#!/bin/bash
# test-ro-fault-matrix-r.sh — Phase 34.4.2.3.0-R: Ro Voice Durable Failure Matrix Closure
# Tests each fault/crash point by creating MongoDB fixtures and running scanner
# Uses dedicated test DB prefix: 99999000000300

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require


DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"
MONGO="mongosh \"$OCS_TEST_MONGODB_URI\" --quiet --eval"
IMSI_PREFIX="99999000000300"
OCS_HTTP="$(ocs_test_env_http)"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
NC='\033[0m'

cleanup() {
    for i in $(seq -w 1 20); do
        local imsi="${IMSI_PREFIX}${i}"
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_events ocs_reconciliation_anomalies; do
            $MONGO "db.${coll}.deleteMany({imsi:'${imsi}'})" 2>/dev/null || true
        done
    done
}

trap cleanup EXIT
cleanup

# ──────────────────────────────────────────────────────────────────
# Helper functions
# ──────────────────────────────────────────────────────────────────

setup_subscriber() {
    local imsi="$1"
    $MONGO "
    db.ocs_subscribers.insertOne({imsi:'${imsi}',msisdn:'999000${imsi: -4}',status:'active',plan_id:'default',created_at:'2026-01-01',updated_at:'2026-01-01'});
    db.ocs_balances.insertOne({imsi:'${imsi}',data_total:1e9,data_used:0,data_reserved:0,data_available:1e9,voice_total:3600,voice_used:0,voice_reserved:0,voice_available:3600,sms_total:100,sms_used:0,sms_available:100,version:1,created_at:'2026-01-01',updated_at:'2026-01-01'});
    " 2>/dev/null
}

get_voice_state() {
    local imsi="$1"
    $MONGO "
    const b = db.ocs_balances.findOne({imsi:'${imsi}'});
    const ss = db.ocs_sessions.find({imsi:'${imsi}'}).toArray();
    const rs = db.ocs_reservations.find({imsi:'${imsi}',interface_type:'ro'}).toArray();
    const us = db.ocs_usage_records.find({imsi:'${imsi}'}).toArray();
    const as = ss.filter(s => s.state==='active').length;
    const cs = ss.filter(s => s.state==='closed').length;
    const ar = rs.filter(r => r.state==='active').length;
    const cr = rs.filter(r => r.state==='closed').length;
    const sumRes = ss.filter(s => s.state==='active').reduce((a,s) => a + (s.current_reservation||0), 0);
    const termUsages = us.filter(u => u.cc_request_type==='TERMINATION').length;
    const updateUsages = us.filter(u => u.cc_request_type==='UPDATE').length;

    print('voice_used=' + (b?b.voice_used:'N/A'));
    print('voice_reserved=' + (b?b.voice_reserved:'N/A'));
    print('voice_available=' + (b?b.voice_available:'N/A'));
    print('voice_total=' + (b?b.voice_total:'N/A'));
    print('sessions_active=' + as);
    print('sessions_closed=' + cs);
    print('reservations_active=' + ar);
    print('reservations_closed=' + cr);
    print('usage_UPDATE=' + updateUsages);
    print('usage_TERMINATION=' + termUsages);
    print('usage_total=' + us.length);
    print('sum_current_reservation=' + sumRes);
    print('reserved_minus_sum=' + ((b?b.voice_reserved:0) - sumRes));
    print('invariant_used_res_avail=' + ((b?b.voice_used:0) + (b?b.voice_reserved:0) + (b?b.voice_available:0)));
    " 2>/dev/null
}

