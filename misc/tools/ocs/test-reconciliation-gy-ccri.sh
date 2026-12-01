#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-gy-ccri.sh — Phase 34.3.2 CCR-I Tests
#
# I1: Healthy CCR-I (1 INITIAL active, grant matches)
# I2: Healthy after CCR-U (INITIAL settled + UPDATE settled + active)
# I3: Missing INITIAL
# I4: Duplicate INITIAL
# I5: Invalid INITIAL request number
# I6: Initial grant mismatch (cc_request_number=0)
# I7: No INITIAL Usage record (healthy, no anomaly)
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
    mongo_cmd '
        var prefixes = ["I1_","I2_","I3_","I4_","I5_","I6_","I7_"];
        var colls = ["ocs_subscribers","ocs_balances","ocs_sessions","ocs_reservations","ocs_usage_records","ocs_balance_lifecycle_events","ocs_reconciliation_anomalies"];
        for (var p of prefixes) {
            for (var c of colls) {
                try { db[c].deleteMany({imsi: new RegExp("^"+p)}); } catch(e) {}
            }
        }
    ' >/dev/null 2>&1 || true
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
echo " Phase 34.3.2 — Gy CCR-I Reconciliation Tests"
echo "═══════════════════════════════════════════════════════════"

# ──────────────────────────────────────────────────────────────
# I1: Healthy CCR-I
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I1] Healthy CCR-I: active Session + 1 INITIAL #0 active Reservation"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I1_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'I1_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('0'),data_reserved:NumberLong('10485760'),data_available:NumberLong('989514240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i1-001',imsi:'I1_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i1-001',imsi:'I1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

MISSING=$(count_anomaly_type "I1_SUB001" "GY_CCRI_MISSING_INITIAL_RESERVATION")
DUPLICATE=$(count_anomaly_type "I1_SUB001" "GY_CCRI_DUPLICATE_INITIAL_RESERVATION")
INVALID_NUM=$(count_anomaly_type "I1_SUB001" "GY_CCRI_INVALID_REQUEST_NUMBER")
MISMATCH=$(count_anomaly_type "I1_SUB001" "GY_CCRI_INITIAL_GRANT_MISMATCH")

[ "$MISSING" = "0" ] && pass "I1 no MISSING_INITIAL" || fail "I1 missing" "expected=0 got=$MISSING"
[ "$DUPLICATE" = "0" ] && pass "I1 no DUPLICATE_INITIAL" || fail "I1 duplicate" "expected=0 got=$DUPLICATE"
[ "$INVALID_NUM" = "0" ] && pass "I1 no INVALID_REQUEST_NUMBER" || fail "I1 invalid_num" "expected=0 got=$INVALID_NUM"
[ "$MISMATCH" = "0" ] && pass "I1 no INITIAL_GRANT_MISMATCH" || fail "I1 mismatch" "expected=0 got=$MISMATCH"

# ──────────────────────────────────────────────────────────────
# I2: Healthy after CCR-U
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I2] Healthy after CCR-U: INITIAL #0 settled + UPDATE #1 settled + UPDATE #2 active"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I2_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'I2_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('20971520'),data_reserved:NumberLong('10485760'),data_available:NumberLong('968542720'),version:3})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i2-001',imsi:'I2_SUB001',apn:'internet',state:'active',cc_request_number:2,granted_total:NumberLong('31457280'),used_total:NumberLong('20971520'),started_at:new Date(),last_update_at:new Date()})" >/dev/null

# INITIAL #0 settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i2-001',imsi:'I2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
# UPDATE #1 settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i2-001',imsi:'I2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
# UPDATE #2 active
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i2-001',imsi:'I2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:2,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

MISSING=$(count_anomaly_type "I2_SUB001" "GY_CCRI_MISSING_INITIAL_RESERVATION")
DUPLICATE=$(count_anomaly_type "I2_SUB001" "GY_CCRI_DUPLICATE_INITIAL_RESERVATION")
INVALID_NUM=$(count_anomaly_type "I2_SUB001" "GY_CCRI_INVALID_REQUEST_NUMBER")
MISMATCH=$(count_anomaly_type "I2_SUB001" "GY_CCRI_INITIAL_GRANT_MISMATCH")
TOTAL=$(total_anomalies "I2_SUB001")

