#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-deferred.sh — Phase 34.2.2 Deferred Global Checks
#
# Runs against an isolated OCS + database (run-recon-isolated.sh).
#
# Tests: G11 (orphan reservation), G12 (orphan usage), G13 (orphan SMS)
# ──────────────────────────────────────────────────────────────────

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

BASE_URL="$(ocs_test_env_http)"
DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"

PASS=0
FAIL=0
TOTAL=0

# ── Helpers ───────────────────────────────────────────────────────
pass() { PASS=$((PASS + 1)); TOTAL=$((TOTAL + 1)); echo "  PASS $1"; }
fail() { FAIL=$((FAIL + 1)); TOTAL=$((TOTAL + 1)); echo "  FAIL $1: $2"; }

mongo_cmd() {
    mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "$1" 2>/dev/null
}

cleanup() {
    echo "[cleanup] Deleting test documents from $DB"
    for prefix in ORPHAN_RES_IMSI G11_NORMAL_SUB ORPHAN_USG_IMSI G12_NOSESS_SUB G12_NORMAL_SUB ORPHAN_SMS_IMSI G13_NORMAL_SUB; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}

scan_global() {
    curl -s "${BASE_URL}/reconciliation/scan"
}

# ── Insert helpers ────────────────────────────────────────────────
insert_subscriber() {
    local imsi="$1"
    mongo_cmd "db.ocs_subscribers.insertOne({imsi:'$imsi',msisdn:'888${imsi:3}',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})"
}

insert_balance() {
    local imsi="$1"
    local total="${2:-10737418240}"
    local used="${3:-0}"
    local reserved="${4:-0}"
    local available="${5:-10737418240}"
    mongo_cmd "db.ocs_balances.insertOne({imsi:'$imsi',data_total:NumberLong('$total'),data_used:NumberLong('$used'),data_reserved:NumberLong('$reserved'),data_available:NumberLong('$available'),version:1})"
}

insert_session() {
    local imsi="$1"
    local sid="$2"
    local state="${3:-active}"
    mongo_cmd "db.ocs_sessions.insertOne({session_id:'$sid',imsi:'$imsi',apn:'internet',state:'$state',interface_type:'Gy',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:'2026-08-12T00:00:00Z',last_update_at:'2026-08-12T00:00:00Z'})"
}

insert_reservation() {
    local imsi="$1"
    local sid="$2"
    local state="${3:-active}"
    local reserved="${4:-10485760}"
    mongo_cmd "db.ocs_reservations.insertOne({session_id:'$sid',imsi:'$imsi',apn:'internet',state:'$state',charging_type:'data',reserved_octets:NumberLong('$reserved'),used_octets:NumberLong('0'),final_unit:false})"
}

# ══════════════════════════════════════════════════════════════════
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.2.2 — Global Deferred Anomaly Checks"
echo "═══════════════════════════════════════════════════════════"
echo ""

# ── Pre-cleanup ───────────────────────────────────────────────────
cleanup

# ══════════════════════════════════════════════════════════════════
# G11: Orphan reservation (active reservation, no subscriber)
# ══════════════════════════════════════════════════════════════════
echo "[G11] Orphan reservation: active reservation without subscriber"

# Insert a reservation for a subscriber that does NOT exist
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-orphan-1',imsi:'ORPHAN_RES_IMSI01',apn:'internet',state:'active',charging_type:'data',reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),final_unit:false})" >/dev/null

# Insert a normal subscriber + reservation (should NOT trigger)
insert_subscriber "G11_NORMAL_SUB01" >/dev/null
insert_reservation "G11_NORMAL_SUB01" "sess-normal-1" "active" >/dev/null

G11_RESULT=$(scan_global)
G11_ORPHAN_RES=$(echo "$G11_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['orphan_reservations'])" 2>/dev/null || echo "-1")
G11_DEFERRED=$(echo "$G11_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['deferred_anomaly_count'])" 2>/dev/null || echo "-1")
G11_DEFERRED_ERR=$(echo "$G11_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['deferred_error_count'])" 2>/dev/null || echo "-1")

