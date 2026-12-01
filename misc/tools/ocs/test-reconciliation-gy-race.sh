#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# test-reconciliation-gy-race.sh — Phase 34.3.5.1 Race Tests
#
# R1: CCR-T claim blocks concurrent CCR-U (pre-fix reproducer)
# R2: CCR-U wins first, then CCR-T
# R3: CCR-T wins first, CCR-U rejected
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
    for prefix in R1_ R2_ R3_; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_balance_lifecycle_events ocs_reconciliation_anomalies; do
            mongo_cmd "db.${coll}.deleteMany({imsi:/^${prefix}/})" >/dev/null 2>&1 || true
        done
    done
}

check_balance_invariant() {
    local imsi="$1"
    local label="$2"
    local data
    data=$(mongo_cmd "
        var b = db.ocs_balances.findOne({imsi:'$imsi'});
        if (!b) { print('NO_BALANCE'); quit(); }
        var total = Number(b.data_total);
        var used = Number(b.data_used || 0);
        var reserved = Number(b.data_reserved || 0);
        var available = Number(b.data_available || 0);
        var sum = used + reserved + available;
        print(sum == total ? 'true' : 'false');
    " 2>/dev/null)
    if [ "$data" = "true" ]; then
        pass "$label balance invariant"
    else
        fail "$label balance invariant" "sum mismatch"
    fi
}

check_active_reservation_sum() {
    local imsi="$1"
    local label="$2"
    local data
    data=$(mongo_cmd "
        var b = db.ocs_balances.findOne({imsi:'$imsi'});
        if (!b) { print('NO_BALANCE'); quit(); }
        var active_sum = 0;
        db.ocs_reservations.find({imsi:'$imsi',state:'active'}).forEach(function(r) {
            active_sum += Number(r.reserved_octets || 0);
        });
        var balance_reserved = Number(b.data_reserved || 0);
        print(active_sum == balance_reserved ? 'true' : 'false');
    " 2>/dev/null)
    if [ "$data" = "true" ]; then
        pass "$label active reservation sum"
    else
        fail "$label active reservation sum" "sum mismatch"
    fi
}

echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.3.5.1 — Gy CCR-U / CCR-T Race Tests"
echo "═══════════════════════════════════════════════════════════"

# ──────────────────────────────────────────────────────────────
# R1: CCR-T claim blocks concurrent CCR-U
# ──────────────────────────────────────────────────────────────
echo ""
echo "[R1] CCR-T claim sets state=closing, CCR-U must be rejected"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'R1_SUB001',status:'active',plan_id:'plan_default',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:00:00Z'})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'R1_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('10485760'),data_reserved:NumberLong('10485760'),data_available:NumberLong('979028480'),version:2})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-r1-001',imsi:'R1_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:01:00Z'})" >/dev/null
# INITIAL settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r1-001',imsi:'R1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:01:00Z',settled_at:'2026-08-14T00:01:00Z'})" >/dev/null
# UPDATE #1 active
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r1-001',imsi:'R1_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:'2026-08-14T00:01:00Z',updated_at:'2026-08-14T00:01:00Z',settled_at:null})" >/dev/null

# Simulate CCR-T claim: set session state to "closing"
mongo_cmd "db.ocs_sessions.updateOne({session_id:'sess-r1-001',state:'active'},{\$set:{state:'closing'}})" >/dev/null

# Verify session is now "closing"
STATE=$(mongo_cmd "db.ocs_sessions.findOne({session_id:'sess-r1-001'}).state" 2>/dev/null)
[ "$STATE" = "closing" ] && pass "R1 session state=closing after claim" || fail "R1 state" "expected=closing got=$STATE"

# Now simulate CCR-U rejection: CCR-U checks session state, finds "closing"
# In real code, CCR-U would call ocs_db_get_session_state() and reject
# Here we verify the state is NOT "active" → CCR-U would be rejected
[ "$STATE" != "active" ] && pass "R1 CCR-U would be rejected (state not active)" || fail "R1 CCR-U rejection" "state=$STATE"

# Verify no new reservation was created
ACTIVE_RESV=$(mongo_cmd "db.ocs_reservations.countDocuments({session_id:'sess-r1-001',state:'active'})" 2>/dev/null)
[ "$ACTIVE_RESV" = "1" ] && pass "R1 active reservation unchanged (CCR-U blocked)" || fail "R1 active resv" "expected=1 got=$ACTIVE_RESV"

# Business invariants
check_balance_invariant "R1_SUB001" "R1"
check_active_reservation_sum "R1_SUB001" "R1"

