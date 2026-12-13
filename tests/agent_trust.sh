#!/bin/sh
# @file agent_trust.sh
# @brief Integration test of the dispatcher's trust record: enrollment, token checks, and revocation in
#        both modes, with restarts in between.
# @details Usage: agent_trust.sh PATH_TO_PEACOCK_CENTRAL
#          Plays the agent with curl and openssl: it creates Ed25519 keys, signs the JWTs itself and talks to
#          the receiver over mutual TLS. Scenarios, in `kid` mode:
#          1. Enrollment is refused (403) until the operator allows the agent; then it succeeds (201), and a
#             repeat with the same key is accepted (200). A different key for the same agent is a conflict (409).
#          2. A valid token is accepted on /events; a missing token, a token signed by another key and a
#             wrong operator token are refused (401).
#          3. Revoking the agent makes its token fail (401) at once, and it still fails after a restart: the
#             revocation is kept in the database.
#          4. A revoked agent cannot enroll again (409).
#          In `jti` mode, on a new database:
#          5. Revoking one token refuses that token only, and a restart keeps the refusal.
#          6. A database made in `jti` mode is refused when the receiver is started in `kid` mode.
#          Requires curl and openssl (3.x, with Ed25519). Exits 0 when every check passes, 1 when a check fails,
#          77 to skip.

set -u

CENTRAL="$1"