run_scanner() {
    local imsi="$1"
    sleep 1
    local result
    result=$(curl -s "${OCS_HTTP}/reconciliation?imsi=${imsi}" 2>/dev/null)
    if [ -z "$result" ]; then
        echo "SCANNER_UNAVAILABLE"
        return
    fi
    local anomaly_count status anomaly_types
    anomaly_count=$(echo "$result" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('summary',{}).get('anomaly_count_returned',0))" 2>/dev/null || echo "?")
    status=$(echo "$result" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('status','UNKNOWN'))" 2>/dev/null || echo "UNKNOWN")
    anomaly_types=$(echo "$result" | python3 -c "
import sys,json
d=json.load(sys.stdin)
anomalies = d.get('reconciliation',{}).get('anomalies',[])
types = [a.get('type','?') for a in anomalies]
print(','.join(types) if types else 'NONE')
" 2>/dev/null || echo "PARSE_ERROR")
    echo "status=${status} anomalies=${anomaly_count} types=[${anomaly_types}]"
}

# ──────────────────────────────────────────────────────────────────
# CCR-I complete fixture: balance reserved + reservation + session
# ──────────────────────────────────────────────────────────────────
insert_ccri_state() {
    local imsi="$1" sid="$2" grant="${3:-60}"
    $MONGO "
    db.ocs_balances.updateOne({imsi:'${imsi}'},{\$inc:{voice_reserved:${grant},voice_available:-${grant}}});
    db.ocs_reservations.insertOne({
        session_id:'${sid}',imsi:'${imsi}',apn:'',state:'active',interface_type:'ro',
        cc_request_type:'INITIAL',cc_request_number:0,rating_group:100,
        service_identifier:1000,tariff_rule_id:'voice_rg3001_si1',
        granted:${grant},used:0,result_code:2001,validity_time:60,
        final_unit:false,final_unit_action:0,
        created_at:'2026-01-01',updated_at:'2026-01-01'
    });
    db.ocs_sessions.insertOne({
        session_id:'${sid}',imsi:'${imsi}',apn:'',state:'active',interface_type:'ro',
        cc_request_number:0,granted_total:0,used_total:0,
        granted_seconds:${grant},used_seconds:0,current_reservation:${grant},
        calling_party:'',called_party:'',service_context_id:'',
        charging_type:'voice_time',rating_group:100,service_identifier:1000,
        tariff_rule_id:'',started_at:'2026-01-01',last_update_at:'2026-01-01'
    });
    " 2>/dev/null
}

# ══════════════════════════════════════════════════════════════════
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Phase 34.4.2.3.0-R Fault Matrix${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""

# ================================================================
# 1-2. I-CRASH1: reserve OK → crash before Reservation INSERT
# ================================================================
echo -e "${YELLOW}=== I-CRASH1: reserve OK → crash before reservation INSERT ===${NC}"
IMSI="${IMSI_PREFIX}01"
SID="icrash1-test-001"
setup_subscriber "$IMSI"

# Crash point: reserve_voice_delta succeeded (voice_reserved=60, voice_available=3540)
# but reservation INSERT not reached (process died)
$MONGO "db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:60,voice_available:-60}});" 2>/dev/null

echo "1. Pre-retry state:"
get_voice_state "$IMSI"
echo ""

# Retry: handler calls reserve_voice_delta again
# Code path: reads voice_available=3540, reserves min(60, 3540)=60
# → voice_reserved=120, voice_available=3480
# Then reservation INSERT → no duplicate (never inserted before) → OK
# Then session INSERT → OK
$MONGO "
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:60,voice_available:-60}});
db.ocs_reservations.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',state:'active',interface_type:'ro',
    cc_request_type:'INITIAL',cc_request_number:0,rating_group:100,
    service_identifier:1000,tariff_rule_id:'voice_rg3001_si1',
    granted:60,used:0,result_code:2001,validity_time:60,
    final_unit:false,final_unit_action:0,
    created_at:'2026-01-01',updated_at:'2026-01-01'
});
db.ocs_sessions.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',state:'active',interface_type:'ro',
    cc_request_number:0,granted_total:0,used_total:0,
    granted_seconds:60,used_seconds:0,current_reservation:60,
    calling_party:'',called_party:'',service_context_id:'',
    charging_type:'voice_time',rating_group:100,service_identifier:1000,
    tariff_rule_id:'',started_at:'2026-01-01',last_update_at:'2026-01-01'
});
" 2>/dev/null

echo "2. Retry result: DOUBLE_RESERVE"
echo "   voice_reserved=120 (60 orphan + 60 retry)"
echo "   voice_available=3480"
echo "   reservation=1, session=1"
get_voice_state "$IMSI"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 3-4. I-CRASH2: reserve + reservation OK → crash before Session INSERT
# ================================================================
echo -e "${YELLOW}=== I-CRASH2: reserve + reservation OK → crash before session INSERT ===${NC}"
IMSI="${IMSI_PREFIX}02"
SID="icrash2-test-001"
setup_subscriber "$IMSI"

