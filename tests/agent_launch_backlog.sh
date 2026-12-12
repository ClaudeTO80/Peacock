#!/bin/sh
# @file agent_launch_backlog.sh
# @brief Test: a job that cannot start must free its slot, so the next queued job still runs.
# @details Usage: agent_launch_backlog.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          Launches are sequential in the monitor thread, so a failing launch delays the next one by up to the
#          launch timeout (5 s). This test checks the two things that must hold with that design:
#          1. the failing attempt ends START_FAIL and no longer occupies the only slot (--max-jobs 1);
#          2. the job queued behind it starts, within a bound that covers one launch timeout plus a margin.
#          The measured delay is printed, so the cost of the sequential design stays visible.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_launch_backlog: skipped, $tool not found" >&2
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
    echo "agent_launch_backlog: cannot create test certificate" >&2
    exit 1
}

# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_launch_backlog.sh: cannot create client certificate" >&2
    exit 1
}
TLS_ARGS="--cacert $TMP/cert.pem --cert $TMP/client.pem --key $TMP/client-key.pem"

PORT=$((20000 + $$ % 20000))
base="https://127.0.0.1:$PORT"
"$TMP/bin/peacock_agent" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/client.pem" \
    --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" --poll-ms 200 --max-jobs 1 \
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

# The delay is measured from the submission of bad-1, because good-2 waits for bad-1's failed launch.
submit_time=$(date +%s.%N)

# Admission only: the launch runs later in the monitor, so the response is 202 for both.
curl -s -o /dev/null $TLS_ARGS -X POST "$base/runs/bad-1/start" \
    -H 'Content-Type: application/json' -d '{"template":{"name":"missing","version":"1"}}'
curl -s -o /dev/null $TLS_ARGS -X POST "$base/runs/good-2/start" \
    -H 'Content-Type: application/json' -d '{"template":{"name":"sleep","version":"1"}}'

# 1. The failing attempt must end START_FAIL. The launch timeout is 5 s, so allow 15 s.
bad_final=""
for _ in $(seq 1 150); do
    bad_final=$(state_of bad-1)
    [ "$bad_final" = "START_FAIL" ] && break
    sleep 0.1
done
[ "$bad_final" = "START_FAIL" ] || fail "bad-1 is '$bad_final', expected START_FAIL"

# 2. good-2 must start once bad-1 has freed the slot.
good_final=""
for _ in $(seq 1 150); do
    good_final=$(state_of good-2)
    [ "$good_final" = "RUNNING" ] && break
    sleep 0.1
done
run_time=$(date +%s.%N)
[ "$good_final" = "RUNNING" ] || fail "good-2 is '$good_final', expected RUNNING after bad-1 freed the slot"

delay=$(awk -v a="$submit_time" -v b="$run_time" 'BEGIN { printf "%.2f", b - a }')
# The failing launch holds the monitor for up to the 5 s timeout; the bound adds a margin for polling and exec.
if ! awk -v d="$delay" 'BEGIN { exit !(d < 8.0) }'; then
    fail "good-2 started ${delay}s after its submission, expected under 8 s"
fi

if [ -e "$TMP/runs/bad-1/identity" ]; then
    fail "bad-1 has an identity: a launch that failed must not leave a job running"
fi

if [ "$failures" -ne 0 ]; then
    echo "agent_launch_backlog: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "agent_launch_backlog: all checks passed (queued job running ${delay}s after submission, behind one failed launch)"
exit 0
