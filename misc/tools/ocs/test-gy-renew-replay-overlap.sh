#!/bin/bash
# test-gy-renew-replay-overlap.sh — protocol-5 replay releases only its own
# completed renewal admission while another legal operation holds the session.
#
# A real two-service session is crashed at after-archive for UPDATE #1. After a
# cold restart, a second operation's exact renewal admission token (installed
# through the production admission API for UPDATE #2 on service 1002) is held
# on the same session. The test proves that replaying UPDATE #1 releases only
# its own token, that CCR-T remains blocked by operation #2, and that operation
# #2 then completes naturally through the real Diameter path, after which
# CCR-T closes and settles every reservation without touching a neighbour.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ "${OCS_TEST_OVERLAP_INNER:-}" != "1" ]; then
    out="${TMPDIR:-/tmp}/gy-renew-replay-overlap.out"
    env OCS_TEST_OVERLAP_INNER=1 OCS_TEST_DIAMETER_PEER=1 \
        OCS_TEST_USAGE_SCHEMA=service \
        OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash \
        OCS_TEST_FAULT_SHAPE=update \
        "$HERE/run-recon-isolated.sh" "$HERE/$(basename "$0")" > "$out" 2>&1
    rc=$?
    cat "$out"
    exit "$rc"
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
HARNESS="${OCS_RECON_HARNESS:-$BUILD_DIR/src/ocs/ocs-recon-harness}"
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"
IMSI="${OCS_TEST_OVERLAP_IMSI:-999000000005220}"
IMSI2="${OCS_TEST_OVERLAP_IMSI2:-999000000005221}"
SID="renew-replay-overlap;1"
SID2="neighbor-session;1"
LOG="$WORK/overlap-peer.log"
PASS=0; FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=overlap::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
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
    print('bal='+b.data_used+'/'+b.data_reserved+'/'+b.data_available+
        ' resv_active='+ar+' resv_settled='+sr+' alloc_committed='+al+
        ' outcomes_complete='+oc+'/'+oo.length+' usage='+u+
        ' session='+(s?s.state:'missing')+' admission='+((s&&s.admission_count)?s.admission_count:0)+
        ' admissions='+((s&&s.admissions)?Object.keys(s.admissions).length:0)+' archive='+a);
    "
}
neighbor_snap() {
    m "
    var b=db.ocs_balances.findOne({imsi:'$IMSI2'});
    var s=db.ocs_sessions.findOne({session_id:'$SID2'});
    var r=db.ocs_reservations.findOne({session_id:'$SID2'});
    print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+b.data_total+
        ' session='+s.state+' admission='+(s.admission_count||0)+
        ' resv='+r.state+'/'+r.reserved_octets+' resv_count='+
        db.ocs_reservations.countDocuments({session_id:'$SID2'}));
    "
}
admit_id() { # session service_key op fp
    python3 - "$1" "$2" "$3" "$4" <<'PY'
import hashlib,sys
s,h,o,f=sys.argv[1:5]
print(hashlib.sha256(("gy.renew-admit|%s|%s|%s|%s"%(s,h,o,f)).encode()).hexdigest()[:24])
PY
}
daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
proc_start() { awk '{print $22}' "/proc/$1/stat" 2>/dev/null || true; }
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

echo ""
echo "== G06 overlap: completed renewal token vs another in-flight operation =="
m "
    db.ocs_subscribers.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_balances.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_sessions.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_reservations.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_usage_records.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_gy_allocations.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_gy_request_outcomes.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_gy_operation_archive.deleteMany({imsi:{\$in:['$IMSI','$IMSI2']}});
    db.ocs_tariff_plans.deleteMany({plan_id:'overlap_plan'});
    var now='2026-12-23T08:00:00Z';
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'overlap_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'overlap_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[
          {rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
           service_identifier:NumberInt(1), unit:'octets',
           quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
           charging_type:'data_volume'},
          {rule_id:'r2', apn:'internet', rating_group:NumberInt(1002),
           service_identifier:NumberInt(1), unit:'octets',
           quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
           charging_type:'data_volume'}]});
    db.ocs_subscribers.insertOne({imsi:'$IMSI2', msisdn:'999000000001',
        status:'active', plan_id:'overlap_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI2',
        data_total:NumberLong('5000'), data_used:NumberLong('100'),
        data_reserved:NumberLong('500'), data_available:NumberLong('4400'),
        version:NumberInt(7), mutation_seq:NumberLong(9),
        gy_fence:{'333333333333333333333333':NumberLong(9)}});
    db.ocs_sessions.insertOne({session_id:'$SID2', imsi:'$IMSI2',
        apn:'internet', state:'active', interface_type:'gy',
        admission_count:NumberInt(0), admissions:{},
        created_at:now, updated_at:now});
    db.ocs_reservations.insertOne({_id:ObjectId('333333333333333333333333'),
        session_id:'$SID2', imsi:'$IMSI2', apn:'internet',
        service_key:'apn:696e7465726e6574|rg:1001|si:1',
        charging_type:'data_volume', grant_cc_request_type:'INITIAL',
        grant_cc_request_number:NumberInt(0), reserved_octets:NumberLong('500'),
        used_octets:NumberLong('0'), released_octets:NumberLong('0'),
        overuse_octets:NumberLong('0'), granted_octets:NumberLong('500'),
        result_code:NumberInt(2001), validity_time:NumberInt(300),
        final_unit:false, final_unit_action:NumberInt(0),
        rating_group:NumberLong(1001), service_identifier:NumberLong(1),
        rating_group_present:true, service_identifier_present:true,
        tariff_rule_id:'r1', state:'active', created_at:now, updated_at:now});
