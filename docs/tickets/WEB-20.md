## WEB-20: Benchmark Nginx against the server on the same files and record the comparison

**Type:** Task
**Milestone:** M5 - Polish
**Priority:** High (Definition of Done item: README table of requests/sec vs Nginx serving the same file)
**Estimate:** 2-3 h
**Mode:** Pair (benchmark config, scripts and docs; no changes under `server/` or `common/`)
**Status:** done

### Description
WEB-19 recorded a stable baseline and gave `bench.sh` a `--url/--pid` mode. This ticket runs the same
matrix against a single-worker Nginx on the same pinned core, serving the same files, in the same
session, and records the comparison in `docs/PERFORMANCE.md` and the README. It sets the target for the
profiling tickets (H1/H2: per-request `openat2` + read vs `sendfile`).

### Scope
- In: `bench/nginx.conf`, `scripts/bench_nginx.sh`, one session (ours, Nginx, ours), the results in
  `PERFORMANCE.md` and a README table.
- Out: any optimisation of our server; flamegraphs, `perf`, `strace -c` (WEB-21); multi-worker Nginx
  (M6, against the pool); an `open_file_cache` variant (possible follow-up).

### Acceptance criteria
- [x] `bench/nginx.conf` committed, each non-default line commented with its reason
- [x] `/` returns exactly `Hello, World!` (13 bytes, `text/plain`); `/static/1k.html` and
  `/static/100k.bin` are the `bench.sh --make-files` files with the same `Content-Type` as ours
  (checked by `bench_nginx.sh` before every run)
- [x] The Nginx worker runs pinned to CPU 0; `bench.sh` reports core busy and clock for it
- [x] c=10000 completes without socket errors against Nginx (smoke run, turbo on)
- [x] Three passes (ours, Nginx, ours) with turbo off, none NOISY, ours A vs C within 3% (max 1.0%)
- [x] `PERFORMANCE.md` lists what differs between the servers (equal-terms table)
- [x] `PERFORMANCE.md` results tables and ratio column filled in
- [x] README M5 checklist ticked with a short req/s table
- [x] Branch pushed, PR against `main`, `WEB-20` in every commit
- [x] No change under `server/` or `common/`

## Findings

### Config choices (equal terms)
- **`keepalive_requests 1000000`.** Nginx's default of 1000 closes each connection after 1000 requests and
  wrk reconnects; our server never closes a busy connection. Without it the cells would partly measure
  TCP handshakes.
- **`worker_connections` / `worker_rlimit_nofile` 20000.** The default 512 refuses the c=10000 cell.
- **`access_log off`.** Our server does not log requests.
- **`listen ... backlog=10000`.** Same as our `--backlog` default (both capped by `somaxconn`).
- **`sendfile on`.** Off in the compiled defaults, on in every shipped distribution config, so it is how
  Nginx is normally run. It is exactly the difference hypothesis H2 is about, so it stays on and is
  stated in the docs.
- **Temp paths, pid and `-e error.log` inside a temp prefix.** The compiled-in paths are under
  `/var/lib/nginx`, `/var/log/nginx` and `/run`, which an unprivileged user cannot write.
- **Pinning:** the whole Nginx (master and worker) starts under `taskset -c BENCH_SERVER_CPU`, like our
  server in `bench.sh`. The master does no request work. `--pid` is the worker, not the master.

### Differences that remain (reported, not removed)
- Response head for `/static/1k.html`: ours 66 bytes, Nginx 239 bytes (`Server`, `Date`,
  `Last-Modified`, `Connection`, `ETag`, `Accept-Ranges`). At 1 KiB that is a real part of the payload,
  and Nginx pays for it.
- Nginx sets `TCP_NODELAY` on keep-alive connections (default `tcp_nodelay on`); our server never sets
  it (only `SO_REUSEADDR` in `Server.h`). Each response is one `send`, so Nagle should rarely delay it,
  but it is a difference. Not changed here (core code).
- Nginx sends the file with `sendfile`; ours does `openat2` + `fstat` + `read` into a string, copies it
  into the serialized response and `send`s it.

### Smoke run (turbo on, 1 x 2 s per cell, not a result)
Only to prove the script works end to end: Nginx answered every cell, including c=10000, with no socket
errors, worker on CPU 0, core 91-100% busy. Numbers with turbo on are not comparable (see
`PERFORMANCE.md`, Stability) and are not recorded.

### Result
| Cell | Ours (A / C) | Nginx | Ours / Nginx |
| --- | ---: | ---: | ---: |
| `/` c=64 | 81802 / 81243 | 64912 | 1.26x |
| 1 KiB c=64 | 42531 / 42094 | 24822 | 1.70x |
| 100 KiB c=64 | 9817 / 9827 | 18781 | 0.52x |
| 1 KiB c=10000 | 38347 / 38076 | 21854 | 1.75x |

- Nginx wins only on 100 KiB, with less process CPU (73% vs 87%): `sendfile` against our read + copy
  (H2). This is the strongest optimisation lead so far.
- Our server is ahead on small responses. Not profiled; H7 (syscalls and header bytes per request in
  Nginx) added to `PERFORMANCE.md` for WEB-21. Not a general "faster than Nginx" claim: one worker, no
  `open_file_cache`, and our server does less per response (no `Date`, validators, `Range`).
- Ours matches the WEB-19 baseline within 3% in every cell (no regression since).

## Verification
- `BENCH_RUNS=1 BENCH_DURATION=2 BENCH_WARMUP=0 BENCH_COOLDOWN=0 scripts/bench_nginx.sh`: exit 0, all
  four cells, worker affinity 0, no Nginx process and nothing on port 8081 left afterwards.
- `curl -sI` on both servers for the header byte counts above.
- Measured session, 2026-12-08, turbo off (`no_turbo=1`, clock 1900 MHz in every run), browser closed,
  `build-prof` binary from `85cf67e`: pass A (ours), pass B (`bench_nginx.sh`), pass C (ours), all
  exit 0, spread at most 2.3%, no socket errors at c=10000. Tables in `PERFORMANCE.md`.
- Turbo back on, fresh Debug build with `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`: 0 warnings, ctest 269/269
  (1 disabled, unchanged); all seven `check_*.sh` exit 0 (`check_write_path.sh` included).
