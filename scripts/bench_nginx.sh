#!/usr/bin/env bash
# WEB-20: run the scripts/bench.sh matrix against a single-worker Nginx serving the same files.
#
# Usage:
#   scripts/bench_nginx.sh [port]          default port 8081
#
# Starts Nginx with bench/nginx.conf from a temp prefix (no root needed), pinned to BENCH_SERVER_CPU
# (default 0, the core bench.sh gives our server), checks that it answers like our server, runs
# `scripts/bench.sh --url ... --pid <worker>`, and stops Nginx. The BENCH_* overrides of bench.sh apply.
# For numbers in docs/PERFORMANCE.md: turbo off, desktop programs closed, and our server measured in the
# same session (see docs/PERFORMANCE.md, "Nginx comparison").
#
# Exit status: that of bench.sh; 1 if Nginx does not start or answers differently.
set -u
export LC_ALL=C

DIR="$(cd "$(dirname "$0")" && pwd)"
CONF="$DIR/../bench/nginx.conf"
PORT="${1:-8081}"
SERVER_CPU="${BENCH_SERVER_CPU:-0}"

die() {
  echo "FAIL: $*" >&2
  exit 1
}

(($# <= 1)) || die "usage: $0 [port]"
[[ "$PORT" =~ ^[1-9][0-9]*$ ]] && ((PORT <= 65535)) || die "bad port: $PORT"
for tool in nginx curl taskset ss pgrep; do
  command -v "$tool" >/dev/null || die "$tool is required"
done
[[ -r "$CONF" ]] || die "missing $CONF"
[[ -z "$(ss -Hltn "sport = :$PORT")" ]] || die "port $PORT is already in use"

PREFIX="$(mktemp -d)"
NGINX_PID=""
cleanup() {
  if [[ -n "$NGINX_PID" ]]; then
    kill -QUIT "$NGINX_PID" 2>/dev/null # graceful: lets the worker exit before the prefix goes
    wait "$NGINX_PID" 2>/dev/null
  fi
  rm -rf "$PREFIX"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

"$DIR/bench.sh" --make-files "$PREFIX/www/static" >/dev/null || die "cannot write the benchmark files"
sed -e "s|@PREFIX@|$PREFIX|g" -e "s|@PORT@|$PORT|g" "$CONF" >"$PREFIX/nginx.conf"

# The worker needs 20,000 fds (worker_rlimit_nofile); bench.sh raises the limit for wrk on its own.
ulimit -Sn 20000 2>/dev/null || die "cannot raise the fd limit to 20000 (hard limit $(ulimit -Hn))"

# -e: the compiled-in error log (/var/log/nginx) is opened before the config is read.
taskset -c "$SERVER_CPU" nginx -p "$PREFIX" -c "$PREFIX/nginx.conf" -e "$PREFIX/error.log" \
  >"$PREFIX/stdout.log" 2>&1 &
NGINX_PID=$!

URL="http://127.0.0.1:$PORT"
for _ in {1..50}; do
  curl -s -o /dev/null --max-time 1 "$URL/" && break
  kill -0 "$NGINX_PID" 2>/dev/null || {
    cat "$PREFIX/stdout.log" "$PREFIX/error.log" >&2 2>/dev/null
    NGINX_PID=""
    die "nginx exited at startup"
  }
  sleep 0.1
done

WORKER="$(pgrep -P "$NGINX_PID" | head -n1)"
[[ -n "$WORKER" ]] || die "no nginx worker process under $NGINX_PID"
(($(pgrep -P "$NGINX_PID" | wc -l) == 1)) || die "expected exactly one nginx worker"

# bench.sh checks the size of the static files but not of /; the hello cell is only comparable with
# the same body.
[[ "$(curl -s --max-time 5 "$URL/")" == "Hello, World!" ]] || die "$URL/ does not return 'Hello, World!'"
for f in 1k.html:text/html 100k.bin:application/octet-stream; do
  type="$(curl -s -o /dev/null --max-time 5 -w '%{content_type}' "$URL/static/${f%%:*}")"
  [[ "$type" == "${f#*:}" ]] || die "/static/${f%%:*}: Content-Type '$type', expected '${f#*:}'"
done

echo "nginx $(nginx -v 2>&1 | sed 's|.*/||'), master $NGINX_PID, worker $WORKER ($(taskset -cp "$WORKER" | sed 's/.*: /CPU /'))"
echo "response head bytes, /static/1k.html: $(curl -s -o /dev/null -w '%{size_header}' "$URL/static/1k.html")"
echo

"$DIR/bench.sh" --url "$URL" --pid "$WORKER"
