#!/bin/sh
# @file dispatch_mtls.sh
# @brief Test: peacock_dispatch talks to peacock_agent over mutual TLS.
# @details Usage: dispatch_mtls.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_DISPATCH
#          Starts a real agent that requires client certificates, then calls it through peacock_dispatch.
#          Checks: health, start (also with options and input arguments containing quotes), runs, cancel;
#          exit status 1 for an agent answer that is not 2xx; exit status 3 when the client certificate comes
#          from another CA or the server certificate is not trusted; exit status 2 for a bad command line.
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

mkdir -p "$TMP/templates/echo" "$TMP/templates/sleep" "$TMP/runs"
echo '{"command":"/bin/echo","args":["{greeting}"],"ramMb":100,"allowInputArgs":true,"options":{"greeting":"hi"}}' \
    > "$TMP/templates/echo/1.json"
echo '{"command":"/bin/sleep","args":["60"],"ramMb":100}' > "$TMP/templates/sleep/1.json"

PORT=$((20000 + $$ % 20000))
"$AGENT" "$PORT" --cert "$TMP/cert.pem" --key "$TMP/key.pem" --client-ca "$TMP/trusted/ca.pem" \
    --runs-dir "$TMP/runs" --templates-dir "$TMP/templates" --poll-ms 200 >"$TMP/agent.log" 2>&1 &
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

# 2. Start a template job; the first admission is 202 (exit 0), a repeat is 200 (exit 0).
# shellcheck disable=SC2086
"$DISPATCH" $COMMON start att-echo echo 1 >"$TMP/start.out" 2>"$TMP/err"
status=$?
[ "$status" -eq 0 ] || fail "start exited $status, expected 0: $(cat "$TMP/err")"
case "$(cat "$TMP/start.out")" in
    *'"outcome":"created"'*) ;;
    *) fail "first start body is '$(cat "$TMP/start.out")', expected outcome created" ;;
esac
# shellcheck disable=SC2086
"$DISPATCH" $COMMON start att-echo echo 1 >"$TMP/again.out" 2>"$TMP/err"
status=$?
[ "$status" -eq 0 ] || fail "repeated start exited $status, expected 0 (200 existing)"
case "$(cat "$TMP/again.out")" in
    *'"outcome":"existing"'*) ;;
    *) fail "repeated start body is '$(cat "$TMP/again.out")', expected outcome existing" ;;
esac

# 3. Options and input arguments with quotes and spaces must reach the program unchanged.
# shellcheck disable=SC2086
"$DISPATCH" $COMMON start att-quote echo 1 --option 'greeting=ciao "mondo"' --input 'file name.txt' \
    >"$TMP/quote.out" 2>"$TMP/err"
status=$?
[ "$status" -eq 0 ] || fail "start with quotes exited $status, expected 0: $(cat "$TMP/err")"
for _ in $(seq 1 100); do
    [ -f "$TMP/runs/att-quote/stdout.log" ] && grep -q 'ciao' "$TMP/runs/att-quote/stdout.log" && break
    sleep 0.1
done
expected='ciao "mondo" file name.txt'
got=$(cat "$TMP/runs/att-quote/stdout.log" 2>/dev/null)
[ "$got" = "$expected" ] || fail "program received '$got', expected '$expected'"

# 4. Runs lists the attempts.
# shellcheck disable=SC2086
out=$("$DISPATCH" $COMMON runs 2>"$TMP/err")
status=$?
[ "$status" -eq 0 ] || fail "runs exited $status, expected 0"
case "$out" in
    *att-echo*) ;;
    *) fail "runs does not list att-echo: '$out'" ;;
esac

# 5. Cancel of a running job is accepted (2xx, exit 0); cancel of an unknown id is an agent answer 404 (exit 1).
# shellcheck disable=SC2086
"$DISPATCH" $COMMON start att-sleep sleep 1 >/dev/null 2>"$TMP/err" || fail "start of sleep job failed: $(cat "$TMP/err")"
sleep 1
# shellcheck disable=SC2086
"$DISPATCH" $COMMON cancel att-sleep >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 0 ] || fail "cancel of att-sleep exited $status, expected 0: $(cat "$TMP/err")"
# shellcheck disable=SC2086
"$DISPATCH" $COMMON cancel no-such-attempt >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 1 ] || fail "cancel of unknown id exited $status, expected 1"

# 6. Client certificates from another CA are refused in the handshake: exit 3.
# shellcheck disable=SC2086
"$DISPATCH" --agent "127.0.0.1:$PORT" --ca "$TMP/cert.pem" \
    --cert "$TMP/rogue/client.pem" --key "$TMP/rogue/client-key.pem" health >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 3 ] || fail "client cert from another CA exited $status, expected 3: $(cat "$TMP/err")"

# 7. A server certificate that the dispatcher does not trust is refused: exit 3.
# shellcheck disable=SC2086
"$DISPATCH" --agent "127.0.0.1:$PORT" --ca "$TMP/rogue/ca.pem" \
    --cert "$TMP/trusted/client.pem" --key "$TMP/trusted/client-key.pem" health >/dev/null 2>"$TMP/err"
status=$?
[ "$status" -eq 3 ] || fail "untrusted server certificate exited $status, expected 3"

# 8. Invalid command line: exit 2.
"$DISPATCH" --agent "127.0.0.1:$PORT" health >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "missing certificate options exited $status, expected 2"
# shellcheck disable=SC2086
"$DISPATCH" $COMMON start only-two-args >/dev/null 2>&1
status=$?
[ "$status" -eq 2 ] || fail "start with missing template arguments exited $status, expected 2"

# 9. The agent is still serving trusted clients after the refused attempts.
# shellcheck disable=SC2086
"$DISPATCH" $COMMON health >/dev/null 2>&1 || fail "agent stopped serving trusted clients after refusals"

if [ "$failures" -ne 0 ]; then
    echo "dispatch_mtls: $failures check(s) failed; agent log in $TMP/agent.log" >&2
    KEEP=1
    exit 1
fi
echo "dispatch_mtls: all checks passed"
exit 0
