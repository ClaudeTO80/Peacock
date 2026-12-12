#!/bin/sh
# @file agent_late_wrapper_restart.sh
# @brief Test: the agent restarts while a launch is unconfirmed, and the wrapper starts late.
# @details Usage: agent_late_wrapper_restart.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          A stub wrapper waits 6 s before running the real one. The agent is killed (SIGKILL) about 1 s after
#          the submission, while the launch is unconfirmed: the attempt is ACCEPTED with no identity. The agent
#          is restarted. The wrapper writes identity afterwards. The test checks that:
#          1. the job is never reported RUNNING;
#          2. the attempt ends TERMINATED with KILLED_BY_REQUEST, and no job process is left alive.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_late_wrapper_restart: skipped, $tool not found" >&2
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

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/runs"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper.real"
cat > "$TMP/bin/peacock_wrapper" <<'EOF'
#!/bin/sh
sleep 6
exec "$(dirname "$0")/peacock_wrapper.real" "$@"
EOF
chmod +x "$TMP/bin/peacock_wrapper"
echo '{"command":"/bin/sleep","args":["60"],"ramMb":100}' > "$TMP/templates/sleep/1.json"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || {
    echo "agent_late_wrapper_restart: cannot create test certificate" >&2
    exit 1
}

# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_late_wrapper_restart.sh: cannot create client certificate" >&2
    exit 1
}
TLS_ARGS="--cacert $TMP/cert.pem --cert $TMP/client.pem --key $TMP/client-key.pem"

PORT=$((20000 + $$ % 20000))
base="https://127.0.0.1:$PORT"

start_agent() {
    "$TMP/bin/peacock_agent" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/client.pem" \
        --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" --poll-ms 200 \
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

state_of() {
    cat "$TMP/runs/late-1/state" 2>/dev/null
}

start_agent || { KEEP=1; exit 1; }
curl -s -o /dev/null $TLS_ARGS -X POST "$base/runs/late-1/start" \
    -H 'Content-Type: application/json' -d '{"template":{"name":"sleep","version":"1"}}'

# Wait for ACCEPTED: the launch is now unconfirmed, the wrapper has not written identity yet.
for _ in $(seq 1 50); do
    [ "$(state_of)" = "ACCEPTED" ] && break
    sleep 0.05
done
[ "$(state_of)" = "ACCEPTED" ] || fail "attempt is '$(state_of)', expected ACCEPTED before the crash"
[ -e "$TMP/runs/late-1/identity" ] && fail "identity exists before the crash; the window was missed"

# The scenario needs the launch to have passed its go byte: the wrapper must already be a process, sleeping in
# its stub. Killing the agent earlier, inside start_detached(), aborts the launch and the job never starts, which
# is a different case. ACCEPTED alone does not guarantee this, because the agent launches the wrapper afterwards.
wrapper_up=0
for _ in $(seq 1 100); do
    if pgrep -f -- "--attempt-dir $TMP/runs/late-1" >/dev/null 2>&1; then
        wrapper_up=1
        break
    fi
    sleep 0.1
done
[ "$wrapper_up" -eq 1 ] || fail "the wrapper did not start before the crash; the launch was aborted"

# Crash the agent while the launch is unconfirmed, then restart it.
kill -KILL "$AGENT_PID" 2>/dev/null
wait "$AGENT_PID" 2>/dev/null
AGENT_PID=""
start_agent || { KEEP=1; exit 1; }

# Sample the state until the attempt is TERMINATED, at most 30 s. START_FAIL is an intermediate state here,
# because the wrapper is still to come. RUNNING at any point is a failure.
saw_running=0
for _ in $(seq 1 300); do
    s=$(state_of)
    [ "$s" = "RUNNING" ] && saw_running=1
    [ "$s" = "TERMINATED" ] && break
    sleep 0.1
done

[ "$saw_running" -eq 0 ] || fail "the attempt was reported RUNNING after the restart; the job must be stopped instead"
[ "$(state_of)" = "TERMINATED" ] || fail "attempt ends as '$(state_of)', expected TERMINATED"
exitcode=$(cat "$TMP/runs/late-1/exitcode" 2>/dev/null)
[ "$exitcode" = "v1 -15 KILLED_BY_REQUEST" ] || fail "exitcode is '$exitcode', expected 'v1 -15 KILLED_BY_REQUEST'"

job_pid=$(awk '{print $2}' "$TMP/runs/late-1/identity" 2>/dev/null)
if [ -n "$job_pid" ] && kill -0 "$job_pid" 2>/dev/null; then
    fail "job process $job_pid is still running after the restart"
    kill -KILL "$job_pid" 2>/dev/null
fi

if [ "$failures" -ne 0 ]; then
    echo "agent_late_wrapper_restart: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "agent_late_wrapper_restart: all checks passed"
exit 0
