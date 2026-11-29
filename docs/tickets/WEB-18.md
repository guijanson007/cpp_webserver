## WEB-18: Treat warnings as errors in CI

**Type:** Tech Debt
**Milestone:** M4 - Quality
**Priority:** Medium (closes M4; stops new warnings from slipping in before M5 brings in profiling builds)
**Estimate:** 1-1.5 h
**Mode:** Pair (CMake and CI only). The user wrote the first version of the CMake and CI change;
Claude fixed the CI placement, the scripts and wrote the docs.

### Description
WEB-12 put `-Wall -Wextra -Wpedantic` on every target and WEB-15 left every toolchain warning-free
(GCC 13/16, Clang 18/22), but nothing enforced it: a PR that added a warning still got a green CI.
This ticket makes CI fail on any warning in project code. Local default builds keep their current
behaviour, so a newer local compiler that adds a warning does not block work.

### Scope
- In: `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON` in the CI configure step of `build (gcc)`,
  `build (clang)` and `sanitize`; `COMPILE_WARNING_AS_ERROR OFF` on GoogleTest's own targets;
  README and CLAUDE.md.
- Out: GoogleTest/gmock (third-party code), new warning flags (`-Wconversion`, `-Wshadow`: separate
  ticket), `-Werror` as the local default.

### Acceptance criteria
- [x] CI configures with warnings-as-errors in all three compiling jobs; all jobs green
- [x] A deliberate warning turns `build (gcc)`, `build (clang)` and `sanitize` red, then reverted
- [x] GoogleTest targets do not get `-Werror` (checked in `flags.make`)
- [x] Local default configure is unchanged (no `-Werror` in `build/server/.../flags.make`)
- [x] Fresh `-Werror` builds with GCC 16, Clang 22 and ASan: 0 warnings, ctest 269/269 each
- [x] All 7 `scripts/check_*.sh` pass
- [x] Ticket, README and CLAUDE.md updated; commits carry `WEB-18`

## Findings

### Design
- **`CMAKE_COMPILE_WARNING_AS_ERROR` instead of a hand-written `-Werror`.** CMake 3.24+ turns this
  variable into the `COMPILE_WARNING_AS_ERROR` target property and adds the right flag per compiler.
  A top-level `add_compile_options(-Werror)` would also reach GoogleTest (FetchContent targets are
  built in the same tree, which is how `-Wall -Wextra` reached it in WEB-15). The property can be
  switched off per target, and `cmake --compile-no-warning-as-error` overrides it locally.
- **GoogleTest opts out** in `tests/CMakeLists.txt`: `set_target_properties(gtest gtest_main gmock
  gmock_main PROPERTIES COMPILE_WARNING_AS_ERROR OFF)`. Clang 21+ already warns inside GoogleTest
  1.15.2 (WEB-15); the next compiler can add another warning we can't fix.
- **CI only.** Local builds stay warning-tolerant so a compiler upgrade on Fedora doesn't stop a
  build. CI uses the oldest supported toolchain; local GCC 16 / Clang 22 are also clean today.

### Bugs
- **Flag in the wrong job (first draft).** The first version added the flag to the `clang-tidy` job,
  which only configures and never compiles, so CI still passed on warnings. Moved to `build` (both
  compilers) and `sanitize`; the `clang-tidy` job has `WarningsAsErrors '*'` already.
- **In-source build in the repo root.** A `cmake -S . -B .` run had left `CMakeCache.txt`,
  `CMakeFiles/`, `Makefile`s, `_deps/` and `compile_commands.json` untracked in the source tree
  (`.gitignore` covers only `build*/`). Removed with `git clean -fd`; nothing was committed.
- **Three check scripts ignored their port argument.** `check_connection_limit.sh`,
  `check_reactor.sh` and `check_write_path.sh` accept a port but started the server without
  `--port`, so the server always listened on 8080 and the checks failed with "Connection refused" on
  any other port. They only ever passed on the default port. Fixed by passing `--port "$PORT"`.
  Found by running every script against the `-Werror` build on non-default ports.

### Observation
- The `clang-tidy` job stayed green on the deliberate unused variable: clang-tidy reports only its
  own checks plus enabled `clang-diagnostic-*`, and compiler warnings are the build jobs' job. That is
  the split we want: compiler warnings fail `build`/`sanitize`, lint findings fail `clang-tidy`.

## Verification

Fresh builds on branch `web-18`, all with `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`:

- GCC 16.2.1 (Debug): 0 warnings; ctest 269/269 pass (1 disabled, unchanged).
- Clang 22.1.8: 0 warnings; ctest 269/269 pass.
- GCC + `WEBSERVER_SANITIZE=ON` (`detect_leaks=1:abort_on_error=1`): 0 warnings; ctest 269/269, no
  sanitizer reports.
- `-Werror` appears in `server.dir/flags.make` and `common_tests.dir/flags.make`, not in
  `gtest.dir` or `gmock_main.dir`. Default `build/` (no flag): no `-Werror`.
- Local negative check (throwaway copy, unused variable in `main.cpp`):
  `error: unused variable 'x' [-Werror=unused-variable]`, build fails.
- All seven scripts against the `-Werror` GCC build (non-default ports after the port fix):

  ```
  check_args              pass
  check_connection_limit  All checks passed.
  check_http              All HTTP checks passed.
  check_idle_timeout      pass
  check_reactor           All executed checks passed.
  check_scale             pass
  check_write_path        All write-path checks passed.
  ```

CI on PR #17:

- `f0b5be7`/`90a0d33` (flag + script fix): all four jobs green.
- `f94e77f` (deliberate `int web18_deliberate_unused_warning = 0;` in `main`): `build (gcc)`,
  `build (clang)` and `sanitize` red:
  ```
  main.cpp:100:9: error: unused variable 'web18_deliberate_unused_warning' [-Werror=unused-variable]          (gcc)
  main.cpp:100:9: error: unused variable 'web18_deliberate_unused_warning' [-Werror,-Wunused-variable]        (clang)
  ```
  `clang-tidy` green (see Observation).
- `a2aacb2` (revert): all four jobs green.
