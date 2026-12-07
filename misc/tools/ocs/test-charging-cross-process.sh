#!/bin/bash
# test-charging-cross-process.sh — cross-process and crash-recovery closure tests.
#
# Every scenario starts independent harness processes against the same
# disposable MongoDB. The harness links the production libocs, so these are
# real multi-process tests of the charging helpers, not in-process mocks.
#
# Crash injection: the harness "phase" commands execute a prefix of the real
# flow and then exit; the next process performs the retry that a Diameter
# client would perform. No production test switch is involved.
#
# Usage: ./test-charging-cross-process.sh
#   OCS_TEST_KEEP=1   keep the disposable dbPath

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="${OCS_HARNESS_BIN:-$BUILD_DIR/src/ocs/ocs-charging-harness}"
. "$HERE/lib/ocs-test-manifest.sh"
MONGOD_BIN="${MONGOD_BIN:-mongod}"
TEST_DB="ocs_cross_process_test"

PASS=0
FAIL=0
FAILED_NAMES=()

DBPATH="$(mktemp -d "${TMPDIR:-/tmp}/ocs-xproc-test.XXXXXX")"
LOGPATH="$DBPATH/mongod.log"
PIDFILE="$DBPATH/mongod.pid"
PORT=0

cleanup() {
    stop_mongod
    if [ "${OCS_TEST_KEEP:-0}" = "1" ]; then
        echo "kept disposable dbPath: $DBPATH"
    else
        rm -rf "$DBPATH"
    fi
}
trap cleanup EXIT

stop_mongod() {
    if [ -f "$PIDFILE" ]; then
        local pid
        pid="$(cat "$PIDFILE" 2>/dev/null)"
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null
            for _ in $(seq 1 50); do
                kill -0 "$pid" 2>/dev/null || break
                sleep 0.1
            done
            kill -9 "$pid" 2>/dev/null
        fi
        rm -f "$PIDFILE"
    fi
}

start_mongod() {
    local base="${1:-27200}" attempt port
    for attempt in $(seq 1 20); do
        port=$((base + attempt - 1))
        "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$port" \
            --dbpath "$DBPATH" --logpath "$LOGPATH" --logappend \
            --pidfilepath "$PIDFILE" --fork \
            --setParameter enableTestCommands=1 \
            --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1
        if [ $? -eq 0 ]; then
            PORT=$port
            return 0
        fi
    done
    return 1
}

verify_isolation() {
    local reported
    reported="$(mongosh "mongodb://127.0.0.1:$PORT/admin" --quiet \
        --eval 'print(db.adminCommand({getCmdLineOpts:1}).parsed.storage.dbPath)' \
        2>/dev/null | tr -d '\r')"
    if [ "$reported" != "$DBPATH" ]; then
        echo "ABORT: isolated mongod dbPath mismatch (expected $DBPATH, got '$reported')" >&2
        exit 3
    fi
    ocs_test_manifest_write "mongodb://127.0.0.1:$PORT/$TEST_DB" \
        "$TEST_DB" "$DBPATH" "$PORT" "$(cat "$PIDFILE")" "$DBPATH"
}

pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); FAILED_NAMES+=("$1"); }

# expect_case <name> <scenario> : run one scenario and require exit 0
expect_case() {
    local name="$1" scenario="$2" out rc
    out="$("$HARNESS" "$scenario" 2>&1)"
    rc=$?
    if [ $rc -eq 0 ]; then
        pass "$name"
    else
        fail "$name (exit $rc)"
        echo "$out" | sed 's/^/      /'
    fi
}

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness not built: $HARNESS" >&2
    exit 2
fi

if ! start_mongod 27200; then
    echo "ABORT: could not start a disposable mongod" >&2
    exit 2
fi
verify_isolation

# The manifest is written by verify_isolation() and refreshed after every
# disposable-server restart, so the harness always sees the live instance.

echo "== two independent processes, same CCR-E =="
"$HARNESS" fixture-sms >/dev/null 2>&1 || { echo "ABORT: fixture failed" >&2; exit 2; }
pids=()
for i in 1 2 3 4; do
    "$HARNESS" sms-xproc-charge >"$DBPATH/xp-$i.log" 2>&1 &
    pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
expect_case "cross-process duplicate charge counted once" sms-verify-charged-once

echo
echo "== crash after the debit, before the usage record =="
"$HARNESS" fixture-sms >/dev/null 2>&1
if "$HARNESS" sms-phase-debit >/dev/null 2>&1; then
    pass "process dies after debit"
else
    fail "process dies after debit"
fi
expect_case "restart completes the interrupted charge" sms-resume

echo
echo "== crash after the usage record, before completion =="
"$HARNESS" fixture-sms >/dev/null 2>&1
if "$HARNESS" sms-phase-debit-usage >/dev/null 2>&1; then
    pass "process dies after usage"
else
    fail "process dies after usage"
fi
expect_case "restart replays without a second charge" sms-resume

echo
echo "== crash after a compensation =="
"$HARNESS" fixture-sms >/dev/null 2>&1
if "$HARNESS" sms-phase-compensated >/dev/null 2>&1; then
    pass "process dies after refund"
else
    fail "process dies after refund"
fi
expect_case "restart re-charges the refunded event exactly once" sms-resume

echo
echo "== ambiguous usage commit (committed, reply lost) =="
"$HARNESS" fixture-sms >/dev/null 2>&1
if "$HARNESS" sms-phase-debit-ambig >/dev/null 2>&1; then
    pass "debit durable in a separate process"
else
    fail "ambiguous commit preconditions"
fi
if "$HARNESS" sms-ambiguous-commit >"$DBPATH/ambiguous.log" 2>&1; then
    pass "ambiguous usage commit completed without a refund"
else
    fail "ambiguous usage commit"
    sed 's/^/      /' "$DBPATH/ambiguous.log"
fi

echo
echo "== two independent processes, same CCR-T settlement =="
"$HARNESS" fixture-gy >/dev/null 2>&1 || { echo "ABORT: gy fixture failed" >&2; exit 2; }
pids=()
for i in 1 2 3 4; do
    "$HARNESS" settle-xproc >"$DBPATH/gy-$i.log" 2>&1 &
    pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
expect_case "concurrent settlement settles exactly once" settle-verify-once

echo
echo "== database outage during settlement, then recovery =="
"$HARNESS" fixture-gy >/dev/null 2>&1
"$HARNESS" settle-db-outage >/dev/null 2>&1
stop_mongod
if start_mongod "$PORT"; then
    verify_isolation
    "$HARNESS" settle-xproc >/dev/null 2>&1
    expect_case "settlement recovers after the database returns" settle-verify-once
else
    fail "could not restart the disposable mongod"
fi

echo
echo "== database outage during an SMS charge, then recovery =="
stop_mongod
if start_mongod "$PORT"; then
    verify_isolation
    "$HARNESS" fixture-sms >/dev/null 2>&1
    "$HARNESS" sms-phase-debit >/dev/null 2>&1 || true
    stop_mongod
    if start_mongod "$PORT"; then
        verify_isolation
        expect_case "interrupted SMS charge recovers after restart" sms-resume
    else
        fail "could not restart the disposable mongod"
    fi
else
    fail "could not restart the disposable mongod"
fi

echo
echo "---------------------------------------------"
echo "cases: passed=$PASS failed=$FAIL"
if [ $FAIL -ne 0 ]; then
    printf 'failed cases: %s\n' "${FAILED_NAMES[*]}"
    exit 1
fi
exit 0
