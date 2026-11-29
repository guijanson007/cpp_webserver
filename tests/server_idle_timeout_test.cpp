// WEB-13: idle connections are closed after ServerConfig::idleTimeout.
//
// In-process test of the public Server API (fixture in ServerTestHelpers.h), plus
// ServerConfig::idleTimeout (seconds) and ServerConfig::sweepInterval (periodic sweep timer).
// Each test takes 1-3 s (idleTimeout is whole seconds).
#include "ServerTestHelpers.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "http/Response.h"

using namespace std::chrono_literals;
using test_support::Clock;
using test_support::PeerState;
using test_support::poll;

namespace
{
    constexpr std::string_view GET_ROOT = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    constexpr std::string_view BODY = "Hello, World!";

    class ServerIdleTimeoutTest : public test_support::ServerFixture
    {
    protected:
        void startServer(std::chrono::seconds idleTimeout)
        {
            http::Router router;
            router.add(http::HttpMethod::GET, "/",
                       [](const http::Request &)
                       {
                           return http::Response(http::StatusCode::Ok, std::string(BODY), "Content-Type: text/plain",
                                                 false);
                       });

            ServerFixture::startServer(
                    ServerConfig{
                            .maxConnections = 1000,
                            .backlogSize = 1000,
                            .rootDirectory = std::nullopt,
                            .idleTimeout = idleTimeout,
                            .sweepInterval = 50ms,
                    },
                    std::move(router));
        }

        // Sends GET / and pumps until the full response arrived. False if the server closed instead.
        bool request(const FileDescriptor &c)
        {
            if (!test_support::sendAll(c, GET_ROOT))
                return false;
            std::string got;
            bool closed = false;
            pumpUntil(
                    [&]
                    {
                        closed = poll(c, &got) == PeerState::Closed;
                        return closed || got.ends_with(BODY);
                    },
                    2s);
            return !closed && got.starts_with("HTTP/1.1 200") && got.ends_with(BODY);
        }

        // Seconds until the server closes `c`, or a negative value if it is still open after `limit`.
        double secondsUntilClosed(const FileDescriptor &c, std::chrono::milliseconds limit)
        {
            const auto t0 = Clock::now();
            if (!pumpUntil([&] { return poll(c) == PeerState::Closed; }, limit))
                return -1.0;
            return std::chrono::duration<double>(Clock::now() - t0).count();
        }
    };
} // namespace

TEST_F(ServerIdleTimeoutTest, SilentConnectionIsClosedAfterTimeout)
{
    startServer(1s);
    auto c = connectClient();
    const double s = secondsUntilClosed(c, 3s);
    ASSERT_GE(s, 0.0) << "silent connection still open after 3 s with a 1 s timeout";
    EXPECT_GE(s, 0.8) << "closed before the timeout";
    EXPECT_LE(s, 1.5) << "closed too late for a 1 s timeout and a 50 ms sweep";
}

TEST_F(ServerIdleTimeoutTest, ActivityPushesTheDeadlineBack)
{
    startServer(1s);
    auto c = connectClient();
    // 4 requests 0.6 s apart: 2.4 s in total, more than twice the timeout.
    for (int i = 0; i < 4; ++i)
    {
        ASSERT_TRUE(request(c)) << "active connection was closed at request " << i;
        pumpFor(600ms);
    }
    // Then silence: closed about 1 s after the last activity (0.6 s of which already passed).
    const double s = secondsUntilClosed(c, 3s);
    ASSERT_GE(s, 0.0) << "connection never closed once it went idle";
    EXPECT_LE(s, 1.0);
}

// A connection closed by the peer must take its timer entry with it. Otherwise the stale entry,
// keyed by an fd number the next client reuses, expires and closes that innocent client.
TEST_F(ServerIdleTimeoutTest, PeerCloseLeavesNoStaleTimerForReusedFd)
{
    startServer(1s);
    {
        auto a = connectClient();
        ASSERT_TRUE(request(a));
    } // A closes here
    pumpFor(100ms);

    auto b = connectClient(); // usually gets A's old fd number on the server
    for (int i = 0; i < 4; ++i)
    {
        ASSERT_TRUE(request(b)) << "B was closed while active, request " << i;
        pumpFor(600ms);
    }
}

TEST_F(ServerIdleTimeoutTest, ConnectionCloseResponseLeavesNoStaleTimer)
{
    startServer(1s);
    {
        auto a = connectClient();
        constexpr std::string_view req = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        ASSERT_EQ(::send(a.get(), req.data(), req.size(), MSG_NOSIGNAL), static_cast<ssize_t>(req.size()));
        ASSERT_TRUE(pumpUntil([&] { return poll(a) == PeerState::Closed; }, 2s)) << "Connection: close not honoured";
    }
    auto b = connectClient();
    for (int i = 0; i < 4; ++i)
    {
        ASSERT_TRUE(request(b)) << "B was closed while active, request " << i;
        pumpFor(600ms);
    }
}

TEST_F(ServerIdleTimeoutTest, ManySilentConnectionsAreAllClosedAndServerStillServes)
{
    startServer(1s);
    constexpr int count = 100;
    std::vector<FileDescriptor> clients;
    clients.reserve(count);
    for (int i = 0; i < count; ++i)
        clients.push_back(connectOnly());

    auto allClosed = [&]
    { return std::ranges::all_of(clients, [](const auto &c) { return poll(c) == PeerState::Closed; }); };
    EXPECT_TRUE(pumpUntil(allClosed, 3s)) << "some silent connections were never closed";

    auto fresh = connectClient();
    EXPECT_TRUE(request(fresh));
}

// ServerConfigParser documents 0 as "no timeout".
TEST_F(ServerIdleTimeoutTest, ZeroTimeoutDisablesIdleClosing)
{
    startServer(0s);
    auto c = connectClient();
    EXPECT_LT(secondsUntilClosed(c, 1500ms), 0.0) << "--idle-timeout 0 closed an idle connection";
    EXPECT_TRUE(request(c));
}
