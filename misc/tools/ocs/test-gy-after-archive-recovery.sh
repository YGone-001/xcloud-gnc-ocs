#!/bin/bash
# test-gy-after-archive-recovery.sh — protocol-5 UPDATE recovery after the
# source settlement was archived but its renewal admission was not released.
#
# Observes CCR-U replay and CCR-T separately (unlike the original crash matrix
# which sends both in one peer process), proves a real PID/start-time change on
# cold restart, checks the exact durable ledger/token/outcome stages, and keeps
# the no-fault control in the same isolated fixture.
set -uo pipefail

if [ "${OCS_TEST_AFTER_ARCHIVE_INNER:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    CASES="${OCS_TEST_AFTER_ARCHIVE_CASES:-control crash-1 crash-2 crash-3}"
    FAILED=0
    for name in $CASES; do
        echo "::group::gy after-archive recovery $name"
        out="${TMPDIR:-/tmp}/gy-after-archive-$name.out"
        case_env=""
        if [ "$name" != "control" ]; then
            case_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SHAPE=update"
        fi
        env OCS_TEST_AFTER_ARCHIVE_INNER=1 OCS_TEST_AFTER_ARCHIVE_CASE="$name" \
            OCS_TEST_DIAMETER_PEER=1 $case_env \
            "$HERE/run-recon-isolated.sh" "$HERE/$(basename "$0")" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'gy-after-archive: passed=' "$out" && \
           ! grep -q 'gy-after-archive:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "gy-after-archive: cases=$(echo $CASES | wc -w) failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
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
CASE="${OCS_TEST_AFTER_ARCHIVE_CASE:-control}"
IMSI="${OCS_TEST_AFTER_ARCHIVE_IMSI:-999000000005150}"
SID="after-archive-recovery;1"
LOG="$WORK/gy-after-archive-peer.log"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=gy-after-archive::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }
peer_run() { # name args...
    local name="$1"; shift
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" "$@" 2>&1)"
    PEER_RC=$?
    {
        echo "--- peer $name rc=$PEER_RC ---"
        printf '%s\n' "$PEER_OUT"
    } >> "$LOG"
    echo "  peer $name rc=$PEER_RC $(printf '%s\n' "$PEER_OUT" | awk '$1=="RESULT"{print $2" "$3" "$4}' | tr '\n' ' ')"
}
peer_result() { # step
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}'
}
peer_granted() { # step
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}'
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
        db.ocs_tariff_plans.deleteMany({plan_id:'crash_plan'});
        db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
            status:'active', plan_id:'crash_plan'});
        db.ocs_balances.insertOne({imsi:'$IMSI',
            data_total:NumberLong('10000'), data_used:NumberLong(0),
            data_reserved:NumberLong(0), data_available:NumberLong('10000'),
            version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'crash_plan',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
                charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+b.data_available.toString());"
}

snap() {
    m "
    var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    var r=db.ocs_reservations.find({imsi:'$IMSI'}).toArray();
    var ar=0,sr=0;
    r.forEach(function(x){if(x.state==='active')ar++; if(x.state==='settled')sr++;});
    var al=db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'});
    var oo=db.ocs_gy_request_outcomes.find({imsi:'$IMSI'}).toArray();
    var oc=0; oo.forEach(function(x){if(x.state===1)oc++;});
    var u=db.ocs_usage_records.countDocuments({imsi:'$IMSI'});
    var s=db.ocs_sessions.findOne({session_id:'$SID'});
    var ad=(s&&s.admission_count)?s.admission_count:0;
    var adkeys=(s&&s.admissions)?Object.keys(s.admissions).length:0;
    var a=db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'});
    print('bal='+b.data_used+'/'+b.data_reserved+'/'+b.data_available+
        ' resv_active='+ar+' resv_settled='+sr+' alloc_committed='+al+
        ' outcomes_complete='+oc+'/'+oo.length+' usage='+u+
        ' session='+(s?s.state:'missing')+' admission='+ad+
        ' admissions='+adkeys+' archive='+a);
    "
}

