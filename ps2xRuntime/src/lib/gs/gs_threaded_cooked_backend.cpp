// MKSM: a cooked backend on its own thread (see gs_threaded_cooked_backend.h).
#include "ThreadNaming.h"
#include "runtime/gs/gs_threaded_cooked_backend.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    // The calls queued since the worker last took the queue: one list of commands, their data in lists by kind.
    struct Batch
    {
        enum class Kind : uint8_t
        {
            Submit,
            LoadClut,
            BeginTransfer,
            Upload,
            Flush,
            TextureFlush,
            Sync,
            VBlank,
            Display, // MKSM: patch 0119
            Picture,
            WriteVram,
            Call,
        };
        struct Cmd
        {
            Kind kind;
            uint32_t index; // into the list of its kind (Upload: into bytes)
            uint32_t size;  // Upload: its bytes
        };
        std::vector<Cmd> cmds;
        std::vector<GSPrimitiveBatch> prims;
        std::vector<std::pair<GSTex0Reg, GSTexClutReg>> cluts;
        std::vector<GSTransferCommand> transfers;
        std::vector<uint8_t> bytes;
        std::vector<GSPresentationRequest> requests;
        std::vector<std::array<uint32_t, 6>> words; // Sync's reason, Picture's settings, WriteVram's arguments
        std::vector<std::function<void()>> calls;

        bool empty() const { return cmds.empty(); }
        void clear()
        {
            cmds.clear();
            prims.clear();
            cluts.clear();
            transfers.clear();
            bytes.clear();
            requests.clear();
            words.clear();
            calls.clear();
        }
    };

    class ThreadedCookedBackend final : public GSRasterBackend
    {
    public:
        explicit ThreadedCookedBackend(std::unique_ptr<GSRasterBackend> inner) : m_inner(std::move(inner))
        {
            if (!m_inner)
                throw std::invalid_argument("threaded cooked GS backend: no backend to wrap");
            m_worker = std::thread([this] {
                ThreadNaming::SetCurrentThreadName("GsThread");
                run();
            });
        }

        ~ThreadedCookedBackend() override
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_wake.notify_all();
            if (m_worker.joinable())
                m_worker.join();
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            call([&] { m_inner->Initialize(vram, vramSize); });
        }
        void Reset() override { call([&] { m_inner->Reset(); }); }

        bool UsesRawCommands() const override { return false; }
        void ReadRegisterState(GSDebugSnapshot &snapshot) const override { m_inner->ReadRegisterState(snapshot); }
        uint64_t GetReadbackCount() const override { return m_inner->GetReadbackCount(); }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::Submit, uint32_t(m_fill.prims.size()), 0u});
            m_fill.prims.push_back(batch);
            queued(lock);
        }
        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::LoadClut, uint32_t(m_fill.cluts.size()), 0u});
            m_fill.cluts.push_back({tex0, texclut});
            queued(lock);
        }
        void BeginTransfer(const GSTransferCommand &command) override
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::BeginTransfer, uint32_t(m_fill.transfers.size()), 0u});
            m_fill.transfers.push_back(command);
            queued(lock);
        }
        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::Upload, uint32_t(m_fill.bytes.size()), sizeBytes});
            if (sizeBytes != 0u)
                m_fill.bytes.insert(m_fill.bytes.end(), data, data + sizeBytes);
            queued(lock);
        }
        void Flush() override { simple(Batch::Kind::Flush, {}); }
        void TextureFlush() override { simple(Batch::Kind::TextureFlush, {}); }
        void Sync(GSSyncReason reason) override { simple(Batch::Kind::Sync, {uint32_t(reason)}); }
        void VBlank(const GSPresentationRequest &request) override
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::VBlank, uint32_t(m_fill.requests.size()), 0u});
            m_fill.requests.push_back(request);
            queued(lock);
        }
        void SetPictureSettings(uint32_t samples, bool progressive) override
        {
            simple(Batch::Kind::Picture, {samples, progressive ? 1u : 0u});
        }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            simple(Batch::Kind::WriteVram, {psm, base, bw, x, y, value});
        }

        PresentationFrame Present(const GSPresentationRequest &request) override { return m_inner->Present(request); }

        void DisplayChanged(const GSPresentationRequest &request) override // MKSM: patch 0119
        {
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({Batch::Kind::Display, uint32_t(m_fill.requests.size()), 0u});
            m_fill.requests.push_back(request);
            queued(lock);
        }

        void WaitIdle() override
        {
            if (m_done.load(std::memory_order_acquire) == m_queuedCount.load(std::memory_order_acquire))
                return;
            call([] {});
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            bool cleared = false;
            call([&] { cleared = m_inner->ClearFramebuffer(context, rgba); });
            return cleared;
        }
        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            uint32_t n = 0;
            call([&] { n = m_inner->ConsumeLocalToHostBytes(dst, maxBytes); });
            return n;
        }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            uint32_t value = 0;
            call([&] { value = m_inner->ReadVram(psm, base, bw, x, y); });
            return value;
        }
        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            call([&] { m_inner->SnapshotVram(out); });
        }
        GSTransferSnapshot GetTransferSnapshot() const override
        {
            GSTransferSnapshot snapshot{};
            call([&] { snapshot = m_inner->GetTransferSnapshot(); });
            return snapshot;
        }

    private:
        // How far the producers may run ahead of the worker (commands), before they wait for it.
        static constexpr size_t kMaxQueued = 1u << 20;

        std::unique_lock<std::mutex> queueLock() const
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_fill.cmds.size() >= kMaxQueued && std::this_thread::get_id() != m_worker.get_id())
                m_drained.wait(lock, [this] { return m_fill.cmds.size() < kMaxQueued || m_stop; });
            return lock;
        }
        void queued(std::unique_lock<std::mutex> &lock) const
        {
            m_queuedCount.fetch_add(1u, std::memory_order_release);
            const bool wake = m_workerWaiting;
            lock.unlock();
            if (wake)
                m_wake.notify_one();
        }
        void simple(Batch::Kind kind, std::initializer_list<uint32_t> values)
        {
            std::array<uint32_t, 6> w{};
            size_t i = 0;
            for (uint32_t v : values)
                w[i++] = v;
            std::unique_lock<std::mutex> lock = queueLock();
            m_fill.cmds.push_back({kind, uint32_t(m_fill.words.size()), 0u});
            m_fill.words.push_back(w);
            queued(lock);
        }
        // runs f on the worker after everything queued before it, and returns when it has run
        void call(std::function<void()> f) const
        {
            if (std::this_thread::get_id() == m_worker.get_id())
            {
                f();
                return;
            }
            bool done = false;
            std::unique_lock<std::mutex> lock(m_mutex);
            m_fill.cmds.push_back({Batch::Kind::Call, uint32_t(m_fill.calls.size()), 0u});
            m_fill.calls.push_back([&f, &done, this] {
                f();
                std::lock_guard<std::mutex> doneLock(m_mutex);
                done = true;
            });
            m_queuedCount.fetch_add(1u, std::memory_order_release);
            m_wake.notify_one();
            m_called.wait(lock, [&] { return done; });
        }

        void run()
        {
            Batch work;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_workerWaiting = true;
                    m_wake.wait(lock, [this] { return m_stop || !m_fill.empty(); });
                    m_workerWaiting = false;
                    if (m_stop && m_fill.empty())
                        return;
                    std::swap(work, m_fill);
                }
                m_drained.notify_all();
                for (const Batch::Cmd &cmd : work.cmds)
                {
                    switch (cmd.kind)
                    {
                    case Batch::Kind::Submit:
                        m_inner->Submit(work.prims[cmd.index]);
                        break;
                    case Batch::Kind::LoadClut:
                        m_inner->LoadClut(work.cluts[cmd.index].first, work.cluts[cmd.index].second);
                        break;
                    case Batch::Kind::BeginTransfer:
                        m_inner->BeginTransfer(work.transfers[cmd.index]);
                        break;
                    case Batch::Kind::Upload:
                        m_inner->UploadImage(cmd.size ? work.bytes.data() + cmd.index : nullptr, cmd.size);
                        break;
                    case Batch::Kind::Flush:
                        m_inner->Flush();
                        break;
                    case Batch::Kind::TextureFlush:
                        m_inner->TextureFlush();
                        break;
                    case Batch::Kind::Sync:
                        m_inner->Sync(GSSyncReason(work.words[cmd.index][0]));
                        break;
                    case Batch::Kind::VBlank:
                        m_inner->VBlank(work.requests[cmd.index]);
                        break;
                    case Batch::Kind::Display:
                        m_inner->DisplayChanged(work.requests[cmd.index]);
                        break;
                    case Batch::Kind::Picture:
                        m_inner->SetPictureSettings(work.words[cmd.index][0], work.words[cmd.index][1] != 0u);
                        break;
                    case Batch::Kind::WriteVram:
                    {
                        const auto &w = work.words[cmd.index];
                        m_inner->WriteVram(w[0], w[1], w[2], w[3], w[4], w[5]);
                        break;
                    }
                    case Batch::Kind::Call:
                        work.calls[cmd.index]();
                        m_called.notify_all();
                        break;
                    }
                }
                m_done.fetch_add(work.cmds.size(), std::memory_order_release);
                work.clear();
            }
        }

        std::unique_ptr<GSRasterBackend> m_inner;
        mutable std::mutex m_mutex;
        mutable std::condition_variable m_wake, m_drained, m_called;
        mutable Batch m_fill;
        mutable bool m_workerWaiting = false;
        mutable std::atomic<uint64_t> m_queuedCount{0}; // calls queued, ever
        std::atomic<uint64_t> m_done{0};                // calls run, ever
        bool m_stop = false;
        std::thread m_worker;
    };
}

std::unique_ptr<GSRasterBackend> CreateThreadedCookedGSBackend(std::unique_ptr<GSRasterBackend> inner)
{
    return std::make_unique<ThreadedCookedBackend>(std::move(inner));
}
