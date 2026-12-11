#include "MiniTest.h"
#include "runtime/ps2_discord_rpc.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <cstdio>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace
{
    using namespace ps2_discord_rpc;

    Activity sampleActivity()
    {
        Activity a;
        a.details = "Playing Mortal Kombat: Shaolin Monks";
        a.startUnix = 1765000000;
        return a;
    }

#if !defined(_WIN32)
    // A fake Discord on a unix socket: accepts one connection, expects a handshake, answers READY, expects
    // SET_ACTIVITY, sends a PING and expects the PONG.
    struct FakeDiscord
    {
        std::string path;
        int listenFd = -1;
        std::thread thread;
        std::string handshake, activity, pong;
        bool gotPong = false;
        bool silent = false; // reads the handshake, never answers

        bool start()
        {
            char name[] = "/tmp/mksm-discord-test-XXXXXX";
            const int tmp = mkstemp(name);
            if (tmp < 0)
                return false;
            ::close(tmp);
            ::unlink(name);
            path = name;
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            path.copy(addr.sun_path, path.size());
            listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (listenFd < 0 || ::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
                ::listen(listenFd, 1) != 0)
                return false;
            thread = std::thread([this] { serve(); });
            return true;
        }

        static bool readFrameFrom(int fd, uint32_t &op, std::string &json)
        {
            uint8_t header[8];
            uint32_t len = 0;
            if (!readAll(fd, header, 8) || !decodeHeader(header, op, len))
                return false;
            std::vector<uint8_t> body(len);
            if (len && !readAll(fd, body.data(), len))
                return false;
            json.assign(body.begin(), body.end());
            return true;
        }

        void serve()
        {
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0)
                return;
            uint32_t op = 0;
            std::string json;
            if (readFrameFrom(fd, op, json) && op == OpHandshake)
            {
                handshake = json;
                if (silent)
                {
                    readFrameFrom(fd, op, json); // blocks until the client disconnects
                    ::close(fd);
                    return;
                }
                const auto ready = encodeFrame(OpFrame, "{\"cmd\":\"DISPATCH\",\"evt\":\"READY\",\"data\":{}}");
                writeAll(fd, ready.data(), ready.size());
                if (readFrameFrom(fd, op, json) && op == OpFrame)
                {
                    activity = json;
                    const auto ping = encodeFrame(OpPing, "{\"n\":7}");
                    writeAll(fd, ping.data(), ping.size());
                    if (readFrameFrom(fd, op, json) && op == OpPong)
                    {
                        pong = json;
                        gotPong = true;
                    }
                }
            }
            ::close(fd);
        }

        ~FakeDiscord()
        {
            if (listenFd >= 0)
                ::shutdown(listenFd, SHUT_RDWR);
            if (thread.joinable())
                thread.join();
            if (listenFd >= 0)
                ::close(listenFd);
            if (!path.empty())
                ::unlink(path.c_str());
        }
    };

    Handle connectFake(void *user)
    {
        return connectUnixSocket(*static_cast<std::string *>(user));
    }

    Handle connectNothing(void *)
    {
        return invalidHandle();
    }
#endif
}

