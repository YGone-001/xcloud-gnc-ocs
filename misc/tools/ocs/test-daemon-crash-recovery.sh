#!/bin/bash
# test-daemon-crash-recovery.sh — actual daemon crash at one durable boundary.
#
# The isolated daemon is started with OCS_TEST_FAULT_POINT=<boundary>; the
# request reaches that boundary, the daemon dies with the durable state written
# so far (no shutdown path), the test inspects that state, restarts a fresh
# daemon on the same disposable database and retransmits the same request. The
# financial effect must happen exactly once.
#
# Invoked through the matrix runner:
#   OCS_TEST_FAULT_POINT=after-alloc-balance \
#     ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-daemon-crash-recovery.sh
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 "$HERE/run-recon-isolated.sh" "$0" "$@"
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
SHAPE="${OCS_TEST_FAULT_SHAPE:-initial}"
IMSI="${OCS_TEST_FAULT_IMSI:-999000000005100}"
SID="crash-${POINT};1"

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
        printf '::error title=daemon-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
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

result_of() { # step -> result code from the RESULT line
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}'
}
granted_of() { # step -> granted units
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}'
}

seed() { # total grant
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
        db.ocs_tariff_plans.deleteMany({plan_id:'crash_plan'});
        db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
            status:'active', plan_id:'crash_plan'});
        db.ocs_balances.insertOne({imsi:'$IMSI',
            data_total:NumberLong('$1'), data_used:NumberLong(0),
            data_reserved:NumberLong(0), data_available:NumberLong('$1'),
            version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'crash_plan',
            quota_per_grant:NumberLong('$2'), validity_time:NumberInt(300),
            rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('$2'), validity_time:NumberInt(300),
                charging_type:'data_volume'}]});
    " >/dev/null 2>&1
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

start_daemon() { # extra env assignments...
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

echo ""
echo "== $POINT ($SHAPE) =="
seed 10000 1000

if [ "$SHAPE" = "update" ]; then
    peer_run baseline "$SID" --requested 1000 --skip-terminate
    eq "$(result_of I)" "2001" "$POINT: baseline CCR-I authorised"
    eq "$(balance_line)" "0 1000 9000" "$POINT: baseline reservation active"
fi

# The request that must reach the failpoint.
if [ "$SHAPE" = "update" ]; then
    peer_run crash "$SID" --skip-initial --update-used 400 --skip-terminate \
        --start-number 1
else
    peer_run crash "$SID" --requested 1000 --skip-terminate
fi
[ "$PEER_RC" != "0" ] && pass "$POINT: request died with the daemon" \
    || fail "$POINT: request unexpectedly completed (peer rc=$PEER_RC)"

for _ in $(seq 1 100); do
    [ -s "$MARKER" ] && break
    sleep 0.1
done
if grep -q "point=$POINT" "$MARKER" 2>/dev/null; then
    pass "$POINT: failpoint reached"
else
    fail "$POINT: failpoint marker missing ($(cat "$MARKER" 2>/dev/null | tr '\n' ' '))"
fi

stop_daemon && pass "$POINT: crashed daemon is gone" \
    || fail "$POINT: a daemon still runs after the injected crash"

echo "  interrupted state: balance=$(balance_line) \
resv=$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))") \
alloc=$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI'}))") \
outcome=$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")"

start_daemon && pass "$POINT: a fresh daemon started on the same database" \
    || fail "$POINT: restarted daemon did not become ready"

# Retransmit the same request after recovery, then close the session.
if [ "$SHAPE" = "update" ]; then
    peer_run recover "$SID" --skip-initial --update-used 400 --terminate-used 0 \
        --start-number 1
else
    peer_run recover "$SID" --requested 1000 --terminate-used 400
fi
eq "$PEER_RC" "0" "$POINT: retransmission completed"
if [ "$SHAPE" = "update" ]; then
    eq "$(result_of U)" "2001" "$POINT: recovered CCR-U answered 2001"
else
    eq "$(result_of I)" "2001" "$POINT: recovered CCR-I answered 2001"
    eq "$(granted_of I)" "1000" "$POINT: recovered grant is the committed amount"
fi

eq "$(balance_line)" "400 0 9600" "$POINT: exactly one 400-octet debit, quota released"
# Initial shape grants once (CCR-I). Update shape grants twice: the baseline
# CCR-I and the recovered CCR-U, which legitimately reserves new quota.
EXPECT_RESV=1
EXPECT_ALLOC=1
if [ "$SHAPE" = "update" ]; then
    EXPECT_RESV=2
    EXPECT_ALLOC=2
fi
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))")" "$EXPECT_RESV" \
    "$POINT: one reservation per committed grant"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'settled'}))")" \
    "$EXPECT_RESV" "$POINT: every reservation is settled"
eq "$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'}))")" \
    "$EXPECT_ALLOC" "$POINT: one committed allocation intent per grant"
# Initial shape: CCR-I and CCR-T outcomes. Update shape: CCR-I, CCR-U, CCR-T.
EXPECT_OUTCOMES=2
EXPECT_USAGE=1
if [ "$SHAPE" = "update" ]; then
    EXPECT_OUTCOMES=3
    EXPECT_USAGE=2
fi
eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI',state:{\$gte:1}}))")" \
    "$EXPECT_OUTCOMES" "$POINT: every request has one completed outcome"
eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")" \
    "$EXPECT_OUTCOMES" "$POINT: no extra outcome documents"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "$EXPECT_USAGE" \
    "$POINT: usage records written exactly once per request"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "$POINT: balance invariant holds"

stop_daemon && pass "$POINT: no daemon outlived the scenario" \
    || fail "$POINT: restarted daemon still runs"

echo ""
echo "crash recovery $POINT: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
