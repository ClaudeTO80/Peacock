#!/bin/sh
# @file central_runs.sh
# @brief Integration test of the centralized queue (phase A): submission to peacock_central, dispatch to one
#        peacock_agent, no-capacity retries, cancellation and a restart of the central node.
# @details Usage: central_runs.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER PATH_TO_PEACOCK_CENTRAL
#          PATH_TO_PEACOCK_DISPATCH
#          Runs the real central node, agent, wrapper and dispatcher CLI with mutual TLS and short jobs.
#          The agent has one slot (--max-jobs 1), so a second run must wait for the first one.
#          1. Submission: a run is created once; the same submission id returns the same run; the same id with
#             another job is refused (exit 1, HTTP 409).
#          2. No capacity: a second run submitted while the slot is busy stays QUEUED, is refused by the agent
#             (503) and is dispatched once the slot is free; its attempts show the refusal.
#          3. Cancellation: a queued run is cancelled without reaching the agent; a dispatched run is cancelled
#             on the agent and ends CANCELLED.
#          4. Restart: the central node is killed and started again on the same runs database; the finished
#             runs keep their state and new submissions still work.
#          5. Errors: an unknown run is 404 (exit 1), cancelling a finished run is 409 (exit 1).
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"
CENTRAL="$3"
DISPATCH="$4"

for tool in curl openssl awk sed; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "central_runs: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
AGENT_PID=""
CENTRAL_PID=""
cleanup() {
    for pid in "$AGENT_PID" "$CENTRAL_PID"; do
        if [ -n "$pid" ]; then
            kill -KILL "$pid" 2>/dev/null
            wait "$pid" 2>/dev/null
        fi
    done
    # Jobs still alive after the test are stopped, so no sleep process outlives the run.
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

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/templates/long" "$TMP/templates/echo" "$TMP/runs" "$TMP/journal"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper"
cp "$CENTRAL" "$TMP/bin/peacock_central"
echo '{"command":"/bin/sleep","args":["1"],"ramMb":100}' > "$TMP/templates/sleep/1.json"
echo '{"command":"/bin/sleep","args":["30"],"ramMb":100}' > "$TMP/templates/long/1.json"

# One CA signs the operator's and the agent's client certificate. Each server has its own self-signed
# certificate for 127.0.0.1, which the peers trust directly.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/ca-key.pem" -out "$TMP/ca.pem" -days 1 \
    -subj "/CN=peacock-runs-test-ca" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1 || { echo "central_runs: cannot create CA" >&2; exit 1; }
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.csr" \
    -subj "/CN=peacock-runs-client" >/dev/null 2>&1 || exit 1
printf 'extendedKeyUsage=clientAuth\n' > "$TMP/ext.cnf"
openssl x509 -req -in "$TMP/client.csr" -CA "$TMP/ca.pem" -CAkey "$TMP/ca-key.pem" -CAcreateserial \
    -out "$TMP/client.pem" -days 1 -extfile "$TMP/ext.cnf" >/dev/null 2>&1 || exit 1
for name in agent central; do
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/$name-key.pem" -out "$TMP/$name.pem" -days 1 \
        -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || exit 1
done

echo 'operator-test-token' > "$TMP/admin-token"

AGENT_PORT=$((20000 + $$ % 20000))
CENTRAL_PORT=$((AGENT_PORT + 1))
AGENT_BASE="https://127.0.0.1:$AGENT_PORT"
CENTRAL_BASE="https://127.0.0.1:$CENTRAL_PORT"
CERTS="--cert $TMP/client.pem --key $TMP/client-key.pem"
CENTRAL_CLI="--central 127.0.0.1:$CENTRAL_PORT --token-file $TMP/admin-token --ca $TMP/central.pem $CERTS"
JOURNAL="$TMP/journal/node-a.journal"

wait_health() {
    for _ in $(seq 1 50); do
        # shellcheck disable=SC2086
        if curl -s --cacert "$1" $CERTS "$2/health" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

start_central() {
    "$TMP/bin/peacock_central" "$CENTRAL_PORT" --cert "$TMP/central.pem" --key "$TMP/central-key.pem" \
        --client-ca "$TMP/ca.pem" --journal-dir "$TMP/journal" --drop-replies 0 \
        --db "$TMP/trust.db" --admin-token-file "$TMP/admin-token" \
        --runs-db "$TMP/runs.db" --templates-dir "$TMP/templates" \
        --agent-id node-a --agent "127.0.0.1:$AGENT_PORT" --agent-ca "$TMP/agent.pem" \
        --agent-cert "$TMP/client.pem" --agent-key "$TMP/client-key.pem" --dispatch-ms 200 \
        >>"$TMP/central.log" 2>&1 &
    CENTRAL_PID=$!
    wait_health "$TMP/central.pem" "$CENTRAL_BASE" || { fail "central did not start; see $TMP/central.log"; return 1; }
}

stop_central() {
    kill -KILL "$CENTRAL_PID" 2>/dev/null
    wait "$CENTRAL_PID" 2>/dev/null
    CENTRAL_PID=""
}

start_agent() {
    "$TMP/bin/peacock_agent" "$AGENT_PORT" --cert "$TMP/agent.pem" --key "$TMP/agent-key.pem" \
        --client-ca "$TMP/ca.pem" --runs-dir "$TMP/runs" \
        --poll-ms 200 --max-jobs 1 --central "127.0.0.1:$CENTRAL_PORT" \
        --central-ca "$TMP/central.pem" --central-cert "$TMP/client.pem" --central-key "$TMP/client-key.pem" \
        --agent-id node-a --identity-dir "$TMP/identity" --events-file "$TMP/events.log" >>"$TMP/agent.log" 2>&1 &
    AGENT_PID=$!
    wait_health "$TMP/agent.pem" "$AGENT_BASE" || { fail "agent did not start; see $TMP/agent.log"; return 1; }
}

# Operator step: the central node accepts node-a's events only after this.
allow_agent() {
    code=$(curl -s -o "$TMP/allow.body" -w '%{http_code}' --cacert "$TMP/central.pem" $CERTS \
        -X POST "$CENTRAL_BASE/allow" -H 'Content-Type: application/json' \
        -H 'Authorization: Bearer operator-test-token' -d '{"agentId":"node-a"}')
    [ "$code" = "200" ] || fail "allow node-a returned $code: $(cat "$TMP/allow.body" 2>/dev/null)"
}

# Runs the dispatcher CLI in central mode. Leaves stdout in $TMP/out and stderr in $TMP/err; prints the status.
central() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI "$@" >"$TMP/out" 2>"$TMP/err"
    echo $?
}

# The runId of the last submit or cancel answer in $TMP/out.
run_id_of_out() {
    sed -n 's/.*"runId":"\([^"]*\)".*/\1/p' "$TMP/out" | head -1
}

# The top-level state of a run, read from its status answer.
run_state() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI status "$1" 2>/dev/null | sed -n 's/.*"runId":"[^"]*","state":"\([A-Z_]*\)".*/\1/p'
}

