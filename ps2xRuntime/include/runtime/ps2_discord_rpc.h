#ifndef PS2_DISCORD_RPC_H
#define PS2_DISCORD_RPC_H

// MKSM: a minimal client for Discord's local IPC ("Rich Presence"), header only.
//
// Discord listens on a local pipe (Windows: \\?\pipe\discord-ipc-0 .. -9; Linux/macOS: a unix socket named
// discord-ipc-0 .. -9 in $XDG_RUNTIME_DIR, $TMPDIR or /tmp). Every message is a frame: a little-endian uint32 opcode,
// a little-endian uint32 length, then that many bytes of JSON. The client sends a handshake (opcode 0,
// {"v":1,"client_id":"..."}), Discord answers with a READY dispatch (opcode 1), then the client sends SET_ACTIVITY
// frames (opcode 1). Discord may send PING (3), which is answered with PONG (4) carrying the same payload, or CLOSE (2).
//
// The client runs on a thread of its own and never blocks the caller; when Discord is not running it only retries
// to connect every few seconds, silently. Nothing here talks to the network.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace ps2_discord_rpc
{
    enum Opcode : uint32_t
    {
        OpHandshake = 0,
        OpFrame = 1,
        OpClose = 2,
        OpPing = 3,
        OpPong = 4,
    };

    // ---- framing and JSON (pure functions) ----

    inline std::vector<uint8_t> encodeFrame(uint32_t opcode, const std::string &json)
    {
        std::vector<uint8_t> out(8u + json.size());
        const uint32_t len = static_cast<uint32_t>(json.size());
        for (int i = 0; i < 4; ++i)
        {
            out[i] = static_cast<uint8_t>(opcode >> (8 * i));
            out[4 + i] = static_cast<uint8_t>(len >> (8 * i));
        }
        for (size_t i = 0; i < json.size(); ++i)
            out[8 + i] = static_cast<uint8_t>(json[i]);
        return out;
    }

    // Decodes the header of a frame (8 bytes); false when the length is above the sanity limit (64 KiB).
    inline bool decodeHeader(const uint8_t *header, uint32_t &opcode, uint32_t &length)
    {
        opcode = 0;
        length = 0;
        for (int i = 0; i < 4; ++i)
        {
            opcode |= static_cast<uint32_t>(header[i]) << (8 * i);
            length |= static_cast<uint32_t>(header[4 + i]) << (8 * i);
        }
        return length <= 65536u;
    }

    inline std::string jsonEscape(const std::string &text)
    {
        std::string out;
        out.reserve(text.size() + 2);
        for (const unsigned char c : text)
        {
            switch (c)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                }
                else
                {
                    out += static_cast<char>(c); // UTF-8 bytes pass through
                }
            }
        }
        return out;
    }

    struct Activity
    {
        std::string details;    // first line ("Playing Mortal Kombat: Shaolin Monks")
        std::string state;      // second line, omitted when empty
        std::string largeImage; // key of an asset uploaded to the Discord application, omitted when empty
        std::string largeText;  // tooltip of the large image, omitted when empty
        int64_t startUnix = 0;  // start of the elapsed-time counter (seconds since the epoch), omitted when 0
    };

    inline std::string handshakeJson(const std::string &clientId)
    {
        return "{\"v\":1,\"client_id\":\"" + jsonEscape(clientId) + "\"}";
    }

    inline std::string setActivityJson(const Activity &a, uint32_t pid, const std::string &nonce)
    {
        std::string act = "{\"details\":\"" + jsonEscape(a.details) + "\"";
        if (!a.state.empty())
            act += ",\"state\":\"" + jsonEscape(a.state) + "\"";
        if (a.startUnix != 0)
            act += ",\"timestamps\":{\"start\":" + std::to_string(a.startUnix) + "}";
        if (!a.largeImage.empty())
        {
            act += ",\"assets\":{\"large_image\":\"" + jsonEscape(a.largeImage) + "\"";
            if (!a.largeText.empty())
                act += ",\"large_text\":\"" + jsonEscape(a.largeText) + "\"";
            act += "}";
        }
        act += "}";
        return "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) + ",\"activity\":" + act +
               "},\"nonce\":\"" + jsonEscape(nonce) + "\"}";
    }

    // ---- transport ----

#if defined(_WIN32)
    using Handle = HANDLE;
    inline Handle invalidHandle() { return INVALID_HANDLE_VALUE; }

    inline Handle connectPipe(int index)
    {
        const std::string name = "\\\\?\\pipe\\discord-ipc-" + std::to_string(index);
        HANDLE h = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        return h;
    }
    inline bool writeAll(Handle h, const uint8_t *data, size_t n)
    {
        while (n > 0)
        {
            DWORD done = 0;
            if (!WriteFile(h, data, static_cast<DWORD>(n), &done, nullptr) || done == 0)
                return false;
            data += done;
            n -= done;
        }
        return true;
    }
    inline bool readAll(Handle h, uint8_t *data, size_t n)
    {
        while (n > 0)
        {
            DWORD done = 0;
            if (!ReadFile(h, data, static_cast<DWORD>(n), &done, nullptr) || done == 0)
                return false;
            data += done;
            n -= done;
        }
        return true;
    }
    inline void interrupt(Handle h) { CancelIoEx(h, nullptr); } // wakes a read blocked on another thread
    inline void closeHandle(Handle h) { CloseHandle(h); }
    inline uint32_t currentPid() { return static_cast<uint32_t>(GetCurrentProcessId()); }
