#!/bin/sh
# @file agent_mtls.sh
# @brief Test: mutual TLS on peacock_agent. Only clients with a certificate issued by the client CA get in.
# @details Usage: agent_mtls.sh PATH_TO_PEACOCK_AGENT
#          Checks that the agent refuses to start without --client-ca, that a client without a certificate
#          is refused in the handshake, that a client whose certificate comes from another CA is refused,
#          and that a client whose certificate is issued by the client CA is served. The agent must keep
#          running after the refused attempts.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"

for tool in curl openssl; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_mtls: skipped, $tool not found" >&2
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

# Self-signed server certificate for 127.0.0.1, trusted by curl through --cacert.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || {
    echo "agent_mtls: cannot create server certificate" >&2
    exit 1
}

# Makes a CA and a client certificate signed by it. Arguments: directory, CA name.
make_ca_and_client() {
    dir="$1"
    name="$2"
    mkdir -p "$dir"
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$dir/ca-key.pem" -out "$dir/ca.pem" -days 1 \
        -subj "/CN=$name" -addext "basicConstraints=critical,CA:TRUE" \
        -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1 || return 1
    openssl req -newkey rsa:2048 -nodes -keyout "$dir/client-key.pem" -out "$dir/client.csr" \
        -subj "/CN=$name-client" >/dev/null 2>&1 || return 1
    printf 'extendedKeyUsage=clientAuth\n' > "$dir/ext.cnf"
    openssl x509 -req -in "$dir/client.csr" -CA "$dir/ca.pem" -CAkey "$dir/ca-key.pem" -CAcreateserial \
        -out "$dir/client.pem" -days 1 -extfile "$dir/ext.cnf" >/dev/null 2>&1 || return 1
    return 0
}

make_ca_and_client "$TMP/trusted" "peacock-test-ca" || { echo "agent_mtls: cannot create trusted CA" >&2; exit 1; }
make_ca_and_client "$TMP/rogue" "rogue-test-ca" || { echo "agent_mtls: cannot create rogue CA" >&2; exit 1; }

PORT=$((20000 + $$ % 20000))
base="https://127.0.0.1:$PORT"
mkdir -p "$TMP/runs" "$TMP/templates"

# 1. Without --client-ca the agent must not start at all.
"$AGENT" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" >"$TMP/noca.log" 2>&1
noca_status=$?
[ "$noca_status" -eq 2 ] || fail "agent without --client-ca exited with $noca_status, expected 2"

# 2. Start the agent with the trusted client CA.
"$AGENT" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/trusted/ca.pem" \
    --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" >"$TMP/agent.log" 2>&1 &
AGENT_PID=$!

TRUSTED_ARGS="--cacert $TMP/cert.pem --cert $TMP/trusted/client.pem --key $TMP/trusted/client-key.pem"

ready=0
for _ in $(seq 1 50); do
    # shellcheck disable=SC2086
    if curl -s $TRUSTED_ARGS "$base/health" >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 0.1
done
if [ "$ready" -ne 1 ]; then
    fail "agent did not start with a trusted client; see $TMP/agent.log"
    KEEP=1
    exit 1
fi

# 3. A trusted client is served.
# shellcheck disable=SC2086
code=$(curl -s -o "$TMP/ok.body" -w '%{http_code}' $TRUSTED_ARGS "$base/health")
[ "$code" = "200" ] || fail "trusted client got $code on /health, expected 200"

# 4. A client without any certificate is refused in the handshake.
code=$(curl -s -o "$TMP/none.body" -w '%{http_code}' --cacert "$TMP/cert.pem" "$base/health")
[ "$code" = "000" ] || fail "client without certificate got $code, expected 000 (refused in the handshake)"

# 5. A client whose certificate is issued by another CA is refused.
code=$(curl -s -o "$TMP/rogue.body" -w '%{http_code}' --cacert "$TMP/cert.pem" \
    --cert "$TMP/rogue/client.pem" --key "$TMP/rogue/client-key.pem" "$base/health")
[ "$code" = "000" ] || fail "client with a certificate from another CA got $code, expected 000"

# 6. The agent is still alive and serving trusted clients after the refused attempts.
# shellcheck disable=SC2086
code=$(curl -s -o /dev/null -w '%{http_code}' $TRUSTED_ARGS "$base/health")
[ "$code" = "200" ] || fail "agent stopped serving trusted clients after refusals: got $code"
if ! kill -0 "$AGENT_PID" 2>/dev/null; then
    fail "agent process exited during the test"
fi

if [ "$failures" -ne 0 ]; then
    echo "agent_mtls: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "agent_mtls: all checks passed"
exit 0
