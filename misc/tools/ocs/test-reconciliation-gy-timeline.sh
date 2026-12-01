#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-gy-timeline.sh — Phase 34.3.1 Tests
#
# Tests Gy Reservation Timeline semantics:
#   T1: CCR-I healthy (1 active INITIAL reservation)
#   T2: CCR-U healthy (3 settled + 1 active)
#   T3: Many CCR-U (10 settled + 1 active)
#   T4: Active without reservation
#   T5: Multiple active reservations
#   T6: Closed + active reservation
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
    for prefix in T1_ T2_ T3_ T4_ T5_ T6_; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_balance_lifecycle_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}

scan_global() {
    curl -s "${BASE_URL}/reconciliation/scan"
}

# Get anomaly count for a specific IMSI from the scan result
anomaly_count_for_imsi() {
    local scan_result="$1"
    local imsi="$2"
    echo "$scan_result" | python3 -c "
import sys,json
d=json.load(sys.stdin)
total=0
for a in d.get('global_scan',{}).get('deferred_anomalies',[]):
    if a.get('imsi','') == '$imsi':
        total+=1
# Also check subscriber-level anomalies via per-IMSI API
import urllib.request
try:
    r=urllib.request.urlopen('${BASE_URL}/reconciliation?imsi=$imsi')
    data=json.loads(r.read())
    total += data.get('reconciliation',{}).get('summary',{}).get('anomaly_count_total',0)
except: pass
print(total)
" 2>/dev/null || echo "0"
}

# Check if specific anomaly type exists for IMSI
has_anomaly_type() {
    local imsi="$1"
    local type="$2"
    curl -s "${BASE_URL}/reconciliation?imsi=$imsi" | python3 -c "
import sys,json
d=json.load(sys.stdin)
for a in d.get('reconciliation',{}).get('anomalies',[]):
    if a.get('type','') == '$type':
        print('YES')
        sys.exit(0)
print('NO')
" 2>/dev/null || echo "NO"
}

# Count anomaly type occurrences for IMSI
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

echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.3.1 — Gy Reservation Timeline Tests"
echo "═══════════════════════════════════════════════════════════"

# ──────────────────────────────────────────────────────────────
# T1: CCR-I healthy
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T1] CCR-I healthy: active Session + 1 INITIAL active Reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T1_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T1_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('0'),data_reserved:NumberLong('10485760'),data_available:NumberLong('989514240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t1-001',imsi:'T1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

scan_result=$(scan_global)
TERM_COUNT=$(count_anomaly_type "T1_SUB001" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION")
MULTI_COUNT=$(count_anomaly_type "T1_SUB001" "GY_MULTIPLE_ACTIVE_RESERVATIONS")
NO_RESV=$(count_anomaly_type "T1_SUB001" "GY_ACTIVE_SESSION_WITHOUT_RESERVATION")

[ "$TERM_COUNT" = "0" ] && pass "T1 no ACTIVE_SESSION_WITH_TERMINAL_RESERVATION" || fail "T1 terminal" "expected=0 got=$TERM_COUNT"
[ "$MULTI_COUNT" = "0" ] && pass "T1 no GY_MULTIPLE_ACTIVE_RESERVATIONS" || fail "T1 multi" "expected=0 got=$MULTI_COUNT"
[ "$NO_RESV" = "0" ] && pass "T1 no GY_ACTIVE_SESSION_WITHOUT_RESERVATION" || fail "T1 no_resv" "expected=0 got=$NO_RESV"

# ──────────────────────────────────────────────────────────────
# T2: CCR-U healthy (3 settled + 1 active)
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T2] CCR-U healthy: active Session + 3 settled + 1 active Reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T2_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T2_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('31457280'),data_reserved:NumberLong('10485760'),data_available:NumberLong('958074240'),version:4})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',state:'active',cc_request_number:3,granted_total:NumberLong('41943040'),used_total:NumberLong('31457280'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

# 3 settled reservations (historical CCR-U cycles)
for n in 0 1 2; do
    mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:['INITIAL','UPDATE','UPDATE'][$n],grant_cc_request_number:$n,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
done

# 1 active reservation (current)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t2-001',imsi:'T2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:3,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