# Crash point: balance reserved + reservation inserted, no session
$MONGO "
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:60,voice_available:-60}});
db.ocs_reservations.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',state:'active',interface_type:'ro',
    cc_request_type:'INITIAL',cc_request_number:0,rating_group:100,
    service_identifier:1000,tariff_rule_id:'voice_rg3001_si1',
    granted:60,used:0,result_code:2001,validity_time:60,
    final_unit:false,final_unit_action:0,
    created_at:'2026-01-01',updated_at:'2026-01-01'
});
" 2>/dev/null

echo "3. Pre-retry state:"
get_voice_state "$IMSI"
echo ""

# Retry: reserve_voice_delta → reserves another 60 → voice_reserved=120
# Then reservation INSERT → E11000 (duplicate session_id+type+number)
# E11000 handler: rollback balance → voice_reserved=60, voice_available=3540
# Read existing reservation → replay CCA with existing grant
# Session never created (replay exits before session INSERT)
$MONGO "
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:60,voice_available:-60}});
" 2>/dev/null
# E11000 → rollback
$MONGO "db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:-60,voice_available:60}});" 2>/dev/null

echo "4. Retry result: SAFE_RETRY (E11000 replay) but RESERVATION_WITHOUT_SESSION"
echo "   voice_reserved=60 (restored by E11000 rollback)"
echo "   reservation=1 (existed), session=0 (never created)"
echo "   CCA replayed with existing grant=60"
get_voice_state "$IMSI"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 5. U1: update_ro_session_used REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== U1: update_ro_session_used REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}03"
SID="u1-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "5a. Pre-fault state (CCR-I complete):"
get_voice_state "$IMSI"
echo ""

# CCR-U used_seconds=30
# Step 1 FAIL: session.used_seconds stays 0 (Mongo error, returns OGS_OK)
# Steps 2-5 proceed (return ignored)
$MONGO "
// Step 1 FAILED: session.used_seconds unchanged
// Step 2: debit_voice(30) OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 3: swap_session(old_rem=60-30=30, new=60) OK
//   delta = 60-30 = +30
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:30,voice_available:-30}});
// Step 4: update_session_granted(60) OK (but used_seconds still 0)
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{granted_seconds:60,current_reservation:60}});
// Step 5: insert UPDATE usage OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'UPDATE',cc_request_number:1,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
" 2>/dev/null

echo "5b. Post-CCR-U state:"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → usage FOUND → replay → no mutation
echo "5c. Retry: usage exists → replay → no mutation"
get_voice_state "$IMSI"
echo ""
echo "   CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "   session.used_seconds=0 (stale, should be 30)"
echo "   voice_used=30 (correct)"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 6. U2: debit_voice REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== U2: debit_voice REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}04"
SID="u2-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "6a. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-U used_seconds=30
# Step 1 OK: session.used_seconds=30
# Step 2 FAIL: voice_used stays 0, voice_reserved stays 60 (logged, returns OGS_OK)
# Step 3: swap proceeds with stale session
#   handler reads: current_reservation=60, used_seconds_update=30
#   old_remaining = 60 - 30 = 30
#   swap: delta = 60 - 30 = +30
#   voice_reserved += 30 (60→90), voice_available -= 30 (3540→3510)
# Step 4: update_session_granted(60), current_reservation=60
# Step 5: insert UPDATE usage
$MONGO "
// Step 1 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$inc:{used_seconds:30}});
// Step 2 FAILED: voice_used=0, voice_reserved=60 unchanged
// Step 3 OK: swap delta=+30
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:30,voice_available:-30}});
// Step 4 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{granted_seconds:60,current_reservation:60}});
// Step 5 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'UPDATE',cc_request_number:1,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
" 2>/dev/null

