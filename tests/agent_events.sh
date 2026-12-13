#!/bin/sh
# @file agent_events.sh
# @brief Integration test of the agent event stream: delivery to peacock_central, lost replies and a
#        crash of the agent while events are still unacknowledged.
# @details Usage: agent_events.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER PATH_TO_PEACOCK_CENTRAL
#          Runs the real agent, wrapper and receiver with mutual TLS and real short jobs. Scenarios:
#          1. Normal delivery: a run's states reach the receiver in order, once each, and are acknowledged.
#          2. Lost replies: the receiver stores the first batches but withholds its answer. The agent must
#             send them again and the receiver must recognise the duplicates: no event twice, none lost.
#          3. Crash with pending events: the receiver is down while a run finishes, the agent is killed
#             with SIGKILL, then both restart. Every event must reach the receiver once.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"
CENTRAL="$3"

for tool in curl openssl awk; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_events: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
AGENT_PID=""
CENTRAL_PID=""
cleanup() {
    for pid in "$AGENT_PID" "$CENTRAL_PID"; do
        if [ -n "$pid" ]; then
            kill -KILL "$pid" 2>/dev/null
            wait "$pid" 2>/dev/null
        fi
    done
    # Jobs still alive after the test are stopped, so no sleep process outlives the run.
    for identity in "$TMP"/runs/*/identity; do
        [ -f "$identity" ] || continue
        kill -KILL "$(awk '{print $2}' "$identity")" 2>/dev/null
    done
    if [ "${KEEP:-0}" != 1 ]; then
        rm -rf "$TMP"
    fi
}
trap cleanup EXIT

failures=0
fail() {
    echo "FAIL: $1" >&2
    failures=$((failures + 1))
}

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/runs" "$TMP/journal"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper"
cp "$CENTRAL" "$TMP/bin/peacock_central"
echo '{"command":"/bin/sleep","args":["1"],"ramMb":100}' > "$TMP/templates/sleep/1.json"

# One CA signs the client certificate used by the operator and by the agent towards the receiver.
# Each server has its own self-signed certificate for 127.0.0.1, which the client trusts directly.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/ca-key.pem" -out "$TMP/ca.pem" -days 1 \
    -subj "/CN=peacock-events-test-ca" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1 || { echo "agent_events: cannot create CA" >&2; exit 1; }
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.csr" \
    -subj "/CN=peacock-events-client" >/dev/null 2>&1 || exit 1
printf 'extendedKeyUsage=clientAuth\n' > "$TMP/ext.cnf"
openssl x509 -req -in "$TMP/client.csr" -CA "$TMP/ca.pem" -CAkey "$TMP/ca-key.pem" -CAcreateserial \
    -out "$TMP/client.pem" -days 1 -extfile "$TMP/ext.cnf" >/dev/null 2>&1 || exit 1
for name in agent central; do
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/$name-key.pem" -out "$TMP/$name.pem" -days 1 \
        -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || exit 1
done

AGENT_PORT=$((20000 + $$ % 20000))
CENTRAL_PORT=$((AGENT_PORT + 1))
AGENT_BASE="https://127.0.0.1:$AGENT_PORT"
CENTRAL_BASE="https://127.0.0.1:$CENTRAL_PORT"
OPERATOR_ARGS="--cacert $TMP/agent.pem --cert $TMP/client.pem --key $TMP/client-key.pem"
JOURNAL="$TMP/journal/node-a.journal"
EVENTS="$TMP/events.log"

wait_health() {
    for _ in $(seq 1 50); do
        # shellcheck disable=SC2086
        if curl -s $1 "$2/health" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

start_central() {
    "$TMP/bin/peacock_central" "$CENTRAL_PORT" --cert "$TMP/central.pem" --key "$TMP/central-key.pem" \
        --client-ca "$TMP/ca.pem" --journal-dir "$TMP/journal" --drop-replies "$1" \
        >>"$TMP/central.log" 2>&1 &
    CENTRAL_PID=$!
    wait_health "--cacert $TMP/central.pem --cert $TMP/client.pem --key $TMP/client-key.pem" "$CENTRAL_BASE" \
        || { fail "receiver did not start; see $TMP/central.log"; return 1; }
}

stop_central() {
    kill -KILL "$CENTRAL_PID" 2>/dev/null
    wait "$CENTRAL_PID" 2>/dev/null
    CENTRAL_PID=""
}

start_agent() {
    "$TMP/bin/peacock_agent" "$AGENT_PORT" --cert "$TMP/agent.pem" --key "$TMP/agent-key.pem" \
        --client-ca "$TMP/ca.pem" --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" \
        --poll-ms 200 --max-jobs 2 --central "127.0.0.1:$CENTRAL_PORT" \
        --central-ca "$TMP/central.pem" --central-cert "$TMP/client.pem" --central-key "$TMP/client-key.pem" \
        --agent-id node-a --events-file "$EVENTS" >>"$TMP/agent.log" 2>&1 &
    AGENT_PID=$!
    wait_health "$OPERATOR_ARGS" "$AGENT_BASE" || { fail "agent did not start; see $TMP/agent.log"; return 1; }
}

# Sends a request to the agent and leaves the body in $TMP/body. Prints the HTTP status.
api_start() {
    # shellcheck disable=SC2086
    curl -s -o "$TMP/body" -w '%{http_code}' $OPERATOR_ARGS -X POST "$AGENT_BASE/runs/$1/start" \
        -H 'Content-Type: application/json' -d '{"template":{"name":"sleep","version":"1"}}'
}

# Waits until the journal holds the given state for the given run.
journal_has() {
    grep "\"attemptId\":\"$1\"" "$JOURNAL" 2>/dev/null | grep -q "\"state\":\"$2\""
}

wait_journal() {
    for _ in $(seq 1 "$3"); do
        if journal_has "$1" "$2"; then
            return 0
        fi
        sleep 0.2
    done
    return 1
}

# Number of events the agent has logged but the receiver has not acknowledged. The acknowledged
# sequence number in the header is rewritten on every ack; appended records are not counted there,
# so the records above it are counted directly.
agent_pending() {
    awk -F'\t' '/^#state/ { split($0, header, " "); acked = header[3]; next }
                 { if ($1 + 0 > acked + 0) n++ }
                 END { print n + 0 }' "$EVENTS" 2>/dev/null
}

wait_delivered() {
    for _ in $(seq 1 "$1"); do
        if [ "$(agent_pending)" = "0" ]; then
            return 0
        fi
        sleep 0.2
    done
    return 1
}

# The journal holds sequence numbers 1, 2, 3, ... with no repetition and no gap.
journal_is_exact() {
    [ -f "$JOURNAL" ] || return 1
    awk -F'\t' '{ if ($1 != NR) bad = 1 } END { exit bad + 0 }' "$JOURNAL"
}

# 1. Normal delivery.
start_central 0 || exit 1
start_agent || exit 1
code=$(api_start run-1)
[ "$code" = "202" ] || fail "start run-1 returned $code, expected 202"
wait_journal run-1 TERMINATED 100 || fail "receiver never got TERMINATED for run-1; agent log in $TMP/agent.log"
wait_delivered 50 || fail "run-1 events were not all acknowledged, $(agent_pending) pending"
journal_is_exact || fail "after normal delivery the journal has a gap or a repeated sequence number"
first=$(grep '"attemptId":"run-1"' "$JOURNAL" | head -1)
echo "$first" | grep -q '"state":"QUEUED"' || fail "first event of run-1 is not QUEUED: $first"
grep -q '"attemptId":"run-1"' "$JOURNAL" && ! grep -q '"attemptId":"run-1".*"state":"QUEUED"' "$JOURNAL" \
    && fail "run-1 has no QUEUED event"

# 2. Lost replies: the receiver stores the next three batches and withholds its answer.
stop_central
start_central 3 || exit 1
code=$(api_start run-2)
[ "$code" = "202" ] || fail "start run-2 returned $code, expected 202"
wait_journal run-2 TERMINATED 150 || fail "receiver never got TERMINATED for run-2 after lost replies"
wait_delivered 100 || fail "run-2 events were not acknowledged after lost replies, $(agent_pending) pending"
grep -q "delivery to dispatcher failed" "$TMP/agent.log" \
    || fail "the agent did not notice the withheld replies; the test did not exercise retries"
journal_is_exact || fail "after lost replies the journal has a duplicate or a gap"

# 3. Crash with pending events: the receiver is down, a run finishes, the agent is killed with SIGKILL.
stop_central
code=$(api_start run-3)
[ "$code" = "202" ] || fail "start run-3 returned $code, expected 202"
for _ in $(seq 1 100); do
    state=$(cat "$TMP/runs/run-3/state" 2>/dev/null)
    [ "$state" = "TERMINATED" ] && break
    sleep 0.2
done
[ "$(cat "$TMP/runs/run-3/state" 2>/dev/null)" = "TERMINATED" ] || fail "run-3 did not finish while the receiver was down"
[ "$(agent_pending)" -gt 0 ] 2>/dev/null || fail "no event is pending while the receiver is down"
kill -KILL "$AGENT_PID"
wait "$AGENT_PID" 2>/dev/null
AGENT_PID=""

start_central 0 || exit 1
start_agent || exit 1
wait_journal run-3 TERMINATED 100 || fail "receiver never got TERMINATED for run-3 after the restart"
wait_delivered 100 || fail "events were not acknowledged after the agent restart, $(agent_pending) pending"
journal_is_exact || fail "after the crash the journal has a duplicate or a gap"

# Every run that was started has its last state at the receiver.
for run in run-1 run-2 run-3; do
    journal_has "$run" TERMINATED || fail "receiver has no TERMINATED for $run"
done

if [ "$failures" -ne 0 ]; then
    echo "agent_events: $failures check(s) failed; logs in $TMP" >&2
    KEEP=1
    exit 1
fi
echo "agent_events: all checks passed"
exit 0
