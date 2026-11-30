#!/bin/sh
# tools/smoke_examples_async.sh - the async examples under a client that hangs up early.
#
# Drives examples/thread_pool, examples/async_thread_pool and examples/async: clients that give up
# while the work still runs (the suspension is cancelled by the hang-up watch or sweep, and the
# worker, or the detached thread, finishes later), then an ordinary request, then a SIGTERM with
# work still queued in the pool (kl_thread_pool_free's cancel_fn meets a pending suspension). Each
# example must answer the ordinary request and exit 0 with no sanitizer report. Build the library and
# the examples with sanitizers to make it a lifetime check (make smoke-examples-async-asan).
# Needs curl.
set -u
command -v curl >/dev/null 2>&1 || { echo "smoke-examples-async: SKIP (no curl)"; exit 0; }
base=${SMOKE_PORT_BASE:-18400}
fail=0
work=$(mktemp -d "${TMPDIR:-/tmp}/keel-smoke-ex.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM

# run <binary> <port> <slow path> <client timeout s> <ok path> <ok marker> <queue burst>
run() {
    bin=$1 port=$2 slow=$3 giveup=$4 ok=$5 marker=$6 burst=$7
    name=$(basename "$bin")
    log="$work/$name.log"
    ./"$bin" "$port" > "$log" 2>&1 &
    pid=$!
    up=0
    for i in $(seq 1 100); do
        curl -s -o /dev/null "http://127.0.0.1:$port/" && { up=1; break; }
        sleep 0.05
    done
    if [ $up -ne 1 ]; then echo "smoke-examples-async: FAIL $name: never answered"; kill $pid 2>/dev/null; fail=1; return; fi
    # Clients that hang up while the work runs.
    for i in $(seq 1 12); do curl -s -o /dev/null -m "$giveup" "http://127.0.0.1:$port$slow" & done
    wait_clients
    sleep 1.5                                  # the work finishes; the hang-up sweep runs (1 s)
    body=$(curl -s -m 10 "http://127.0.0.1:$port$ok")
    case "$body" in *"$marker"*) ;; *) echo "smoke-examples-async: FAIL $name: ordinary request got '$body'"; fail=1 ;; esac
    # Shutdown with work in flight and queued.
    for i in $(seq 1 "$burst"); do curl -s -o /dev/null -m 10 "http://127.0.0.1:$port$slow" & done
    sleep 0.2
    kill -TERM $pid
    rc=0; wait $pid || rc=$?
    wait_clients
    if [ $rc -ne 0 ] || grep -q -E 'ERROR: AddressSanitizer|runtime error|LeakSanitizer' "$log"; then
        echo "smoke-examples-async: FAIL $name: exit $rc"; sed 's/^/    /' "$log" | head -60; fail=1
    else
        echo "smoke-examples-async: ok   $name"
    fi
}
wait_clients() { for j in $(jobs -p); do [ "$j" = "${pid:-}" ] || wait "$j" 2>/dev/null; done; }

run examples/thread_pool       $base       /query     0.02 /query     '"answer":42'   0
run examples/async_thread_pool $((base+1)) /slow      0.05 /fast      '"work_ms":10'  24
run examples/async             $((base+2)) /delay/400 0.05 /delay/10  '"delayed_ms":10' 0
[ $fail -eq 0 ] && echo "smoke-examples-async: OK" || { echo "smoke-examples-async: FAILED"; exit 1; }