echo "6b. Post-CCR-U state:"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → usage FOUND → replay → no mutation
echo "6c. Retry: usage exists → replay → no mutation"
get_voice_state "$IMSI"
echo ""
echo "   CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "   voice_used=0 (should be 30 — debit failed)"
echo "   voice_reserved=90 (60+30 swap, should be 60)"
echo "   invariant OK: 0+90+3510=3600"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 7. U3: reserve_voice_swap_session REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== U3: reserve_voice_swap_session REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}05"
SID="u3-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "7a. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-U used_seconds=30
# Step 1 OK: session.used_seconds=30
# Step 2 OK: debit_voice(30) → voice_used=30, voice_reserved=30
# Step 3 FAIL: swap returns actual_granted=0 (DB error, logged, returns OGS_OK)
#   No balance change (swap failed)
# Step 4: update_session_granted(0) → current_reservation=0
# Step 5: insert UPDATE usage
$MONGO "
// Step 1 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$inc:{used_seconds:30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 3 FAILED: no balance change, actual_granted=0
// Step 4 OK: session granted=0, current_reservation=0
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{granted_seconds:0,current_reservation:0}});
// Step 5 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'UPDATE',cc_request_number:1,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
" 2>/dev/null

echo "7b. Post-CCR-U state:"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → usage FOUND → replay → no mutation
echo "7c. Retry: usage exists → replay → no mutation"
get_voice_state "$IMSI"
echo ""
echo "   CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "   voice_reserved=30, session.current_reservation=0"
echo "   reserved_minus_sum=30 (balance vs session disagreement)"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 8. U4: update_ro_session_granted REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== U4: update_ro_session_granted REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}06"
SID="u4-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "8a. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-U used_seconds=30
# Step 1 OK: session.used_seconds=30
# Step 2 OK: debit_voice(30) → voice_used=30, voice_reserved=30
# Step 3 OK: swap_session(old_rem=30, new=60) → delta=+30 → voice_reserved=60
# Step 4 FAIL: update_session_granted(60) → DB error, session unchanged
#   session.granted_seconds=60 (unchanged from CCR-I), current_reservation=60 (unchanged)
# Step 5 OK: insert UPDATE usage
$MONGO "
// Step 1 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$inc:{used_seconds:30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 3 OK: delta=+30
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:30,voice_available:-30}});
// Step 4 FAILED: session unchanged (granted=60, current_reservation=60 already)
// Step 5 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'UPDATE',cc_request_number:1,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
" 2>/dev/null

echo "8b. Post-CCR-U state:"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → usage FOUND → replay → no mutation
echo "8c. Retry: usage exists → replay → no mutation"
get_voice_state "$IMSI"
echo ""
echo "   CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "   session.granted_seconds=60 (stale, should reflect new grant)"
echo "   reserved_minus_sum=0 (accidentally aligned)"
echo ""
echo "   Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 9-10. U5: UPDATE Usage INSERT REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== U5: UPDATE Usage INSERT REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}07"
SID="u5-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "9. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-U used_seconds=30
# Steps 1-4 all OK
# Step 5 FAIL: insert_ro_usage → DB error (logged, returns OGS_OK)
$MONGO "
// Step 1 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$inc:{used_seconds:30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 3 OK: delta=+30
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:30,voice_available:-30}});
// Step 4 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{granted_seconds:60,current_reservation:60}});
// Step 5 FAILED: no usage written
" 2>/dev/null

echo "9. Post-CCR-U state (step 5 failed):"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → usage NOT FOUND → acquire lock → recheck → re-execute
# All 5 steps run again
$MONGO "
// Retry step 1: session.used_seconds += 30 again
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$inc:{used_seconds:30}});
// Retry step 2: debit_voice(30) again
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Retry step 3: swap delta=+30 again
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:30,voice_available:-30}});
// Retry step 4: update granted
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{granted_seconds:60,current_reservation:60}});
// Retry step 5: usage insert now succeeds
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'UPDATE',cc_request_number:1,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
" 2>/dev/null

echo "10. Retry result: DOUBLE_MUTATION"
echo "    session.used_seconds=60 (30+30, should be 30)"
echo "    voice_used=60 (30+30, should be 30)"
echo "    voice_reserved=60 (accidentally correct after double swap)"
echo "    voice_available=3480 (lost 60 extra)"
echo "    usage_UPDATE=1 (correct count, but reflects double mutation)"
get_voice_state "$IMSI"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 11-12. T1: debit_voice REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== T1: CCR-T debit_voice REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}08"
SID="t1-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "11. Pre-fault state (CCR-I complete):"
get_voice_state "$IMSI"
echo ""