" >/dev/null 2>&1
NEIGHBOR_BEFORE="$(neighbor_snap)"

peer_run initial-two --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 --skip-terminate
eq "$PEER_RC" "0" "initial: two-service CCR-I completed"
eq "$(peer_result I)" "2001" "initial: CCA-I result 2001"
eq "$(snap)" "bal=0/2000/8000 resv_active=2 resv_settled=0 alloc_committed=2 outcomes_complete=1/1 usage=0 session=active admission=0 admissions=0 archive=0" \
    "initial: both service reservations active"

OLD_PIDS="$(daemon_pids | tr '\n' ' ')"
peer_run crash-a --skip-initial --skip-terminate --start-number 1 --mscc 1001:1:1000:400
[ "$PEER_RC" != "0" ] && pass "crash-a: UPDATE 1001 died with faulted daemon" \
    || fail "crash-a: UPDATE 1001 unexpectedly completed"
for _ in $(seq 1 100); do [ -s "$MARKER" ] && break; sleep 0.1; done
grep -q "point=after-archive" "$MARKER" 2>/dev/null && pass "crash-a: after-archive reached" \
    || fail "crash-a: after-archive marker missing"
eq "$(snap)" "bal=400/2000/7600 resv_active=2 resv_settled=1 alloc_committed=3 outcomes_complete=1/2 usage=0 session=active admission=1 admissions=1 archive=1" \
    "crash-a: service 1001 source settled/target active, admission A present"

IFS='|' read -r A_SERVICE A_OP A_FP <<< "$(m "var r=db.ocs_reservations.findOne({imsi:'$IMSI',settle_protocol:5,state:'settled'}); print(r.service_key+'|'+r.settle_operation_id+'|'+r.settle_usage_fingerprint);")"
A_ADMIT="$(admit_id "$SID" "$A_SERVICE" "$A_OP" "$A_FP")"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print((s.admissions||{})['$A_ADMIT']?1:0)")" "1" \
    "crash-a: admission key is the exact renewal token of operation A"

stop_daemon && pass "crash-a: faulted daemon process group gone" || fail "crash-a: daemon still running"
start_daemon && pass "restart: fresh daemon started on the same database" \
    || fail "restart: daemon did not become ready"
NEW_PIDS="$(daemon_pids | tr '\n' ' ')"
[ -n "$NEW_PIDS" ] && [ "$OLD_PIDS" != "$NEW_PIDS" ] && pass "restart: cold restart changed PID (old=$OLD_PIDS new=$NEW_PIDS)" \
    || fail "restart: PID did not change (old=$OLD_PIDS new=$NEW_PIDS)"