// MKSM: the Discord Rich Presence client (runtime/ps2_discord_rpc.h).
void register_ps2_discord_rpc_tests()
{
    MiniTest::Case("PS2DiscordRpc", [](TestCase &tc)
    {
        tc.Run("a frame is a little-endian opcode, a little-endian length and the JSON", [](TestCase &t)
        {
            const std::vector<uint8_t> f = encodeFrame(OpFrame, "{\"a\":1}");
            t.Equals(f.size(), size_t(8 + 7), "the frame is 8 header bytes and the payload");
            t.Equals(int(f[0]), 1, "opcode 1, low byte first");
            t.Equals(int(f[1]) + int(f[2]) + int(f[3]), 0, "the opcode's other bytes are zero");
            t.Equals(int(f[4]), 7, "length 7, low byte first");
            t.Equals(std::string(f.begin() + 8, f.end()), std::string("{\"a\":1}"), "the payload follows the header");

            std::string big(300, 'x');
            const std::vector<uint8_t> g = encodeFrame(OpHandshake, big);
            t.Equals(int(g[4]), 0x2C, "length 300 = 0x012C, low byte 0x2C");
            t.Equals(int(g[5]), 0x01, "length 300 = 0x012C, next byte 0x01");
            uint32_t op = 99, len = 0;
            t.IsTrue(decodeHeader(g.data(), op, len), "the header decodes");
            t.Equals(op, 0u, "the opcode decodes");
            t.Equals(len, 300u, "the length decodes");
            const uint8_t tooLong[8] = {1, 0, 0, 0, 0, 0, 1, 0}; // 65536 + ... = 0x00010000
            t.IsTrue(decodeHeader(tooLong, op, len), "65536 is still accepted");
            const uint8_t huge[8] = {1, 0, 0, 0, 1, 0, 1, 0};
            t.IsFalse(decodeHeader(huge, op, len), "a length above 64 KiB is refused");
        });

        tc.Run("JSON strings are escaped", [](TestCase &t)
        {
            t.Equals(jsonEscape("a\"b\\c\nd\te"), std::string("a\\\"b\\\\c\\nd\\te"), "quote, backslash, newline, tab");
            t.Equals(jsonEscape(std::string("x\x01y")), std::string("x\\u0001y"), "control characters become \\u00XX");
            t.Equals(jsonEscape("Sh\xC3\xA3o"), std::string("Sh\xC3\xA3o"), "UTF-8 passes through unchanged");
        });

        tc.Run("the handshake and the activity are the JSON Discord expects", [](TestCase &t)
        {
            t.Equals(handshakeJson("123456789"), std::string("{\"v\":1,\"client_id\":\"123456789\"}"),
                     "the handshake carries version 1 and the client id");
            t.Equals(setActivityJson(sampleActivity(), 4242, "1"),
                     std::string("{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":4242,\"activity\":{\"details\":"
                                 "\"Playing Mortal Kombat: Shaolin Monks\",\"timestamps\":{\"start\":1765000000}}},"
                                 "\"nonce\":\"1\"}"),
                     "details and start time, no empty fields");
            Activity a = sampleActivity();
            a.state = "Goro's Lair";
            a.largeImage = "icon";
            a.largeText = "MKSM";
            const std::string json = setActivityJson(a, 1, "2");
            t.IsTrue(json.find("\"state\":\"Goro's Lair\"") != std::string::npos, "the state is included when set");
            t.IsTrue(json.find("\"assets\":{\"large_image\":\"icon\",\"large_text\":\"MKSM\"}") != std::string::npos,
                     "the assets are included when set");
        });

#if !defined(_WIN32)
        tc.Run("the client talks to a fake Discord: handshake, activity, pong", [](TestCase &t)
        {
            FakeDiscord fake;
            t.IsTrue(fake.start(), "the fake Discord listens");
            Client client("987654321", sampleActivity());
            client.setConnector(connectFake, &fake.path);
            client.start();
            for (int i = 0; i < 200 && !fake.gotPong; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            client.stop();
            t.Equals(fake.handshake, std::string("{\"v\":1,\"client_id\":\"987654321\"}"), "the handshake arrived");
            t.IsTrue(fake.activity.find("\"cmd\":\"SET_ACTIVITY\"") != std::string::npos, "the activity arrived");
            t.IsTrue(fake.activity.find("Playing Mortal Kombat: Shaolin Monks") != std::string::npos,
                     "the activity holds the text");
            t.IsTrue(fake.gotPong, "the PING was answered with a PONG");
            t.Equals(fake.pong, std::string("{\"n\":7}"), "the PONG repeats the PING's payload");
            t.Equals(client.activitiesSent(), 1u, "one activity was sent");
        });

        tc.Run("without Discord the client stays silent and stops at once", [](TestCase &t)
        {
            Client client("1", sampleActivity());
            client.setConnector(connectNothing, nullptr);
            client.setRetryInterval(std::chrono::milliseconds(5));
            client.start();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto begin = std::chrono::steady_clock::now();
            client.stop();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
            t.IsTrue(ms.count() < 1000, "stop() returns without waiting for a retry");
            t.Equals(client.activitiesSent(), 0u, "nothing was sent");
        });

        tc.Run("stop() wakes a client blocked on a silent Discord", [](TestCase &t)
        {
            FakeDiscord fake;
            fake.silent = true;
            t.IsTrue(fake.start(), "the fake Discord listens");
            Client client("1", sampleActivity());
            client.setConnector(connectFake, &fake.path);
            client.start();
            std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the client waits for READY
            const auto begin = std::chrono::steady_clock::now();
            client.stop();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
            t.IsTrue(ms.count() < 1000, "stop() returned while the client was blocked reading");
            t.Equals(client.activitiesSent(), 0u, "no activity without READY");
        });
#endif
    });
}
