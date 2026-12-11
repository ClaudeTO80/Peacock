#!/bin/sh
# @file wrapper_smoke.sh
# @brief Smoke test of peacock_wrapper: exit code, cancel marker, and failure to start.
# @details Usage: wrapper_smoke.sh PATH_TO_PEACOCK_WRAPPER
#          Exits 0 when every check passes, 1 otherwise.

set -u

WRAPPER="$1"
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
failures=0

fail() {
    echo "FAIL: $1" >&2
    failures=$((failures + 1))
}

# 1. A job that exits with code 3 records EXITED 3 and an identity line.
mkdir "$TMP/exit"
if ! "$WRAPPER" --attempt-dir "$TMP/exit" -- /bin/sh -c 'exit 3'; then
    fail "wrapper returned non-zero for a finished job"
fi
if [ "$(cat "$TMP/exit/exitcode" 2>/dev/null)" != "v1 3 EXITED" ]; then
    fail "exitcode is '$(cat "$TMP/exit/exitcode" 2>/dev/null)', expected 'v1 3 EXITED'"
fi
if ! head -n 1 "$TMP/exit/identity" 2>/dev/null | grep -Eq '^v1 [0-9]+ [0-9]+$'; then
    fail "identity line is malformed"
fi
if [ -e "$TMP/exit/exitcode.tmp" ] || [ -e "$TMP/exit/identity.tmp" ]; then
    fail "temporary files left behind"
fi

# 2. A cancel marker present before the job starts makes the wrapper stop it.
mkdir "$TMP/cancel"
: > "$TMP/cancel/cancel_requested"
"$WRAPPER" --attempt-dir "$TMP/cancel" -- /bin/sleep 30
if ! grep -Eq '^v1 -(15|9) KILLED_BY_REQUEST$' "$TMP/cancel/exitcode" 2>/dev/null; then
    fail "cancelled job: exitcode is '$(cat "$TMP/cancel/exitcode" 2>/dev/null)'"
fi

# 3. A command that cannot be started returns 3 and writes neither identity nor exitcode.
mkdir "$TMP/missing"
"$WRAPPER" --attempt-dir "$TMP/missing" -- /nonexistent/peacock-command >/dev/null 2>&1
status=$?
if [ "$status" -ne 3 ]; then
    fail "missing command: wrapper returned $status, expected 3"
fi
if [ -e "$TMP/missing/identity" ] || [ -e "$TMP/missing/exitcode" ]; then
    fail "missing command: state files were written"
fi

# 4. Invalid arguments return 2.
"$WRAPPER" --attempt-dir "$TMP/does-not-exist" -- /bin/true >/dev/null 2>&1
if [ $? -ne 2 ]; then
    fail "invalid attempt directory did not return 2"
fi

if [ "$failures" -ne 0 ]; then
    echo "wrapper_smoke: $failures check(s) failed" >&2
    exit 1
fi
echo "wrapper_smoke: all checks passed"
exit 0
