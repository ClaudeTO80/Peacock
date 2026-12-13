#!/bin/sh
# @file agent_failed_launch.sh
# @brief Test: a job that cannot start holds its slot until START_FAIL, then the slot is free again.
# @details Usage: agent_failed_launch.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          The agent has no queue: a run that does not fit is refused with 503 NO_CAPACITY. This test checks:
#          1. while a failing launch holds the only slot (--max-jobs 1), a new run is refused with 503;
#          2. the failing attempt ends START_FAIL with no job left running;
#          3. afterwards the same run is admitted (202) and starts.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_failed_launch: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
AGENT_PID=""
cleanup() {
    if [ -n "$AGENT_PID" ]; then
        kill -TERM "$AGENT_PID" 2>/dev/null
        wait "$AGENT_PID" 2>/dev/null
    fi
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

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/templates/missing" "$TMP/runs"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper"
echo '{"command":"/bin/sleep","args":["60"],"ramMb":100}' > "$TMP/templates/sleep/1.json"
echo '{"command":"/nonexistent/peacock-test-program","args":[],"ramMb":100}' > "$TMP/templates/missing/1.json"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || {
    echo "agent_failed_launch: cannot create test certificate" >&2
    exit 1
}

# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_failed_launch.sh: cannot create client certificate" >&2
    exit 1
}
TLS_ARGS="--cacert $TMP/cert.pem --cert $TMP/client.pem --key $TMP/client-key.pem"

PORT=$((20000 + $$ % 20000))
base="https://127.0.0.1:$PORT"
"$TMP/bin/peacock_agent" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/client.pem" \
    --runs-dir "$TMP/runs" --poll-ms 200 --max-jobs 1 \
    >"$TMP/agent.log" 2>&1 &
AGENT_PID=$!

ready=0
for _ in $(seq 1 50); do
    if curl -s $TLS_ARGS "$base/health" >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 0.1
done
if [ "$ready" -ne 1 ]; then
    fail "agent did not start; see $TMP/agent.log"
    KEEP=1
    exit 1
fi

state_of() {
    cat "$TMP/runs/$1/state" 2>/dev/null
}

# 1. A failed launch holds its slot until it is recorded as START_FAIL, so a run submitted meanwhile is refused.
code=$(curl -s -o "$TMP/body" -w '%{http_code}' $TLS_ARGS -X POST "$base/runs/bad-1/start" \
    -H 'Content-Type: application/json' -d "$(cat "$TMP/templates/missing/1.json")")
[ "$code" = "202" ] || fail "start bad-1 returned $code, expected 202"
code=$(curl -s -o "$TMP/body" -w '%{http_code}' $TLS_ARGS -X POST "$base/runs/good-2/start" \
    -H 'Content-Type: application/json' -d "$(cat "$TMP/templates/sleep/1.json")")
[ "$code" = "503" ] || fail "start good-2 while bad-1 holds the slot returned $code, expected 503"

# 2. The failing attempt must end START_FAIL. The launch timeout is 5 s, so allow 15 s.
bad_final=""
for _ in $(seq 1 150); do
    bad_final=$(state_of bad-1)
    [ "$bad_final" = "START_FAIL" ] && break
    sleep 0.1
done
[ "$bad_final" = "START_FAIL" ] || fail "bad-1 is '$bad_final', expected START_FAIL"
[ -e "$TMP/runs/bad-1/identity" ] && fail "bad-1 has an identity: a launch that failed must not leave a job running"

# 3. Once bad-1 has freed its slot, the same run is admitted and launched.
code=$(curl -s -o "$TMP/body" -w '%{http_code}' $TLS_ARGS -X POST "$base/runs/good-2/start" \
    -H 'Content-Type: application/json' -d "$(cat "$TMP/templates/sleep/1.json")")
[ "$code" = "202" ] || fail "start good-2 after the slot was freed returned $code, expected 202"
good_final=""
for _ in $(seq 1 100); do
    good_final=$(state_of good-2)
    [ "$good_final" = "RUNNING" ] && break
    sleep 0.1
done
[ "$good_final" = "RUNNING" ] || fail "good-2 is '$good_final', expected RUNNING after bad-1 freed the slot"

if [ "$failures" -ne 0 ]; then
    echo "agent_failed_launch: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "agent_failed_launch: all checks passed (refused while a failed launch held the slot, admitted after START_FAIL)"
exit 0
