#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-gy-ccrt.sh — Phase 34.3.4 CCR-T Tests
#
# T1: Healthy CCR-T (closed, TERMINATION usage, no active resv)
# T2: SESSION_NOT_CLOSED (TERMINATION usage but state=active)
# T3: ACTIVE_RESERVATION_REMAINS (closed but active reservation)
# T4: CLOSED_AT_MISSING (state=closed, no closed_at)
# T5: NONZERO_TERMINATION_GRANT (TERMINATION granted>0)
# T6: DUPLICATE_TERMINATION_USAGE (two TERMINATION records)
# T7: Missing TERMINATION (Lifecycle-closed, no anomaly)
# ──────────────────────────────────────────────────────────────────

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require


BASE_URL="$(ocs_test_env_http)"
DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"

PASS=0
FAIL=0

pass() { PASS=$((PASS+1)); echo "  PASS $1"; }
fail() { FAIL=$((FAIL+1)); echo "  FAIL $1: $2"; }

mongo_cmd() {
    mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "$1" 2>/dev/null
}

cleanup() {
    echo "[cleanup] Deleting test documents from $DB"
    for prefix in T1_ T2_ T3_ T4_ T5_ T6_ T7_; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_balance_lifecycle_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}

count_anomaly_type() {
    local imsi="$1"
    local type="$2"
    curl -s "${BASE_URL}/reconciliation?imsi=$imsi" | python3 -c "
import sys,json
d=json.load(sys.stdin)
count=0
for a in d.get('reconciliation',{}).get('anomalies',[]):
    if a.get('type','') == '$type':
        count+=1
print(count)
" 2>/dev/null || echo "0"
}

total_anomalies() {
    local imsi="$1"
    curl -s "${BASE_URL}/reconciliation?imsi=$imsi" | python3 -c "
import sys,json
d=json.load(sys.stdin)
print(d.get('reconciliation',{}).get('summary',{}).get('anomaly_count_total',0))
" 2>/dev/null || echo "0"
}

echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.3.4 — Gy CCR-T Reconciliation Tests"
echo "═══════════════════════════════════════════════════════════"

# ──────────────────────────────────────────────────────────────
# T1: Healthy CCR-T
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T1] Healthy: closed session, TERMINATION usage, no active resv"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T1_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T1_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('31457280'),data_reserved:NumberLong('0'),data_available:NumberLong('968542720'),version:3})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',state:'closed',cc_request_number:3,granted_total:NumberLong('31457280'),used_total:NumberLong('31457280'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:05:00Z',closed_at:'2026-08-14T00:05:00Z'})" >/dev/null

# INITIAL #0 settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
# UPDATE #1 settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
# UPDATE #2 settled (released at CCR-T)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:2,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('10485760'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'released',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

# Usage records
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'UPDATE',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('10485760'),result_code:2001,charged:true,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'UPDATE',cc_request_number:2,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('10485760'),result_code:2001,charged:true,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null
# TERMINATION usage
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:3,input_octets:NumberLong('1048576'),output_octets:NumberLong('1048576'),total_octets:NumberLong('2097152'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

TOTAL=$(total_anomalies "T1_SUB001")
[ "$TOTAL" = "0" ] && pass "T1 healthy: 0 anomalies" || fail "T1 total" "expected=0 got=$TOTAL"

# ──────────────────────────────────────────────────────────────
# T2: SESSION_NOT_CLOSED
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T2] Session NOT closed: TERMINATION usage but state=active"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T2_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('5242880'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('5242880'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

# TERMINATION usage exists but session still active
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:1,input_octets:NumberLong('2621440'),output_octets:NumberLong('2621440'),total_octets:NumberLong('5242880'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

COUNT=$(count_anomaly_type "T2_SUB001" "GY_CCRT_SESSION_NOT_CLOSED")
[ "$COUNT" = "1" ] && pass "T2: SESSION_NOT_CLOSED detected" || fail "T2" "expected=1 got=$COUNT"

# ──────────────────────────────────────────────────────────────
# T3: ACTIVE_RESERVATION_REMAINS
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T3] Closed session with active reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T3_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:05:00Z',closed_at:'2026-08-14T00:05:00Z'})" >/dev/null

