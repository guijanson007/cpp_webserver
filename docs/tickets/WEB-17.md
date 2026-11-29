## WEB-17: Add in-process tests for the connection read/write buffers

**Type:** Test
**Milestone:** M4 - Quality
**Priority:** High (last open M4 item; the M5 buffer/erase profiling work needs a safety net first)
**Mode:** Pair (tests and fixture written by Claude; no core code changed)

### Description
M4 asks for unit tests of the "parser, router, buffers". Parser and router tests existed; the buffer
logic in `Server::clientCallback` and `Server::flush()` was covered only by shell scripts, and the
heavy ones (`check_write_path.sh`) do not run in CI or under ASan. This ticket pins that behaviour
with in-process tests, so the M5 change (parse from an offset and compact once, maybe `sendfile`)
can be shown not to change it.

### Scope
- In:
  - `tests/ServerTestHelpers.h`: `test_support::ServerFixture` (start a real `Server` +
    `EpollReactor` on a free loopback port, 20 ms test tick timerfd, `pumpUntil`, `connectClient`
    with optional `SO_RCVBUF`), plus `freePort`, `poll` (with a per-call byte cap for slow readers)
    and `sendAll`. Moved out of `server_idle_timeout_test.cpp`, which now derives from it.
  - `tests/server_buffer_test.cpp`: `ServerBufferTest`, 11 tests.
- Out: changing the quadratic `buf.erase`, a write-buffer cap, `-Werror` in CI, the timer-sweep spin
  (Known issues).

### Tests
Read side:
- `RequestSentOneByteAtATimeGetsExactlyOneResponse`: the reactor runs between bytes; no response
  until the last byte, exactly one after.
- `PostBodySplitAcrossWritesIsEchoedWhole`: head, then part of the body, then the rest.
- `PipelinedRequestsInOneSendAreAnsweredInOrder`: POST, GET, POST in one `send`.
- `PipelinedHeadThenGetKeepsResponseFraming`: the HEAD answer has `Content-Length: 13` and no body
  bytes, so the next response starts right after its head.
- `PartialTrailingRequestIsKeptAndCompletedLater`: a full request plus half a head; the half is kept
  and answered when the rest arrives.
- `ParseErrorAnswersEarlierRequestsThenClosesAndDropsTheRest`: 200, then 400 + `Connection: close`,
  then EOF; the valid request after the bad one is never answered.

Write side (an 8 MiB `/big` body, client `SO_RCVBUF` 128 KiB):
- `LargeResponseReachesSlowReaderByteExact`: after a 100 ms stall the client holds less than the
  whole body (`FIONREAD`), so the server hit `EAGAIN`; the client then reads 64 KiB per reactor pass
  and gets every byte; the connection is still usable afterwards (EPOLLOUT disarmed, EPOLLIN on).
- `OtherClientIsServedWhileOneIsBackpressured`: a second client gets its 200 within 1 s while the
  first is stalled.
- `ConnectionCloseSendsTheWholeLargeResponseBeforeEof`: read side closed with a full write buffer;
  EOF only after the last byte.
- `HalfClosedClientGetsAllPipelinedResponsesThenEof`: two requests then `shutdown(SHUT_WR)`.
- `HalfClosedSlowReaderStillGetsTheWholeLargeResponse`: FIN plus backpressure.

## Findings

- **No bugs found in `Server`.** Every case passed on the first run against `main` (`7e9f135`).
- **The tests do detect regressions (mutation check).** Each change below was applied to
  `server/include/server/Server.h` alone, the suite run, and the file restored:

  | Mutation | Tests that failed |
  | --- | --- |
  | HEAD keeps its body bytes | `PipelinedHeadThenGetKeepsResponseFraming` |
  | `EPOLLOUT` never armed in `flush()` | the 4 large-response tests (time out at 10 s) |
  | `buf.erase(0, consumed - 1)` | 8 of 11 |
  | parse error clears the buffer but keeps reading | `ParseErrorAnswersEarlierRequests...` |
  | read-closed connection not closed after the drain | `ConnectionClose...`, `HalfClosedSlowReader...` |

- **A test that was dropped:** "bytes sent after a parse error, in a later read, are ignored". The
  server closes right after flushing the 400, so the client's second `send` hits a closed socket and
  draws an RST, which can discard the 400 before the client reads it. The behaviour is not testable
  from the outside without a race; the in-one-read variant covers the dropped-bytes rule.
- **Sizing:** the body must exceed the server's autotuned send buffer (`tcp_wmem` max, 4 MiB by
  default) plus the client's receive buffer, or no `EAGAIN` happens. The `FIONREAD` assertion fails
  loudly if a kernel ever makes that false. A first version with 16 MiB and a 16 KiB `SO_RCVBUF` took
  5 s per test (one TCP window update per 20 ms test tick); 8 MiB / 128 KiB brings the suite to
  ~5 s total, of which the deliberately slow reader is ~2.7 s.
- **Nit seen while reading (not changed, mentor code):** `client.queueWrite(std::move(serialized_resp))`
  in `Server::clientCallback` passes a `std::string` to a `std::string_view` parameter, so the move
  does nothing.

## Verification

Fresh builds on branch `web-17`:

- `build` (GCC 16, Debug): no warnings; ctest 270 tests, 269 run, all pass (1 disabled, as before).
- `build-clang` (Clang 22): no warnings; ctest 269/269 pass.
- `build-asan` (`WEBSERVER_SANITIZE=ON`, `detect_leaks=1:abort_on_error=1`): ctest 269/269 pass, no
  sanitizer reports.
- `ServerBufferTest` repeated: 10x in `build`, 3x in `build-asan`, no failures.
- `scripts/run_clang_tidy.sh build '/tests/'` (clang-tidy 22.1.8): exit 0; `ServerTestHelpers.h`
  also checked with `--header-filter` (the project filter only covers `server/` and `common/`).
- `/ship-ticket` re-run after the commits: `cmake --build build --clean-first` (0 warnings), ctest
  269/269 pass (1 disabled), and all seven scripts pass against that build:

  ```
  check_args              ALL CHECKS PASSED
  check_connection_limit  All checks passed.
  check_http              All HTTP checks passed.
  check_idle_timeout      ALL CHECKS PASSED
  check_reactor           All executed checks passed.
  check_scale             All checks passed.
  check_write_path        All write-path checks passed.
  ```
