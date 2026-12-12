#!/bin/sh
# @file agent_e2e.sh
# @brief End-to-end test of peacock_agent: queue with one slot, cancel of running and queued jobs,
#        and a restart with a job still queued.
# @details Usage: agent_e2e.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          Runs the real wrapper and real jobs (`sleep`), with --max-jobs 1. The scenario:
#          1. run-a starts and runs; run-b and run-c queue behind it.
#          2. run-b is cancelled while queued: it must never be launched.
#          3. The agent is restarted: run-a is recovered as RUNNING, run-c stays QUEUED.
#          4. run-a is cancelled: it ends TERMINATED / KILLED_BY_REQUEST, a second cancel answers 409,
#             and run-c is launched in the freed slot.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_e2e: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
AGENT_PID=""
# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_e2e.sh: cannot create client certificate" >&2
    exit 1
}
TLS_ARGS="--cacert $TMP/cert.pem --cert $TMP/client.pem --key $TMP/client-key.pem"

PORT=$((20000 + $$ % 20000))
base="https://127.0.0.1:$PORT"

cleanup() {
    if [ -n "$AGENT_PID" ]; then
        kill -TERM "$AGENT_PID" 2>/dev/null
        wait "$AGENT_PID" 2>/dev/null
    fi
    # Jobs still alive after the test are stopped, so no sleep process outlives the run.
    for identity in "$TMP"/runs/*/identity; do
        [ -f "$identity" ] || continue
        pid=$(awk '{print $2}' "$identity")
        kill -KILL "$pid" 2>/dev/null
    done
    # On failure the directory (agent log, state files) is kept for inspection.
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

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/runs"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper"
echo '{"command":"/bin/sleep","args":["60"],"ramMb":100}' > "$TMP/templates/sleep/1.json"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || {
    echo "agent_e2e: cannot create test certificate" >&2
    exit 1
}

start_agent() {
    "$TMP/bin/peacock_agent" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/client.pem" \
        --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" --poll-ms 200 --max-jobs 1 \
        >>"$TMP/agent.log" 2>&1 &
    AGENT_PID=$!
    for _ in $(seq 1 50); do
        if curl -s $TLS_ARGS "$base/health" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
    done
    fail "agent did not start; see $TMP/agent.log"
    return 1
}

stop_agent() {
    kill -TERM "$AGENT_PID" 2>/dev/null
    wait "$AGENT_PID" 2>/dev/null
    AGENT_PID=""
}

# Sends a request and leaves the body in $TMP/body. Prints the HTTP status.
api() {
    method="$1"
    path="$2"
    body="${3:-}"
    if [ -n "$body" ]; then
        curl -s -o "$TMP/body" -w '%{http_code}' $TLS_ARGS -X "$method" "$base$path" \
            -H 'Content-Type: application/json' -d "$body"
    else
        curl -s -o "$TMP/body" -w '%{http_code}' $TLS_ARGS -X "$method" "$base$path"
    fi
}

state_of() {
    cat "$TMP/runs/$1/state" 2>/dev/null
}

# Waits for an attempt to reach a state, at most the given number of tenths of a second.
wait_state() {
    for _ in $(seq 1 "$3"); do
        if [ "$(state_of "$1")" = "$2" ]; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

job_pid() {
    awk '{print $2}' "$TMP/runs/$1/identity" 2>/dev/null
}

pid_alive() {
    [ -n "$1" ] && kill -0 "$1" 2>/dev/null
}

template_body='{"template":{"name":"sleep","version":"1"}}'

start_agent || exit 1

# 1. run-a takes the only slot; run-b and run-c queue behind it.
code=$(api POST /runs/run-a/start "$template_body")
[ "$code" = "202" ] || fail "start run-a returned $code, expected 202"
wait_state run-a RUNNING 50 || fail "run-a is '$(state_of run-a)', expected RUNNING"

code=$(api POST /runs/run-b/start "$template_body")
[ "$code" = "202" ] || fail "start run-b returned $code, expected 202"
code=$(api POST /runs/run-c/start "$template_body")
[ "$code" = "202" ] || fail "start run-c returned $code, expected 202"
sleep 1
[ "$(state_of run-b)" = "QUEUED" ] || fail "run-b is '$(state_of run-b)', expected QUEUED behind run-a"
[ "$(state_of run-c)" = "QUEUED" ] || fail "run-c is '$(state_of run-c)', expected QUEUED behind run-a"

# 2. Cancelling a queued job closes it without launching it.
code=$(api POST /runs/run-b/cancel)
[ "$code" = "200" ] || fail "cancel of queued run-b returned $code, expected 200"
[ "$(state_of run-b)" = "CANCELLED" ] || fail "run-b is '$(state_of run-b)', expected CANCELLED"
[ -e "$TMP/runs/run-b/identity" ] && fail "run-b was launched although it was cancelled in the queue"

# 3. Restart with run-c still queued. run-a's wrapper keeps running detached.
pid_a=$(job_pid run-a)
stop_agent
pid_alive "$pid_a" || fail "run-a job ended when the agent stopped; the wrapper must keep it"
start_agent || exit 1
wait_state run-a RUNNING 50 || fail "after restart run-a is '$(state_of run-a)', expected RUNNING"
[ "$(state_of run-c)" = "QUEUED" ] || fail "after restart run-c is '$(state_of run-c)', expected QUEUED"
sleep 1
[ -e "$TMP/runs/run-c/identity" ] && fail "run-c launched while run-a still occupies the only slot"

# 4. Cancelling run-a ends it, a second cancel is refused, and run-c takes the freed slot.
code=$(api POST /runs/run-a/cancel)
[ "$code" = "202" ] || fail "cancel of running run-a returned $code, expected 202"
wait_state run-a TERMINATED 100 || fail "run-a is '$(state_of run-a)', expected TERMINATED"
[ "$(cat "$TMP/runs/run-a/exitcode" 2>/dev/null)" = "v1 -15 KILLED_BY_REQUEST" ] \
    || fail "run-a exitcode is '$(cat "$TMP/runs/run-a/exitcode" 2>/dev/null)', expected KILLED_BY_REQUEST"
pid_alive "$pid_a" && fail "run-a job $pid_a is still running after cancel"

code=$(api POST /runs/run-a/cancel)
[ "$code" = "409" ] || fail "second cancel of run-a returned $code, expected 409"

wait_state run-c RUNNING 100 || fail "run-c is '$(state_of run-c)', expected RUNNING once the slot is free"
[ -e "$TMP/runs/run-c/identity" ] || fail "run-c was not launched after the slot was freed"

if [ "$failures" -ne 0 ]; then
    echo "agent_e2e: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "agent_e2e: all checks passed"
exit 0
