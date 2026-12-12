#!/bin/sh
# @file agent_responsive.sh
# @brief Regression test: a slow job launch must not block the HTTP endpoints that change the queue.
# @details Usage: agent_responsive.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER
#          A stub wrapper takes 6 s to start, so the agent's launch of the job lasts about 5 s. While that
#          launch is in progress, a cancel request for the same attempt must still be answered at once.
#          It must return 202, because the attempt is ACCEPTED, and within 2 s.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_responsive: skipped, $tool not found" >&2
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
    echo "agent_responsive: cannot create test certificate" >&2
    exit 1
}

# Client certificate for mutual TLS. It is self-signed and passed to the agent as its client CA.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.pem" -days 1 \
    -subj "/CN=peacock-test-client" >/dev/null 2>&1 || {
    echo "agent_responsive.sh: cannot create client certificate" >&2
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

curl -s $TLS_ARGS -X POST "$base/runs/slow-1/start" \
    -H 'Content-Type: application/json' -d '{"template":{"name":"sleep","version":"1"}}' >/dev/null

# Wait until the monitor has marked the attempt ACCEPTED, which is when its launch begins.
accepted=0
for _ in $(seq 1 50); do
    if [ "$(cat "$TMP/runs/slow-1/state" 2>/dev/null)" = "ACCEPTED" ]; then
        accepted=1
        break
    fi
    sleep 0.1
done
if [ "$accepted" -ne 1 ]; then
    fail "attempt did not reach ACCEPTED"
    exit 1
fi

# The launch is still in progress (about 5 s). The cancel must not wait for it.
result=$(curl -s -o "$TMP/cancel.body" -w '%{http_code} %{time_total}' $TLS_ARGS \
    -X POST "$base/runs/slow-1/cancel")
code=${result%% *}
seconds=${result#* }

if [ "$code" != "202" ]; then
    fail "cancel during launch returned $code, expected 202: $(cat "$TMP/cancel.body")"
fi
if ! awk -v t="$seconds" 'BEGIN { exit !(t < 2.0) }'; then
    fail "cancel during launch took ${seconds}s, expected under 2 s: the launch blocks the request"
fi

if [ "$failures" -ne 0 ]; then
    echo "agent_responsive: $failures check(s) failed" >&2
    exit 1
fi
echo "agent_responsive: all checks passed (cancel answered in ${seconds}s)"
exit 0
