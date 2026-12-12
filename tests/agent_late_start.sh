#!/bin/sh
# @file agent_late_start.sh
# @brief Regression test: a job whose start times out must not run after being reported as START_FAIL.
# @details Usage: agent_late_start.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          The agent waits 5 s for the wrapper's identity. A stub wrapper waits 6 s before running the
#          real one, so the launch times out while the wrapper is still alive. The test then checks that
#          the attempt ends as TERMINATED with KILLED_BY_REQUEST and that the job process is gone.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_late_start: skipped, $tool not found" >&2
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
    rm -rf "$TMP"
}
trap cleanup EXIT

failures=0
fail() {
    echo "FAIL: $1" >&2
    failures=$((failures + 1))
}

# Layout: the agent looks for peacock_wrapper next to its own executable, so both live in $TMP/bin.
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
    echo "agent_late_start: cannot create test certificate" >&2
    exit 1
}

# A port per run, so parallel test runs do not collide.
# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_late_start.sh: cannot create client certificate" >&2
    exit 1
}
TLS_ARGS="--cacert $TMP/cert.pem --cert $TMP/client.pem --key $TMP/client-key.pem"

PORT=$((20000 + $$ % 20000))
"$TMP/bin/peacock_agent" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/client.pem" \
    --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" --poll-ms 200 \
    >"$TMP/agent.log" 2>&1 &
AGENT_PID=$!

base="https://127.0.0.1:$PORT"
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
    exit 1
fi

response=$(curl -s $TLS_ARGS -X POST "$base/runs/late-1/start" \
    -H 'Content-Type: application/json' -d '{"template":{"name":"sleep","version":"1"}}')
case "$response" in
    *'"state":"QUEUED"'*) ;;
    *) fail "start was not queued: $response" ;;
esac

# Wait for the attempt to reach a final state, at most 30 s.
final=""
for _ in $(seq 1 300); do
    final=$(cat "$TMP/runs/late-1/state" 2>/dev/null)
    if [ "$final" = "TERMINATED" ]; then
        break
    fi
    sleep 0.1
done

if [ "$final" != "TERMINATED" ]; then
    fail "attempt ended as '$final', expected TERMINATED"
fi
if [ "$(cat "$TMP/runs/late-1/exitcode" 2>/dev/null)" != "v1 -15 KILLED_BY_REQUEST" ]; then
    fail "exitcode is '$(cat "$TMP/runs/late-1/exitcode" 2>/dev/null)', expected 'v1 -15 KILLED_BY_REQUEST'"
fi

# The job must not be alive. The identity file records its pid.
job_pid=$(awk '{print $2}' "$TMP/runs/late-1/identity" 2>/dev/null)
if [ -n "$job_pid" ] && kill -0 "$job_pid" 2>/dev/null; then
    fail "job process $job_pid is still running after a failed start"
    kill -KILL "$job_pid" 2>/dev/null
fi

if [ "$failures" -ne 0 ]; then
    echo "agent_late_start: $failures check(s) failed" >&2
    exit 1
fi
echo "agent_late_start: all checks passed"
exit 0