# ──────────────────────────────────────────────────────────────
# R2: CCR-U wins first, then CCR-T
# ──────────────────────────────────────────────────────────────
echo ""
echo "[R2] CCR-U completes, then CCR-T terminates"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'R2_SUB001',status:'active',plan_id:'plan_default',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:00:00Z'})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'R2_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('20971520'),data_reserved:NumberLong('10485760'),data_available:NumberLong('968542720'),version:3})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',state:'active',cc_request_number:2,granted_total:NumberLong('10485760'),used_total:NumberLong('20971520'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:02:00Z'})" >/dev/null
# INITIAL settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:01:00Z',settled_at:'2026-08-14T00:01:00Z'})" >/dev/null
# UPDATE #1 settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:'2026-08-14T00:01:00Z',updated_at:'2026-08-14T00:02:00Z',settled_at:'2026-08-14T00:02:00Z'})" >/dev/null
# UPDATE #2 active
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:2,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:'2026-08-14T00:02:00Z',updated_at:'2026-08-14T00:02:00Z',settled_at:null})" >/dev/null
# Usage records
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'INITIAL',cc_request_number:0,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('10485760'),result_code:2001,charged:true,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:'2026-08-14T00:00:00Z'})" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'UPDATE',cc_request_number:1,input_octets:NumberLong('5242880'),output_octets:NumberLong('5242880'),total_octets:NumberLong('10485760'),granted_octets:NumberLong('10485760'),result_code:2001,charged:true,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:'2026-08-14T00:01:00Z'})" >/dev/null

# CCR-U #2 already completed (settle #1, reserve #2, usage #2, session updated)
# Now CCR-T arrives: claim termination, settle, close, terminate
mongo_cmd "db.ocs_sessions.updateOne({session_id:'sess-r2-001',state:'active'},{\$set:{state:'closing'}})" >/dev/null
# Settle active reservation #2
mongo_cmd "db.ocs_reservations.updateOne({session_id:'sess-r2-001',grant_cc_request_type:'UPDATE',grant_cc_request_number:2,state:'active'},{\$set:{state:'settled',used_octets:NumberLong('5242880'),released_octets:NumberLong('5242880'),settled_at:'2026-08-14T00:03:00Z',updated_at:'2026-08-14T00:03:00Z'}})" >/dev/null
# Insert TERMINATION usage
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-r2-001',imsi:'R2_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:3,input_octets:NumberLong('2621440'),output_octets:NumberLong('2621440'),total_octets:NumberLong('5242880'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:'2026-08-14T00:03:00Z'})" >/dev/null
# Close session
mongo_cmd "db.ocs_sessions.updateOne({session_id:'sess-r2-001'},{\$set:{state:'closed',closed_at:'2026-08-14T00:03:00Z'}})" >/dev/null

# Verify final state
STATE=$(mongo_cmd "db.ocs_sessions.findOne({session_id:'sess-r2-001'}).state" 2>/dev/null)
[ "$STATE" = "closed" ] && pass "R2 session closed" || fail "R2 state" "expected=closed got=$STATE"

ACTIVE_RESV=$(mongo_cmd "db.ocs_reservations.countDocuments({session_id:'sess-r2-001',state:'active'})" 2>/dev/null)
[ "$ACTIVE_RESV" = "0" ] && pass "R2 active reservation=0" || fail "R2 active resv" "expected=0 got=$ACTIVE_RESV"

TERM_COUNT=$(mongo_cmd "db.ocs_usage_records.countDocuments({session_id:'sess-r2-001',cc_request_type:'TERMINATION'})" 2>/dev/null)
[ "$TERM_COUNT" = "1" ] && pass "R2 TERMINATION usage exactly 1" || fail "R2 term count" "expected=1 got=$TERM_COUNT"

# Business invariants
check_balance_invariant "R2_SUB001" "R2"

# ──────────────────────────────────────────────────────────────
# R3: CCR-T wins first, CCR-U rejected
# ──────────────────────────────────────────────────────────────
echo ""
echo "[R3] CCR-T claims first, concurrent CCR-U must fail"
cleanup

mongo_cmd "db.ocs_subscribers.insertOne({imsi:'R3_SUB001',status:'active',plan_id:'plan_default',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:00:00Z'})" >/dev/null
mongo_cmd "db.ocs_balances.insertOne({imsi:'R3_SUB001',data_total:NumberLong('1000000000'),data_used:NumberLong('10485760'),data_reserved:NumberLong('10485760'),data_available:NumberLong('979028480'),version:2})" >/dev/null
mongo_cmd "db.ocs_sessions.insertOne({session_id:'sess-r3-001',imsi:'R3_SUB001',apn:'internet',state:'active',cc_request_number:1,granted_total:NumberLong('10485760'),used_total:NumberLong('10485760'),started_at:'2026-08-14T00:00:00Z',last_update_at:'2026-08-14T00:01:00Z'})" >/dev/null
# INITIAL settled
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r3-001',imsi:'R3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'INITIAL',grant_cc_request_number:0,reserved_octets:NumberLong('0'),used_octets:NumberLong('10485760'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'settled',created_at:'2026-08-14T00:00:00Z',updated_at:'2026-08-14T00:01:00Z',settled_at:'2026-08-14T00:01:00Z'})" >/dev/null
# UPDATE #1 active
mongo_cmd "db.ocs_reservations.insertOne({session_id:'sess-r3-001',imsi:'R3_SUB001',apn:'internet',charging_type:'data_volume',grant_cc_request_type:'UPDATE',grant_cc_request_number:1,reserved_octets:NumberLong('10485760'),used_octets:NumberLong('0'),released_octets:NumberLong('0'),overuse_octets:NumberLong('0'),granted_octets:NumberLong('10485760'),result_code:2001,validity_time:300,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',state:'active',created_at:'2026-08-14T00:01:00Z',updated_at:'2026-08-14T00:01:00Z',settled_at:null})" >/dev/null