# Waits until a run reaches the given state. Arguments: run id, state, tries (0.2 s each).
wait_run_state() {
    for _ in $(seq 1 "$3"); do
        [ "$(run_state "$1")" = "$2" ] && return 0
        sleep 0.2
    done
    return 1
}

# Number of attempts a run has, read from its status answer.
attempt_count() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI status "$1" 2>/dev/null | grep -o '"attemptId"' | wc -l
}

# 1. Submission is idempotent per submission id, and a different job under the same id is refused.
start_central || exit 1
allow_agent
start_agent || exit 1

code=$(central submit sub-1 sleep 1)
[ "$code" = "0" ] || fail "submit sub-1 exited $code, expected 0: $(cat "$TMP/err")"
R1=$(run_id_of_out)
case "$R1" in
    run-*) ;;
    *) fail "submit sub-1 gave no run id: '$(cat "$TMP/out")'" ;;
esac
code=$(central submit sub-1 sleep 1)
[ "$code" = "0" ] || fail "repeated submit sub-1 exited $code, expected 0 (existing run)"
[ "$(run_id_of_out)" = "$R1" ] || fail "repeated submit sub-1 gave another run id"
code=$(central submit sub-1 long 1)
[ "$code" = "1" ] || fail "submit sub-1 with another job exited $code, expected 1 (409)"
wait_run_state "$R1" TERMINATED 150 || fail "run $R1 did not reach TERMINATED: $(run_state "$R1")"
[ "$(attempt_count "$R1")" -eq 1 ] || fail "run $R1 should have one attempt"
# shellcheck disable=SC2086
"$DISPATCH" $CENTRAL_CLI status "$R1" 2>/dev/null | grep -q "\"attemptId\":\"$R1-a1\"" \
    || fail "the attempt of $R1 is not numbered $R1-a1"

# 1b. Options and input arguments reach the program: the template must accept them inside its object.
echo '{"command":"/bin/echo","args":["{greeting}"],"ramMb":100,"allowInputArgs":true,"options":{"greeting":"hi"}}' \
    > "$TMP/templates/echo/1.json"
code=$(central submit sub-echo echo 1 --option 'greeting=ciao' --input 'file.txt')
[ "$code" = "0" ] || fail "submit with options exited $code, expected 0: $(cat "$TMP/err")"
RE=$(run_id_of_out)
wait_run_state "$RE" TERMINATED 150 || fail "run $RE with options did not finish"
for _ in $(seq 1 50); do
    [ -f "$TMP/runs/$RE-a1/stdout.log" ] && break
    sleep 0.1
done
[ "$(cat "$TMP/runs/$RE-a1/stdout.log" 2>/dev/null)" = "ciao file.txt" ] \
    || fail "program received '$(cat "$TMP/runs/$RE-a1/stdout.log" 2>/dev/null)', expected 'ciao file.txt'"