# Check that the orphan anomaly type appears in deferred_anomalies
G11_HAS_TYPE=$(echo "$G11_RESULT" | python3 -c "
import sys,json
d=json.load(sys.stdin)['global_scan']
anomalies = d.get('deferred_anomalies', [])
types = [a['type'] for a in anomalies]
print('YES' if 'ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER' in types else 'NO')
" 2>/dev/null || echo "NO")

[ "$G11_ORPHAN_RES" -ge 1 ] && pass "G11 orphan_reservations>=1" || fail "G11 orphan_reservations" "expected>=1 got=$G11_ORPHAN_RES"
[ "$G11_DEFERRED_ERR" -ge 1 ] && pass "G11 deferred_error>=1" || fail "G11 deferred_error" "expected>=1 got=$G11_DEFERRED_ERR"
[ "$G11_HAS_TYPE" = "YES" ] && pass "G11 anomaly type=ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER" || fail "G11 anomaly type" "expected=YES got=$G11_HAS_TYPE"

# Cleanup for next test
cleanup

# ══════════════════════════════════════════════════════════════════
# G12: Orphan usage record (usage with missing subscriber or session)
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[G12] Orphan usage record: usage without valid subscriber or session"

# Case A: usage record with NO subscriber
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-orphan-u1',imsi:'ORPHAN_USG_IMSI01',apn:'internet',cc_request_type:'UPDATE',cc_request_number:1,input_octets:NumberLong('1000'),output_octets:NumberLong('2000'),total_octets:NumberLong('3000'),charging_type:'data',created_at:'2026-08-12T00:00:00Z',interface_type:'gy'})" >/dev/null

# Case B: usage record with subscriber but NO session
insert_subscriber "G12_NOSESS_SUB01" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-missing-1',imsi:'G12_NOSESS_SUB01',apn:'internet',cc_request_type:'UPDATE',cc_request_number:1,input_octets:NumberLong('1000'),output_octets:NumberLong('2000'),total_octets:NumberLong('3000'),charging_type:'data',created_at:'2026-08-12T00:00:00Z',interface_type:'gy'})" >/dev/null

# Case C: normal usage (subscriber + session exist) — should NOT trigger
insert_subscriber "G12_NORMAL_SUB01" >/dev/null
insert_session "G12_NORMAL_SUB01" "sess-normal-u1" "active" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-normal-u1',imsi:'G12_NORMAL_SUB01',apn:'internet',cc_request_type:'UPDATE',cc_request_number:1,input_octets:NumberLong('1000'),output_octets:NumberLong('2000'),total_octets:NumberLong('3000'),charging_type:'data',created_at:'2026-08-12T00:00:00Z',interface_type:'gy'})" >/dev/null

G12_RESULT=$(scan_global)
G12_ORPHAN_USG=$(echo "$G12_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['orphan_usage_records'])" 2>/dev/null || echo "-1")
G12_DEFERRED_WARN=$(echo "$G12_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['deferred_warning_count'])" 2>/dev/null || echo "-1")

G12_HAS_TYPE=$(echo "$G12_RESULT" | python3 -c "
import sys,json
d=json.load(sys.stdin)['global_scan']
anomalies = d.get('deferred_anomalies', [])
types = [a['type'] for a in anomalies]
print('YES' if 'ORPHAN_USAGE_RECORD' in types else 'NO')
" 2>/dev/null || echo "NO")

[ "$G12_ORPHAN_USG" -ge 2 ] && pass "G12 orphan_usage_records>=2" || fail "G12 orphan_usage_records" "expected>=2 got=$G12_ORPHAN_USG"
[ "$G12_DEFERRED_WARN" -ge 2 ] && pass "G12 deferred_warning>=2" || fail "G12 deferred_warning" "expected>=2 got=$G12_DEFERRED_WARN"
[ "$G12_HAS_TYPE" = "YES" ] && pass "G12 anomaly type=ORPHAN_USAGE_RECORD" || fail "G12 anomaly type" "expected=YES got=$G12_HAS_TYPE"

# Cleanup for next test
cleanup

# ══════════════════════════════════════════════════════════════════
# G13: Orphan SMS usage (SMS event without subscriber)
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[G13] Orphan SMS usage: SMS event without subscriber"

# Case A: SMS event with NO subscriber (has sms_total field)
mongo_cmd "db.ocs_events.insertOne({imsi:'ORPHAN_SMS_IMSI01',event_type:'sms_charge',action:'debit',delta:NumberLong('1'),reason:'MO-SMS',source:'ro',sms_total:NumberLong('10'),sms_used:NumberLong('1'),created_at:'2026-08-12T00:00:00Z'})" >/dev/null

# Case B: SMS event with NO subscriber (has sms_used field)
mongo_cmd "db.ocs_events.insertOne({imsi:'ORPHAN_SMS_IMSI02',event_type:'sms_charge',action:'debit',delta:NumberLong('1'),reason:'MO-SMS',source:'ro',sms_used:NumberLong('1'),created_at:'2026-08-12T00:00:00Z'})" >/dev/null

# Case C: SMS event with subscriber — should NOT trigger
insert_subscriber "G13_NORMAL_SUB01" >/dev/null
mongo_cmd "db.ocs_events.insertOne({imsi:'G13_NORMAL_SUB01',event_type:'sms_charge',action:'debit',delta:NumberLong('1'),reason:'MO-SMS',source:'ro',sms_total:NumberLong('10'),sms_used:NumberLong('1'),created_at:'2026-08-12T00:00:00Z'})" >/dev/null

# Case D: non-SMS event (no sms_total or sms_used) — should NOT trigger
mongo_cmd "db.ocs_events.insertOne({imsi:'ORPHAN_SMS_IMSI03',event_type:'data_charge',action:'debit',delta:NumberLong('10485760'),reason:'CCR-U',source:'gy',created_at:'2026-08-12T00:00:00Z'})" >/dev/null

G13_RESULT=$(scan_global)
G13_ORPHAN_SMS=$(echo "$G13_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['orphan_sms_usage'])" 2>/dev/null || echo "-1")
G13_DEFERRED_WARN=$(echo "$G13_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['deferred_warning_count'])" 2>/dev/null || echo "-1")

G13_HAS_TYPE=$(echo "$G13_RESULT" | python3 -c "
import sys,json
d=json.load(sys.stdin)['global_scan']
anomalies = d.get('deferred_anomalies', [])
types = [a['type'] for a in anomalies]
print('YES' if 'ORPHAN_SMS_USAGE' in types else 'NO')
" 2>/dev/null || echo "NO")

[ "$G13_ORPHAN_SMS" -ge 2 ] && pass "G13 orphan_sms_usage>=2" || fail "G13 orphan_sms_usage" "expected>=2 got=$G13_ORPHAN_SMS"
[ "$G13_DEFERRED_WARN" -ge 2 ] && pass "G13 deferred_warning>=2" || fail "G13 deferred_warning" "expected>=2 got=$G13_DEFERRED_WARN"
[ "$G13_HAS_TYPE" = "YES" ] && pass "G13 anomaly type=ORPHAN_SMS_USAGE" || fail "G13 anomaly type" "expected=YES got=$G13_HAS_TYPE"

# ── Cleanup ───────────────────────────────────────────────────────
cleanup

# ══════════════════════════════════════════════════════════════════
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $PASS passed, $FAIL failed, $TOTAL total"
echo "═══════════════════════════════════════════════════════════"
echo ""

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
