// Shared fixture for in-process Server tests (WEB-13 idle timeouts, WEB-17 buffers).
//
// Uses the public Server API only:
//   Server(ServerConfig, network::EpollReactor &, http::Router);  Result<void> start();
// The test drives the reactor itself with reactor.run(). The fixture registers its own 20 ms tick
// timerfd in the same reactor so run() never blocks for long, without relying on the server's sweep
// timer (with idleTimeout 0 the server may legitimately never wake up).
// Clients are non-blocking sockets on 127.0.0.1.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "common/FileDescriptor.h"
#include "http/Router.h"
#include "network/EpollReactor.h"
#include "server/Server.h"
#include "server/ServerConfig.h"

namespace test_support
{
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    // Asks the kernel for a free port. Small race with other processes, fine for a test.
    inline int freePort()
    {
        FileDescriptor s(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(s.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            return -1;
        socklen_t len = sizeof(addr);
        ::getsockname(s.get(), reinterpret_cast<sockaddr *>(&addr), &len);
        return ntohs(addr.sin_port);
    }

    enum class PeerState : std::uint8_t
    {
        Open,
        Closed
    };

    // Reads what is available (at most `maxBytes`) into `into`. Closed on EOF or reset.
    inline PeerState poll(const FileDescriptor &c, std::string *into = nullptr,
                          std::size_t maxBytes = std::numeric_limits<std::size_t>::max())
    {
        std::array<char, 4096> buf{};
        std::size_t total = 0;
        while (total < maxBytes)
        {
            const std::size_t want = std::min(buf.size(), maxBytes - total);
            const ssize_t n = ::recv(c.get(), buf.data(), want, 0);
            if (n > 0)
            {
                if (into)
                    into->append(buf.data(), static_cast<std::size_t>(n));
                total += static_cast<std::size_t>(n);
                continue;
            }
            if (n == 0)
                return PeerState::Closed;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return PeerState::Open;
            if (errno == EINTR)
                continue;
            return PeerState::Closed; // ECONNRESET and friends
        }
        return PeerState::Open;
    }

    // Sends all of `data` on a non-blocking socket that is expected to have room (small payloads).
    inline bool sendAll(const FileDescriptor &c, std::string_view data)
    {
        return ::send(c.get(), data.data(), data.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(data.size());
    }

    class ServerFixture : public ::testing::Test
    {
    protected:
        // Fills in ip and port, then starts a server with `router` on a fresh reactor.
        void startServer(ServerConfig config, http::Router router)
        {
            m_port = freePort();
            ASSERT_GT(m_port, 0);
            config.ip = "127.0.0.1";
            config.port = m_port;

            m_reactor = std::make_unique<network::EpollReactor>();
            armTestTick();
            m_server = std::make_unique<Server>(std::move(config), *m_reactor, std::move(router));
            auto started = m_server->start();
            ASSERT_TRUE(started.ok()) << started.error().message();
        }

        // A connected non-blocking client; the server has accepted it when this returns.
        FileDescriptor connectClient(int receiveBufferBytes = 0)
        {
            FileDescriptor c = connectOnly(receiveBufferBytes);
            pumpFor(20ms);
            return c;
        }

        // Starts the connect without running the reactor (for opening many clients quickly).
        // A non-zero `receiveBufferBytes` sets SO_RCVBUF before connect (it bounds the TCP window).
        [[nodiscard]] FileDescriptor connectOnly(int receiveBufferBytes = 0) const
        {
            FileDescriptor c(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
            if (receiveBufferBytes > 0)
            {
                EXPECT_EQ(::setsockopt(c.get(), SOL_SOCKET, SO_RCVBUF, &receiveBufferBytes, sizeof(receiveBufferBytes)),
                          0);
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(m_port));
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const int r = ::connect(c.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
            EXPECT_TRUE(r == 0 || errno == EINPROGRESS) << std::strerror(errno);
            return c;
        }

        // Runs the reactor until `done()` is true or `limit` passes. Returns whether done() became true.
        bool pumpUntil(const std::function<bool()> &done, std::chrono::milliseconds limit)
        {
            const auto deadline = Clock::now() + limit;
            while (Clock::now() < deadline)
            {
                if (done())
                    return true;
                auto r = m_reactor->run(); // wakes at least every 20 ms (test tick)
                EXPECT_TRUE(r.ok());
            }
            return done();
        }

        void pumpFor(std::chrono::milliseconds d)
        {
            pumpUntil([] { return false; }, d);
        }

        int m_port{-1};
        std::unique_ptr<network::EpollReactor> m_reactor;
        std::unique_ptr<Server> m_server;
        FileDescriptor m_tick;

    private:
        // Test-owned periodic timer in the same reactor: keeps pumpUntil() from blocking.
        void armTestTick()
        {
            m_tick = FileDescriptor(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
            ASSERT_TRUE(m_tick.valid());
            itimerspec its{.it_interval = {.tv_sec = 0, .tv_nsec = 20'000'000},
                           .it_value = {.tv_sec = 0, .tv_nsec = 20'000'000}};
            ASSERT_EQ(::timerfd_settime(m_tick.get(), 0, &its, nullptr), 0);
            auto added = m_reactor->add(m_tick.get(), EPOLLIN,
                                        [](int fd, uint32_t)
                                        {
                                            std::uint64_t n{};
                                            static_cast<void>(::read(fd, &n, sizeof(n)));
                                        });
            ASSERT_TRUE(added.ok());
        }
    };
} // namespace test_support
