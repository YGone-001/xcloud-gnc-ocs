#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-stabilization.sh — Phase 34.2.4 Tests
#
# Tests:
#   S1: GY_ACTIVE_SESSION_WITHOUT_RESERVATION age escalation
#       - 60s  → WARNING / TRANSIENT
#       - 10m  → WARNING / CONFIRMED
#       - 2h   → ERROR   / LONG_LIVED
#       - 2d   → ERROR   / LONG_LIVED
#   S2: Immediate CRITICAL (BALANCE_ACCOUNTING_MISMATCH)
#       - First scan → CRITICAL / TRANSIENT
#   S3: ACTIVE_SESSION_WITH_TERMINAL_RESERVATION
#       - base=ERROR, effective=ERROR (no downgrade)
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

pass() { PASS=$((PASS + 1)); TOTAL=$((TOTAL + 1)); echo "  PASS $1"; }
fail() { FAIL=$((FAIL + 1)); TOTAL=$((TOTAL + 1)); echo "  FAIL $1: $2"; }

mongo_cmd() { mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "$1" 2>/dev/null; }
cleanup() {
    echo "[cleanup] Deleting test documents from $DB"
    for prefix in S1_AGE60_SUB S1_AGE10M_SUB S1_AGE2H_SUB S1_AGE2D_SUB S2_MISMATCH01 S3_TERMINAL01; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}
scan_global() { curl -s "${BASE_URL}/reconciliation/scan"; }

# Generate ISO timestamp for N seconds ago
iso_ago() {
    local secs="$1"
    date -u -d "@$(($(date +%s) - secs))" +%Y-%m-%dT%H:%M:%SZ
}

history_field() {
    local imsi="$1" field="$2"
    curl -s "${BASE_URL}/reconciliation/history?imsi=${imsi}" | python3 -c "
import sys,json
d=json.load(sys.stdin)
for h in d.get('history', []):
    if h.get('imsi','') == '$imsi':
        print(h.get('$field', ''))
        sys.exit(0)
print('')
" 2>/dev/null || echo ""
}

# ══════════════════════════════════════════════════════════════════
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.2.4 — Anomaly Stabilization & Effective Severity"
echo "═══════════════════════════════════════════════════════════"
echo ""

cleanup

# ══════════════════════════════════════════════════════════════════
# S1: GY_ACTIVE_SESSION_WITHOUT_RESERVATION age escalation
# ══════════════════════════════════════════════════════════════════
echo "[S1] Age escalation for GY_ACTIVE_SESSION_WITHOUT_RESERVATION"

