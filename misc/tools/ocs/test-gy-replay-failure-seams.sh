#!/bin/bash
# test-gy-replay-failure-seams.sh — reversible failure/uncertainty and second
# cleanup-boundary exit around completed-renewal admission retirement.
#
# Cases (each a fresh isolated daemon/DB):
#   fail-before-release  temporary failure immediately before admission release
#   fail-after-release   admission release already durable, reply uncertain
#   crash-cleanup        second process exit inside fence retirement (after-archive)
# In every case no outcome is marked complete while recovery is pending, retry
# after the fault clears completes the exact UPDATE replay, and normal CCR-T
# then settles the tail to 400/0/9600.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ "${OCS_TEST_SEAM_INNER:-}" != "1" ]; then
    CASES="${OCS_TEST_SEAM_CASES:-fail-before-release fail-after-release crash-cleanup}"
    FAILED=0
    for name in $CASES; do
        echo "::group::renew replay seam $name"
        out="${TMPDIR:-/tmp}/gy-replay-seam-$name.out"
        env OCS_TEST_SEAM_INNER=1 OCS_TEST_DIAMETER_PEER=1 \
            OCS_TEST_SEAM_CASE="$name" \
            OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash \
            OCS_TEST_FAULT_SHAPE=update \
            "$HERE/run-recon-isolated.sh" "$HERE/$(basename "$0")" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'replay-seams: passed=' "$out" && \
           ! grep -q 'replay-seams:.*failed=[1-9]' "$out"; then
            echo "PASS  seam $name"
        else
            echo "FAIL  seam $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "replay-seams: cases=$(echo $CASES | wc -w) failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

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
SEAM_MARKER="$WORK/seam.marker"
SEAM_RELEASE="$WORK/seam.release"
CASE="${OCS_TEST_SEAM_CASE:-fail-before-release}"
IMSI="${OCS_TEST_SEAM_IMSI:-999000000005230}"
SID="renew-replay-seam;1"
LOG="$WORK/seam-peer.log"
PASS=0; FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=replay-seam::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }
peer_run() { # name args...
    local name="$1"; shift
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" "$@" 2>&1)"
    PEER_RC=$?
    {
        echo "--- peer $name rc=$PEER_RC ---"
        printf '%s\n' "$PEER_OUT"
    } >> "$LOG"
    echo "  peer $name rc=$PEER_RC $(printf '%s\n' "$PEER_OUT" | awk '$1=="RESULT"{print $2" "$3" "$4}' | tr '\n' ' ')"
}
peer_result() { printf '%s\n' "$PEER_OUT" | awk -v s="$1" '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}'; }
peer_granted() { printf '%s\n' "$PEER_OUT" | awk -v s="$1" '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}'; }
snap() {
    m "
    var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    var r=db.ocs_reservations.find({imsi:'$IMSI'}).toArray();
    var ar=0,sr=0; r.forEach(function(x){if(x.state==='active')ar++; if(x.state==='settled')sr++;});
    var al=db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'});
    var oo=db.ocs_gy_request_outcomes.find({imsi:'$IMSI'}).toArray();
    var oc=0; oo.forEach(function(x){if(x.state===1)oc++;});
    var u=db.ocs_usage_records.countDocuments({imsi:'$IMSI'});
    var s=db.ocs_sessions.findOne({session_id:'$SID'});
    var a=db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'});
    var f=(b.gy_fence?Object.keys(b.gy_fence).length:0);
    var rcpt=(b.gy_receipts?Object.keys(b.gy_receipts).length:0);
    print('bal='+b.data_used+'/'+b.data_reserved+'/'+b.data_available+
        ' resv_active='+ar+' resv_settled='+sr+' alloc_committed='+al+
        ' outcomes_complete='+oc+'/'+oo.length+' usage='+u+
        ' session='+(s?s.state:'missing')+' admission='+((s&&s.admission_count)?s.admission_count:0)+
        ' admissions='+((s&&s.admissions)?Object.keys(s.admissions).length:0)+
        ' archive='+a+' fence='+f+' receipts='+rcpt);
    "
}
daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon() {
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 60); do [ -z "$(daemon_pids)" ] && return 0; sleep 0.1; done
    return 1
}
start_daemon() {
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE -u OCS_TEST_FAULT_TIMEOUT \
             -u OCS_TEST_FAULT_REPEAT "$@" "$OCSD" -c "$YAML" \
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
        db.ocs_tariff_plans.deleteMany({plan_id:'seam_plan'});
        db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
            status:'active', plan_id:'seam_plan'});
        db.ocs_balances.insertOne({imsi:'$IMSI',
            data_total:NumberLong('10000'), data_used:NumberLong(0),
            data_reserved:NumberLong(0), data_available:NumberLong('10000'),
            version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'seam_plan',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
                charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

echo ""
echo "== G07 replay seam case=$CASE =="
seed
peer_run initial --requested 1000 --skip-terminate
eq "$PEER_RC" "0" "initial: CCR-I completed"
peer_run crash-init --skip-initial --update-used 400 --skip-terminate --start-number 1
[ "$PEER_RC" != "0" ] && pass "crash-init: UPDATE died with faulted daemon" \
    || fail "crash-init: UPDATE unexpectedly completed"
for _ in $(seq 1 100); do [ -s "$MARKER" ] && break; sleep 0.1; done
grep -q "point=after-archive" "$MARKER" 2>/dev/null && pass "crash-init: after-archive reached" \
    || fail "crash-init: after-archive marker missing"
eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=1/2 usage=0 session=active admission=1 admissions=1 archive=1 fence=1 receipts=0" \
    "crash-init: source settled/target active, admission and hot fence pending"
stop_daemon && pass "crash-init: faulted daemon gone" || fail "crash-init: daemon still running"

rm -f "$SEAM_MARKER" "$SEAM_RELEASE"
if [ "$CASE" = "crash-cleanup" ]; then
    start_daemon OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash \
        OCS_TEST_FAULT_MARKER="$SEAM_MARKER" \
        && pass "seam: daemon restarted with second after-archive crash armed" \
        || fail "seam: daemon failed to start with second crash armed"
else
    if [ "$CASE" = "fail-before-release" ]; then
        SEAM_POINT="renew-replay-before-admission-release"
    else
        SEAM_POINT="renew-replay-after-admission-release"
    fi
    start_daemon OCS_TEST_FAULT_POINT="$SEAM_POINT" OCS_TEST_FAULT_ACTION=fail \
        OCS_TEST_FAULT_MARKER="$SEAM_MARKER" OCS_TEST_FAULT_REPEAT=1 \
        && pass "seam: daemon restarted with $SEAM_POINT temporary failure armed" \
        || fail "seam: daemon failed to start with failure seam armed"
fi

peer_run recover-seam --skip-initial --update-used 400 --skip-terminate --start-number 1
[ "$PEER_RC" != "0" ] && pass "seam: first retry did not report durable success" \
    || fail "seam: first retry unexpectedly succeeded (rc=$PEER_RC)"
if [ "$CASE" = "crash-cleanup" ]; then
    for _ in $(seq 1 100); do
        [ -s "$SEAM_MARKER" ] && break
        sleep 0.1
    done
    grep -q "point=after-archive" "$SEAM_MARKER" 2>/dev/null \
        && pass "seam: second process exit reached after-archive boundary" \
        || fail "seam: second after-archive marker missing"
    [ -z "$(daemon_pids)" ] && pass "seam: daemon exited at cleanup boundary" \
        || fail "seam: daemon still alive after second crash"
    eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=1/2 usage=0 session=active admission=1 admissions=1 archive=1 fence=1 receipts=0" \
        "seam: second crash stayed pending, token/outcome/usage not falsely advanced"
else
    grep -q "point=$SEAM_POINT" "$SEAM_MARKER" 2>/dev/null \
        && pass "seam: temporary failure point reached" \
        || fail "seam: failure marker missing ($(cat "$SEAM_MARKER" 2>/dev/null | tr '\n' ' '))"
    if [ "$CASE" = "fail-before-release" ]; then
        eq "$(peer_result U)" "5012" "seam: temporary failure answered incomplete (not durable 2001)"
        eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=1/2 usage=0 session=active admission=1 admissions=1 archive=1 fence=0 receipts=0" \
            "seam: pre-release failure kept token/outcome/usage pending after source fence cleanup"
    else
        eq "$(peer_result U)" "5012" "seam: post-release uncertainty answered incomplete (not durable 2001)"
        eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=1/2 usage=0 session=active admission=0 admissions=0 archive=1 fence=0 receipts=0" \
            "seam: post-release uncertainty kept outcome pending while token/fence cleanup was durable"
    fi
    stop_daemon && pass "seam: daemon stopped cleanly after failure case" \
        || fail "seam: daemon still running after failure case"
fi

start_daemon && pass "recover: fresh normal daemon started on same database" \
    || fail "recover: daemon did not become ready after fault cleared"
peer_run recover-u --skip-initial --update-used 400 --skip-terminate --start-number 1
eq "$PEER_RC" "0" "recover-u: replay completed after fault cleared"
eq "$(peer_result U)" "2001" "recover-u: CCA-U result 2001"
eq "$(peer_granted U)" "1000" "recover-u: CCA-U grant 1000"
eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=2/2 usage=1 session=active admission=0 admissions=0 archive=1 fence=0 receipts=0" \
    "recover-u: exact replay completed and retired admission/fence once"

peer_run recovery-t --skip-initial --terminate-used 0 --start-number 2
eq "$PEER_RC" "0" "recovery-t: CCR-T completed"
eq "$(peer_result T)" "2001" "recovery-t: CCA-T result 2001"
eq "$(snap)" "bal=400/0/9600 resv_active=0 resv_settled=2 alloc_committed=2 outcomes_complete=3/3 usage=2 session=closed admission=0 admissions=0 archive=2 fence=0 receipts=0" \
    "recovery-t: final 400/0/9600 with all reservations settled and session closed"

echo ""
echo "replay-seams: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
