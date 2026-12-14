#!/bin/sh
# @file central_fleet.sh
# @brief Integration test of phases B and C of the centralized queue: two agents, placement by tags and operating
#        system, UNSATISFIABLE and NO_CAPACITY reasons, UNREACHABLE and DECLARED_DEAD, and retry on another agent.
# @details Usage: central_fleet.sh PATH_TO_PEACOCK_AGENT PATH_TO_PEACOCK_WRAPPER PATH_TO_PEACOCK_CENTRAL
#          PATH_TO_PEACOCK_DISPATCH
#          Runs the real central node, two agents (node-a has the tag gpu, each has one slot) and the dispatcher CLI.
#          1. Placement: a job that needs the tag gpu runs on node-a; a job for another operating system is
#             UNSATISFIABLE and waits; two long jobs run on the two agents at once.
#          2. NO_CAPACITY: a third job waits while both slots are busy.
#          3. Silence: node-b is killed; after the silence limit it is UNREACHABLE and it cannot be declared dead
#             while node-a, which still answers, cannot be declared dead at all (409).
#          4. Declaration: node-b is declared dead by an operator; its job goes back to the queue (one retry) and
#             runs on node-a as soon as node-a has room.
#          Requires curl and openssl. Exits 0 when every check passes, 1 when a check fails, 77 to skip.

set -u

AGENT="$1"
WRAPPER="$2"
CENTRAL="$3"
DISPATCH="$4"

for tool in curl openssl awk sed; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "central_fleet: skipped, $tool not found" >&2
        exit 77
    fi
done

TMP=$(mktemp -d) || exit 1
PIDS=""
cleanup() {
    for pid in $PIDS; do
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    done
    for identity in "$TMP"/runs-*/*/identity; do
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

mkdir -p "$TMP/bin" "$TMP/templates/sleep" "$TMP/templates/long" "$TMP/templates/gpu" "$TMP/templates/windows" \
    "$TMP/runs-a" "$TMP/runs-b" "$TMP/journal" "$TMP/identity-a" "$TMP/identity-b"
cp "$AGENT" "$TMP/bin/peacock_agent"
cp "$WRAPPER" "$TMP/bin/peacock_wrapper"
cp "$CENTRAL" "$TMP/bin/peacock_central"
echo '{"command":"/bin/sleep","args":["1"],"ramMb":100}' > "$TMP/templates/sleep/1.json"
echo '{"command":"/bin/sleep","args":["30"],"ramMb":100}' > "$TMP/templates/long/1.json"
echo '{"command":"/bin/sleep","args":["1"],"ramMb":100,"requirements":{"tags":["gpu"]}}' > "$TMP/templates/gpu/1.json"
echo '{"command":"/bin/sleep","args":["1"],"ramMb":100,"requirements":{"os":"windows"}}' > "$TMP/templates/windows/1.json"

# One CA signs the client certificates; the agents share one server certificate, and the central has its own.
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/ca-key.pem" -out "$TMP/ca.pem" -days 1 \
    -subj "/CN=peacock-fleet-test-ca" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1 || exit 1
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/client-key.pem" -out "$TMP/client.csr" \
    -subj "/CN=peacock-fleet-client" >/dev/null 2>&1 || exit 1
printf 'extendedKeyUsage=clientAuth\n' > "$TMP/ext.cnf"
openssl x509 -req -in "$TMP/client.csr" -CA "$TMP/ca.pem" -CAkey "$TMP/ca-key.pem" -CAcreateserial \
    -out "$TMP/client.pem" -days 1 -extfile "$TMP/ext.cnf" >/dev/null 2>&1 || exit 1
for name in agent central; do
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/$name-key.pem" -out "$TMP/$name.pem" -days 1 \
        -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 || exit 1
done
echo 'operator-test-token' > "$TMP/admin-token"

PORT_A=$((20000 + $$ % 20000))
PORT_B=$((PORT_A + 1))
PORT_C=$((PORT_A + 2))
CERTS="--cert $TMP/client.pem --key $TMP/client-key.pem"
CENTRAL_BASE="https://127.0.0.1:$PORT_C"
CENTRAL_CLI="--central 127.0.0.1:$PORT_C --token-file $TMP/admin-token --ca $TMP/central.pem $CERTS"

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
    "$TMP/bin/peacock_central" "$PORT_C" --cert "$TMP/central.pem" --key "$TMP/central-key.pem" \
        --client-ca "$TMP/ca.pem" --journal-dir "$TMP/journal" --drop-replies 0 \
        --db "$TMP/trust.db" --admin-token-file "$TMP/admin-token" \
        --runs-db "$TMP/runs.db" --templates-dir "$TMP/templates" \
        --agent node-a="127.0.0.1:$PORT_A" --agent node-b="127.0.0.1:$PORT_B" \
        --agent-ca "$TMP/agent.pem" --agent-cert "$TMP/client.pem" --agent-key "$TMP/client-key.pem" \
        --dispatch-ms 200 --capacity-ms 300 --silence-ms 1500 --max-attempts 3 >>"$TMP/central.log" 2>&1 &
    CENTRAL_PID=$!
    PIDS="$PIDS $CENTRAL_PID"
    wait_health "$TMP/central.pem" "$CENTRAL_BASE" || { fail "central did not start; see $TMP/central.log"; exit 1; }
}

# Starts an agent. Arguments: id, port, runs directory, identity directory, tags (may be empty).
start_agent() {
    tags_arg=""
    if [ -n "$5" ]; then
        tags_arg="--tags $5"
    fi
    # shellcheck disable=SC2086
    "$TMP/bin/peacock_agent" "$2" --cert "$TMP/agent.pem" --key "$TMP/agent-key.pem" \
        --client-ca "$TMP/ca.pem" --runs-dir "$3" --poll-ms 200 --max-jobs 1 \
        --central "127.0.0.1:$PORT_C" --central-ca "$TMP/central.pem" \
        --central-cert "$TMP/client.pem" --central-key "$TMP/client-key.pem" \
        --agent-id "$1" --identity-dir "$4" --events-file "$TMP/events-$1.log" $tags_arg >>"$TMP/$1.log" 2>&1 &
    AGENT_PID_LAST=$!
    PIDS="$PIDS $AGENT_PID_LAST"
    wait_health "$TMP/agent.pem" "https://127.0.0.1:$2" || { fail "agent $1 did not start; see $TMP/$1.log"; exit 1; }
}

allow_agent() {
    code=$(curl -s -o "$TMP/allow.body" -w '%{http_code}' --cacert "$TMP/central.pem" $CERTS \
        -X POST "$CENTRAL_BASE/allow" -H 'Content-Type: application/json' \
        -H 'Authorization: Bearer operator-test-token' -d "{\"agentId\":\"$1\"}")
    [ "$code" = "200" ] || fail "allow $1 returned $code: $(cat "$TMP/allow.body" 2>/dev/null)"
}

# Runs the dispatcher CLI in central mode. Stdout in $TMP/out, stderr in $TMP/err. Prints the exit status.
central() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI "$@" >"$TMP/out" 2>"$TMP/err"
    echo $?
}

run_id_of_out() {
    sed -n 's/.*"runId":"\([^"]*\)".*/\1/p' "$TMP/out" | head -1
}

