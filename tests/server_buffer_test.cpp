// WEB-17: the per-connection read and write buffers in Server::clientCallback and Server::flush().
//
// In-process tests over loopback (fixture in ServerTestHelpers.h). They pin the framing behaviour
// that the M5 buffer work (parse from an offset, compact once; sendfile) must keep:
//   read side:  partial requests survive across reads, pipelined requests are answered in order,
//               a trailing partial request is kept, a parse error closes and drops what follows.
//   write side: a response bigger than the socket buffers reaches a slow reader byte-exact (the
//               EPOLLOUT path), other clients are served meanwhile, close and half-close flush first.
// EPOLLOUT is not observable from outside; the proof is that every byte arrives while the reader
// is slower than the server.
#include "ServerTestHelpers.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <vector>

#include "http/Response.h"

using namespace std::chrono_literals;
using test_support::PeerState;
using test_support::poll;
using test_support::sendAll;

namespace
{
    constexpr std::string_view GET_ROOT = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    constexpr std::string_view GET_BIG = "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
    constexpr std::string_view HELLO = "Hello, World!";

    // Larger than any loopback socket buffer pair the kernel autotunes to (tcp_wmem max is 4 MiB by
    // default), so the server must stop on EAGAIN and resume on EPOLLOUT.
    constexpr std::size_t BIG_SIZE = std::size_t{8} * 1024 * 1024;
    // Small client receive window (the kernel doubles it): keeps the in-flight data below BIG_SIZE.
    constexpr int SMALL_RCVBUF = 128 * 1024;
    // Bytes a slow reader takes per reactor pass.
    constexpr std::size_t SLOW_CHUNK = std::size_t{64} * 1024;

    // Deterministic, non-repeating-at-a-glance content so a dropped or duplicated chunk shows up.
    std::string makeBigBody()
    {
        std::string s(BIG_SIZE, '\0');
        std::uint32_t x = 2463534242U;
        for (char &ch: s)
        {
            x ^= x << 13U;
            x ^= x >> 17U;
            x ^= x << 5U;
            ch = static_cast<char>('a' + (x % 26U));
        }
        return s;
    }

    std::string postEcho(std::string_view body, std::string_view extraHeaders = "")
    {
        return std::string("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: ") + std::to_string(body.size()) +
               "\r\n" + std::string(extraHeaders) + "\r\n" + std::string(body);
    }

    struct ParsedResponse
    {
        int status{0};
        std::string head;
        std::string body;
    };

    // Splits a byte stream into complete responses (framed by Content-Length). An incomplete tail is
    // ignored. `bodyless[i]` marks response i as the answer to a HEAD (Content-Length, no body bytes).
    std::vector<ParsedResponse> splitResponses(std::string_view stream, const std::vector<bool> &bodyless = {})
    {
        std::vector<ParsedResponse> out;
        while (true)
        {
            const auto headEnd = stream.find("\r\n\r\n");
            if (headEnd == std::string_view::npos)
                return out;
            const std::string_view head = stream.substr(0, headEnd + 4);

            constexpr std::string_view CL = "Content-Length: ";
            std::size_t length = 0;
            if (const auto pos = head.find(CL); pos != std::string_view::npos)
                length =
                        std::stoul(std::string(head.substr(pos + CL.size(), head.find("\r\n", pos) - pos - CL.size())));
            if (out.size() < bodyless.size() && bodyless[out.size()])
                length = 0;

            if (stream.size() - head.size() < length)
                return out;

            ParsedResponse r;
            r.status = std::stoi(std::string(head.substr(9, 3))); // "HTTP/1.1 200 ..."
            r.head = std::string(head);
            r.body = std::string(stream.substr(head.size(), length));
            out.push_back(std::move(r));
            stream.remove_prefix(head.size() + length);
        }
    }

    std::size_t bytesQueuedForReading(const FileDescriptor &c)
    {
        int n = 0;
        EXPECT_EQ(::ioctl(c.get(), FIONREAD, &n), 0);
        return static_cast<std::size_t>(n);
    }