# Reservation still active (close failed)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('5242880'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

# TERMINATION usage
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

COUNT=$(count_anomaly_type "T3_SUB001" "GY_CCRT_ACTIVE_RESERVATION_REMAINS")
[ "$COUNT" = "1" ] && pass "T3: ACTIVE_RESERVATION_REMAINS detected" || fail "T3" "expected=1 got=$COUNT"

# ──────────────────────────────────────────────────────────────
# T4: CLOSED_AT_MISSING
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T4] Closed session without closed_at timestamp"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T4_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
# state=closed but no closed_at field
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t4-001',imsi:'T4_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t4-001',imsi:'T4_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('10485760'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'released',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

# TERMINATION usage
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t4-001',imsi:'T4_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

COUNT=$(count_anomaly_type "T4_SUB001" "GY_CCRT_CLOSED_AT_MISSING")
[ "$COUNT" = "1" ] && pass "T4: CLOSED_AT_MISSING detected" || fail "T4" "expected=1 got=$COUNT"

# ──────────────────────────────────────────────────────────────
# T5: NONZERO_TERMINATION_GRANT
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T5] TERMINATION usage with granted_octets > 0"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T5_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:05:00Z',closed_at:'2026-08-14T00:05:00Z'})" >/dev/null

mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('10485760'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'released',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

# TERMINATION usage with granted_octets=5242880 (should be 0)
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('5242880'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

COUNT=$(count_anomaly_type "T5_SUB001" "GY_CCRT_NONZERO_TERMINATION_GRANT")
[ "$COUNT" = "1" ] && pass "T5: NONZERO_TERMINATION_GRANT detected" || fail "T5" "expected=1 got=$COUNT"

# ──────────────────────────────────────────────────────────────
# T6: DUPLICATE_TERMINATION_USAGE
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T6] Duplicate TERMINATION usage records"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T6_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:05:00Z',closed_at:'2026-08-14T00:05:00Z'})" >/dev/null

mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('10485760'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'released',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

# Two TERMINATION usage records (different request_number to bypass unique index)
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:2,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:new Date()})" >/dev/null

COUNT=$(count_anomaly_type "T6_SUB001" "GY_CCRT_DUPLICATE_TERMINATION_USAGE")
[ "$COUNT" = "1" ] && pass "T6: DUPLICATE_TERMINATION_USAGE detected" || fail "T6" "expected=1 got=$COUNT"

# ──────────────────────────────────────────────────────────────
# T7: Missing TERMINATION (Lifecycle-closed, no anomaly)
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T7] Lifecycle-closed session without TERMINATION usage (no anomaly)"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T7_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t7-001',imsi:'T7_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:05:00Z',closed_at:'2026-08-14T00:05:00Z',cleanup_stage:'completed',cleanup_token:'lifecycle-t7'})" >/dev/null

mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t7-001',imsi:'T7_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('10485760'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'released',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

# No TERMINATION usage — Lifecycle closed the session
# CCR-I/U rules may fire (INITIAL settled, no UPDATE), but CCR-T rules should NOT
TOTAL=$(total_anomalies "T7_SUB001")
CCRT_COUNT=0
for typ in GY_CCRT_SESSION_NOT_CLOSED GY_CCRT_ACTIVE_RESERVATION_REMAINS GY_CCRT_CLOSED_AT_MISSING GY_CCRT_NONZERO_TERMINATION_GRANT GY_CCRT_DUPLICATE_TERMINATION_USAGE; do
    c=$(count_anomaly_type "T7_SUB001" "$typ")
    CCRT_COUNT=$((CCRT_COUNT + c))
done
[ "$CCRT_COUNT" = "0" ] && pass "T7: No CCR-T anomalies for lifecycle-closed" || fail "T7" "ccrt_count expected=0 got=$CCRT_COUNT"

# ──────────────────────────────────────────────────────────────
# Summary
# ──────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $PASS passed, $FAIL failed"
echo "═══════════════════════════════════════════════════════════"
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