# Top-level state and reason of a run, from its status answer.
run_state() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI status "$1" 2>/dev/null | sed -n 's/.*"runId":"[^"]*","state":"\([A-Z_]*\)".*/\1/p'
}

run_reason() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI status "$1" 2>/dev/null | sed -n 's/.*"runId":"[^"]*","state":"[A-Z_]*","reason":"\([^"]*\)".*/\1/p'
}

# Agent of the latest attempt of a run.
run_agent() {
    # shellcheck disable=SC2086
    "$DISPATCH" $CENTRAL_CLI status "$1" 2>/dev/null | sed -n 's/.*"attemptId":"[^"]*","agentId":"\([^"]*\)".*/\1/p' | tail -1
}

wait_run_state() {
    for _ in $(seq 1 "$3"); do
        [ "$(run_state "$1")" = "$2" ] && return 0
        sleep 0.2
    done
    return 1
}

# Waits until a run is DISPATCHED to the given agent. Arguments: run id, agent id, tries.
wait_run_on() {
    for _ in $(seq 1 "$3"); do
        [ "$(run_state "$1")" = "DISPATCHED" ] && [ "$(run_agent "$1")" = "$2" ] && return 0
        sleep 0.2
    done
    return 1
}

# Waits until the fleet listing shows the agent in the given state. Arguments: agent id, state, tries.
wait_agent_state() {
    for _ in $(seq 1 "$3"); do
        # shellcheck disable=SC2086
        "$DISPATCH" $CENTRAL_CLI agents >"$TMP/agents" 2>/dev/null
        grep -q "\"agentId\":\"$1\",\"state\":\"$2\"" "$TMP/agents" && return 0
        sleep 0.3
    done
    return 1
}

start_central
allow_agent node-a
allow_agent node-b
start_agent node-a "$PORT_A" "$TMP/runs-a" "$TMP/identity-a" gpu
start_agent node-b "$PORT_B" "$TMP/runs-b" "$TMP/identity-b" ""
B_PID=$AGENT_PID_LAST

# 1. Placement. The gpu job can only go to node-a, which has the tag.
code=$(central submit sub-gpu gpu 1)
[ "$code" = "0" ] || fail "submit gpu exited $code: $(cat "$TMP/err")"
RG=$(run_id_of_out)
wait_run_state "$RG" TERMINATED 150 || fail "gpu run $RG did not finish"
[ "$(run_agent "$RG")" = "node-a" ] || fail "gpu run went to '$(run_agent "$RG")', expected node-a"