    class ServerBufferTest : public test_support::ServerFixture
    {
    protected:
        void SetUp() override
        {
            m_big = std::make_shared<const std::string>(makeBigBody());

            http::Router router;
            router.add(
                    http::HttpMethod::GET, "/", [](const http::Request &)
                    { return http::Response(http::StatusCode::Ok, std::string(HELLO), "Content-Type: text/plain"); });
            router.add(http::HttpMethod::POST, "/echo",
                       [](const http::Request &req)
                       {
                           return http::Response(http::StatusCode::Ok, std::string(req.body),
                                                 "Content-Type: text/plain");
                       });
            router.add(http::HttpMethod::GET, "/big", [big = m_big](const http::Request &)
                       { return http::Response(http::StatusCode::Ok, *big, "Content-Type: text/plain"); });

            startServer(
                    ServerConfig{
                            .maxConnections = 1000,
                            .backlogSize = 1000,
                            .rootDirectory = std::nullopt,
                            .idleTimeout = std::chrono::seconds{0}, // no idle closing in these tests
                            .sweepInterval = 1s,
                    },
                    std::move(router));
        }

        // Runs the reactor until `c` has `count` complete responses or the server closed it.
        // Reads at most `chunk` bytes per reactor pass (a slow reader when small).
        struct Collected
        {
            std::string raw;
            std::vector<ParsedResponse> responses;
            bool closed{false};
        };

        Collected collect(const FileDescriptor &c, std::size_t count, std::chrono::milliseconds limit,
                          const std::vector<bool> &bodyless = {},
                          std::size_t chunk = std::numeric_limits<std::size_t>::max())
        {
            Collected got;
            pumpUntil(
                    [&]
                    {
                        got.closed = poll(c, &got.raw, chunk) == PeerState::Closed;
                        got.responses = splitResponses(got.raw, bodyless);
                        return got.closed || got.responses.size() >= count;
                    },
                    limit);
            return got;
        }

        // Pumps until the server closes `c`, reading (and keeping) anything it still sends.
        bool waitForClose(const FileDescriptor &c, std::string &raw, std::chrono::milliseconds limit)
        {
            return pumpUntil([&] { return poll(c, &raw) == PeerState::Closed; }, limit);
        }

        std::shared_ptr<const std::string> m_big;
    };
} // namespace

// ---------------------------------------------------------------------------------------------
// Read side
// ---------------------------------------------------------------------------------------------

// The reactor runs between bytes, so every byte is a separate read and a separate parse attempt.
TEST_F(ServerBufferTest, RequestSentOneByteAtATimeGetsExactlyOneResponse)
{
    auto c = connectClient();
    std::string raw;
    for (std::size_t i = 0; i + 1 < GET_ROOT.size(); ++i)
    {
        ASSERT_TRUE(sendAll(c, GET_ROOT.substr(i, 1)));
        pumpFor(1ms);
    }
    pumpFor(20ms);
    ASSERT_EQ(poll(c, &raw), PeerState::Open);
    EXPECT_TRUE(raw.empty()) << "server answered an incomplete request: " << raw;

    ASSERT_TRUE(sendAll(c, GET_ROOT.substr(GET_ROOT.size() - 1)));
    auto got = collect(c, 1, 2s);
    ASSERT_FALSE(got.closed);
    ASSERT_EQ(got.responses.size(), 1U);
    EXPECT_EQ(got.responses[0].status, 200);
    EXPECT_EQ(got.responses[0].body, HELLO);

    pumpFor(50ms);
    EXPECT_EQ(poll(c, &got.raw), PeerState::Open);
    EXPECT_EQ(splitResponses(got.raw).size(), 1U) << "one request produced more than one response";
}

TEST_F(ServerBufferTest, PostBodySplitAcrossWritesIsEchoedWhole)
{
    auto c = connectClient();
    const std::string body = "first half|second half";
    const std::string req = postEcho(body);
    const std::size_t headSize = req.size() - body.size();

    ASSERT_TRUE(sendAll(c, std::string_view(req).substr(0, headSize)));
    pumpFor(30ms);
    ASSERT_TRUE(sendAll(c, std::string_view(req).substr(headSize, 11)));
    pumpFor(30ms);
    std::string early;
    ASSERT_EQ(poll(c, &early), PeerState::Open);
    EXPECT_TRUE(early.empty()) << "server answered before the body was complete: " << early;

    ASSERT_TRUE(sendAll(c, std::string_view(req).substr(headSize + 11)));
    auto got = collect(c, 1, 2s);
    ASSERT_EQ(got.responses.size(), 1U);
    EXPECT_EQ(got.responses[0].status, 200);
    EXPECT_EQ(got.responses[0].body, body);
}

