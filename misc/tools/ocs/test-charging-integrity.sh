#!/bin/bash
# test-charging-integrity.sh — real C path charging integrity suite.
#
# Starts a disposable MongoDB instance on a random loopback port, verifies that
# the instance really is the one just created (dbPath check), then runs the
# production charging helpers through build/src/ocs/ocs-charging-harness.
#
# Safety:
#   * never connects to the system mongod or to the production "xcloud" db;
#   * the disposable dbPath is removed on exit;
#   * aborts if isolation cannot be positively established.
#
# Usage: ./test-charging-integrity.sh
#   OCS_TEST_KEEP=1     keep the disposable dbPath for inspection
#   MONGOD_BIN=path     override the mongod binary
#   OCS_HARNESS_BIN=... override the harness binary

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="${OCS_HARNESS_BIN:-$BUILD_DIR/src/ocs/ocs-charging-harness}"
. "$HERE/lib/ocs-test-manifest.sh"
MONGOD_BIN="${MONGOD_BIN:-mongod}"
TEST_DB="ocs_integrity_test"

PASS=0
FAIL=0
FAILED_NAMES=()

DBPATH="$(mktemp -d "${TMPDIR:-/tmp}/ocs-charging-test.XXXXXX")"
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
    local base=${1:-27100} attempt port
    for attempt in $(seq 1 20); do
        port=$((base + attempt - 1))
        "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$port" \
            --dbpath "$DBPATH" --logpath "$LOGPATH" --logappend \
            --pidfilepath "$PIDFILE" --fork \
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
}

run_case() {
    local name="$1" out rc
    out="$("$HARNESS" "$name" 2>&1)"
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "PASS  $name"
        PASS=$((PASS + 1))
    else
        echo "FAIL  $name (exit $rc)"
        echo "$out" | sed 's/^/      /'
        FAIL=$((FAIL + 1))
        FAILED_NAMES+=("$name")
    fi
}

# Outage cases shut the disposable server down on purpose; restart it after.
run_outage_case() {
    local name="$1"
    run_case "$name"
    stop_mongod
    if ! start_mongod "$PORT"; then
        echo "FATAL: could not restart the disposable mongod" >&2
        exit 2
    fi
    verify_isolation
    ocs_test_manifest_write "mongodb://127.0.0.1:$PORT/$TEST_DB" \
        "$TEST_DB" "$DBPATH" "$PORT" "$(cat "$PIDFILE")" "$DBPATH"
}

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness not built: $HARNESS" >&2
    echo "       build it with: ninja -C '$ROOT/build' src/ocs/ocs-charging-harness" >&2
    exit 2
fi

if ! command -v "$MONGOD_BIN" >/dev/null 2>&1; then
    echo "ABORT: mongod not found ($MONGOD_BIN)" >&2
    exit 2
fi

if ! start_mongod 27100; then
    echo "ABORT: could not start a disposable mongod" >&2
    exit 2
fi
verify_isolation

ocs_test_manifest_write "mongodb://127.0.0.1:$PORT/$TEST_DB" \
    "$TEST_DB" "$DBPATH" "$PORT" "$(cat "$PIDFILE")" "$DBPATH"

# The isolation guard itself must reject the production database name.
guard_rc=0
( OCS_TEST_MONGODB_URI="mongodb://127.0.0.1:$PORT/xcloud" \
  bash -c '. "$1"; ocs_test_env_require' _ "$HERE/lib/ocs-test-env.sh" ) \
  >/dev/null 2>&1 || guard_rc=$?
if [ $guard_rc -eq 3 ]; then
    echo "PASS  isolation-guard rejects production db"
    PASS=$((PASS + 1))
else
    echo "FAIL  isolation-guard did not reject 'xcloud' (exit $guard_rc)"
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("isolation-guard")
fi

guard_rc=0
( env -u OCS_TEST_MONGODB_URI bash -c '. "$1"; ocs_test_env_require' \
    _ "$HERE/lib/ocs-test-env.sh" ) >/dev/null 2>&1 || guard_rc=$?
if [ $guard_rc -eq 3 ]; then
    echo "PASS  isolation-guard requires explicit URI"
    PASS=$((PASS + 1))
else
    echo "FAIL  isolation-guard accepted a missing URI (exit $guard_rc)"
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("isolation-guard-no-uri")
fi

echo
echo "== Ro Voice =="
run_case voice-ok
run_case voice-zero
run_case voice-missing
run_case voice-capped

echo
echo "== Ro SMS =="
run_case sms-ok
run_case sms-insufficient
run_case sms-concurrent-last
run_case sms-rollback
run_case sms-rollback-guard
run_case sms-usage-idempotent

echo
echo "== Ro SMS operation ledger =="
run_case sms-op-charge
run_case sms-op-replay
run_case sms-ab-compensate
run_case sms-compensate-complete
run_case sms-reject-retry
run_case sms-op-concurrent
run_case sms-stale-worker
run_case sms-generation-aba
run_case sms-complete-vs-compensate
run_case sms-conflict-duplicate
run_case sms-unknown-state

echo
echo "== Gy settlement =="
run_case settle-ok
run_case settle-retry
run_case settle-overuse
run_case settle-crash-recovery
run_case settle-no-reservation
run_case settle-eviction
run_case settle-resume-plan
run_case settle-no-plan-double
run_case settle-terminal-guard
run_case settle-stale-worker
run_case settle-token-no-plan
run_case settle-concurrent-distinct
run_case settle-unresolved-100
run_case settle-64bit

echo
echo "== Subscriber eligibility =="
run_case eligibility

echo
echo "== Fault injection: database unavailable =="
run_outage_case voice-db-outage
run_outage_case sms-db-outage
run_outage_case settle-db-outage

echo
echo "== Index contract (read-only diagnostic) =="
run_case index-report

echo
echo "---------------------------------------------"
echo "checks: passed=$PASS failed=$FAIL"
if [ $FAIL -ne 0 ]; then
    printf 'failed cases: %s\n' "${FAILED_NAMES[*]}"
    exit 1
fi
exit 0