detail() {
    m "
    var s=db.ocs_sessions.findOne({session_id:'$SID'});
    print('SESSION '+JSON.stringify(s?{state:s.state,admission_count:s.admission_count,admissions:s.admissions}:null));
    db.ocs_reservations.find({imsi:'$IMSI'}).sort({created_at:1}).forEach(function(r){
        print('RESV '+r._id+' type='+r.grant_cc_request_type+' num='+r.grant_cc_request_number+
            ' state='+r.state+' settle_state='+r.settle_state+
            ' protocol='+r.settle_protocol+' op='+r.settle_operation_id+
            ' reserved='+r.reserved_octets+' granted='+r.granted_octets+
            ' carried='+r.carried_octets+' target='+r.renew_target_reservation_id+
            ' source='+r.renew_source_reservation_id);
    });
    db.ocs_gy_request_outcomes.find({imsi:'$IMSI'}).sort({created_at:1}).forEach(function(o){
        print('OUTCOME type='+o.cc_request_type+' num='+o.cc_request_number+
            ' state='+o.state+' result='+o.cca_result+' groups='+o.groups.length);
    });
    db.ocs_gy_operation_archive.find({imsi:'$IMSI'}).forEach(function(a){
        print('ARCHIVE id='+a._id+' kind='+a.kind+' fence='+a.fence+' terminal='+a.terminal_state);
    });
    "
}

daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
proc_start() { awk '{print $22}' "/proc/$1/stat" 2>/dev/null || true; }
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
             -u OCS_TEST_FAULT_RELEASE "$OCSD" -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}

echo ""
echo "== gy after-archive recovery case=$CASE =="
seed

peer_run initial --requested 1000 --skip-terminate
eq "$PEER_RC" "0" "control/initial: CCR-I completed"
eq "$(peer_result I)" "2001" "control/initial: CCA-I result 2001"
eq "$(peer_granted I)" "1000" "control/initial: grant 1000"
eq "$(snap)" "bal=0/1000/9000 resv_active=1 resv_settled=0 alloc_committed=1 outcomes_complete=1/1 usage=0 session=active admission=0 admissions=0 archive=0" \
    "control/initial: frozen starting state"

if [ "$CASE" = "control" ]; then
    peer_run update --skip-initial --update-used 400 --skip-terminate --start-number 1
    eq "$PEER_RC" "0" "control/update: CCR-U completed"
    eq "$(peer_result U)" "2001" "control/update: CCA-U result 2001"
    eq "$(peer_granted U)" "1000" "control/update: granted next grant 1000"
    eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=2/2 usage=1 session=active admission=0 admissions=0 archive=1" \
        "control/update: renewal settled source, target active, admission released"
    echo "  detail after control update:"
    detail | sed 's/^/    /'

    peer_run update-replay --skip-initial --update-used 400 --skip-terminate --start-number 1
    eq "$PEER_RC" "0" "control/update-replay: repeated CCR-U completed"
    eq "$(peer_result U)" "2001" "control/update-replay: CCA-U result 2001"
    eq "$(peer_granted U)" "1000" "control/update-replay: same grant 1000"
    eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=2/2 usage=1 session=active admission=0 admissions=0 archive=1" \
        "control/update-replay: idempotent, no extra debit/grant"