TEST_F(ServerBufferTest, PipelinedRequestsInOneSendAreAnsweredInOrder)
{
    auto c = connectClient();
    const std::string burst = postEcho("one") + std::string(GET_ROOT) + postEcho("three");
    ASSERT_TRUE(sendAll(c, burst));

    auto got = collect(c, 3, 2s);
    ASSERT_FALSE(got.closed);
    ASSERT_EQ(got.responses.size(), 3U);
    EXPECT_EQ(got.responses[0].body, "one");
    EXPECT_EQ(got.responses[1].body, HELLO);
    EXPECT_EQ(got.responses[2].body, "three");
}

// The HEAD answer carries Content-Length but no body; stray body bytes would corrupt the next one.
TEST_F(ServerBufferTest, PipelinedHeadThenGetKeepsResponseFraming)
{
    auto c = connectClient();
    const std::string burst = std::string("HEAD / HTTP/1.1\r\nHost: x\r\n\r\n") + std::string(GET_ROOT);
    ASSERT_TRUE(sendAll(c, burst));

    auto got = collect(c, 2, 2s, {true, false});
    ASSERT_EQ(got.responses.size(), 2U) << got.raw;
    EXPECT_EQ(got.responses[0].status, 200);
    EXPECT_NE(got.responses[0].head.find("Content-Length: 13\r\n"), std::string::npos);
    EXPECT_TRUE(got.responses[0].body.empty());
    EXPECT_TRUE(got.responses[1].head.starts_with("HTTP/1.1 200")) << got.raw;
    EXPECT_EQ(got.responses[1].body, HELLO);
}

TEST_F(ServerBufferTest, PartialTrailingRequestIsKeptAndCompletedLater)
{
    auto c = connectClient();
    const std::string second = postEcho("tail body");
    const std::size_t cut = second.size() / 2; // inside the head
    ASSERT_TRUE(sendAll(c, std::string(GET_ROOT) + second.substr(0, cut)));

    auto got = collect(c, 1, 2s);
    ASSERT_EQ(got.responses.size(), 1U);
    EXPECT_EQ(got.responses[0].body, HELLO);
    pumpFor(30ms);
    ASSERT_EQ(poll(c, &got.raw), PeerState::Open);
    ASSERT_EQ(splitResponses(got.raw).size(), 1U) << "the partial second request was answered early";

    ASSERT_TRUE(sendAll(c, std::string_view(second).substr(cut)));
    got = collect(c, 1, 2s);
    ASSERT_EQ(got.responses.size(), 1U);
    EXPECT_EQ(got.responses[0].body, "tail body");
}

// Requests before the bad one are answered; the bad one gets 400 + close; what follows is dropped.
// All of it arrives in one read, so the server has drained its socket and closes with a FIN (a
// later send by the client would hit a closed socket and draw an RST, which can discard the 400).
TEST_F(ServerBufferTest, ParseErrorAnswersEarlierRequestsThenClosesAndDropsTheRest)
{
    auto c = connectClient();
    const std::string burst = std::string(GET_ROOT) + "BROKEN\r\n\r\n" + std::string(GET_ROOT);
    ASSERT_TRUE(sendAll(c, burst));

    std::string raw;
    ASSERT_TRUE(waitForClose(c, raw, 2s)) << "connection not closed after a parse error";
    const auto responses = splitResponses(raw);
    ASSERT_EQ(responses.size(), 2U) << raw;
    EXPECT_EQ(responses[0].status, 200);
    EXPECT_EQ(responses[1].status, 400);
    EXPECT_NE(responses[1].head.find("Connection: close\r\n"), std::string::npos);
}

// ---------------------------------------------------------------------------------------------
// Write side
// ---------------------------------------------------------------------------------------------