#else
    using Handle = int;
    inline Handle invalidHandle() { return -1; }

    inline Handle connectUnixSocket(const std::string &path)
    {
        sockaddr_un addr{};
        if (path.size() >= sizeof(addr.sun_path))
            return -1;
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        addr.sun_family = AF_UNIX;
        path.copy(addr.sun_path, path.size());
        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            ::close(fd);
            return -1;
        }
        return fd;
    }
    inline Handle connectPipe(int index)
    {
        std::vector<std::string> dirs;
        for (const char *var : {"XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP"})
            if (const char *v = std::getenv(var))
                if (*v)
                    dirs.emplace_back(v);
        dirs.emplace_back("/tmp");
        for (const std::string &d : dirs)
        {
            const Handle h = connectUnixSocket(d + "/discord-ipc-" + std::to_string(index));
            if (h >= 0)
                return h;
        }
        return -1;
    }
    inline bool writeAll(Handle h, const uint8_t *data, size_t n)
    {
        while (n > 0)
        {
            const ssize_t done = ::send(h, data, n, MSG_NOSIGNAL);
            if (done <= 0)
            {
                if (done < 0 && errno == EINTR)
                    continue;
                return false;
            }
            data += done;
            n -= static_cast<size_t>(done);
        }
        return true;
    }
    inline bool readAll(Handle h, uint8_t *data, size_t n)
    {
        while (n > 0)
        {
            const ssize_t done = ::recv(h, data, n, 0);
            if (done <= 0)
            {
                if (done < 0 && errno == EINTR)
                    continue;
                return false;
            }
            data += done;
            n -= static_cast<size_t>(done);
        }
        return true;
    }
    inline void interrupt(Handle h) { ::shutdown(h, SHUT_RDWR); }
    inline void closeHandle(Handle h) { ::close(h); }
    inline uint32_t currentPid() { return static_cast<uint32_t>(::getpid()); }
#endif

    // ---- the client ----

    class Client
    {
    public:
        // connect: how a connection to Discord is opened (default: pipes 0..9); retry: pause between attempts.
        using ConnectFn = Handle (*)(void *);

        Client(std::string clientId, Activity activity) : m_clientId(std::move(clientId)), m_activity(std::move(activity)) {}
        ~Client() { stop(); }
        Client(const Client &) = delete;
        Client &operator=(const Client &) = delete;

        // Test hook: replaces the search of pipes 0..9 (call before start()).
        void setConnector(ConnectFn fn, void *user)
        {
            m_connectFn = fn;
            m_connectUser = user;
        }
        void setRetryInterval(std::chrono::milliseconds d) { m_retry = d; }

        void start()
        {
            if (m_thread.joinable())
                return;
            m_thread = std::thread([this] { run(); });
        }

        void stop()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
                const Handle h = m_handle.load();
                if (h != invalidHandle())
                    interrupt(h);
            }
            m_cv.notify_all();
            if (m_thread.joinable())
                m_thread.join();
        }

        uint32_t activitiesSent() const { return m_sent.load(); }

    private:
        bool stopping()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_stop;
        }

        Handle open()
        {
            if (m_connectFn)
                return m_connectFn(m_connectUser);
            for (int i = 0; i < 10; ++i)
            {
                const Handle h = connectPipe(i);
                if (h != invalidHandle())
                    return h;
            }
            return invalidHandle();
        }

        bool sendFrame(Handle h, uint32_t opcode, const std::string &json)
        {
            const std::vector<uint8_t> frame = encodeFrame(opcode, json);
            return writeAll(h, frame.data(), frame.size());
        }

        bool readFrame(Handle h, uint32_t &opcode, std::string &json)
        {
            uint8_t header[8];
            uint32_t length = 0;
            if (!readAll(h, header, sizeof(header)) || !decodeHeader(header, opcode, length))
                return false;
            std::vector<uint8_t> body(length);
            if (length > 0 && !readAll(h, body.data(), length))
                return false;
            json.assign(body.begin(), body.end());
            return true;
        }

        // One connection: handshake, wait for READY, set the activity, then answer pings until the link drops.
        void session(Handle h)
        {
            if (!sendFrame(h, OpHandshake, handshakeJson(m_clientId)))
                return;
            uint32_t opcode = 0;
            std::string json;
            if (!readFrame(h, opcode, json) || opcode != OpFrame || json.find("READY") == std::string::npos)
                return;
            const std::string nonce = std::to_string(++m_nonce);
            if (!sendFrame(h, OpFrame, setActivityJson(m_activity, currentPid(), nonce)))
                return;
            ++m_sent;
            while (readFrame(h, opcode, json))
            {
                if (opcode == OpPing)
                {
                    if (!sendFrame(h, OpPong, json))
                        return;
                }
                else if (opcode == OpClose)
                {
                    return;
                }
                // anything else (the SET_ACTIVITY reply, events) is ignored
            }
        }

        void run()
        {
            while (!stopping())
            {
                const Handle h = open();
                if (h != invalidHandle())
                {
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_handle.store(h);
                        if (m_stop)
                        {
                            m_handle.store(invalidHandle());
                            closeHandle(h);
                            return;
                        }
                    }
                    session(h);
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_handle.store(invalidHandle());
                    }
                    closeHandle(h);
                }
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait_for(lock, m_retry, [this] { return m_stop; });
            }
        }

        std::string m_clientId;
        Activity m_activity;
        ConnectFn m_connectFn = nullptr;
        void *m_connectUser = nullptr;
        std::chrono::milliseconds m_retry{15000};
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_stop = false;
        std::atomic<Handle> m_handle{invalidHandle()};
        std::atomic<uint32_t> m_sent{0};
        uint32_t m_nonce = 0;
        std::thread m_thread;
    };
}

#endif
