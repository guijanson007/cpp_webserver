## WEB-19: Add a reproducible benchmark harness and record the baseline

**Type:** Spike (profiling)
**Milestone:** M5 - Polish
**Priority:** High (every profiling decision and the Nginx table depend on it)
**Estimate:** 2-3 h
**Mode:** Pair (script, CMake and docs; no changes to core code)

### Description
CLAUDE.md requires baseline -> profile -> hypothesis -> change -> re-measure, and the baseline did not
exist. This ticket adds a profiling build, a fixed-parameter `wrk` script and the first version of
`docs/PERFORMANCE.md`. The script reports the spread between runs, so later claims can be defended.

### Scope
- In: `WEBSERVER_PROFILE`, `scripts/bench.sh`, `docs/PERFORMANCE.md`, README and CLAUDE.md.
- Out: Nginx comparison (WEB-20), flamegraphs, `perf` and `strace -c` (WEB-21), any optimisation or
  change under `server/` or `common/`, benchmarks in CI.

### Acceptance criteria
- [x] `-DWEBSERVER_PROFILE=ON` compiles with exactly `-O2 -g -fno-omit-frame-pointer`; with
  `WEBSERVER_SANITIZE` (or a build type) it is a configure error
- [x] `bench.sh` starts and stops its own server, or measures a running one (`--url`)
- [x] Fixed matrix, warm-up, 5 runs, median/min/max/p99/spread, environment printed
- [x] Exits non-zero on `wrk` failure, socket errors, non-2xx, dead server
- [x] Baseline spread at most 5% in the c=64 cells (two passes: 0.7% to 1.5%)
- [x] c=10000 without socket errors; the server answers afterwards
- [x] Builds clean with warnings as errors; ctest and all `check_*.sh` pass (turbo on, see Findings)
- [x] README, CLAUDE.md and ticket updated; commits carry `WEB-19`

## Findings

### Design
- **Interleaved cells and a 15 s warm-up per cell.** Three identical manual runs fell from 56.7k to 40.5k
  req/s while the laptop left its turbo budget.
- **Empty build type.** `RelWithDebInfo` adds `-DNDEBUG`. The option refuses a build type instead of
  silently mixing flags.
- **Core busy next to process CPU.** The process showed 66% on `/` while its core was 100% busy. Process
  CPU alone would have suggested that `wrk` was the bottleneck.
- **Preflight.** Status and body size are checked first, so a wrong path is not benchmarked as a fast 404.

### Noise
- Turbo on: spread 2.5% to 24.5%. Turbo off and desktop programs closed: 0.7% to 1.5%.
- Turbo off with a browser open again: 2.0% to 17.0% at a constant 1900 MHz. A fixed clock is not enough.
  The browser is the likely cause, not isolated.

### Bugs and gaps found (none fixed here: core code)
- **`check_write_path.sh` backpressure fails with turbo off**, also on a clean build of `main` (3 of 3). A
  second client waits 4.5 to 5.6 s at 1.9 GHz and 1.1 to 1.3 s with turbo on (`-O2`; budget 3 s). One
  `-O2` run used 5.9 s of user and 0.02 s of kernel CPU. The quadratic `buf.erase` is the likely cause, not
  yet profiled. The limit was not raised. In Known issues.
- **`--idle-timeout 0` deadline mismatch** between `accept()` and `clientCallback` (latent). In Known
  issues.
- **`perf record` is refused** for the normal user on this machine; needed for WEB-21.
- CLAUDE.md said the read buffer was 1028 bytes; it is 4096.

## Verification

Fresh builds on branch `web-19` (GCC 16.2.1):

- Debug, `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`: 0 warnings; ctest 269/269 (1 disabled, unchanged).
- `-DWEBSERVER_PROFILE=ON`: 0 warnings; ctest 269/269. `flags.make`:
  `-std=c++20 -Wall -Wextra -Wpedantic -O2 -g -fno-omit-frame-pointer`.
- The baseline was measured on a build with the same flags passed by hand; its `.text` section is
  byte-identical to the `WEBSERVER_PROFILE` binary (`cmp`).
- `WEBSERVER_PROFILE` + `WEBSERVER_SANITIZE`, and `WEBSERVER_PROFILE` + `Release`: configure errors.
- `scripts/run_clang_tidy.sh build`: clean.
- `bench.sh` exits 1 for: dead port, 404 path, port in use, missing binary, socket errors (cap 100 with
  10,000 connections), server killed during a run. Interrupting it leaves no server or `wrk`.
- Check scripts, turbo on (Debug build):

  ```
  check_args              pass
  check_connection_limit  pass
  check_http              pass
  check_idle_timeout      pass
  check_reactor           pass
  check_scale             pass
  check_write_path        pass (5 of 5 runs)
  ```

  With turbo off, six pass and `check_write_path.sh` failed 4 of 4 (Debug) and 3 of 3 (`-O2`).

Baseline (pass 1 / pass 2, median req/s): `/` 81,934 / 82,043; 1 KiB 41,393 / 40,870; 100 KiB
9,716 / 9,674; 1 KiB at c=10000 38,110 / 37,808. Full tables: `docs/PERFORMANCE.md`.