TEST_F(ServerBufferTest, LargeResponseReachesSlowReaderByteExact)
{
    auto c = connectClient(SMALL_RCVBUF);
    ASSERT_TRUE(sendAll(c, GET_BIG));
    pumpFor(100ms); // the server fills the socket and has to stop
    EXPECT_LT(bytesQueuedForReading(c), BIG_SIZE) << "the whole response fit in the socket buffers; "
                                                     "this test no longer exercises EPOLLOUT";

    auto got = collect(c, 1, 10s, {}, SLOW_CHUNK);
    ASSERT_FALSE(got.closed);
    ASSERT_EQ(got.responses.size(), 1U) << "received " << got.raw.size() << " bytes";
    EXPECT_EQ(got.responses[0].status, 200);
    ASSERT_EQ(got.responses[0].body.size(), BIG_SIZE);
    EXPECT_TRUE(got.responses[0].body == *m_big) << "body bytes differ from what the handler returned";

    // The connection is still usable after the write buffer drained (EPOLLOUT disarmed, EPOLLIN on).
    ASSERT_TRUE(sendAll(c, GET_ROOT));
    got = collect(c, 1, 2s);
    ASSERT_EQ(got.responses.size(), 1U);
    EXPECT_EQ(got.responses[0].body, HELLO);
}

TEST_F(ServerBufferTest, OtherClientIsServedWhileOneIsBackpressured)
{
    auto slow = connectClient(SMALL_RCVBUF);
    ASSERT_TRUE(sendAll(slow, GET_BIG));
    pumpFor(100ms);
    ASSERT_LT(bytesQueuedForReading(slow), BIG_SIZE);

    auto fast = connectClient();
    ASSERT_TRUE(sendAll(fast, GET_ROOT));
    auto quick = collect(fast, 1, 1s);
    ASSERT_EQ(quick.responses.size(), 1U) << "a backpressured client starved another one";
    EXPECT_EQ(quick.responses[0].body, HELLO);

    auto big = collect(slow, 1, 10s);
    ASSERT_EQ(big.responses.size(), 1U);
    EXPECT_TRUE(big.responses[0].body == *m_big);
}

// Read side closed while the write buffer is still full: close only after the last byte.
TEST_F(ServerBufferTest, ConnectionCloseSendsTheWholeLargeResponseBeforeEof)
{
    auto c = connectClient(SMALL_RCVBUF);
    ASSERT_TRUE(sendAll(c, "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
    pumpFor(100ms);
    ASSERT_LT(bytesQueuedForReading(c), BIG_SIZE);

    auto got = collect(c, 1, 10s);
    ASSERT_EQ(got.responses.size(), 1U) << "closed after " << got.raw.size() << " bytes";
    EXPECT_NE(got.responses[0].head.find("Connection: close\r\n"), std::string::npos);
    EXPECT_TRUE(got.responses[0].body == *m_big);

    std::string rest;
    ASSERT_TRUE(waitForClose(c, rest, 2s)) << "not closed after the response drained";
    EXPECT_TRUE(rest.empty()) << "bytes after the Connection: close response";
}

TEST_F(ServerBufferTest, HalfClosedClientGetsAllPipelinedResponsesThenEof)
{
    auto c = connectClient();
    ASSERT_TRUE(sendAll(c, std::string(GET_ROOT) + postEcho("two")));
    ASSERT_EQ(::shutdown(c.get(), SHUT_WR), 0);

    std::string raw;
    ASSERT_TRUE(waitForClose(c, raw, 2s)) << "server did not close after the peer's FIN";
    const auto responses = splitResponses(raw);
    ASSERT_EQ(responses.size(), 2U) << raw;
    EXPECT_EQ(responses[0].body, HELLO);
    EXPECT_EQ(responses[1].body, "two");
}

TEST_F(ServerBufferTest, HalfClosedSlowReaderStillGetsTheWholeLargeResponse)
{
    auto c = connectClient(SMALL_RCVBUF);
    ASSERT_TRUE(sendAll(c, GET_BIG));
    ASSERT_EQ(::shutdown(c.get(), SHUT_WR), 0);
    pumpFor(100ms);
    ASSERT_LT(bytesQueuedForReading(c), BIG_SIZE);

    auto got = collect(c, 1, 10s);
    ASSERT_EQ(got.responses.size(), 1U) << "closed after " << got.raw.size() << " bytes";
    EXPECT_TRUE(got.responses[0].body == *m_big);

    std::string rest;
    EXPECT_TRUE(waitForClose(c, rest, 2s));
}
