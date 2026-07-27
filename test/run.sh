#!/usr/bin/env bash
# hlpt regression tests. Each case reproduces a way a server can dodge or break
# the load generator; see the assertions for what the correct behaviour is.
#
#   usage: test/run.sh [build-dir]   (default: repo root, where cmake was run)

set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${1:-$ROOT}"
HLPT="$BUILD/hlpt"
SERVER="$BUILD/hlpt_testserver"
WORK="$(mktemp -d)"
PORT="${HLPT_TEST_PORT:-18080}"

trap 'rm -rf "$WORK"; kill $(jobs -p) 2>/dev/null' EXIT

for bin in "$HLPT" "$SERVER"; do
    if [ ! -x "$bin" ]; then
        echo "missing $bin - build first:" >&2
        echo "  cmake -DCMAKE_BUILD_TYPE=Release . && make -j" >&2
        exit 2
    fi
done

# Small workload: these tests are about connections, not throughput.
TASKS="$WORK/tasks.json"
awk 'BEGIN {
    for (i = 1; i <= 2000; i++)
        printf "{\"id\":%d,\"dependsOn\":[],\"method\":\"GET\",\"location\":\"/ping\",\"path\":\"/ping\",\"checks\":{\"code\":200,\"textBody\":\"ok\"}}\n", i
}' > "$TASKS"

FAILED=0
CASE=""
SUMMARY=""

# Production pins the tester to one core and the solution to two (see the
# checker's container setup); mirror that so the tests behave like a real run.
HLPT_CPUS="${HLPT_CPUS:-0}"
SERVER_CPUS="${SERVER_CPUS:-1,2}"

# Production uses a 10,000-connection pool. The suite defaults to a smaller one
# so a full pass does not park the whole ephemeral port range in TIME_WAIT -
# every case would then be measuring port exhaustion instead of the server.
# Set HLPT_TEST_POOL=10000 to run it at production size.
POOL="${HLPT_TEST_POOL:-2000}"
MOST=$((POOL * 8 / 10))
ALMOST_ALL=$((POOL * 9 / 10))
AT_MOST=$((POOL + 100))

start_server() {
    taskset -c "$SERVER_CPUS" "$SERVER" --port "$PORT" "$@" > "$WORK/server.out" 2> "$WORK/server.err" &
    SERVER_PID=$!
    # A case may deliberately delay listen(); just make sure the process lives.
    for _ in $(seq 1 50); do
        kill -0 "$SERVER_PID" 2>/dev/null || break
        grep -q listening "$WORK/server.out" 2>/dev/null && break
        sleep 0.1
    done
}

stop_server() {
    kill "$SERVER_PID" 2>/dev/null
    wait "$SERVER_PID" 2>/dev/null
}

run_hlpt() {
    rm -f "$WORK/result.json.gz"
    HLPT_CONNECTIONS="$POOL" \
    HLPT_TIME_BEFORE_START_US="${TIME_BEFORE_START_US:-200000}" \
    HLPT_WARMUP_US="${WARMUP_US:-3000000}" \
    HLPT_MAX_TEST_US="${MAX_TEST_US:-30000000}" \
        taskset -c "$HLPT_CPUS" "$HLPT" 127.0.0.1 "$PORT" "$TASKS" "$WORK/result.json.gz" \
        > "$WORK/hlpt.out" 2> "$WORK/hlpt.err"
    HLPT_RC=$?
    if [ ! -s "$WORK/result.json.gz" ]; then
        SUMMARY=""
        return
    fi
    SUMMARY="$(gzip -dc "$WORK/result.json.gz" | head -1)"
}

field() { # field <name> -> value, or empty when absent
    echo "$SUMMARY" | grep -o "\"$1\"[[:space:]]*:[[:space:]]*[0-9]*" | grep -o '[0-9]*$'
}

fail() {
    echo "  FAIL: $*"
    echo "    summary: ${SUMMARY:-<no result file>}"
    echo "    hlpt rc: $HLPT_RC"
    sed 's/^/    hlpt: /' "$WORK/hlpt.err" | tail -5
    sed 's/^/    server: /' "$WORK/server.err" | tail -5
    FAILED=1
}