else
    OLD_PIDS="$(daemon_pids | tr '\n' ' ')"
    OLD_START=""
    for p in $OLD_PIDS; do OLD_START="$OLD_START$p:$(proc_start "$p") "; done
    peer_run crash-update --skip-initial --update-used 400 --skip-terminate --start-number 1
    [ "$PEER_RC" != "0" ] && pass "crash: CCR-U died with the faulted daemon" \
        || fail "crash: CCR-U unexpectedly completed (peer rc=$PEER_RC)"
    for _ in $(seq 1 100); do
        [ -s "$MARKER" ] && break
        sleep 0.1
    done
    if grep -q "point=after-archive" "$MARKER" 2>/dev/null; then
        pass "crash: failpoint after-archive reached"
    else
        fail "crash: failpoint marker missing ($(cat "$MARKER" 2>/dev/null | tr '\n' ' '))"
    fi
    echo "  crash state: $(snap)"
    detail | sed 's/^/    /'
    eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=1/2 usage=0 session=active admission=1 admissions=1 archive=1" \
        "crash/after-archive: durable source settled/target active, outcome pending, renewal admission still owned"
    stop_daemon && pass "crash: faulted daemon process group is gone" \
        || fail "crash: a daemon still runs after the injected crash"
    start_daemon && pass "crash: fresh daemon started on the same database" \
        || fail "crash: restarted daemon did not become ready"
    NEW_PIDS="$(daemon_pids | tr '\n' ' ')"
    NEW_START=""
    for p in $NEW_PIDS; do NEW_START="$NEW_START$p:$(proc_start "$p") "; done
    if [ -n "$NEW_PIDS" ] && [ "$OLD_PIDS" != "$NEW_PIDS" ] && [ "$OLD_START" != "$NEW_START" ]; then
        pass "crash: cold restart changed PID and start identity (old=$OLD_PIDS new=$NEW_PIDS)"
    else
        fail "crash: PID/start identity did not change on restart (old=$OLD_PIDS/$OLD_START new=$NEW_PIDS/$NEW_START)"
    fi
fi

# Replay the exact same CCR-U after the cold restart (or after normal U in the
# control case). Then repeat once more to prove replay equality.
peer_run recover-u --skip-initial --update-used 400 --skip-terminate --start-number 1
eq "$PEER_RC" "0" "recover-u: repeated CCR-U completed"
eq "$(peer_result U)" "2001" "recover-u: CCA-U result 2001"
eq "$(peer_granted U)" "1000" "recover-u: CCA-U advertises committed grant 1000"
echo "  after recover-u: $(snap)"
detail | sed 's/^/    /'
eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=2/2 usage=1 session=active admission=0 admissions=0 archive=1" \
    "recover-u: exact U replay settled, admission released, one debit/grant/usage"

peer_run recover-u-again --skip-initial --update-used 400 --skip-terminate --start-number 1
eq "$PEER_RC" "0" "recover-u-again: repeated CCR-U completed"
eq "$(peer_result U)" "2001" "recover-u-again: CCA-U result 2001"
eq "$(peer_granted U)" "1000" "recover-u-again: same grant 1000"
eq "$(snap)" "bal=400/1000/8600 resv_active=1 resv_settled=1 alloc_committed=2 outcomes_complete=2/2 usage=1 session=active admission=0 admissions=0 archive=1" \
    "recover-u-again: replay equal, zero extra debit/grant/usage"

# Now send CCR-T separately and verify it reaches the daemon, settles the
# active renewal target, releases tail quota and closes the session.
peer_run terminate --skip-initial --terminate-used 0 --start-number 2
eq "$PEER_RC" "0" "terminate: CCR-T completed"
eq "$(peer_result T)" "2001" "terminate: CCA-T result 2001"
echo "  after terminate: $(snap)"
detail | sed 's/^/    /'
eq "$(snap)" "bal=400/0/9600 resv_active=0 resv_settled=2 alloc_committed=2 outcomes_complete=3/3 usage=2 session=closed admission=0 admissions=0 archive=2" \
    "terminate: final 400/0/9600, two settled reservations, three outcomes, two usages, session closed"

peer_run terminate-again --skip-initial --terminate-used 0 --start-number 2
eq "$PEER_RC" "0" "terminate-again: repeated CCR-T completed"
eq "$(peer_result T)" "2001" "terminate-again: CCA-T result 2001"
eq "$(snap)" "bal=400/0/9600 resv_active=0 resv_settled=2 alloc_committed=2 outcomes_complete=3/3 usage=2 session=closed admission=0 admissions=0 archive=2" \
    "terminate-again: idempotent close, no reopening/reservation"

echo ""
echo "gy-after-archive: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