# A job for an operating system no agent has can never run: UNSATISFIABLE, and it waits.
code=$(central submit sub-win windows 1)
[ "$code" = "0" ] || fail "submit windows exited $code"
RW=$(run_id_of_out)
sleep 1
[ "$(run_state "$RW")" = "QUEUED" ] || fail "windows run is $(run_state "$RW"), expected QUEUED"
[ "$(run_reason "$RW")" = "UNSATISFIABLE" ] || fail "windows run reason is '$(run_reason "$RW")', expected UNSATISFIABLE"
[ "$(central cancel "$RW")" = "0" ] || fail "cancel of the unsatisfiable run failed: $(cat "$TMP/err")"

# Two long jobs take both agents at once.
code=$(central submit sub-l1 long 1)
RL1=$(run_id_of_out)
[ "$code" = "0" ] || fail "submit l1 exited $code"
code=$(central submit sub-l2 long 1)
RL2=$(run_id_of_out)
[ "$code" = "0" ] || fail "submit l2 exited $code"
wait_run_state "$RL1" DISPATCHED 100 || fail "l1 $RL1 was not dispatched"
wait_run_state "$RL2" DISPATCHED 100 || fail "l2 $RL2 was not dispatched"
L1_AGENT=$(run_agent "$RL1")
L2_AGENT=$(run_agent "$RL2")
[ -n "$L1_AGENT" ] && [ -n "$L2_AGENT" ] && [ "$L1_AGENT" != "$L2_AGENT" ] \
    || fail "two jobs should use both agents, got '$L1_AGENT' and '$L2_AGENT'"

# 2. Both slots are busy: a third job waits with NO_CAPACITY.
code=$(central submit sub-l3 long 1)
RL3=$(run_id_of_out)
[ "$code" = "0" ] || fail "submit l3 exited $code"
sleep 1
[ "$(run_state "$RL3")" = "QUEUED" ] || fail "l3 is $(run_state "$RL3"), expected QUEUED while the fleet is full"
[ "$(run_reason "$RL3")" = "NO_CAPACITY" ] || fail "l3 reason is '$(run_reason "$RL3")', expected NO_CAPACITY"

# 3. Silence. node-b is killed: after the limit it is UNREACHABLE. node-a still answers, so it cannot be declared dead.
# The job that runs on node-b is the one that must be retried.
if [ "$L1_AGENT" = "node-b" ]; then DEAD_RUN=$RL1; OTHER_RUN=$RL2; else DEAD_RUN=$RL2; OTHER_RUN=$RL1; fi
kill -KILL "$B_PID" 2>/dev/null
wait "$B_PID" 2>/dev/null
wait_agent_state node-b UNREACHABLE 60 || fail "node-b did not become UNREACHABLE"
code=$(central declare-dead node-a --operator ops --reason "test: still alive")
[ "$code" = "1" ] || fail "declare-dead of a reachable agent exited $code, expected 1 (409): $(cat "$TMP/err")"
code=$(central declare-dead node-nobody --operator ops --reason "test")
[ "$code" = "1" ] || fail "declare-dead of an unknown agent exited $code, expected 1 (404)"
code=$(central declare-dead node-b --operator ops --reason "")
[ "$code" = "2" ] || fail "declare-dead with an empty reason exited $code, expected 2 (usage)"

# 4. Declaration. The job on node-b goes back to the queue; it cannot run until node-a has room.
code=$(central declare-dead node-b --operator ops --reason "machine lost in the test")
[ "$code" = "0" ] || fail "declare-dead node-b exited $code: $(cat "$TMP/err")"
sleep 1
[ "$(run_state "$DEAD_RUN")" = "QUEUED" ] || fail "run $DEAD_RUN is $(run_state "$DEAD_RUN"), expected QUEUED after the declaration"
# shellcheck disable=SC2086
"$DISPATCH" $CENTRAL_CLI status "$DEAD_RUN" 2>/dev/null | grep -q '"state":"DECLARED_DEAD"' \
    || fail "the attempt of $DEAD_RUN is not DECLARED_DEAD"
# The other job still holds node-a; cancelling it frees node-a, and the retried job takes it.
code=$(central cancel "$OTHER_RUN")
[ "$code" = "0" ] || fail "cancel of $OTHER_RUN exited $code, expected 0 (202)"
wait_run_on "$DEAD_RUN" node-a 150 || fail "retried run $DEAD_RUN did not run on node-a"
# shellcheck disable=SC2086
"$DISPATCH" $CENTRAL_CLI agents 2>/dev/null | grep -q '"agentId":"node-b","state":"DECLARED_DEAD"' \
    || fail "node-b is not listed as DECLARED_DEAD"

# Cleanup of the runs that are left.
central cancel "$DEAD_RUN" >/dev/null
central cancel "$RL3" >/dev/null

if [ "$failures" -ne 0 ]; then
    echo "central_fleet: $failures check(s) failed; logs in $TMP" >&2
    KEEP=1
    exit 1
fi
echo "central_fleet: all checks passed"
exit 0