[ "$MISSING" = "0" ] && pass "I2 no MISSING_INITIAL" || fail "I2 missing" "expected=0 got=$MISSING"
[ "$DUPLICATE" = "0" ] && pass "I2 no DUPLICATE_INITIAL" || fail "I2 duplicate" "expected=0 got=$DUPLICATE"
[ "$INVALID_NUM" = "0" ] && pass "I2 no INVALID_REQUEST_NUMBER" || fail "I2 invalid_num" "expected=0 got=$INVALID_NUM"
[ "$MISMATCH" = "0" ] && pass "I2 no INITIAL_GRANT_MISMATCH" || fail "I2 mismatch" "expected=0 got=$MISMATCH"
[ "$TOTAL" = "0" ] && pass "I2 total=0 (no false positive)" || fail "I2 total" "expected=0 got=$TOTAL"

# ──────────────────────────────────────────────────────────────
# I3: Missing INITIAL
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I3] Missing INITIAL: Gy Session has UPDATE but no INITIAL"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I3_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i3-001',imsi:'I3_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('5242880'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
# Only UPDATE, no INITIAL
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i3-001',imsi:'I3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

MISSING=$(count_anomaly_type "I3_SUB001" "GY_CCRI_MISSING_INITIAL_RESERVATION")
[ "$MISSING" -ge "1" ] && pass "I3 GY_CCRI_MISSING_INITIAL_RESERVATION detected" || fail "I3 missing" "expected>=1 got=$MISSING"

# ──────────────────────────────────────────────────────────────
# I4: Duplicate INITIAL
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I4] Duplicate INITIAL: two INITIAL #0 reservations"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I4_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i4-001',imsi:'I4_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
# First INITIAL (apn=internet)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i4-001',imsi:'I4_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:new Date(),updated_at:new Date(),settled_at:new Date()})" >/dev/null
# Duplicate INITIAL (apn=different to bypass unique index, but same session_id)
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i4-001',imsi:'I4_SUB001',apn:'duplicate',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

DUPLICATE=$(count_anomaly_type "I4_SUB001" "GY_CCRI_DUPLICATE_INITIAL_RESERVATION")
[ "$DUPLICATE" -ge "1" ] && pass "I4 GY_CCRI_DUPLICATE_INITIAL_RESERVATION detected" || fail "I4 duplicate" "expected>=1 got=$DUPLICATE"

# ──────────────────────────────────────────────────────────────
# I5: Invalid INITIAL request number
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I5] Invalid INITIAL request number: INITIAL with grant_cc_request_number=3"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I5_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i5-001',imsi:'I5_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
# INITIAL with wrong request_number
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i5-001',imsi:'I5_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:3,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

INVALID_NUM=$(count_anomaly_type "I5_SUB001" "GY_CCRI_INVALID_REQUEST_NUMBER")
[ "$INVALID_NUM" -ge "1" ] && pass "I5 GY_CCRI_INVALID_REQUEST_NUMBER detected" || fail "I5 invalid_num" "expected>=1 got=$INVALID_NUM"

# ──────────────────────────────────────────────────────────────
# I6: Initial grant mismatch
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I6] Initial grant mismatch: cc_request_number=0, granted_total != initial grant"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I6_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i6-001',imsi:'I6_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('20971520'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
# INITIAL with grant=10MB, but session says granted_total=20MB
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i6-001',imsi:'I6_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null

MISMATCH=$(count_anomaly_type "I6_SUB001" "GY_CCRI_INITIAL_GRANT_MISMATCH")
[ "$MISMATCH" -ge "1" ] && pass "I6 GY_CCRI_INITIAL_GRANT_MISMATCH detected" || fail "I6 mismatch" "expected>=1 got=$MISMATCH"

# ──────────────────────────────────────────────────────────────
# I7: No INITIAL Usage (healthy — no anomaly)
# ──────────────────────────────────────────────────────────────
echo ""
echo "[I7] No INITIAL Usage record: healthy CCR-I, no usage expected"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'I7_SUB001',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'I7_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('0'),data_reserved:NumberLong('10485760'),data_available:NumberLong('989514240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-i7-001',imsi:'I7_SUB001',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:new Date(),last_update_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-i7-001',imsi:'I7_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:new Date(),updated_at:new Date(),settled_at:null})" >/dev/null
# No usage record inserted

TOTAL=$(total_anomalies "I7_SUB001")
[ "$TOTAL" = "0" ] && pass "I7 no anomaly (no INITIAL Usage is normal)" || fail "I7 total" "expected=0 got=$TOTAL"

# ──────────────────────────────────────────────────────────────
# Results
# ──────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: ${PASS} passed, ${FAIL} failed, $((PASS+FAIL)) total"
echo "═══════════════════════════════════════════════════════════"

cleanup
exit $FAIL