scan_result=$(scan_global)
TERM_COUNT=$(count_anomaly_type "T2_SUB001" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION")
MULTI_COUNT=$(count_anomaly_type "T2_SUB001" "GY_MULTIPLE_ACTIVE_RESERVATIONS")
NO_RESV=$(count_anomaly_type "T2_SUB001" "GY_ACTIVE_SESSION_WITHOUT_RESERVATION")

[ "$TERM_COUNT" = "0" ] && pass "T2 no ACTIVE_SESSION_WITH_TERMINAL_RESERVATION" || fail "T2 terminal" "expected=0 got=$TERM_COUNT"
[ "$MULTI_COUNT" = "0" ] && pass "T2 no GY_MULTIPLE_ACTIVE_RESERVATIONS" || fail "T2 multi" "expected=0 got=$MULTI_COUNT"
[ "$NO_RESV" = "0" ] && pass "T2 no GY_ACTIVE_SESSION_WITHOUT_RESERVATION" || fail "T2 no_resv" "expected=0 got=$NO_RESV"

# ──────────────────────────────────────────────────────────────
# T3: Many CCR-U (10 settled + 1 active)
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T3] Many CCR-U: active Session + 10 settled + 1 active Reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T3_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T3_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('104857600'),data_reserved:NumberLong('10485760'),data_available:NumberLong('884786400'),version:11})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',state:'active',cc_request_number:10,granted_total:NumberLong('115343360'),used_total:NumberLong('104857600'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

# 10 settled reservations
for n in $(seq 0 9); do
    rtype="UPDATE"; [ "$n" = "0" ] && rtype="INITIAL"
    mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'$rtype',grant_cc_request_number:$n,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
done

# 1 active reservation
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t3-001',imsi:'T3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:10,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

scan_result=$(scan_global)
TERM_COUNT=$(count_anomaly_type "T3_SUB001" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION")
MULTI_COUNT=$(count_anomaly_type "T3_SUB001" "GY_MULTIPLE_ACTIVE_RESERVATIONS")
NO_RESV=$(count_anomaly_type "T3_SUB001" "GY_ACTIVE_SESSION_WITHOUT_RESERVATION")

[ "$TERM_COUNT" = "0" ] && pass "T3 no ACTIVE_SESSION_WITH_TERMINAL_RESERVATION" || fail "T3 terminal" "expected=0 got=$TERM_COUNT"
[ "$MULTI_COUNT" = "0" ] && pass "T3 no GY_MULTIPLE_ACTIVE_RESERVATIONS" || fail "T3 multi" "expected=0 got=$MULTI_COUNT"
[ "$NO_RESV" = "0" ] && pass "T3 no GY_ACTIVE_SESSION_WITHOUT_RESERVATION" || fail "T3 no_resv" "expected=0 got=$NO_RESV"

# ──────────────────────────────────────────────────────────────
# T4: Active without reservation
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T4] Active Session + 0 active Reservation (historical settled exists)"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T4_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T4_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('10485760'),data_reserved:NumberLong('0'),data_available:NumberLong('989514240'),version:2})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t4-001',imsi:'T4_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

# Settled reservation (no active)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t4-001',imsi:'T4_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null

scan_result=$(scan_global)
NO_RESV=$(count_anomaly_type "T4_SUB001" "GY_ACTIVE_SESSION_WITHOUT_RESERVATION")

[ "$NO_RESV" -ge "1" ] && pass "T4 GY_ACTIVE_SESSION_WITHOUT_RESERVATION detected" || fail "T4 no_resv" "expected>=1 got=$NO_RESV"

# ──────────────────────────────────────────────────────────────
# T5: Multiple active reservations
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T5] Active Session + 2 active Reservations"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T5_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'T5_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('0'),data_reserved:NumberLong('20971520'),data_available:NumberLong('979028480'),version:2})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('20971520'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

# 2 active reservations (wrong state)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t5-001',imsi:'T5_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

scan_result=$(scan_global)
MULTI_COUNT=$(count_anomaly_type "T5_SUB001" "GY_MULTIPLE_ACTIVE_RESERVATIONS")

[ "$MULTI_COUNT" -ge "1" ] && pass "T5 GY_MULTIPLE_ACTIVE_RESERVATIONS detected" || fail "T5 multi" "expected>=1 got=$MULTI_COUNT"

# ──────────────────────────────────────────────────────────────
# T6: Closed + active reservation
# ──────────────────────────────────────────────────────────────
echo ""
echo "[T6] Closed Session + active Reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'T6_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',state:'closed',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:new Date(),last_update_at:new Date(),closed_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-t6-001',imsi:'T6_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

scan_result=$(scan_global)
CLOSED_ACTIVE=$(has_anomaly_type "T6_SUB001" "CLOSED_SESSION_WITH_ACTIVE_RESERVATION")
GY_CLOSED=$(has_anomaly_type "T6_SUB001" "GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION")

[ "$CLOSED_ACTIVE" = "YES" ] && pass "T6 CLOSED_SESSION_WITH_ACTIVE_RESERVATION detected" || fail "T6 closed_active" "expected=YES got=$CLOSED_ACTIVE"
[ "$GY_CLOSED" = "YES" ] && pass "T6 GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION detected" || fail "T6 gy_closed" "expected=YES got=$GY_CLOSED"

# ──────────────────────────────────────────────────────────────
# Results
# ──────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: ${PASS} passed, ${FAIL} failed, $((PASS+FAIL)) total"
echo "═══════════════════════════════════════════════════════════"

cleanup
exit $FAIL