expect_eq() { # expect_eq <field> <value>
    local got; got="$(field "$1")"
    if [ "$got" != "$2" ]; then fail "$1 = ${got:-<missing>}, want $2"; fi
}

expect_ge() { # expect_ge <field> <value>
    local got; got="$(field "$1")"
    if [ -z "$got" ] || [ "$got" -lt "$2" ]; then fail "$1 = ${got:-<missing>}, want >= $2"; fi
}

expect_le() { # expect_le <field> <value>
    local got; got="$(field "$1")"
    if [ -z "$got" ] || [ "$got" -gt "$2" ]; then fail "$1 = ${got:-<missing>}, want <= $2"; fi
}

case_begin() {
    CASE="$1"
    echo "== $CASE"
}

report() {
    echo "   connections=$(field connections) connection_errors=$(field connection_errors) test_duration=$(field test_duration)"
}

# 1. A tiny accept backlog limits how many handshakes may be *pending*, not how
#    many connections the server ends up holding. It must cost nothing.
case_begin "small backlog is not an advantage"
start_server --backlog 8
run_hlpt
report
expect_eq connections "$POOL"
expect_eq connection_errors 0
BACKLOG8_DURATION="$(field test_duration)"
stop_server

case_begin "normal backlog"
start_server --backlog 1024
run_hlpt
report
expect_eq connections "$POOL"
expect_eq connection_errors 0
NORMAL_DURATION="$(field test_duration)"
stop_server

# Reported, not asserted. The two runs do land in the same ballpark at
# production scale (10,000 connections: 15ms vs 13ms, with only the unmeasured
# warm-up differing), but at this suite's scale the timed phase is ~10ms, so a
# threshold tight enough to mean anything just measures scheduler noise. What
# actually catches the bug is `connections` above: before the fix a backlog=8
# server only ever saw a few dozen connections, and scored better for it.
echo "   backlog=8 test_duration=$BACKLOG8_DURATION vs normal=$NORMAL_DURATION"

# 2. Warm-up is forgiving: a server still coming up is retried, not penalised.
case_begin "server starts listening late"
start_server --backlog 1024 --listen-delay-ms 2000
run_hlpt
report
expect_eq connections "$POOL"
expect_eq connection_errors 0
stop_server

# 3. Refusing the pool outright is priced, once per slot. The backlog is small
#    too, so the kernel cannot quietly complete handshakes into an accept queue
#    the server never drains - those would look established to the tester and
#    show up as task errors instead of connection errors.
case_begin "server accepts only 10 connections"
start_server --backlog 8 --accept-max 10
WARMUP_US=1000000 MAX_TEST_US=10000000 run_hlpt
report
expect_ge connection_errors "$MOST"
expect_le connection_errors "$AT_MOST"
stop_server

# 4. Accept the pool, then drop it mid-run and keep re-accepting.
case_begin "server sheds the pool mid-run"
start_server --backlog 1024 --shed-after-requests 100 --keep 10
MAX_TEST_US=10000000 run_hlpt
report
expect_ge connection_errors "$ALMOST_ALL"
stop_server

# 5. Same, but refuse the re-connects: charged per slot loss, not per retry.
case_begin "server sheds the pool and stops accepting"
start_server --backlog 1024 --shed-after-requests 100 --keep 10 --stop-accept-after-shed
MAX_TEST_US=10000000 run_hlpt
report
expect_ge connection_errors "$ALMOST_ALL"
expect_le connection_errors "$AT_MOST"
stop_server

# 6. An explicit Connection: close is honoured and free - the server pays for it
#    with a fresh handshake per response.
case_begin "server responds Connection: close"
start_server --backlog 1024 --connection-close
run_hlpt
report
expect_eq connection_errors 0
stop_server

echo
if [ "$FAILED" -eq 0 ]; then
    echo "all cases passed"
else
    echo "FAILURES"
fi
exit "$FAILED"
