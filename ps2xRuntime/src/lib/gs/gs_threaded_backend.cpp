// MKSM: the GS on its own thread (see gs_threaded_backend.h). Patch 0047.
#include "ThreadNaming.h"
#include "runtime/gs/gs_threaded_backend.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace
{
    static_assert(std::is_trivially_copyable_v<GSPresentationRequest>, "a vertical blank is queued as bytes");

    // A record in the ring: a 16-byte header, then its payload padded to 16 bytes. A record never straddles the end
    // of the ring; a Wrap record fills the rest of it instead.
    struct RecordHeader
    {
        uint16_t op;
        uint16_t small; // GIF path, register address or sync reason
        uint32_t size;  // payload bytes
        uint64_t arg;   // register value
    };
    static_assert(sizeof(RecordHeader) == 16u);

    enum class Op : uint16_t
    {
        Wrap,
        ProcessGIF,
        WriteRegisterRaw,
        UploadImage,
        Flush,
        TextureFlush,
        Sync,
        VBlank,
    };

    constexpr size_t padded(size_t bytes)
    {
        return (bytes + 15u) & ~size_t{15u};
    }

    class ThreadedGSBackend final : public GSRasterBackend
    {
    public:
        ThreadedGSBackend(std::unique_ptr<GSRasterBackend> inner, size_t ringBytes)
            : m_inner(std::move(inner)), m_ring(padded(ringBytes < 4096u ? 4096u : ringBytes))
        {
            if (!m_inner)
                throw std::invalid_argument("threaded GS backend: no backend to wrap");
            m_worker = std::thread([this] {
                ThreadNaming::SetCurrentThreadName("GsThread"); // MKSM: named for the frame panel
                workerLoop();
            });
        }

        ~ThreadedGSBackend() override
        {
            {
                std::lock_guard<std::mutex> produce(m_produceMutex);
                drainLocked();
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop.store(true);
                m_workCv.notify_one();
            }
            m_worker.join();
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->Initialize(vram, vramSize);
        }

        void Reset() override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->Reset();
        }

        bool UsesRawCommands() const override
        {
            return m_inner->UsesRawCommands();
        }

        void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
        {
            if (!data || !size)
                return;
            std::lock_guard<std::mutex> produce(m_produceMutex);
            if (!enqueueLocked(Op::ProcessGIF, static_cast<uint16_t>(path), 0u, data, size))
                m_inner->ProcessGIF(path, data, size);
        }

        void WriteRegisterRaw(uint8_t addr, uint64_t value) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            enqueueLocked(Op::WriteRegisterRaw, addr, value, nullptr, 0u);
        }

        // Observations for the debug panel: straight to the wrapped backend, which locks itself.
        void ReadRegisterState(GSDebugSnapshot &snapshot) const override
        {
            m_inner->ReadRegisterState(snapshot);
        }

        uint64_t GetReadbackCount() const override
        {
            return m_inner->GetReadbackCount();
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            return m_inner->GetTransferSnapshot();
        }

        // The CPU backend's commands (never queued: only raw backends are wrapped).
        void Submit(const GSPrimitiveBatch &batch) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->Submit(batch);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->LoadClut(tex0, texclut);
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->BeginTransfer(command);
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            return m_inner->ClearFramebuffer(context, rgba);
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            if (!data || !sizeBytes)
                return;
            std::lock_guard<std::mutex> produce(m_produceMutex);
            if (!enqueueLocked(Op::UploadImage, 0u, 0u, data, sizeBytes))
                m_inner->UploadImage(data, sizeBytes);
        }

        void Flush() override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            enqueueLocked(Op::Flush, 0u, 0u, nullptr, 0u);
        }

        void TextureFlush() override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            enqueueLocked(Op::TextureFlush, 0u, 0u, nullptr, 0u);
        }

        void Sync(GSSyncReason reason) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            if (reason == GSSyncReason::Reset)
            {
                drainLocked();
                m_inner->Sync(reason);
                return;
            }
            enqueueLocked(Op::Sync, static_cast<uint16_t>(reason), 0u, nullptr, 0u);
        }

        // Called by the host's presentation; the wrapped backend hands over its last picture under its own lock.
        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            return m_inner->Present(request);
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            return m_inner->ConsumeLocalToHostBytes(dst, maxBytes);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            return m_inner->ReadVram(psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->WriteVram(psm, base, bw, x, y, value);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            drainLocked();
            m_inner->SnapshotVram(out);
        }

        void VBlank(const GSPresentationRequest &request) override
        {
            std::lock_guard<std::mutex> produce(m_produceMutex);
            enqueueLocked(Op::VBlank, 0u, 0u, reinterpret_cast<const uint8_t *>(&request), sizeof(request));
        }

        // MKSM: as Present, straight to the wrapped backend, which applies the settings under its own lock.
        void SetPictureSettings(uint32_t samples, bool progressive) override
        {
            m_inner->SetPictureSettings(samples, progressive);
        }

    private:
        // Producer side (m_produceMutex held). Returns false, after draining the ring, for a payload too large for
        // it: the caller then runs the command itself.
        bool enqueueLocked(Op op, uint16_t small, uint64_t arg, const uint8_t *payload, uint32_t size)
        {
            const size_t ringSize = m_ring.size();
            const size_t total = sizeof(RecordHeader) + padded(size);
            if (total > ringSize / 2u)
            {
                drainLocked();
                return false;
            }
            uint64_t write = m_write.load(std::memory_order_relaxed);
            const size_t offset = static_cast<size_t>(write % ringSize);
            const size_t pad = (offset + total > ringSize) ? ringSize - offset : 0u;
            producerWait([&] { return write + pad + total - m_read.load() <= ringSize; });
            if (pad != 0u)
            {
                const RecordHeader wrap{static_cast<uint16_t>(Op::Wrap), 0u, 0u, 0u};
                std::memcpy(m_ring.data() + offset, &wrap, sizeof(wrap));
                write += pad;
            }
            uint8_t *record = m_ring.data() + static_cast<size_t>(write % ringSize);
            const RecordHeader header{static_cast<uint16_t>(op), small, size, arg};
            std::memcpy(record, &header, sizeof(header));
            if (size != 0u)
                std::memcpy(record + sizeof(header), payload, size);
            m_write.store(write + total);
            if (m_workerSleeping.load())
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_workCv.notify_one();
            }
            return true;
        }

        void drainLocked() const
        {
            producerWait([&] { return m_read.load() == m_write.load(); });
        }

        template <typename Predicate>
        void producerWait(Predicate ready) const
        {
            for (int spin = 0; spin < 64; ++spin)
            {
                if (ready())
                    return;
                std::this_thread::yield();
            }
            std::unique_lock<std::mutex> lock(m_mutex);
            m_producerSleeping.store(true);
            m_doneCv.wait(lock, ready);
            m_producerSleeping.store(false);
        }

        void workerLoop()
        {
            const size_t ringSize = m_ring.size();
            for (;;)
            {
                const uint64_t read = m_read.load(std::memory_order_relaxed);
                // MKSM: the worker waits a moment for the next record before it sleeps: the game thread then rarely
                // has to wake it (a system call for every packet of a frame otherwise)
                if (read == m_write.load())
                {
                    const auto spinUntil = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
                    do
                        std::this_thread::yield();
                    while (read == m_write.load() && !m_stop.load() && std::chrono::steady_clock::now() < spinUntil);
                }
                if (read == m_write.load())
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_workerSleeping.store(true);
                    m_workCv.wait(lock, [&] { return m_write.load() != read || m_stop.load(); });
                    m_workerSleeping.store(false);
                    if (m_write.load() == read && m_stop.load())
                        return;
                    continue;
                }
                const size_t offset = static_cast<size_t>(read % ringSize);
                RecordHeader header;
                std::memcpy(&header, m_ring.data() + offset, sizeof(header));
                uint64_t next = 0;
                if (static_cast<Op>(header.op) == Op::Wrap)
                {
                    next = read + (ringSize - offset);
                }
                else
                {
                    run(header, m_ring.data() + offset + sizeof(header));
                    next = read + sizeof(header) + padded(header.size);
                }
                m_read.store(next);
                if (m_producerSleeping.load())
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_doneCv.notify_one();
                }
            }
        }

        void run(const RecordHeader &header, const uint8_t *payload)
        {
            try
            {
                switch (static_cast<Op>(header.op))
                {
                case Op::ProcessGIF:
                    m_inner->ProcessGIF(header.small, payload, header.size);
                    break;
                case Op::WriteRegisterRaw:
                    m_inner->WriteRegisterRaw(static_cast<uint8_t>(header.small), header.arg);
                    break;
                case Op::UploadImage:
                    m_inner->UploadImage(payload, header.size);
                    break;
                case Op::Flush:
                    m_inner->Flush();
                    break;
                case Op::TextureFlush:
                    m_inner->TextureFlush();
                    break;
                case Op::Sync:
                    m_inner->Sync(static_cast<GSSyncReason>(header.small));
                    break;
                case Op::VBlank:
                {
                    GSPresentationRequest request;
                    std::memcpy(&request, payload, sizeof(request));
                    m_inner->VBlank(request);
                    break;
                }
                case Op::Wrap:
                    break;
                }
            }
            catch (const std::exception &e)
            {
                if (!m_reportedError.exchange(true))
                    std::cerr << "[gs-thread] the GS backend failed: " << e.what() << std::endl;
            }
        }

        std::unique_ptr<GSRasterBackend> m_inner;
        std::vector<uint8_t> m_ring;
        std::atomic<uint64_t> m_write{0}; // bytes queued, published by the producer
        std::atomic<uint64_t> m_read{0};  // bytes run, published by the worker
        mutable std::mutex m_produceMutex; // one producer at a time (the EE thread; the host's debug readbacks)
        mutable std::mutex m_mutex;        // sleeping and waking only
        mutable std::condition_variable m_workCv;
        mutable std::condition_variable m_doneCv;
        mutable std::atomic<bool> m_workerSleeping{false};
        mutable std::atomic<bool> m_producerSleeping{false};
        std::atomic<bool> m_stop{false};
        std::atomic<bool> m_reportedError{false};
        std::thread m_worker;
    };
}

std::unique_ptr<GSRasterBackend> CreateThreadedGSBackend(std::unique_ptr<GSRasterBackend> inner, size_t ringBytes)
{
    return std::make_unique<ThreadedGSBackend>(std::move(inner), ringBytes);
}
