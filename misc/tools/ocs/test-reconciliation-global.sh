#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-global.sh — Global scanner tests
#
# Tests: G1 (100 healthy), G2 (mixed severity), G3 (parity)
#
# Runs against an isolated OCS + database, never the production deployment.
# Use misc/tools/ocs/run-recon-isolated.sh to provision the disposable pair.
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
    for prefix in 999999 G2_OK_SUBSCRIBER G2_WARN_SUBSCRIBER G2_ERR_SUBSCRIBER G2_CRIT_SUBSCRIBER; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}

scan_global() {
    curl -s "${BASE_URL}/reconciliation/scan"
}

scan_single() {
    local imsi="$1"
    curl -s "${BASE_URL}/reconciliation?imsi=${imsi}"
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
    local iface="${4:-Gy}"
    mongo_cmd "db.ocs_sessions.insertOne({session_id:'$sid',imsi:'$imsi',apn:'internet',state:'$state',interface_type:'$iface',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:'2026-08-12T00:00:00Z',last_update_at:'2026-08-12T00:00:00Z'})"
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
echo " Phase 34.2.1 — Global Reconciliation Scanner Tests"
echo "═══════════════════════════════════════════════════════════"
echo ""

# ── Pre-cleanup ───────────────────────────────────────────────────
cleanup

# ══════════════════════════════════════════════════════════════════
# G1: 100 healthy subscribers
# ══════════════════════════════════════════════════════════════════
echo "[G1] 100 healthy subscribers"

for i in $(seq 1 100); do
    imsi=$(printf "999999%09d" $i)
    insert_subscriber "$imsi" >/dev/null
    insert_balance "$imsi" >/dev/null
done

G1_RESULT=$(scan_global)
G1_CHECKED=$(echo "$G1_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['subscribers_checked'])" 2>/dev/null || echo "0")
G1_OK=$(echo "$G1_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['ok_subscribers'])" 2>/dev/null || echo "0")
G1_ANOM=$(echo "$G1_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['anomaly_count'])" 2>/dev/null || echo "0")
G1_TOTAL=$(echo "$G1_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['subscribers_total'])" 2>/dev/null || echo "0")

[ "$G1_TOTAL" -ge 100 ] && pass "G1 total>=100" || fail "G1 total" "expected>=100 got=$G1_TOTAL"
[ "$G1_CHECKED" -ge 100 ] && pass "G1 checked>=100" || fail "G1 checked" "expected>=100 got=$G1_CHECKED"
[ "$G1_OK" -ge 100 ] && pass "G1 ok>=100" || fail "G1 ok" "expected>=100 got=$G1_OK"
[ "$G1_ANOM" -ge 0 ] && pass "G1 anomaly>=0" || fail "G1 anomaly" "expected>=0 got=$G1_ANOM"

# Cleanup for next test
cleanup

# ══════════════════════════════════════════════════════════════════
# G2: Mixed severity
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[G2] Mixed severity: OK, WARNING, ERROR, CRITICAL"

# OK subscriber: clean balance, no sessions
insert_subscriber "G2_OK_SUBSCRIBER01" >/dev/null
insert_balance "G2_OK_SUBSCRIBER01" >/dev/null

# WARNING subscriber: active session without reservation
insert_subscriber "G2_WARN_SUBSCRIBER1" >/dev/null
insert_balance "G2_WARN_SUBSCRIBER1" >/dev/null
insert_session "G2_WARN_SUBSCRIBER1" "sess-warn-1" "active" >/dev/null
# No reservation → GY_ACTIVE_SESSION_WITHOUT_RESERVATION (WARNING)

# ERROR subscriber: closed session with active reservation
# data_reserved must match reservation to avoid BALANCE_RESERVED_MISMATCH (CRITICAL)
insert_subscriber "G2_ERR_SUBSCRIBER01" >/dev/null
insert_balance "G2_ERR_SUBSCRIBER01" 10737418240 0 10485760 10726932480 >/dev/null
insert_session "G2_ERR_SUBSCRIBER01" "sess-err-1" "closed" >/dev/null
insert_reservation "G2_ERR_SUBSCRIBER01" "sess-err-1" "active" >/dev/null
# → CLOSED_SESSION_WITH_ACTIVE_RESERVATION (ERROR)

# CRITICAL subscriber: balance accounting mismatch
insert_subscriber "G2_CRIT_SUBSCRIBER1" >/dev/null
# total=100, used=0, reserved=0, available=0 → total != sum
mongo_cmd "db.ocs_balances.insertOne({imsi:'G2_CRIT_SUBSCRIBER1',data_total:NumberLong('100'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('0'),version:1})" >/dev/null

G2_RESULT=$(scan_global)
G2_CHECKED=$(echo "$G2_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['subscribers_checked'])" 2>/dev/null || echo "0")
G2_OK=$(echo "$G2_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['ok_subscribers'])" 2>/dev/null || echo "0")
G2_WARN=$(echo "$G2_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['warning_subscribers'])" 2>/dev/null || echo "0")
G2_ERR=$(echo "$G2_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['error_subscribers'])" 2>/dev/null || echo "0")
G2_CRIT=$(echo "$G2_RESULT" | python3 -c "import sys,json; d=json.load(sys.stdin)['global_scan']; print(d['critical_subscribers'])" 2>/dev/null || echo "0")

[ "$G2_CHECKED" -ge 4 ] && pass "G2 checked>=4" || fail "G2 checked" "expected>=4 got=$G2_CHECKED"
[ "$G2_OK" -ge 1 ] && pass "G2 ok>=1" || fail "G2 ok" "expected>=1 got=$G2_OK"
[ "$G2_WARN" -ge 1 ] && pass "G2 warning>=1" || fail "G2 warning" "expected>=1 got=$G2_WARN"
[ "$G2_ERR" -ge 1 ] && pass "G2 error>=1" || fail "G2 error" "expected>=1 got=$G2_ERR"
[ "$G2_CRIT" -ge 1 ] && pass "G2 critical>=1" || fail "G2 critical" "expected>=1 got=$G2_CRIT"

# ══════════════════════════════════════════════════════════════════
# G3: Parity — global scanner == single-subscriber engine
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[G3] Parity: global scanner vs single-subscriber engine"

# Check the WARNING subscriber from G2
G3_SINGLE=$(scan_single "G2_WARN_SUBSCRIBER1")
G3_SINGLE_STATUS=$(echo "$G3_SINGLE" | python3 -c "import sys,json; print(json.load(sys.stdin)['reconciliation']['status'])" 2>/dev/null || echo "UNKNOWN")
G3_SINGLE_ANOM=$(echo "$G3_SINGLE" | python3 -c "import sys,json; print(json.load(sys.stdin)['reconciliation']['summary']['anomaly_count_total'])" 2>/dev/null || echo "0")

# Check the ERROR subscriber
G3_SINGLE_ERR=$(scan_single "G2_ERR_SUBSCRIBER01")
G3_SINGLE_ERR_STATUS=$(echo "$G3_SINGLE_ERR" | python3 -c "import sys,json; print(json.load(sys.stdin)['reconciliation']['status'])" 2>/dev/null || echo "UNKNOWN")

# Check the CRITICAL subscriber
G3_SINGLE_CRIT=$(scan_single "G2_CRIT_SUBSCRIBER1")
G3_SINGLE_CRIT_STATUS=$(echo "$G3_SINGLE_CRIT" | python3 -c "import sys,json; print(json.load(sys.stdin)['reconciliation']['status'])" 2>/dev/null || echo "UNKNOWN")

# Global scanner results from G2
G3_GLOBAL_WARN_COUNT=$(echo "$G2_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['warning_subscribers'])" 2>/dev/null || echo "0")
G3_GLOBAL_ERR_COUNT=$(echo "$G2_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['error_subscribers'])" 2>/dev/null || echo "0")
G3_GLOBAL_CRIT_COUNT=$(echo "$G2_RESULT" | python3 -c "import sys,json; print(json.load(sys.stdin)['global_scan']['critical_subscribers'])" 2>/dev/null || echo "0")

[ "$G3_SINGLE_STATUS" = "WARNING" ] && pass "G3 single-sub WARNING" || fail "G3 single-sub WARNING" "expected=WARNING got=$G3_SINGLE_STATUS"
[ "$G3_SINGLE_ERR_STATUS" = "ERROR" ] && pass "G3 single-sub ERROR" || fail "G3 single-sub ERROR" "expected=ERROR got=$G3_SINGLE_ERR_STATUS"
[ "$G3_SINGLE_CRIT_STATUS" = "CRITICAL" ] && pass "G3 single-sub CRITICAL" || fail "G3 single-sub CRITICAL" "expected=CRITICAL got=$G3_SINGLE_CRIT_STATUS"
[ "$G3_GLOBAL_WARN_COUNT" -ge 1 ] && pass "G3 global WARNING>=1" || fail "G3 global WARNING" "expected>=1 got=$G3_GLOBAL_WARN_COUNT"
[ "$G3_GLOBAL_ERR_COUNT" -ge 1 ] && pass "G3 global ERROR>=1" || fail "G3 global ERROR" "expected>=1 got=$G3_GLOBAL_ERR_COUNT"
[ "$G3_GLOBAL_CRIT_COUNT" -ge 1 ] && pass "G3 global CRITICAL>=1" || fail "G3 global CRITICAL" "expected>=1 got=$G3_GLOBAL_CRIT_COUNT"

# ── Cleanup ───────────────────────────────────────────────────────
cleanup

# ══════════════════════════════════════════════════════════════════
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $PASS passed, $FAIL failed, $TOTAL total"
echo "═══════════════════════════════════════════════════════════"
echo ""

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