for tool in curl openssl awk; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "agent_trust: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
CENTRAL_PID=""
cleanup() {
    if [ -n "$CENTRAL_PID" ]; then
        kill -KILL "$CENTRAL_PID" 2>/dev/null
        wait "$CENTRAL_PID" 2>/dev/null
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

# Compares a status code with the expected one.
expect() {
    if [ "$2" = "$3" ]; then
        return 0
    fi
    fail "$1: got HTTP $3, expected $2 ($(cat "$TMP/body" 2>/dev/null))"
}

# One CA signs the client certificate; the receiver has its own certificate for 127.0.0.1.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/ca-key.pem" -out "$TMP/ca.pem" -days 1 \
    -subj "/CN=peacock-trust-test-ca" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1 || { echo "agent_trust: cannot create CA" >&2; exit 1; }
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.csr" \
    -subj "/CN=peacock-trust-client" >/dev/null 2>&1 || exit 1
printf 'extendedKeyUsage=clientAuth\n' > "$TMP/ext.cnf"
openssl x509 -req -in "$TMP/client.csr" -CA "$TMP/ca.pem" -CAkey "$TMP/ca-key.pem" -CAcreateserial \
    -out "$TMP/client.pem" -days 1 -extfile "$TMP/ext.cnf" >/dev/null 2>&1 || exit 1
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/central-key.pem" -out "$TMP/central.pem" -days 1 \
    -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || exit 1

# Ed25519 keys: one for each agent, and one that is not enrolled anywhere.
for name in node-a node-b rogue; do
    openssl genpkey -algorithm ED25519 -out "$TMP/$name.key" >/dev/null 2>&1 || exit 1
    openssl pkey -in "$TMP/$name.key" -pubout -out "$TMP/$name.pub" >/dev/null 2>&1 || exit 1
done

echo 'operator-test-token' > "$TMP/admin-token"
CLIENT="--cacert $TMP/central.pem --cert $TMP/client.pem --key $TMP/client-key.pem"
PORT=$((30000 + $$ % 20000))
BASE="https://127.0.0.1:$PORT"
ADMIN="operator-test-token"

b64url() {
    openssl base64 -A | tr '+/' '-_' | tr -d '='
}

# make_token KEY SUBJECT JTI: a JWT for the receiver, signed with KEY, valid for five minutes.
make_token() {
    now=$(date +%s)
    header=$(printf '{"alg":"EdDSA","typ":"JWT","kid":"%s"}' "$2" | b64url)
    payload=$(printf '{"iss":"peacock-agent","sub":"%s","aud":["peacock-central"],"iat":%s,"nbf":%s,"exp":%s,"jti":"%s"}' \
        "$2" "$now" "$now" $((now + 300)) "$3" | b64url)
    printf '%s.%s' "$header" "$payload" > "$TMP/signing-input"
    openssl pkeyutl -sign -inkey "$1" -rawin -in "$TMP/signing-input" -out "$TMP/signature" >/dev/null 2>&1 || return 1
    printf '%s.%s' "$(cat "$TMP/signing-input")" "$(b64url < "$TMP/signature")"
}

# post PATH BODY [TOKEN] [ADMIN]: prints the status; the answer is left in $TMP/body.
post() {
    if [ -n "${3:-}" ]; then
        auth="Authorization: Bearer $3"
    elif [ -n "${4:-}" ]; then
        auth="Authorization: Bearer $4"
    else
        auth="X-None: 1"
    fi
    # shellcheck disable=SC2086
    curl -s -o "$TMP/body" -w '%{http_code}' $CLIENT -X POST "$BASE$1" \
        -H 'Content-Type: application/json' -H "$auth" -d "$2"
}

# enroll_body AGENT KEY_NAME: the enrollment body for a key, with a proof signed by that key.
enroll_body() {
    proof=$(make_token "$TMP/$2.key" "$1" "enroll-$1-$2-$(date +%s%N)") || return 1
    pem=$(awk 'BEGIN { ORS = "\\n" } { print }' "$TMP/$2.pub")
    printf '{"agentId":"%s","publicKeyPem":"%s","proof":"%s"}' "$1" "$pem" "$proof"
}

# events_body AGENT: one batch with one event, so that the stream is accepted.
events_body() {
    printf '{"agentId":"%s","stream":"s-%s","events":[{"seq":1,"event":{"attemptId":"a-%s","state":"QUEUED"}}]}' \
        "$1" "$1" "$1"
}

start_central() {
    "$CENTRAL" "$PORT" --cert "$TMP/central.pem" --key "$TMP/central-key.pem" --client-ca "$TMP/ca.pem" \
        --journal-dir "$TMP/journal" --admin-token-file "$TMP/admin-token" "$@" >>"$TMP/central.log" 2>&1 &
    CENTRAL_PID=$!
    for _ in $(seq 1 50); do
        if curl -s $CLIENT "$BASE/health" >/dev/null 2>&1; then
            return 0
        fi
        if ! kill -0 "$CENTRAL_PID" 2>/dev/null; then
            break
        fi
        sleep 0.1
    done
    fail "receiver did not start with: $*; see $TMP/central.log"
    return 1
}

stop_central() {
    kill -KILL "$CENTRAL_PID" 2>/dev/null
    wait "$CENTRAL_PID" 2>/dev/null
    CENTRAL_PID=""
}

# ---- kid mode -------------------------------------------------------------------------------------------
start_central --db "$TMP/trust-kid.db" --revocation kid || exit 1

expect "enroll before allow" 403 "$(post /enroll "$(enroll_body node-a node-a)")"
expect "allow with wrong operator token" 401 "$(post /allow '{"agentId":"node-a"}' "" wrong-token)"
expect "allow node-a" 200 "$(post /allow '{"agentId":"node-a"}' "" "$ADMIN")"
expect "enroll node-a" 201 "$(post /enroll "$(enroll_body node-a node-a)")"
expect "enroll node-a again, same key" 200 "$(post /enroll "$(enroll_body node-a node-a)")"
expect "enroll node-a with another key" 409 "$(post /enroll "$(enroll_body node-a rogue)")"
expect "enroll with a proof from another key" 400 \
    "$(post /enroll "$(printf '{"agentId":"node-a","publicKeyPem":"%s","proof":"%s"}' \
        "$(awk 'BEGIN { ORS = "\\n" } { print }' "$TMP/node-a.pub")" \
        "$(make_token "$TMP/rogue.key" node-a "forged-$$")")")"

token_a=$(make_token "$TMP/node-a.key" node-a "tok-a-1") || fail "cannot sign a token"
expect "valid token accepted" 200 "$(post /events "$(events_body node-a)" "$token_a")"
expect "request without token refused" 401 "$(post /events "$(events_body node-a)")"
forged=$(make_token "$TMP/rogue.key" node-a "tok-rogue-1") || fail "cannot sign a token"
expect "token signed by another key refused" 401 "$(post /events "$(events_body node-a)" "$forged")"

expect "revoke node-a" 200 "$(post /revoke '{"agentId":"node-a"}' "" "$ADMIN")"
expect "revoked agent's token refused" 401 "$(post /events "$(events_body node-a)" "$token_a")"
expect "revoked agent cannot enroll" 409 "$(post /enroll "$(enroll_body node-a node-a)")"
expect "revoke with jti fields in kid mode" 400 "$(post /revoke '{"jti":"x","expiresAt":1}' "" "$ADMIN")"

stop_central
start_central --db "$TMP/trust-kid.db" --revocation kid || exit 1
expect "revocation kept after restart" 401 "$(post /events "$(events_body node-a)" "$token_a")"
expect "enrollment refusal kept after restart" 409 "$(post /enroll "$(enroll_body node-a node-a)")"
stop_central

# ---- jti mode -------------------------------------------------------------------------------------------
start_central --db "$TMP/trust-jti.db" --revocation jti || exit 1
expect "allow node-b" 200 "$(post /allow '{"agentId":"node-b"}' "" "$ADMIN")"
expect "enroll node-b" 201 "$(post /enroll "$(enroll_body node-b node-b)")"
token_b1=$(make_token "$TMP/node-b.key" node-b "tok-b-1") || fail "cannot sign a token"
token_b2=$(make_token "$TMP/node-b.key" node-b "tok-b-2") || fail "cannot sign a token"
expect "token b1 accepted" 200 "$(post /events "$(events_body node-b)" "$token_b1")"
expect "token b2 accepted" 200 "$(post /events "$(events_body node-b)" "$token_b2")"
exp_later=$(($(date +%s) + 300))
expect "revoke token b1" 200 "$(post /revoke "{\"jti\":\"tok-b-1\",\"expiresAt\":$exp_later}" "" "$ADMIN")"
expect "revoked token b1 refused" 401 "$(post /events "$(events_body node-b)" "$token_b1")"
expect "other token b2 still accepted" 200 "$(post /events "$(events_body node-b)" "$token_b2")"
expect "revoke with agentId in jti mode" 400 "$(post /revoke '{"agentId":"node-b"}' "" "$ADMIN")"

stop_central
start_central --db "$TMP/trust-jti.db" --revocation jti || exit 1
expect "token revocation kept after restart" 401 "$(post /events "$(events_body node-b)" "$token_b1")"
expect "other token still accepted after restart" 200 "$(post /events "$(events_body node-b)" "$token_b2")"
stop_central

# The database records its mode; opening it in the other mode is refused.
"$CENTRAL" "$PORT" --cert "$TMP/central.pem" --key "$TMP/central-key.pem" --client-ca "$TMP/ca.pem" \
    --journal-dir "$TMP/journal" --admin-token-file "$TMP/admin-token" --db "$TMP/trust-jti.db" --revocation kid \
    >>"$TMP/central.log" 2>&1
[ "$?" -eq 1 ] || fail "a jti database was opened in kid mode"

if [ "$failures" -ne 0 ]; then
    echo "agent_trust: $failures check(s) failed; logs in $TMP" >&2
    KEEP=1
    exit 1
fi
echo "agent_trust: all checks passed"
exit 0
