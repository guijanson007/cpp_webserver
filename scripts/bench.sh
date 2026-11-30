#!/usr/bin/env bash
# WEB-19 benchmark: fixed wrk matrix, repeated and interleaved, with the spread reported.
#
# Cells (concurrency is wrk connections, keep-alive, closed loop):
#   hello      /                  c=64
#   static-1k  /static/1k.html    c=64
#   static-100k /static/100k.bin  c=64
#   static-1k-10k-conns /static/1k.html c=10000
#
# The cells are interleaved (hello, 1k, 100k, 10k, hello, ...) after one discarded warm-up round, so
# slow drift (heat, CPU frequency) hits every cell instead of only the last one.
# Report: median/min/max requests per second, spread = (max-min)/median, median p50/p99, the CPU time
# of the server process, how busy its core was (softirq included) and the mean clock of that core.
#
# Usage:
#   scripts/bench.sh [server-binary] [port]            start the server, benchmark it, stop it
#   scripts/bench.sh --url http://127.0.0.1:8081 [--pid PID]
#                                                      benchmark a running server; --pid measures the
#                                                      CPU of that process (an Nginx worker, say).
#                                                      Pin it to BENCH_SERVER_CPU yourself
#   scripts/bench.sh --make-files DIR                  write the benchmark files into DIR and exit, so
#                                                      another server can serve them under /static/
# Defaults: build-prof/server/server, 18080.
#
# Environment overrides (a quick look only; numbers for docs/PERFORMANCE.md use the defaults):
#   BENCH_RUNS=5 BENCH_DURATION=10 BENCH_WARMUP=15 BENCH_COOLDOWN=2 (seconds) BENCH_SERVER_CPU=0
#
# Exit status: 0 ok; 1 if a run failed, reported socket errors or non-2xx, or the server died. A
# noisy result (spread > 5% at c=64) is flagged in the report but does not change the exit status.
set -u
export LC_ALL=C

RUNS="${BENCH_RUNS:-5}"
DURATION="${BENCH_DURATION:-10}"
WARMUP="${BENCH_WARMUP:-15}"
COOLDOWN="${BENCH_COOLDOWN:-2}"
SERVER_CPU="${BENCH_SERVER_CPU:-0}"
MAX_SPREAD=5

# name  path  connections  expected body size ("-" = do not check)
CELLS=(
  "hello / 64 -"
  "static-1k /static/1k.html 64 1024"
  "static-100k /static/100k.bin 64 102400"
  "static-1k-10k-conns /static/1k.html 10000 1024"
)

die() {
  echo "FAIL: $*" >&2
  exit 1
}
usage() { sed -n '/^# Usage:/,/^# Defaults:/s/^# \{0,1\}//p' "$0"; }

# Fixed content, so every server and every run serves the same bytes.
make_files() {
  mkdir -p "$1" || return 1
  yes '0123456789abcdef' | head -c 1024 >"$1/1k.html"
  yes '0123456789abcdef' | head -c 102400 >"$1/100k.bin"
  [[ -s "$1/1k.html" && -s "$1/100k.bin" ]]
}

URL=""
SERVER_BIN="build-prof/server/server"
PORT=18080
MEASURE_PID=""
POSITIONAL=()
while (($#)); do
  case "$1" in
  --url | --pid | --make-files)
    (($# >= 2)) || die "$1 needs a value"
    case "$1" in
    --url) URL="${2%/}" ;;
    --pid) MEASURE_PID="$2" ;;
    --make-files)
      make_files "$2" || die "cannot write to $2"
      echo "wrote $2/1k.html and $2/100k.bin"
      exit 0
      ;;
    esac
    shift 2
    ;;
  -h | --help)
    usage
    exit 0
    ;;
  -*) die "unknown option: $1" ;;
  *)
    POSITIONAL+=("$1")
    shift
    ;;
  esac