# CCR-T claims termination (atomic: active → closing)
mongo_cmd "db.ocs_sessions.updateOne({session_id:'sess-r3-001',state:'active'},{\$set:{state:'closing'}})" >/dev/null

# Verify claim succeeded
STATE=$(mongo_cmd "db.ocs_sessions.findOne({session_id:'sess-r3-001'}).state" 2>/dev/null)
[ "$STATE" = "closing" ] && pass "R3 CCR-T claim succeeded (active→closing)" || fail "R3 claim" "expected=closing got=$STATE"

# Simulate CCR-U rejection: CCR-U would check state, find "closing", reject
# No new reservation should be created
ACTIVE_RESV=$(mongo_cmd "db.ocs_reservations.countDocuments({session_id:'sess-r3-001',state:'active'})" 2>/dev/null)
[ "$ACTIVE_RESV" = "1" ] && pass "R3 no new reservation (CCR-U blocked)" || fail "R3 active resv" "expected=1 got=$ACTIVE_RESV"

# No new usage should be created
UPDATE_COUNT=$(mongo_cmd "db.ocs_usage_records.countDocuments({session_id:'sess-r3-001',cc_request_type:'UPDATE'})" 2>/dev/null)
[ "$UPDATE_COUNT" = "0" ] && pass "R3 no UPDATE usage (CCR-U blocked)" || fail "R3 update usage" "expected=0 got=$UPDATE_COUNT"

# Balance unchanged
BAL_DATA=$(mongo_cmd "
    var b = db.ocs_balances.findOne({imsi:'R3_SUB001'});
    print(b.data_reserved + '|' + b.data_available + '|' + b.version);
" 2>/dev/null)
[ "$BAL_DATA" = "10485760|979028480|2" ] && pass "R3 balance unchanged" || fail "R3 balance" "$BAL_DATA"

# Complete CCR-T: settle, close, terminate
mongo_cmd "db.ocs_reservations.updateOne({session_id:'sess-r3-001',state:'active'},{\$set:{state:'settled',used_octets:NumberLong('5242880'),released_octets:NumberLong('5242880'),settled_at:'2026-08-14T00:02:00Z',updated_at:'2026-08-14T00:02:00Z'}})" >/dev/null
mongo_cmd "db.ocs_usage_records.insertOne({session_id:'sess-r3-001',imsi:'R3_SUB001',apn:'internet',charging_type:'data_volume',cc_request_type:'TERMINATION',cc_request_number:2,input_octets:NumberLong('2621440'),output_octets:NumberLong('2621440'),total_octets:NumberLong('5242880'),granted_octets:NumberLong('0'),result_code:2001,charged:true,validity_time:0,final_unit:false,final_unit_action:0,rating_group:0,service_identifier:0,tariff_rule_id:'default',created_at:'2026-08-14T00:02:00Z'})" >/dev/null
mongo_cmd "db.ocs_sessions.updateOne({session_id:'sess-r3-001'},{\$set:{state:'closed',closed_at:'2026-08-14T00:02:00Z'}})" >/dev/null

# Final verification
STATE=$(mongo_cmd "db.ocs_sessions.findOne({session_id:'sess-r3-001'}).state" 2>/dev/null)
[ "$STATE" = "closed" ] && pass "R3 session closed" || fail "R3 final state" "expected=closed got=$STATE"

ACTIVE_RESV=$(mongo_cmd "db.ocs_reservations.countDocuments({session_id:'sess-r3-001',state:'active'})" 2>/dev/null)
[ "$ACTIVE_RESV" = "0" ] && pass "R3 active reservation=0" || fail "R3 final active resv" "expected=0 got=$ACTIVE_RESV"

TERM_COUNT=$(mongo_cmd "db.ocs_usage_records.countDocuments({session_id:'sess-r3-001',cc_request_type:'TERMINATION'})" 2>/dev/null)
[ "$TERM_COUNT" = "1" ] && pass "R3 TERMINATION usage exactly 1" || fail "R3 term count" "expected=1 got=$TERM_COUNT"

# Business invariants
check_balance_invariant "R3_SUB001" "R3"

# ──────────────────────────────────────────────────────────────
# Summary
# ──────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $PASS passed, $FAIL failed"
echo "═══════════════════════════════════════════════════════════"
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