# Install the exact in-flight admission token of legal operation B (UPDATE #2
# on service 1002, used 200) through the production admission API. This is the
# durable state left after B passed its admission barrier; B itself will later
# complete through the real Diameter UPDATE request.
TOKEN_LINE="$("$HARNESS" renew-token "$IMSI" "$SID" internet 1002 1 2 2 200 0 0 2>&1 | grep '^TOKEN ' | tail -1)"
B_SERVICE="$(printf '%s\n' "$TOKEN_LINE" | sed -n 's/.*service_key=\([^ ]*\).*/\1/p')"
B_OP="$(printf '%s\n' "$TOKEN_LINE" | sed -n 's/.*mutation=\([^ ]*\).*/\1/p')"
B_FP="$(printf '%s\n' "$TOKEN_LINE" | sed -n 's/.*fp=\([^ ]*\).*/\1/p')"
B_ADMIT="$(admit_id "$SID" "$B_SERVICE" "$B_OP" "$B_FP")"
echo "  operation B token input: $TOKEN_LINE"
echo "  operation B admission token: $B_ADMIT"
ADMIT_OUT="$("$HARNESS" session-admit "$SID" "$B_ADMIT" 2>&1 | grep '^ADMIT ' | tail -1)"
echo "  $ADMIT_OUT"
printf '%s\n' "$ADMIT_OUT" | grep -q '^ADMIT rc=0 ' && pass "operation B admission installed through production API" \
    || fail "operation B admission installation failed: $ADMIT_OUT"
eq "$(snap)" "bal=400/2000/7600 resv_active=2 resv_settled=1 alloc_committed=3 outcomes_complete=1/2 usage=0 session=active admission=2 admissions=2 archive=1" \
    "operation B: same session now holds two admission tokens"

peer_run replay-a --skip-initial --skip-terminate --start-number 1 --mscc 1001:1:1000:400
eq "$PEER_RC" "0" "replay-a: completed UPDATE 1001 replayed"
eq "$(peer_result U)" "2001" "replay-a: CCA-U result 2001"
eq "$(peer_granted U)" "1000" "replay-a: CCA-U grant 1000"
eq "$(snap)" "bal=400/2000/7600 resv_active=2 resv_settled=1 alloc_committed=3 outcomes_complete=2/2 usage=1 session=active admission=1 admissions=1 archive=1" \
    "replay-a: only operation A token released; operation B token preserved"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print((s.admissions||{})['$B_ADMIT']?1:0)")" "1" \
    "replay-a: operation B exact token still installed"

peer_run t-blocked --skip-initial --terminate-used 0 --start-number 3
[ "$PEER_RC" != "0" ] && pass "t-blocked: CCR-T blocked while operation B holds admission" \
    || fail "t-blocked: CCR-T unexpectedly completed while B held"
eq "$(peer_result T)" "5012" "t-blocked: CCR-T returned unable-to-comply 5012"
eq "$(snap)" "bal=400/2000/7600 resv_active=2 resv_settled=1 alloc_committed=3 outcomes_complete=2/2 usage=1 session=active admission=1 admissions=1 archive=1" \
    "t-blocked: blocked termination changed no ledger/session state"

peer_run update-b --skip-initial --skip-terminate --start-number 2 --mscc 1002:1:1000:200
eq "$PEER_RC" "0" "update-b: legal operation B completed through real Diameter path"
eq "$(peer_result U)" "2001" "update-b: CCA-U result 2001"
eq "$(peer_granted U)" "1000" "update-b: CCA-U grant 1000"
eq "$(snap)" "bal=600/2000/7400 resv_active=2 resv_settled=2 alloc_committed=4 outcomes_complete=3/3 usage=2 session=active admission=0 admissions=0 archive=2" \
    "update-b: B naturally released its own token without overwrite"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print((s.admissions||{})['$B_ADMIT']?1:0)")" "0" \
    "update-b: operation B exact admission token retired"

peer_run terminate --skip-initial --terminate-used 0 --start-number 3
eq "$PEER_RC" "0" "terminate: CCR-T completed after all admissions retired"
eq "$(peer_result T)" "2001" "terminate: CCA-T result 2001"
eq "$(snap)" "bal=600/0/9400 resv_active=0 resv_settled=4 alloc_committed=4 outcomes_complete=4/4 usage=3 session=closed admission=0 admissions=0 archive=4" \
    "terminate: all reservations settled, no active tail, session closed"
eq "$(neighbor_snap)" "$NEIGHBOR_BEFORE" \
    "neighbor subscriber/session untouched by the whole overlap scenario"

peer_run terminate-again --skip-initial --terminate-used 0 --start-number 3
eq "$PEER_RC" "0" "terminate-again: repeated CCR-T completed"
eq "$(peer_result T)" "2001" "terminate-again: CCA-T result 2001"
eq "$(snap)" "bal=600/0/9400 resv_active=0 resv_settled=4 alloc_committed=4 outcomes_complete=4/4 usage=3 session=closed admission=0 admissions=0 archive=4" \
    "terminate-again: idempotent close, no reopening/reservation"

echo ""
echo "renew-replay-overlap: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