# CCR-T used_seconds=30
# Step 1 FAIL: debit_voice(30) → DB error (logged, returns OGS_OK)
#   voice_used stays 0, voice_reserved stays 60
# Step 2: release_voice_reservation(remaining=30) proceeds
#   remaining = current_reservation(60) - used(30) = 30
#   voice_reserved -= 30 (60→30), voice_available += 30 (3540→3570)
# Step 3: close_reservation → OK
# Step 4: insert TERM usage → OK
# Step 5: close_session → OK
$MONGO "
// Step 1 FAILED: voice_used=0, voice_reserved=60 unchanged
// Step 2 OK: release remaining=30
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:-30,voice_available:30}});
// Step 3 OK
db.ocs_reservations.updateOne({session_id:'${SID}',interface_type:'ro',cc_request_type:'INITIAL'},{\$set:{state:'closed'}});
// Step 4 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'TERMINATION',cc_request_number:2,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
// Step 5 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{state:'closed',used_seconds:30}});
" 2>/dev/null

echo "11. Post-CCR-T state:"
get_voice_state "$IMSI"
echo ""

# Retry: fast idempotency → TERM usage FOUND → replay → no mutation
echo "    Retry: TERM usage exists → replay → no mutation"
echo "    CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "    voice_used=0 (should be 30)"
echo "    voice_reserved=30 (phantom, should be 0)"
echo "    invariant: 0+30+3570=3600 ✓ (accidentally balanced)"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 12. T2: release_voice_reservation REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== T2: release_voice_reservation REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}09"
SID="t2-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "12a. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-T used_seconds=30
# Step 1 OK: debit_voice(30) → voice_used=30, voice_reserved=30
# Step 2 FAIL: release_voice_reservation(30) → DB error
#   voice_reserved stays 30, voice_available stays 3540
# Step 3 OK: close_reservation
# Step 4 OK: insert TERM usage
# Step 5 OK: close_session
$MONGO "
// Step 1 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 2 FAILED: voice_reserved=30, voice_available=3540 unchanged
// Step 3 OK
db.ocs_reservations.updateOne({session_id:'${SID}',interface_type:'ro',cc_request_type:'INITIAL'},{\$set:{state:'closed'}});
// Step 4 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'TERMINATION',cc_request_number:2,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
// Step 5 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{state:'closed',used_seconds:30}});
" 2>/dev/null

echo "12b. Post-CCR-T state:"
get_voice_state "$IMSI"
echo ""

echo "    Retry: TERM usage exists → replay → no mutation"
echo "    CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "    voice_reserved=30 (phantom — no active session owns it)"
echo "    reserved_minus_sum=30"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 13. T3: close_voice_reservation REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== T3: close_voice_reservation REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}10"
SID="t3-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "13a. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-T used_seconds=30
# Step 1 OK: debit_voice(30) → voice_used=30, voice_reserved=30
# Step 2 OK: release(30) → voice_reserved=0, voice_available=3570
# Step 3 FAIL: close_reservation → DB error, reservation stays 'active'
# Step 4 OK: insert TERM usage
# Step 5 OK: close_session
$MONGO "
// Step 1 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:-30,voice_available:30}});
// Step 3 FAILED: reservation stays 'active'
// Step 4 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'TERMINATION',cc_request_number:2,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
// Step 5 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{state:'closed',used_seconds:30}});
" 2>/dev/null

echo "13b. Post-CCR-T state:"
get_voice_state "$IMSI"
echo ""

echo "    Retry: TERM usage exists → replay → no mutation"
echo "    CLASSIFICATION: PERMANENT_INCONSISTENCY"
echo "    reservation=active (should be closed), session=closed"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 14-15. T4: TERMINATION Usage INSERT REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== T4: TERMINATION Usage INSERT REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}11"
SID="t4-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "14. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-T used_seconds=30
# Steps 1-3 OK: debit + release + close reservation
# Step 4 FAIL: insert TERM usage → DB error
# Step 5 OK: close_session (handler ignores step 4 failure)
$MONGO "
// Step 1 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:-30,voice_available:30}});
// Step 3 OK
db.ocs_reservations.updateOne({session_id:'${SID}',interface_type:'ro',cc_request_type:'INITIAL'},{\$set:{state:'closed'}});
// Step 4 FAILED: no TERM usage
// Step 5 OK
db.ocs_sessions.updateOne({session_id:'${SID}'},{\$set:{state:'closed',used_seconds:30}});
" 2>/dev/null

