#!/bin/sh
# bench_compare.sh: compare KEEL's Linux event backends on ONE machine.
#
# Builds the library + bench_server for epoll (default) and io_uring (completion-native,
# BACKEND=iouring), then runs the SAME wrk workload against each and prints a comparison.
# Back-to-back on one host keeps it RELATIVE-fair (same CPU, same noise floor). (The
# readiness-adapted io_uring backend was retired in 8f-5d; it benchmarked ~2–2.3× slower
# than completion; see docs/phase8f5_iouring_default_migration_design.md.)
#
# Usage:  bench/bench_compare.sh          (needs wrk, curl, liburing-dev, gcc)
#         DURATION=8s CONNECTIONS=100 THREADS=4 bench/bench_compare.sh
set -e

cd "$(dirname "$0")/.."
PORT=${PORT:-9099}
DUR=${DURATION:-8s}
CONN=${CONNECTIONS:-100}
THR=${THREADS:-4}
CFLAGS="-std=c11 -O2 -Iinclude -Ivendor/llhttp"

command -v wrk  >/dev/null 2>&1 || { echo "wrk not found (apt install wrk)"; exit 1; }
command -v curl >/dev/null 2>&1 || { echo "curl not found"; exit 1; }

# results accumulate here: "<label>\t<endpoint>\t<req/s>\t<p99>"
RESULTS=$(mktemp)
trap 'rm -f "$RESULTS"' EXIT

bench_backend() {
    make_args="$1"; label="$2"; extra_cc="$3"
    echo ">>> building: $label  ($make_args)" >&2
    make clean >/dev/null 2>&1
    make $make_args >/dev/null 2>&1
    # the allocation alignment libkeel.a was just built with (written next to it by the Makefile):
    # its configured include directory, which must precede include/, and the define
    alloc_def=$(sed -n 's/^KEEL_ALLOC_CFLAG := //p' keel_alloc.mk | sed 's#\$(KEEL_ROOT)#.#g')
    # shellcheck disable=SC2086
    cc $alloc_def $CFLAGS $extra_cc -o bench/bench_server bench/bench_server.c -L. -lkeel -lpthread \
        $(echo "$make_args" | grep -q iouring && echo -luring)

    ./bench/bench_server "$PORT" >/dev/null 2>&1 &
    pid=$!
    ready=0
    for _ in $(seq 1 40); do
        if curl -s "http://localhost:$PORT/hello" >/dev/null 2>&1; then ready=1; break; fi
        sleep 0.2
    done
    if [ "$ready" = 0 ]; then echo "$label: server failed to start" >&2; kill $pid 2>/dev/null || true; return; fi

    wrk -t2 -c10 -d2s "http://localhost:$PORT/hello" >/dev/null 2>&1   # warmup

    for ep in "/hello:GET" "/echo:POST"; do
        path=${ep%:*}; method=${ep#*:}
        if [ "$method" = POST ]; then
            out=$(wrk -t"$THR" -c"$CONN" -d"$DUR" --latency -s bench/post_body.lua "http://localhost:$PORT$path")
        else
            out=$(wrk -t"$THR" -c"$CONN" -d"$DUR" --latency "http://localhost:$PORT$path")
        fi
        rps=$(echo "$out" | awk '/Requests\/sec/{print $2}')
        p99=$(echo "$out" | awk '/^ *99%/{print $2}')
        printf '%s\t%s %s\t%s\t%s\n' "$label" "$method" "$path" "${rps:-?}" "${p99:-?}" >>"$RESULTS"
    done

    kill $pid 2>/dev/null || true
    wait $pid 2>/dev/null || true
}

bench_backend ""                "epoll"                 ""
bench_backend "BACKEND=iouring" "io_uring (completion)" ""
# pollcomp is the poll()-facade completion double (the CI/ASan test backend, not a
# production one). Included as a reference: it runs completion_driver.c WITHOUT
# io_uring's kernel offload, so its delta from epoll isolates the completion-driver
# cost and io_uring's delta from it isolates the kernel-offload win. Skip with
# NO_POLLCOMP=1 (no extra deps; plain poll()).
[ "${NO_POLLCOMP:-0}" = 1 ] || bench_backend "BACKEND=pollcomp" "pollcomp (completion double)" ""

echo ""
echo "=== KEEL backend comparison (relative; single host) ==="
[ -f /proc/cpuinfo ] && echo "cpu: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //')"
echo "wrk: -t$THR -c$CONN -d$DUR"
echo ""
printf '%-24s %-12s %14s %10s\n' "backend" "endpoint" "req/s" "p99"
printf '%-24s %-12s %14s %10s\n' "------------------------" "------------" "--------------" "----------"
while IFS="$(printf '\t')" read -r label ep rps p99; do
    printf '%-24s %-12s %14s %10s\n' "$label" "$ep" "$rps" "$p99"
done <"$RESULTS"