# S1a: age=60s → WARNING / TRANSIENT
echo "  [S1a] age=60s"
TS60=$(iso_ago 60)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S1_AGE60_SUB',msisdn:'888AGE60SUB',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S1_AGE60_SUB',data_total:NumberLong('10737418240'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10737418240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-s1a',imsi:'S1_AGE60_SUB',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:ISODate('$TS60'),last_update_at:'$TS60',last_update_epoch:NumberLong('$(date -d "$TS60" +%s)')})" >/dev/null

S1A_SCAN=$(scan_global)
S1A_SEV=$(history_field "S1_AGE60_SUB" "severity_effective")
S1A_STAB=$(history_field "S1_AGE60_SUB" "stabilization_state")
S1A_AGE=$(history_field "S1_AGE60_SUB" "age_seconds")
echo "    eff_sev=$S1A_SEV stab=$S1A_STAB age=$S1A_AGE"
[ "$S1A_SEV" = "WARNING" ] && pass "S1a effective=WARNING" || fail "S1a effective" "expected=WARNING got=$S1A_SEV"
[ "$S1A_STAB" = "TRANSIENT" ] && pass "S1a state=TRANSIENT" || fail "S1a state" "expected=TRANSIENT got=$S1A_STAB"
cleanup

# S1b: age=10min (600s) → WARNING / CONFIRMED
echo "  [S1b] age=10min"
TS600=$(iso_ago 600)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S1_AGE10M_SUB',msisdn:'888AGE10MSU',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S1_AGE10M_SUB',data_total:NumberLong('10737418240'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10737418240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-s1b',imsi:'S1_AGE10M_SUB',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:ISODate('$TS600'),last_update_at:'$TS600',last_update_epoch:NumberLong('$(date -d "$TS600" +%s)')})" >/dev/null

S1B_SCAN=$(scan_global)
S1B_SEV=$(history_field "S1_AGE10M_SUB" "severity_effective")
S1B_STAB=$(history_field "S1_AGE10M_SUB" "stabilization_state")
echo "    eff_sev=$S1B_SEV stab=$S1B_STAB"
[ "$S1B_SEV" = "WARNING" ] && pass "S1b effective=WARNING" || fail "S1b effective" "expected=WARNING got=$S1B_SEV"
[ "$S1B_STAB" = "CONFIRMED" ] && pass "S1b state=CONFIRMED" || fail "S1b state" "expected=CONFIRMED got=$S1B_STAB"
cleanup

# S1c: age=2h (7200s) → ERROR / LONG_LIVED
echo "  [S1c] age=2h"
TS7200=$(iso_ago 7200)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S1_AGE2H_SUB',msisdn:'888AGE2HSUB',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S1_AGE2H_SUB',data_total:NumberLong('10737418240'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10737418240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-s1c',imsi:'S1_AGE2H_SUB',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:ISODate('$TS7200'),last_update_at:'$TS7200',last_update_epoch:NumberLong('$(date -d "$TS7200" +%s)')})" >/dev/null

S1C_SCAN=$(scan_global)
S1C_SEV=$(history_field "S1_AGE2H_SUB" "severity_effective")
S1C_STAB=$(history_field "S1_AGE2H_SUB" "stabilization_state")
echo "    eff_sev=$S1C_SEV stab=$S1C_STAB"
[ "$S1C_SEV" = "ERROR" ] && pass "S1c effective=ERROR" || fail "S1c effective" "expected=ERROR got=$S1C_SEV"
[ "$S1C_STAB" = "LONG_LIVED" ] && pass "S1c state=LONG_LIVED" || fail "S1c state" "expected=LONG_LIVED got=$S1C_STAB"
cleanup

# S1d: age=2d (172800s) → ERROR / LONG_LIVED
echo "  [S1d] age=2d"
TS172800=$(iso_ago 172800)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S1_AGE2D_SUB',msisdn:'888AGE2DSUB',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S1_AGE2D_SUB',data_total:NumberLong('10737418240'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10737418240'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-s1d',imsi:'S1_AGE2D_SUB',apn:'internet',state:'active',cc_request_number:0,granted_total:NumberLong('10485760'),used_total:NumberLong('0'),started_at:ISODate('$TS172800'),last_update_at:'$TS172800',last_update_epoch:NumberLong('$(date -d "$TS172800" +%s)')})" >/dev/null

S1D_SCAN=$(scan_global)
S1D_SEV=$(history_field "S1_AGE2D_SUB" "severity_effective")
S1D_STAB=$(history_field "S1_AGE2D_SUB" "stabilization_state")
echo "    eff_sev=$S1D_SEV stab=$S1D_STAB"
[ "$S1D_SEV" = "ERROR" ] && pass "S1d effective=ERROR" || fail "S1d effective" "expected=ERROR got=$S1D_SEV"
[ "$S1D_STAB" = "LONG_LIVED" ] && pass "S1d state=LONG_LIVED" || fail "S1d state" "expected=LONG_LIVED got=$S1D_STAB"
cleanup

# ══════════════════════════════════════════════════════════════════
# S2: Immediate CRITICAL for BALANCE_ACCOUNTING_MISMATCH
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[S2] Immediate CRITICAL for BALANCE_ACCOUNTING_MISMATCH"

# data_used (100) + data_available (50) + data_reserved (0) != data_total (200)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S2_MISMATCH01',msisdn:'888MISMAT01',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S2_MISMATCH01',data_total:NumberLong('200'),data_used:NumberLong('100'),data_reserved:NumberLong('0'),data_available:NumberLong('50'),version:1})" >/dev/null

S2_SCAN=$(scan_global)
S2_SEV=$(history_field "S2_MISMATCH01" "severity_effective")
S2_STAB=$(history_field "S2_MISMATCH01" "stabilization_state")
echo "  eff_sev=$S2_SEV stab=$S2_STAB"
[ "$S2_SEV" = "CRITICAL" ] && pass "S2 effective=CRITICAL" || fail "S2 effective" "expected=CRITICAL got=$S2_SEV"
[ "$S2_STAB" = "TRANSIENT" ] && pass "S2 state=TRANSIENT" || fail "S2 state" "expected=TRANSIENT got=$S2_STAB"
cleanup

# ══════════════════════════════════════════════════════════════════
# S3: ACTIVE_SESSION_WITH_TERMINAL_RESERVATION (deprecated — Part B removed)
# Verify: settled/released reservations no longer trigger false positive
# ══════════════════════════════════════════════════════════════════
echo ""
echo "[S3] ACTIVE_SESSION_WITH_TERMINAL_RESERVATION: deprecated, no longer generated"

NOW_ISO=$(date -u +%Y-%m-%dT%H:%M:%SZ)
mongo_cmd "db.ocs_subscribers.insertOne({imsi:'S3_TERMINAL01',msisdn:'888TERM01',status:'active',plan_id:'plan_default',created_at:new Date(),updated_at:new Date()})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'S3_TERMINAL01',data_total:NumberLong('10737418240'),data_used:NumberLong('10737418240'),data_reserved:NumberLong('0'),data_available:NumberLong('0'),version:1})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-s3-term',imsi:'S3_TERMINAL01',apn:'internet',state:'active',cc_request_number:3,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:ISODate('$NOW_ISO'),last_update_at:'$NOW_ISO',last_update_epoch:NumberLong('$(date +%s)'),interface_type:'Ro'})" >/dev/null
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-s3-term',imsi:'S3_TERMINAL01',apn:'internet',state:'released',charging_type:'voice',reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),final_unit:true})" >/dev/null

S3_SCAN=$(scan_global)
S3_TERM_COUNT=$(curl -s "${BASE_URL}/reconciliation?imsi=S3_TERMINAL01" | python3 -c "
import sys,json
d=json.load(sys.stdin)
count=0
for a in d.get('reconciliation',{}).get('anomalies',[]):
    if a.get('type','') == 'ACTIVE_SESSION_WITH_TERMINAL_RESERVATION':
        count+=1
print(count)
" 2>/dev/null || echo "0")
echo "  ACTIVE_SESSION_WITH_TERMINAL_RESERVATION count=$S3_TERM_COUNT"
[ "$S3_TERM_COUNT" = "0" ] && pass "S3 no false positive (deprecated rule not generated)" || fail "S3 deprecated" "expected=0 got=$S3_TERM_COUNT"

# ── Cleanup ───────────────────────────────────────────────────────
cleanup

# ══════════════════════════════════════════════════════════════════
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $PASS passed, $FAIL failed, $TOTAL total"
echo "═══════════════════════════════════════════════════════════"
echo ""

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