done
if [[ -n "$URL" ]]; then
  ((${#POSITIONAL[@]} == 0)) || die "--url does not take a server binary or port"
else
  ((${#POSITIONAL[@]} <= 2)) || die "too many arguments"
  [[ -z "$MEASURE_PID" ]] || die "--pid only makes sense with --url"
  SERVER_BIN="${POSITIONAL[0]:-$SERVER_BIN}"
  PORT="${POSITIONAL[1]:-$PORT}"
fi

for v in RUNS DURATION; do [[ "${!v}" =~ ^[1-9][0-9]*$ ]] || die "BENCH_$v must be a positive integer"; done
for v in WARMUP COOLDOWN SERVER_CPU; do [[ "${!v}" =~ ^(0|[1-9][0-9]*)$ ]] || die "BENCH_$v must be an integer >= 0"; done
for tool in wrk curl taskset lscpu ss awk; do
  command -v "$tool" >/dev/null || die "$tool is required"
done

TMP="$(mktemp -d)"
SERVER_PID=""
SAMPLER_PID=""
cleanup() {
  [[ -n "$SAMPLER_PID" ]] && kill "$SAMPLER_PID" 2>/dev/null
  [[ -n "$SERVER_PID" ]] && kill "$SERVER_PID" 2>/dev/null
  wait 2>/dev/null
  rm -rf "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# --- CPU placement: the server gets one CPU, wrk one CPU of every other physical core. The SMT
# sibling of the server's CPU stays idle. ---
SERVER_CORE="$(lscpu -p=CPU,CORE | awk -F, -v c="$SERVER_CPU" '!/^#/ && $1 == c { print $2 }')"
[[ -n "$SERVER_CORE" ]] || die "CPU $SERVER_CPU does not exist"
CLIENT_CPUS="$(lscpu -p=CPU,CORE | awk -F, -v core="$SERVER_CORE" \
  '!/^#/ && $2 != core && !seen[$2]++ { printf "%s%s", sep, $1; sep = "," }')"
[[ -n "$CLIENT_CPUS" ]] || die "need at least two physical cores"
THREADS="$(awk -F, '{ print NF }' <<<"$CLIENT_CPUS")"

# wrk needs one fd per connection, and the server inherits the same limit.
FD_LIMIT="$(ulimit -Sn)"
if [[ "$FD_LIMIT" != unlimited ]] && ((FD_LIMIT < 11000)); then
  ulimit -Sn 11000 2>/dev/null || die "fd limit is $FD_LIMIT, the c=10000 cell needs 11000"
fi

if [[ -z "$URL" ]]; then
  [[ -x "$SERVER_BIN" ]] || die "server binary not found: $SERVER_BIN (build it first, see docs/PERFORMANCE.md)"
  [[ -z "$(ss -Hltn "sport = :$PORT")" ]] || die "port $PORT is already in use"
  make_files "$TMP/www" || die "cannot write the benchmark files"
  taskset -c "$SERVER_CPU" "$SERVER_BIN" --port "$PORT" --max-connections 20000 --root "$TMP/www" \
    >"$TMP/server.log" 2>&1 &
  SERVER_PID=$!
  MEASURE_PID=$SERVER_PID
  URL="http://127.0.0.1:$PORT"
  for _ in {1..50}; do
    curl -s -o /dev/null --max-time 1 "$URL/" && break
    kill -0 "$SERVER_PID" 2>/dev/null || {
      cat "$TMP/server.log" >&2
      die "server exited at startup"
    }
    sleep 0.1
  done
fi
[[ -z "$MEASURE_PID" || -r "/proc/$MEASURE_PID/stat" ]] || die "no such process: $MEASURE_PID"

# Core busy time and clock describe SERVER_CPU, so they mean nothing for a server that runs elsewhere.
PINNED=0
if [[ -n "$MEASURE_PID" && "$(taskset -cp "$MEASURE_PID" 2>/dev/null | sed 's/.*: //')" == "$SERVER_CPU" ]]; then
  PINNED=1
fi

# A wrong path would be benchmarked as a very fast 404, so check status and size first.
preflight() {
  local path="$1" size="$2" got
  got="$(curl -s -o /dev/null --max-time 5 -w '%{http_code} %{size_download}' "$URL$path")" ||
    die "$URL$path: no answer"
  [[ "${got% *}" == 200 ]] || die "$URL$path: status ${got% *}, expected 200"
  [[ "$size" == - || "${got#* }" == "$size" ]] || die "$URL$path: ${got#* } bytes, expected $size"
}
for cell in "${CELLS[@]}"; do
  read -r _ path _ size <<<"$cell"
  preflight "$path" "$size"
done

# Only done() is defined, so wrk still sends its one prebuilt request (no per-request Lua).
cat >"$TMP/report.lua" <<'LUA'
done = function(summary, latency, requests)
  local e = summary.errors
  io.write(string.format("BENCH %d %d %d %d %.3f %.3f %.3f\n", summary.requests, summary.duration,
    e.connect + e.read + e.write + e.timeout, e.status,
    latency:percentile(50) / 1000, latency:percentile(99) / 1000, summary.bytes / 1048576))
end
LUA

CLK_TCK="$(getconf CLK_TCK)"
# utime+stime in ticks; the command name may contain spaces, so cut at the last ')'.
cpu_ticks() { awk '{ sub(/^.*\) /, ""); print $12 + $13 }' "/proc/$MEASURE_PID/stat" 2>/dev/null; }

# "busy total" ticks of the server's CPU. Loopback TCP work runs in softirq context and may not be
# charged to the process, so process CPU alone can look idle on a saturated core.
core_ticks() {
  awk -v c="cpu$SERVER_CPU" '$1 == c { t = 0; for (i = 2; i <= 9; i++) t += $i; print t - $5 - $6, t }' /proc/stat
}

FREQ_FILE="/sys/devices/system/cpu/cpu$SERVER_CPU/cpufreq/scaling_cur_freq"

# run_wrk <name> <path> <connections> <seconds>: prints "rps p50_ms p99_ms cpu_pct core_pct mhz"
run_wrk() {
  local name="$1" path="$2" conns="$3" secs="$4" out status t0 t1 cpu=- core=- mhz=- wall0 wall1 c0 c1
  : >"$TMP/freq"
  if ((PINNED)) && [[ -r "$FREQ_FILE" ]]; then
    (while sleep 0.5; do cat "$FREQ_FILE"; done) >"$TMP/freq" 2>/dev/null &
    SAMPLER_PID=$!
  fi
  [[ -n "$MEASURE_PID" ]] && t0="$(cpu_ticks)"
  c0="$(core_ticks)"
  wall0="$(date +%s%N)"
  out="$(taskset -c "$CLIENT_CPUS" wrk -t"$THREADS" -c"$conns" -d"${secs}s" --timeout 10s \
    -s "$TMP/report.lua" "$URL$path" 2>&1)"
  status=$?
  wall1="$(date +%s%N)"
  c1="$(core_ticks)"
  [[ -n "$MEASURE_PID" ]] && t1="$(cpu_ticks)"
  if [[ -n "$SAMPLER_PID" ]]; then
    kill "$SAMPLER_PID" 2>/dev/null
    wait "$SAMPLER_PID" 2>/dev/null
    SAMPLER_PID=""
    mhz="$(awk '{ s += $1 } END { if (NR) printf "%.0f", s / NR / 1000; else print "-" }' "$TMP/freq")"
  fi
  local line reqs dur sock non2xx p50 p99
  line="$(grep '^BENCH ' <<<"$out")"
  ((status == 0)) && [[ -n "$line" ]] || {
    echo "$out" >&2
    echo "FAIL: $name: wrk exited $status" >&2
    return 1
  }
  read -r _ reqs dur sock non2xx p50 p99 _ <<<"$line"
  ((sock == 0)) || {
    echo "$out" >&2
    echo "FAIL: $name: $sock socket errors" >&2
    return 1
  }
  ((non2xx == 0)) || {
    echo "FAIL: $name: $non2xx non-2xx responses" >&2
    return 1
  }
  ((reqs > 0)) || {
    echo "FAIL: $name: no request completed" >&2
    return 1
  }
  if [[ -n "$MEASURE_PID" ]]; then
    [[ -n "$t0" && -n "$t1" ]] || {
      echo "FAIL: $name: process $MEASURE_PID died" >&2
      return 1
    }
    # Over wrk's whole lifetime, connection setup included.
    cpu="$(awk -v t="$((t1 - t0))" -v hz="$CLK_TCK" -v ns="$((wall1 - wall0))" \
      'BEGIN { printf "%.0f", 100 * (t / hz) / (ns / 1e9) }')"
  fi
  ((PINNED)) && core="$(awk '{ if (NR == 1) { b = $1; t = $2 } else printf "%.0f", 100 * ($1 - b) / ($2 - t) }' <<<"$c0"$'\n'"$c1")"
  awk -v r="$reqs" -v us="$dur" -v a="$p50" -v b="$p99" -v c="$cpu" -v k="$core" -v m="$mhz" \
    'BEGIN { printf "%.0f %s %s %s %s %s\n", r / (us / 1e6), a, b, c, k, m }'
}

# run_wrk changes SAMPLER_PID, so it must not run in $(...): go through a file.
run_cell() {
  run_wrk "$@" >"$TMP/result" || exit 1
  RESULT="$(<"$TMP/result")"
}

median() { sort -n | awk '{ v[NR] = $1 } END { m = NR % 2 ? v[(NR + 1) / 2] : (v[NR / 2] + v[NR / 2 + 1]) / 2; if (m >= 1000) printf "%.0f\n", m; else print m }'; }
column() { awk -v c="$2" '{ print $c }' "$TMP/cell.$1"; }
sysfs() { cat "$1" 2>/dev/null || echo unknown; }

power_source() {
  local d
  for d in /sys/class/power_supply/*; do
    [[ "$(sysfs "$d/type")" == Mains ]] || continue
    if [[ "$(sysfs "$d/online")" == 1 ]]; then echo AC; else echo battery; fi
    return
  done
  echo unknown
}

turbo_state() {
  case "$(sysfs /sys/devices/system/cpu/intel_pstate/no_turbo)" in
  0) echo on ;;
  1) echo off ;;
  *) echo unknown ;;
  esac
}

environment() {
  local commit dirty="" flags
  commit="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
  [[ -z "$(git status --porcelain -- server common CMakeLists.txt 2>/dev/null)" ]] || dirty=" (sources modified)"
  echo "- CPU: $(lscpu | sed -n 's/^Model name: *//p')"
  echo "- Kernel: $(uname -r)"
  echo "- Governor: $(sysfs "/sys/devices/system/cpu/cpu$SERVER_CPU/cpufreq/scaling_governor"), turbo $(turbo_state), power: $(power_source)"
  echo "- wrk: $(wrk -v 2>&1 | awk 'NR == 1 { print $2 }'), $THREADS threads on CPUs $CLIENT_CPUS"
  echo "- Load average before the first run: $LOADAVG"
  if [[ -n "$SERVER_PID" ]]; then
    echo "- Server: $SERVER_BIN on CPU $SERVER_CPU, git $commit$dirty"
    echo "- Compiler (from the binary): $(readelf -p .comment "$SERVER_BIN" 2>/dev/null | sed -n 's/^ *\[ *[0-9a-f]*\] *//p' | paste -sd';')"
    flags="$(dirname "$SERVER_BIN")/CMakeFiles/server.dir/flags.make"
    if [[ -r "$flags" ]]; then
      echo "- Flags: $(sed -n 's/^CXX_FLAGS = *//p' "$flags") $(sed -n 's/^CXX_DEFINES = *//p' "$flags")"
    fi
  else
    echo "- Server: external, $URL (not started or pinned by this script)"
    [[ -z "$MEASURE_PID" ]] || echo "- Process $MEASURE_PID: $(taskset -cp "$MEASURE_PID" 2>/dev/null)"
  fi
  echo "- Runs: $RUNS x ${DURATION}s per cell, ${WARMUP}s warm-up, ${COOLDOWN}s pause, cells interleaved"
}

LOADAVG="$(cut -d' ' -f1-3 /proc/loadavg)"

if ((WARMUP > 0)); then
  echo "warm-up (discarded)" >&2
  for cell in "${CELLS[@]}"; do
    read -r name path conns _ <<<"$cell"
    run_cell "$name" "$path" "$conns" "$WARMUP"
  done
fi

for ((run = 1; run <= RUNS; run++)); do
  for cell in "${CELLS[@]}"; do
    read -r name path conns _ <<<"$cell"
    sleep "$COOLDOWN"
    run_cell "$name" "$path" "$conns" "$DURATION"
    echo "$RESULT" >>"$TMP/cell.$name"
    read -r rps p50 p99 cpu core mhz <<<"$RESULT"
    printf 'run %d/%d  %-20s %8s req/s  p50 %s ms  p99 %s ms  process %s%%  core %s%%  %s MHz\n' \
      "$run" "$RUNS" "$name" "$rps" "$p50" "$p99" "$cpu" "$core" "$mhz" >&2
  done
done

# The server must still answer after the c=10000 runs.
preflight / -

echo
environment
echo
echo "| Cell | Connections | Median req/s | Min | Max | Spread | p50 (ms) | p99 (ms) | Process CPU | Core busy | Clock (MHz) |"
echo "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
NOISY=()
for cell in "${CELLS[@]}"; do
  read -r name path conns _ <<<"$cell"
  med="$(column "$name" 1 | median)"
  min="$(column "$name" 1 | sort -n | head -n1)"
  max="$(column "$name" 1 | sort -n | tail -n1)"
  spread="$(awk -v a="$min" -v b="$max" -v m="$med" 'BEGIN { printf "%.1f", 100 * (b - a) / m }')"
  cpu="-" core="-" mhz="-"
  [[ -z "$MEASURE_PID" ]] || cpu="$(column "$name" 4 | median)%"
  ((PINNED)) && core="$(column "$name" 5 | median)%"
  [[ "$(column "$name" 6 | head -n1)" == - ]] || mhz="$(column "$name" 6 | median)"
  printf '| `%s` %s | %s | %s | %s | %s | %s%% | %.2f | %.2f | %s | %s | %s |\n' "$name" "$path" "$conns" \
    "$med" "$min" "$max" "$spread" "$(column "$name" 2 | median)" "$(column "$name" 3 | median)" "$cpu" "$core" "$mhz"
  if ((conns == 64)) && awk -v s="$spread" -v l="$MAX_SPREAD" 'BEGIN { exit !(s > l) }'; then
    NOISY+=("$name")
  fi
done
echo
if ((RUNS < 2)); then
  echo "Spread not measured (one run)."
elif ((${#NOISY[@]})); then
  echo "NOISY: spread above $MAX_SPREAD% in: ${NOISY[*]}. A change smaller than the spread cannot be claimed."
else
  echo "Spread within $MAX_SPREAD% in every c=64 cell."
fi