# 2. No capacity: the second run waits for the slot and is dispatched when the first one has ended.
code=$(central submit sub-2 sleep 1)
[ "$code" = "0" ] || fail "submit sub-2 exited $code"
R2=$(run_id_of_out)
code=$(central submit sub-3 sleep 1)
[ "$code" = "0" ] || fail "submit sub-3 exited $code"
R3=$(run_id_of_out)
wait_run_state "$R2" TERMINATED 150 || fail "run $R2 did not reach TERMINATED"
wait_run_state "$R3" TERMINATED 150 || fail "run $R3 did not reach TERMINATED after the slot was free"
[ "$(attempt_count "$R3")" -ge 2 ] \
    || fail "run $R3 has no refused attempt; the agent was never full in the test"

# 3. Cancellation. A queued run is cancelled without an attempt on the agent; a dispatched run is cancelled
#    on the agent and ends CANCELLED.
code=$(central submit sub-long long 1)
[ "$code" = "0" ] || fail "submit sub-long exited $code"
RL=$(run_id_of_out)
wait_run_state "$RL" DISPATCHED 100 || fail "run $RL was not dispatched"
code=$(central submit sub-queued sleep 1)
[ "$code" = "0" ] || fail "submit sub-queued exited $code"
RQ=$(run_id_of_out)
code=$(central cancel "$RQ")
[ "$code" = "0" ] || fail "cancel of queued $RQ exited $code, expected 0: $(cat "$TMP/err")"
[ "$(run_state "$RQ")" = "CANCELLED" ] || fail "queued run $RQ is not CANCELLED after cancel"
code=$(central cancel "$RL")
[ "$code" = "0" ] || fail "cancel of dispatched $RL exited $code, expected 0: $(cat "$TMP/err")"
wait_run_state "$RL" CANCELLED 150 || fail "dispatched run $RL did not end CANCELLED, now $(run_state "$RL")"
[ "$(attempt_count "$RQ")" -eq 0 ] || fail "cancelled queued run $RQ reached the agent"

# 4. Restart: the central node is killed and started again on the same database.
stop_central
start_central || exit 1
[ "$(run_state "$R1")" = "TERMINATED" ] || fail "run $R1 lost its state across a restart"
[ "$(run_state "$RL")" = "CANCELLED" ] || fail "run $RL lost its state across a restart"
code=$(central submit sub-after-restart sleep 1)
[ "$code" = "0" ] || fail "submit after restart exited $code"
RA=$(run_id_of_out)
wait_run_state "$RA" TERMINATED 150 || fail "run $RA submitted after the restart did not finish"

# 5. Errors: an unknown run is 404, cancelling a finished run is 409.
code=$(central status run-0000000000000000)
[ "$code" = "1" ] || fail "status of an unknown run exited $code, expected 1"
code=$(central cancel "$R1")
[ "$code" = "1" ] || fail "cancel of a finished run exited $code, expected 1"

# 6. Revocation of the agent: its dispatched run becomes AGENT_REVOKED (final), a queued run stays QUEUED and is
#    not sent. The job may still run on the revoked agent; the test does not require it to stop.
code=$(central submit sub-revoke-long long 1)
[ "$code" = "0" ] || fail "submit sub-revoke-long exited $code"
RV=$(run_id_of_out)
wait_run_state "$RV" DISPATCHED 100 || fail "run $RV was not dispatched before the revocation"
code=$(central submit sub-revoke-queued sleep 1)
[ "$code" = "0" ] || fail "submit sub-revoke-queued exited $code"
RW=$(run_id_of_out)
code=$(curl -s -o "$TMP/revoke.body" -w '%{http_code}' --cacert "$TMP/central.pem" $CERTS \
    -X POST "$CENTRAL_BASE/revoke" -H 'Content-Type: application/json' \
    -H 'Authorization: Bearer operator-test-token' -d '{"agentId":"node-a"}')
[ "$code" = "200" ] || fail "revoke node-a returned $code: $(cat "$TMP/revoke.body" 2>/dev/null)"
[ "$(run_state "$RV")" = "AGENT_REVOKED" ] || fail "run $RV is $(run_state "$RV") after the revocation, expected AGENT_REVOKED"
# shellcheck disable=SC2086
"$DISPATCH" $CENTRAL_CLI status "$RV" 2>/dev/null | grep -q '"state":"AGENT_REVOKED"' \
    || fail "the attempt of $RV is not AGENT_REVOKED"
sleep 1
[ "$(run_state "$RW")" = "QUEUED" ] || fail "queued run $RW is $(run_state "$RW") after the revocation, expected QUEUED"
[ "$(attempt_count "$RW")" -eq 0 ] || fail "queued run $RW was sent to the revoked agent"
code=$(central cancel "$RV")
[ "$code" = "1" ] || fail "cancel of revoked run $RV exited $code, expected 1 (already final)"

if [ "$failures" -ne 0 ]; then
    echo "central_runs: $failures check(s) failed; logs in $TMP" >&2
    KEEP=1
    exit 1
fi
echo "central_runs: all checks passed"
exit 0
