# Performance

Every optimisation follows the same steps: baseline, profile, hypothesis, change, re-measure. This
file holds the method and the numbers. The only tool that produces numbers for it is
`scripts/bench.sh` with its default parameters.

**Status:** baseline recorded (WEB-19) with turbo off and desktop programs closed. The spread is at most
1.5% in every cell, and the two passes agree within 1.3%. A later pass with a browser open was noisy again. See [Stability](#stability) for how it got there.

## Environment

| | |
| --- | --- |
| CPU | Intel Core i7-8665U, 4 cores / 8 threads (laptop), 8 MiB L3 |
| Kernel | 7.3.3-200.fc44.x86_64 |
| Compiler | GCC 16.2.1 |
| Flags | `-O2 -g -fno-omit-frame-pointer -std=c++20`, no `CMAKE_BUILD_TYPE` |
| Load generator | wrk 4.2.0 |
| Governor / turbo | `powersave` (intel_pstate) / **off** (core fixed at 1900 MHz) |
| Power | AC |
| Background load | Desktop session, browser and office suite closed |
| Server commit | `e942649` |

`bench.sh` prints this information with every report, so a new result carries its own environment.

## Reproduce

```
cmake -S . -B build-prof -DWEBSERVER_PROFILE=ON
cmake --build build-prof --target server
scripts/bench.sh build-prof/server/server 18080     # about 5 minutes
```

`WEBSERVER_PROFILE` refuses a `CMAKE_BUILD_TYPE` (`RelWithDebInfo` would add `-DNDEBUG`) and refuses
`WEBSERVER_SANITIZE`, so the flags are exactly the ones in the table above.

Close other programs and turn turbo off before the run (needs root). Results with turbo on are not
comparable with the baseline below:

```
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
```

Turn it back on afterwards:

```
echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
```

To benchmark Nginx on the same terms (WEB-20), use `scripts/bench_nginx.sh [port]` (default 8081). It
starts a single-worker Nginx with `bench/nginx.conf` from a temp prefix (no root needed), pinned to the
same CPU as our server, checks that `/` returns the same 13 bytes and that both files carry the same
`Content-Type`, runs `bench.sh --url ... --pid <worker>`, and stops Nginx. See
[Nginx comparison](#nginx-comparison) for the config choices.

Any other server: let it serve the files from `scripts/bench.sh --make-files DIR` under `/static/` and
answer 200 with `Hello, World!` on `/`, pin its worker to CPU 0 (`taskset -cp 0 <pid>`), then
`scripts/bench.sh --url http://127.0.0.1:<port> --pid <worker-pid>`. It must accept 10,000 connections at
once, or the last cell fails.

## Method

- **Cells.** `/` (13-byte body), a 1 KiB file and a 100 KiB file at 64 connections, and the 1 KiB
  file at 10,000 connections. All are keep-alive `GET` requests over loopback, without pipelining.
- **Placement.** The server runs on CPU 0. wrk runs three threads on CPUs 1-3. CPU 4, the SMT sibling
  of CPU 0, gets no benchmark work (the rest of the desktop may still use it).
- **Repetition.** 15 s of warm-up per cell (discarded), then 5 runs of 10 s per cell. The cells are
  interleaved, so slow drift affects all of them.
- **Reported.** Median, minimum and maximum requests per second. Spread is `(max - min) / median`.
  p50 and p99 are medians of the per-run percentiles.
- **Core busy vs process CPU.** Process CPU is the server's own time. Core busy counts everything that
  ran on its CPU, softirq included. Near 100% core busy means the server's core is the bottleneck, and
  not wrk.
- **Validity checks.** Every URL must return 200 with the expected size before the run. Socket errors,
  non-2xx responses or a dead server fail the benchmark.

Limits of the method:

- Client and server share one machine, including its L3 cache and power budget. There is no real
  network.
- wrk is closed-loop: a slow response delays the next request. Its p99 hides coordinated omission, so
  latency is only comparable between runs of this script.

## Baseline

Two passes of the same binary, back to back, turbo off (2026-11-30).

Pass 1:

| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 64 | 81934 | 81666 | 82450 | 1.0% | 0.74 | 1.24 | 66% | 100% | 1900 |
| `static-1k` /static/1k.html | 64 | 41393 | 41293 | 41781 | 1.2% | 1.49 | 2.05 | 76% | 100% | 1900 |
| `static-100k` /static/100k.bin | 64 | 9716 | 9708 | 9778 | 0.7% | 6.36 | 8.19 | 87% | 100% | 1900 |
| `static-1k-10k-conns` /static/1k.html | 10000 | 38110 | 37825 | 38400 | 1.5% | 250.55 | 306.99 | 75% | 98% | 1900 |

Pass 2:

| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 64 | 82043 | 81726 | 82303 | 0.7% | 0.74 | 1.21 | 66% | 100% | 1900 |
| `static-1k` /static/1k.html | 64 | 40870 | 40416 | 41032 | 1.5% | 1.50 | 2.15 | 76% | 100% | 1900 |
| `static-100k` /static/100k.bin | 64 | 9674 | 9606 | 9727 | 1.3% | 6.42 | 8.00 | 87% | 100% | 1900 |
| `static-1k-10k-conns` /static/1k.html | 10000 | 37808 | 37672 | 37994 | 0.9% | 254.37 | 302.03 | 75% | 98% | 1900 |

What the numbers show:

- The server's core was 98% to 100% busy in every cell, so these are server limits.
- 10,000 keep-alive connections ran without a socket error in all 10 runs, and the server still
  answered afterwards.
- Softirq and other work took 13% to 34% of the core on top of the process's own time.
- The 1 KiB file got about half the requests per second of the fixed `/` response (41.4k against
  81.9k, and 40.9k against 82.0k).
- Absolute numbers are for a 1.9 GHz core. With turbo on, the same binary reached 99k to 105k on `/`.

## Stability

| Setup | Result |
| --- | --- |
| Pinned CPUs, same 5 s command three times, no warm-up (manual wrk, separate `RelWithDebInfo` build) | 1 KiB file: 56.7k, 49.3k, 40.5k req/s |
| Interleaved, 1 s warm-up, 2 runs of 2 s, turbo on | Spread 24% to 38%; clock fell from 4200 to about 2850 MHz |
| 15 s warm-up, 5 runs of 10 s, turbo on, two passes | Spread 2.5% to 24.5%; medians of the passes differ by 6% to 12% |
| The same, turbo off and desktop programs closed, two passes | **Spread 0.7% to 1.5%; medians of the passes differ by 0.1% to 1.3%** |

| Third pass, turbo off, browser open again, rebuilt binary with identical machine code | Spread 2.0% to 17.0%; `/` ranged from 68.2k to 81.7k |

With turbo on, the clock of the server's core moved between 2.6 and 3.2 GHz during the measured runs of
the two passes, and throughput followed it. With turbo off it read 1900 MHz in every run. Turbo
and desktop load changed together between the last turbo-on pass and the baseline. The third pass was noisy
at a constant 1900 MHz, so a fixed clock alone is not enough. The open browser is the likely cause, but it
was not isolated.

Rules that follow:

- A before/after difference is noise unless it is larger than both spreads, and never below 3%
  (twice the largest baseline spread).
- A pass that `bench.sh` marks NOISY is not used as evidence. Close other programs and repeat it.
- Compare before and after in the same session, with turbo off and the clock column at 1900 MHz.

## Hypotheses

Not measured yet. Each one needs a profile before any change.

| # | Hypothesis | Where | Evidence needed |
| --- | --- | --- | --- |
| H1 | Opening and reading the file on every request explains the gap between `hello` and `static-1k` | `readRegularFileBeneath` | `strace -c`, flamegraph |
| H2 | Copying the body (file to string to serialized response to socket) dominates at 100 KiB; `sendfile()` avoids it | `StaticFileHandler`, `Response::serialize` | flamegraph, `perf stat` |
| H3 | Per-request and per-event allocations cost measurable time | `EpollReactor::run` copies a `std::function`; `serialize` builds strings | `heaptrack`, flamegraph |
| H4 | Draining until `EAGAIN` adds one `read` per wakeup that level-triggered epoll would not need | `SocketIo::readAllAvailable` | `strace -c` |
| H5 | The 4096-byte read buffer is larger than these requests need, with no effect here; it matters for large `POST` bodies | `SocketIo::readAllAvailable` | a `POST` cell |
| H6 | `buf.erase` per pipelined request is quadratic | `Server::clientCallback` | a pipelined cell (this matrix does not pipeline) |
| H7 | Nginx is slower on small responses because it makes more syscalls and writes more header bytes per request | Nginx worker, `bench/nginx.conf` | `strace -c -f` on both servers during `static-1k` |

## Nginx comparison

**Status:** measured (WEB-20), 2026-12-08, one session with turbo off and desktop programs closed. Every
pass had a spread of at most 2.3%, and our two passes agree within 1.0% in every cell.

Session order, all in one sitting so the clock and the machine state are the same:

```
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
scripts/bench.sh build-prof/server/server 18080     # pass A: ours
scripts/bench_nginx.sh                              # pass B: Nginx
scripts/bench.sh build-prof/server/server 18080     # pass C: ours again (drift check)
echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
```

Pass A and pass C must agree within 3% per cell, and no pass may be NOISY; otherwise repeat the session.

### Equal terms

| | Our server | Nginx (`bench/nginx.conf`) |
| --- | --- | --- |
| Processes on the benchmark core | 1 thread, CPU 0 | 1 worker, CPU 0 (master idle, same CPU) |
| Keep-alive | never closes a busy connection | `keepalive_requests 1000000` (default 1000 would force reconnects) |
| Logging | none | `access_log off` |
| Connections / fds | `--max-connections 20000` | `worker_connections 20000`, `worker_rlimit_nofile 20000` |
| Listen backlog | 10,000 (capped by `somaxconn`) | `backlog=10000` |
| `/` | `text/plain`, 13 bytes | `return 200 "Hello, World!"`, `text/plain` |
| File body | `openat2` + `read` into a string, copied into the response, `send` | `sendfile` (the shipped distribution config enables it) |
| `TCP_NODELAY` | not set (Nagle on) | on for keep-alive connections (`tcp_nodelay on`, the default) |
| File metadata | none cached | none cached (`open_file_cache` off, the default) |
| Response head, `/static/1k.html` | 66 bytes (`Content-Length`, `Content-Type`) | 239 bytes (adds `Server`, `Date`, `Last-Modified`, `ETag`, `Accept-Ranges`, `Connection`) |

What is deliberately different: Nginx keeps its normal file path (`sendfile`) and its normal headers. The
comparison is our server against Nginx as it is usually run, not against an Nginx stripped down to match
us. `open_file_cache` would make Nginx faster still; it is a possible follow-up variant, not measured.

### Results

Same machine and environment as the baseline (i7-8665U, kernel 7.3.3, turbo off, core at 1900 MHz),
server commit `85cf67e` (no change under `server/` since the baseline), Nginx 1.30.7.

Pass A, our server:

| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 64 | 81802 | 81476 | 82109 | 0.8% | 0.75 | 1.13 | 65% | 100% | 1900 |
| `static-1k` /static/1k.html | 64 | 42531 | 41961 | 42760 | 1.9% | 1.46 | 2.10 | 75% | 100% | 1900 |
| `static-100k` /static/100k.bin | 64 | 9817 | 9774 | 9884 | 1.1% | 6.34 | 7.83 | 87% | 100% | 1900 |
| `static-1k-10k-conns` /static/1k.html | 10000 | 38347 | 38074 | 38513 | 1.1% | 249.58 | 299.62 | 74% | 98% | 1900 |

Pass B, Nginx (one worker, CPU 0):

| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 64 | 64912 | 64376 | 65186 | 1.2% | 0.94 | 1.38 | 70% | 100% | 1900 |
| `static-1k` /static/1k.html | 64 | 24822 | 24642 | 25207 | 2.3% | 2.49 | 3.47 | 73% | 100% | 1900 |
| `static-100k` /static/100k.bin | 64 | 18781 | 18706 | 18940 | 1.2% | 3.29 | 4.31 | 73% | 100% | 1900 |
| `static-1k-10k-conns` /static/1k.html | 10000 | 21854 | 21788 | 21991 | 0.9% | 435.93 | 533.30 | 71% | 98% | 1900 |

Pass C, our server again (drift check):

| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 64 | 81243 | 80949 | 81782 | 1.0% | 0.75 | 1.11 | 65% | 100% | 1900 |
| `static-1k` /static/1k.html | 64 | 42094 | 41864 | 42281 | 1.0% | 1.47 | 1.99 | 75% | 100% | 1900 |
| `static-100k` /static/100k.bin | 64 | 9827 | 9773 | 9937 | 1.7% | 6.32 | 7.86 | 87% | 100% | 1900 |
| `static-1k-10k-conns` /static/1k.html | 10000 | 38076 | 37782 | 38224 | 1.2% | 251.07 | 303.76 | 74% | 98% | 1900 |

Summary (ours = mean of the A and C medians):

| Cell | Ours (A) | Ours (C) | A vs C | Nginx (B) | Ours / Nginx |
| --- | ---: | ---: | ---: | ---: | ---: |
| `hello` / | 81802 | 81243 | 0.7% | 64912 | **1.26x** |
| `static-1k` | 42531 | 42094 | 1.0% | 24822 | **1.70x** |
| `static-100k` | 9817 | 9827 | 0.1% | 18781 | **0.52x** |
| `static-1k-10k-conns` | 38347 | 38076 | 0.7% | 21854 | **1.75x** |

What the numbers show:

- Every cell ran with the measured core 98-100% busy, for both servers, so these are server limits.
- Our server is ahead on the fixed response and on the 1 KiB file, at 64 and at 10,000 connections.
- Nginx serves the 100 KiB file at 1.91 times our rate, with less process CPU (73% against 87%).
- Pass A and pass C agree with the WEB-19 baseline within 3% in every cell.

How to read it (hypotheses, not measured; `strace -c` and flamegraphs are WEB-21):

- **100 KiB: copies.** Nginx hands the file to the kernel with `sendfile`. We `read` 100 KiB into a
  string, copy it into the serialized response and `send` it from user space. This is H2, and the size
  of the gap makes it the first optimisation candidate.
- **Small responses: per-request work in Nginx.** Nginx is general: a phase engine per request, a
  formatted `Date`, `ETag` and `Last-Modified`, and 173 more header bytes per 1 KiB response (1263
  bytes against 1090, about 16%). With `open_file_cache` off (the default) it also opens, `fstat`s and
  closes the file on every request, as we do. Header bytes alone do not explain a 1.7x gap; a syscall
  count per request (H7) should.
- **Not a claim that our server is faster than Nginx in general.** This is one worker, loopback, a fixed
  13-byte route and two files. Nginx with `open_file_cache`, more workers or real file sizes is a
  different comparison. Our server also does less: no `Date`, no validators, no `Range`.

## Optimisation log

One row per change: median before and after, both measured in the same session.

| Ticket | Change | Cell | Before | After | Spread (before / after) | Kept? |
| --- | --- | --- | ---: | ---: | --- | --- |
| - | none yet | | | | | |

## Not measured yet

- Flamegraphs, `perf stat`, `strace -c` and `heaptrack`
- Edge- vs level-triggered epoll, and one thread vs a pool (M6)
