#!/bin/bash
# test-multi-service-crash-recovery.sh — one multi-service crash boundary.
#
# Driven by test-multi-service-crash-matrix.sh with:
#   OCS_TEST_FAULT_POINT, OCS_TEST_FAULT_SKIP, OCS_TEST_MS_CRASH_SHAPE
#   OCS_TEST_USAGE_SCHEMA=service (the only schema that admits multi-service)
#
# The isolated daemon dies at the selected boundary. The test records the
# interrupted durable state, starts a fresh daemon on the same database,
# retransmits the same encoded requests and verifies that every service has
# exactly one financial effect and one Usage row.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA=service \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"

POINT="${OCS_TEST_FAULT_POINT:-}"
SHAPE="${OCS_TEST_MS_CRASH_SHAPE:-initial}"
IMSI="${OCS_TEST_FAULT_IMSI:-999000000005300}"
SID="ms-crash-${SHAPE}-${POINT};1"

if [ -z "$POINT" ]; then
    echo "ABORT: OCS_TEST_FAULT_POINT is required" >&2
    exit 2
fi

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=multi-service-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

[ -x "$PEER" ] || { echo "ABORT: peer missing: $PEER" >&2; exit 2; }

peer_run() { # name session [args...]
    local name="$1" sid="$2"
    shift 2
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" "$@" 2>&1)"
    PEER_RC=$?
}
result_of() {
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}'
}
balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+b.data_available.toString());"
}
daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon() {
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 60); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
    return 1
}
start_daemon() {
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE "$@" "$OCSD" -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}

seed() {
    m "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({imsi:'$IMSI'});
        db.ocs_reservations.deleteMany({imsi:'$IMSI'});
        db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
        db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
        db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
        db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
        db.ocs_charging_operations.deleteMany({imsi:'$IMSI'});
        db.ocs_tariff_plans.deleteMany({plan_id:'ms_crash_plan'});
        db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
            status:'active', plan_id:'ms_crash_plan'});
        db.ocs_balances.insertOne({imsi:'$IMSI',
            data_total:NumberLong('10000'), data_used:NumberLong('0'),
            data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
            version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'ms_crash_plan',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            rules:[
             {rule_id:'c1', apn:'internet', rating_group:NumberInt(1001),
              service_identifier:NumberInt(1), unit:'octets',
              quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
              charging_type:'data_volume'},
             {rule_id:'c2', apn:'internet', rating_group:NumberInt(1002),
              service_identifier:NumberInt(1), unit:'octets',
              quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
              charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

echo ""
echo "== multi-service crash: shape=$SHAPE point=$POINT skip=${OCS_TEST_FAULT_SKIP:-0} =="
seed

# Baseline for UPDATE/TERMINATION shapes: both services are admitted first.
if [ "$SHAPE" = "update" ] || [ "$SHAPE" = "term" ]; then
    peer_run baseline "$SID" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
        --skip-terminate
    eq "$(result_of I)" "2001" "$SHAPE: baseline CCR-I authorised"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
        "2" "$SHAPE: both baseline reservations are active"
fi

case "$SHAPE" in
    initial)
        peer_run crash "$SID" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
            --skip-terminate ;;
    update)
        peer_run crash "$SID" --skip-initial \
            --mscc 1001:1:1000:200 --mscc 1002:1:1000:300 \
            --skip-terminate --start-number 1 ;;
    term)
        peer_run crash "$SID" --skip-initial \
            --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 --start-number 1 ;;
    *)
        echo "ABORT: unknown shape $SHAPE" >&2
        exit 2 ;;
esac
[ "$PEER_RC" != "0" ] && pass "$POINT: request died with the daemon" \
    || fail "$POINT: request unexpectedly completed (peer rc=$PEER_RC)"

for _ in $(seq 1 100); do
    [ -s "$MARKER" ] && break
    sleep 0.1
done
grep -q "point=$POINT" "$MARKER" 2>/dev/null \
    && pass "$POINT: failpoint reached" \
    || fail "$POINT: failpoint marker missing"

stop_daemon && pass "$POINT: crashed daemon is gone" \
    || fail "$POINT: a daemon still runs after the injected crash"

echo "  interrupted state: balance=$(balance_line) \
resv=$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))") \
alloc=$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI'}))") \
outcome=$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")"

start_daemon && pass "$POINT: a fresh daemon started on the same database" \
    || fail "$POINT: restarted daemon did not become ready"

case "$SHAPE" in
    initial)
        peer_run recover "$SID" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
            --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 ;;
    update)
        peer_run recover "$SID" --skip-initial \
            --mscc 1001:1:1000:200 --mscc 1002:1:1000:300 \
            --skip-terminate --start-number 1
        eq "$PEER_RC" "0" "$POINT: recovered CCR-U completed"
        eq "$(result_of U)" "2001" "$POINT: recovered CCR-U answered 2001"
        peer_run recover-t "$SID" --skip-initial \
            --mscc-t 1001:1:0:0 --mscc-t 1002:1:0:0 --start-number 2 ;;
    term)
        peer_run recover "$SID" --skip-initial \
            --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 --start-number 1 ;;
esac
eq "$PEER_RC" "0" "$POINT: retransmission completed"
eq "$(result_of T)" "2001" "$POINT: termination answered 2001"

case "$SHAPE" in
    initial) EXP_RESV=2; EXP_ALLOC=2; EXP_USAGE=2; EXP_OUT=2 ;;
    update)  EXP_RESV=4; EXP_ALLOC=4; EXP_USAGE=4; EXP_OUT=3 ;;
    term)    EXP_RESV=2; EXP_ALLOC=2; EXP_USAGE=2; EXP_OUT=2 ;;
esac

eq "$(balance_line)" "500 0 9500" "$POINT: exactly one 500-octet debit"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))")" "$EXP_RESV" \
    "$POINT: one reservation per committed grant"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'settled'}))")" \
    "$EXP_RESV" "$POINT: every reservation is settled"
eq "$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'}))")" \
    "$EXP_ALLOC" "$POINT: one committed allocation per grant"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "$EXP_USAGE" \
    "$POINT: one Usage row per executed service request"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI',service_key:{\$exists:true}}))")" \
    "$EXP_USAGE" "$POINT: every Usage row carries its service identity"
eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI',state:1}))")" \
    "$EXP_OUT" "$POINT: every completed request has one outcome"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "$POINT: balance invariant holds"
eq "$(m "print(db.ocs_sessions.countDocuments({imsi:'$IMSI',admission_count:{\$gt:0}}))")" \
    "0" "$POINT: no admission token remains"

stop_daemon && pass "$POINT: no daemon outlived the scenario" \
    || fail "$POINT: restarted daemon still runs"

echo ""
echo "multi-service crash $POINT ($SHAPE): passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