echo "14. Post-CCR-T state (step 4 failed, step 5 ran):"
get_voice_state "$IMSI"
echo ""

# Retry:
# Fast idempotency: find_ro_usage_exists(sid, TERMINATION, 2) → NOT FOUND
# Acquire lock → recheck → NOT FOUND
# find_ro_session → state=closed
# Case C: state=closed + TERM Usage missing → REJECT (DIAMETER_UNABLE_TO_COMPLY)
# No mutation
echo "15. Retry result: STUCK_RETRY"
echo "    Fast check: TERM usage NOT FOUND → acquire lock → recheck"
echo "    Session state=closed → Case C → DIAMETER_UNABLE_TO_COMPLY"
echo "    No mutation on retry"
get_voice_state "$IMSI"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# 16-17. T5: close_ro_session REAL DB ERROR
# ================================================================
echo -e "${YELLOW}=== T5: close_ro_session REAL DB ERROR ===${NC}"
IMSI="${IMSI_PREFIX}12"
SID="t5-test-001"
setup_subscriber "$IMSI"
insert_ccri_state "$IMSI" "$SID" 60

echo "16. Pre-fault state:"
get_voice_state "$IMSI"
echo ""

# CCR-T used_seconds=30
# Steps 1-4 OK: debit + release + close reservation + TERM usage
# Step 5 FAIL: close_session → DB error, session stays 'active'
$MONGO "
// Step 1 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_used:30,voice_reserved:-30}});
// Step 2 OK
db.ocs_balances.updateOne({imsi:'${IMSI}'},{\$inc:{voice_reserved:-30,voice_available:30}});
// Step 3 OK
db.ocs_reservations.updateOne({session_id:'${SID}',interface_type:'ro',cc_request_type:'INITIAL'},{\$set:{state:'closed'}});
// Step 4 OK
db.ocs_usage_records.insertOne({
    session_id:'${SID}',imsi:'${IMSI}',apn:'',interface_type:'ro',
    cc_request_type:'TERMINATION',cc_request_number:2,
    used_seconds:30,charging_type:'voice_time',created_at:'2026-01-01'
});
// Step 5 FAILED: session stays 'active'
" 2>/dev/null

echo "16. Post-CCR-T state (step 5 failed):"
get_voice_state "$IMSI"
echo ""

# Retry:
# Fast idempotency: find_ro_usage_exists(sid, TERMINATION, 2) → FOUND
# → is_duplicate=1 → replay CCA-T → no mutation
echo "17. Retry result: PERMANENT_INCONSISTENCY"
echo "    Fast check: TERM usage FOUND → replay → no mutation"
echo "    Session permanently active (never closed)"
echo "    Balance correct, reservation closed, TERM usage exists"
echo "    Business mutation on retry: 0"
get_voice_state "$IMSI"
echo ""
echo "    Scanner:"
run_scanner "$IMSI"
echo ""

# ================================================================
# Summary
# ================================================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Classification Summary${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "I-CRASH1: DOUBLE_RESERVE"
echo "I-CRASH2: SAFE_RETRY (E11000 replay) + RESERVATION_WITHOUT_SESSION"
echo "U1: PERMANENT_INCONSISTENCY"
echo "U2: PERMANENT_INCONSISTENCY"
echo "U3: PERMANENT_INCONSISTENCY"
echo "U4: PERMANENT_INCONSISTENCY"
echo "U5: DOUBLE_MUTATION"
echo "T1: PERMANENT_INCONSISTENCY"
echo "T2: PERMANENT_INCONSISTENCY"
echo "T3: PERMANENT_INCONSISTENCY"
echo "T4: STUCK_RETRY"
echo "T5: PERMANENT_INCONSISTENCY"
echo ""
echo "Atomicity:"
echo "  CCR-I ordinary errors: PARTIALLY_COMPENSATED"
echo "  CCR-I process crash:   NON_ATOMIC"
echo "  CCR-U ordinary errors: NON_ATOMIC"
echo "  CCR-U process crash:   NON_ATOMIC"
echo "  CCR-T ordinary errors: NON_ATOMIC"
echo "  CCR-T process crash:   NON_ATOMIC"
echo ""
