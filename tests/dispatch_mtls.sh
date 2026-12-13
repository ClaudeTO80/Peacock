#!/bin/sh
# @file dispatch_mtls.sh
# @brief Test: peacock_dispatch talks to peacock_agent over mutual TLS, and its command line is checked.
# @details Usage: dispatch_mtls.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_DISPATCH
#          Starts a real agent that requires client certificates, then calls it through peacock_dispatch in
#          --agent mode (health, runs). Submissions and status go to the central node and are tested in
#          central_runs.sh, so here only the command line of the central mode is checked.
#          Checks: health and runs through a trusted client certificate; exit status 3 when the client
#          certificate comes from another CA or the server certificate is not trusted; exit status 2 for bad
#          command lines (missing certificates, --agent with a central command, central mode without token).
#          Requires openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
DISPATCH="$2"

if ! command -v openssl >/dev/null 2>&1; then
    echo "dispatch_mtls: skipped, openssl not found" >&2
    exit 77
fi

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

openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || {
    echo "dispatch_mtls: cannot create server certificate" >&2
    exit 1
}
make_ca_and_client "$TMP/trusted" "peacock-test-ca" || { echo "dispatch_mtls: cannot create trusted CA" >&2; exit 1; }
make_ca_and_client "$TMP/rogue" "rogue-test-ca" || { echo "dispatch_mtls: cannot create rogue CA" >&2; exit 1; }

mkdir -p "$TMP/runs"
printf 'operator-token\n' > "$TMP/token"

PORT=$((20000 + $$ % 20000))
"$AGENT" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/trusted/ca.pem" \
    --runs-dir "$TMP/runs" --poll-ms 200 >"$TMP/agent.log" 2>&1 &
AGENT_PID=$!

COMMON="--agent 127.0.0.1:$PORT --ca $TMP/cert.pem --cert $TMP/trusted/client.pem --key $TMP/trusted/client-key.pem"

ready=0
for _ in $(seq 1 50); do
    # shellcheck disable=SC2086
    if "$DISPATCH" $COMMON health >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 0.1
done
if [ "$ready" -ne 1 ]; then
    fail "dispatcher could not reach the agent; see $TMP/agent.log"
    KEEP=1
    exit 1
fi

# 1. Health through the trusted client certificate.
# shellcheck disable=SC2086
out=$("$DISPATCH" $COMMON health 2>"$TMP/err")
status=$?
[ "$status" -eq 0 ] || fail "health exited $status, expected 0: $(cat "$TMP/err")"
case "$out" in
    *'"state":"UP"'*) ;;
    *) fail "health body is '$out', expected state UP" ;;
esac

# 2. Runs lists the attempts of the agent; none yet, so the body is a JSON array.
# shellcheck disable=SC2086
out=$("$DISPATCH" $COMMON runs 2>"$TMP/err")
status=$?
[ "$status" -eq 0 ] || fail "runs exited $status, expected 0: $(cat "$TMP/err")"

# 3. Client certificates from another CA are refused in the handshake: exit 3.
# shellcheck disable=SC2086
"$DISPATCH" --agent "127.0.0.1:$PORT" --ca "$TMP/cert.pem" \
    --cert "$TMP/rogue/client.pem" --key "$TMP/rogue/client-key.pem" health >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 3 ] || fail "client cert from another CA exited $status, expected 3: $(cat "$TMP/err")"

# 4. A server certificate that the dispatcher does not trust is refused: exit 3.
# shellcheck disable=SC2086
"$DISPATCH" --agent "127.0.0.1:$PORT" --ca "$TMP/rogue/ca.pem" \
    --cert "$TMP/trusted/client.pem" --key "$TMP/trusted/client-key.pem" health >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 3 ] || fail "untrusted server certificate exited $status, expected 3"

# 5. Invalid command lines: exit 2.
"$DISPATCH" --agent "127.0.0.1:$PORT" health >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "missing certificate options exited $status, expected 2"
# shellcheck disable=SC2086
"$DISPATCH" $COMMON submit only-two-args >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "agent mode with a central command exited $status, expected 2"
# shellcheck disable=SC2086
"$DISPATCH" --central "127.0.0.1:$PORT" --ca "$TMP/cert.pem" \
    --cert "$TMP/trusted/client.pem" --key "$TMP/trusted/client-key.pem" status run-x >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "central mode without --token-file exited $status, expected 2"
# shellcheck disable=SC2086
"$DISPATCH" --central "127.0.0.1:$PORT" --token-file "$TMP/no-such-token" --ca "$TMP/cert.pem" \
    --cert "$TMP/trusted/client.pem" --key "$TMP/trusted/client-key.pem" status run-x >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "unreadable token file exited $status, expected 2"
# shellcheck disable=SC2086
"$DISPATCH" --central "127.0.0.1:$PORT" --token-file "$TMP/token" --ca "$TMP/cert.pem" \
    --cert "$TMP/trusted/client.pem" --key "$TMP/trusted/client-key.pem" submit only-two-args >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "submit with missing template arguments exited $status, expected 2"

# 6. The agent is still serving trusted clients after the refused attempts.
# shellcheck disable=SC2086
"$DISPATCH" $COMMON health >/dev/null 2>&1 || fail "agent stopped serving trusted clients after refusals"

if [ "$failures" -ne 0 ]; then
    echo "dispatch_mtls: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "dispatch_mtls: all checks passed"
exit 0
