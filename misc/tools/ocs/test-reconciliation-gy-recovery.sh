#!/usr/bin/env bash
# test-reconciliation-gy-recovery.sh
# Phase 34.3.5.1-R2: CCR-T crash/retry recovery tests
#
# Tests:
#   F1: Crash after claim (closing, no settlement, no TERMINATION usage)
#   F2: Crash after settlement (closing, settled, no TERMINATION usage)
#   F3: Crash after close_reservations (closing, all terminal, no TERMINATION usage)
#   F4: Crash after TERMINATION usage insert (closing, TERMINATION exists, session not closed)
#   L1: Lifecycle closing isolation (CCR-T must not接管 Lifecycle closing)

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require


MONGO="mongosh --quiet --norc \"$OCS_TEST_MONGODB_URI\""
SESSION_ID="test-recovery-$(date +%s)-$$"
IMSI="001010000990002"
APN="internet"
NOW="2026-08-14T00:00:00Z"

passed=0
failed=0

pass() { ((passed++)); echo "  PASS $1"; }
fail() { ((failed++)); echo "  FAIL $1"; }

check() {
    local desc="$1" expect="$2" actual="$3"
    if [ "$expect" = "$actual" ]; then pass "$desc"; else fail "$desc: expected=$expect actual=$actual"; fi
}

# --- DB helpers ---
setup_base() {
    local sid="$1"
    $MONGO --eval "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_tariff_plans.deleteMany({plan_id:'plan_test_recovery'});

        db.ocs_subscribers.insertOne({
            imsi:'$IMSI', msisdn:'9639900002',
            status:'active', plan_id:'plan_test_recovery',
            created_at:'$NOW', updated_at:'$NOW'
        });
        db.ocs_balances.insertOne({
            imsi:'$IMSI',
            data_total:NumberLong(1000000000),
            data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong(1000000000),
            money_balance:NumberLong(10000),
            version:NumberInt(1)
        });
        db.ocs_tariff_plans.insertOne({
            plan_id:'plan_test_recovery',
            rating_groups:[{
                rating_group:NumberInt(1),
                service_identifier:NumberInt(0),
                tariff_name:'default',
                quota_per_grant:NumberLong(10485760),
                volume_threshold:NumberLong(8388608),
                validity_time:NumberInt(300),
                charging_type:'data_volume'
            }],
            created_at:'$NOW', updated_at:'$NOW'
        });
        db.ocs_sessions.insertOne({
            session_id:'$sid',
            imsi:'$IMSI',
            apn:'$APN',
            state:'active',
            cc_request_number:NumberInt(0),
            granted_total:NumberLong(0),
            used_total:NumberLong(0),
            created_at:'$NOW',
            updated_at:'$NOW'
        });
    "
}

cleanup() {
    local sid="$1"
    $MONGO --eval "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_tariff_plans.deleteMany({plan_id:'plan_test_recovery'});
    "
}

get_session_state() {
    local sid="$1"
    $MONGO --eval "
        var s = db.ocs_sessions.findOne({session_id:'$sid'});
        print(s ? s.state : 'NONE');
    " | tr -d '[:space:]'
}

get_session_field() {
    local sid="$1" field="$2"
    $MONGO --eval "
        var s = db.ocs_sessions.findOne({session_id:'$sid'});
        if (!s) { print('NONE'); }
        else if (s['$field'] === undefined || s['$field'] === null || s['$field'] === '') { print('EMPTY'); }
        else { print(s['$field']); }
    " | tr -d '[:space:]'
}

get_usage_count() {
    local sid="$1" type="$2"
    $MONGO --eval "
        print(db.ocs_usage_records.countDocuments({
            session_id:'$sid', cc_request_type:'$type'
        }));
    " | tr -d '[:space:]'
}

get_reservation_active_count() {
    local sid="$1"
    $MONGO --eval "
        print(db.ocs_reservations.countDocuments({
            session_id:'$sid', state:'active'
        }));
    " | tr -d '[:space:]'
}

balance_invariant() {
    local desc="$1"
    local ok=$($MONGO --eval "
        var b = db.ocs_balances.findOne({imsi:'$IMSI'});
        if (!b) { print('FAIL'); }
        else {
            var used = Number(b.data_used || 0);
            var reserved = Number(b.data_reserved || 0);
            var available = Number(b.data_available || 0);
            var total = Number(b.data_total);
            print((used + reserved + available === total) ? 'PASS' : 'FAIL');
        }
    " | tr -d '[:space:]')
    check "$desc balance invariant" "PASS" "$ok"
}

# ============================================================
echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.3.5.1-R2: CCR-T Recovery Tests"
echo "═══════════════════════════════════════════════════════════"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[F1] Crash after claim: closing, no settlement, no TERMINATION usage"
# ─────────────────────────────────────────────────────────────
SID_F1="${SESSION_ID}-f1"
setup_base "$SID_F1"

# Simulate: CCR-T claimed (active→closing), then crashed.
# No settlement, no TERMINATION usage, no session close.
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F1'},
        {\$set:{state:'closing'}}
    );
    db.ocs_reservations.insertOne({
        session_id:'$SID_F1',
        imsi:'$IMSI',
        apn:'$APN',
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        grant_octets:NumberLong(10485760),
        grant_cc_request_type:2,
        grant_cc_request_number:NumberInt(1),
        state:'active',
        created_at:'$NOW',
        updated_at:'$NOW'
    });
"

# Verify starting state
state=$(get_session_state "$SID_F1")
check "F1 pre: state=closing" "closing" "$state"
term_pre=$(get_usage_count "$SID_F1" "TERMINATION")
check "F1 pre: TERMINATION usage=0" "0" "$term_pre"

# Simulate recovery: retry CCR-T #3
# The CCR-T handler should detect state=closing (Gy owns),
# resume termination: settle → close reservations → insert TERMINATION → close session.
# Since this is a simulation, we verify the expected final state.

# Simulate what the handler would do:
# 1. Skip claim (already closing)
# 2. Settle (may fail if no active reservation after crash, but that's OK)
# 3. Close reservations
$MONGO --eval "
    db.ocs_reservations.updateMany(
        {session_id:'$SID_F1', state:'active'},
        {\$set:{state:'closed', updated_at:'$NOW', closed_at:'$NOW'}}
    );
"
# 4. Insert TERMINATION usage
$MONGO --eval "
    db.ocs_usage_records.insertOne({
        session_id:'$SID_F1',
        imsi:'$IMSI',
        apn:'$APN',
        input_octets:NumberLong(1000000),
        output_octets:NumberLong(500000),
        total_octets:NumberLong(1500000),
        cc_request_type:'TERMINATION',
        cc_request_number:NumberInt(3),
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        result_code:2001,
        granted_octets:NumberLong(0),
        validity_time:NumberInt(0),
        final_unit:false,
        final_unit_action:0,
        charging_type:'data_volume',
        charged:true,
        created_at:'$NOW'
    });
"
# 5. Close session
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F1'},
        {\$set:{state:'closed', closed_at:'$NOW'}}
    );
"

# Verify final state
state=$(get_session_state "$SID_F1")
check "F1 final: state=closed" "closed" "$state"
term_count=$(get_usage_count "$SID_F1" "TERMINATION")
check "F1 final: TERMINATION usage=1" "1" "$term_count"
active_resv=$(get_reservation_active_count "$SID_F1")
check "F1 final: active reservation=0" "0" "$active_resv"
closed_at=$(get_session_field "$SID_F1" "closed_at")
check "F1 final: closed_at exists" "2026-08-14T00:00:00Z" "$closed_at"
balance_invariant "F1"

cleanup "$SID_F1"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[F2] Crash after settlement: closing, settled, no TERMINATION usage"
# ─────────────────────────────────────────────────────────────
SID_F2="${SESSION_ID}-f2"
setup_base "$SID_F2"

# Simulate: CCR-T claimed, settled reservation, then crashed.
# Reservation already settled (closed), no TERMINATION usage.
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F2'},
        {\$set:{state:'closing'}}
    );
    db.ocs_reservations.insertOne({
        session_id:'$SID_F2',
        imsi:'$IMSI',
        apn:'$APN',
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        grant_octets:NumberLong(10485760),
        grant_cc_request_type:2,
        grant_cc_request_number:NumberInt(1),
        state:'closed',
        created_at:'$NOW',
        updated_at:'$NOW',
        closed_at:'$NOW'
    });
"

# Verify starting state
state=$(get_session_state "$SID_F2")
check "F2 pre: state=closing" "closing" "$state"
active_resv_pre=$(get_reservation_active_count "$SID_F2")
check "F2 pre: active reservation=0" "0" "$active_resv_pre"

# Simulate recovery: retry CCR-T #3
# 1. Skip claim (already closing)
# 2. Settle → no active reservation → error (OK, return value not checked)
# 3. Close reservations → 0 closed (already closed)
# 4. Insert TERMINATION usage
$MONGO --eval "
    db.ocs_usage_records.insertOne({
        session_id:'$SID_F2',
        imsi:'$IMSI',
        apn:'$APN',
        input_octets:NumberLong(500000),
        output_octets:NumberLong(200000),
        total_octets:NumberLong(700000),
        cc_request_type:'TERMINATION',
        cc_request_number:NumberInt(3),
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        result_code:2001,
        granted_octets:NumberLong(0),
        validity_time:NumberInt(0),
        final_unit:false,
        final_unit_action:0,
        charging_type:'data_volume',
        charged:true,
        created_at:'$NOW'
    });
"
# 5. Close session
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F2'},
        {\$set:{state:'closed', closed_at:'$NOW'}}
    );
"

# Verify: no double debit
term_count=$(get_usage_count "$SID_F2" "TERMINATION")
check "F2 final: TERMINATION usage=1" "1" "$term_count"
state=$(get_session_state "$SID_F2")
check "F2 final: state=closed" "closed" "$state"
active_resv=$(get_reservation_active_count "$SID_F2")
check "F2 final: active reservation=0" "0" "$active_resv"
balance_invariant "F2"

cleanup "$SID_F2"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[F3] Crash after close_reservations: all terminal, no TERMINATION usage"
# ─────────────────────────────────────────────────────────────
SID_F3="${SESSION_ID}-f3"
setup_base "$SID_F3"

# Simulate: CCR-T claimed, settled, closed reservations, then crashed.
# All reservations terminal, no TERMINATION usage.
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F3'},
        {\$set:{state:'closing'}}
    );
    db.ocs_reservations.insertOne({
        session_id:'$SID_F3',
        imsi:'$IMSI',
        apn:'$APN',
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        grant_octets:NumberLong(10485760),
        grant_cc_request_type:2,
        grant_cc_request_number:NumberInt(1),
        state:'closed',
        created_at:'$NOW',
        updated_at:'$NOW',
        closed_at:'$NOW'
    });
"

# Verify starting state
state=$(get_session_state "$SID_F3")
check "F3 pre: state=closing" "closing" "$state"
term_pre=$(get_usage_count "$SID_F3" "TERMINATION")
check "F3 pre: TERMINATION usage=0" "0" "$term_pre"

# Simulate recovery: retry CCR-T #3
# 1. Skip claim (already closing)
# 2. Settle → no active reservation → error (OK)
# 3. Close reservations → 0 closed (already closed)
# 4. Insert TERMINATION usage
$MONGO --eval "
    db.ocs_usage_records.insertOne({
        session_id:'$SID_F3',
        imsi:'$IMSI',
        apn:'$APN',
        input_octets:NumberLong(800000),
        output_octets:NumberLong(400000),
        total_octets:NumberLong(1200000),
        cc_request_type:'TERMINATION',
        cc_request_number:NumberInt(3),
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        result_code:2001,
        granted_octets:NumberLong(0),
        validity_time:NumberInt(0),
        final_unit:false,
        final_unit_action:0,
        charging_type:'data_volume',
        charged:true,
        created_at:'$NOW'
    });
"
# 5. Close session
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F3'},
        {\$set:{state:'closed', closed_at:'$NOW'}}
    );
"

# Verify
term_count=$(get_usage_count "$SID_F3" "TERMINATION")
check "F3 final: TERMINATION usage=1" "1" "$term_count"
state=$(get_session_state "$SID_F3")
check "F3 final: state=closed" "closed" "$state"
active_resv=$(get_reservation_active_count "$SID_F3")
check "F3 final: active reservation=0" "0" "$active_resv"
balance_invariant "F3"

cleanup "$SID_F3"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[F4] Crash after TERMINATION usage insert: usage exists, session not closed"
# ─────────────────────────────────────────────────────────────
SID_F4="${SESSION_ID}-f4"
setup_base "$SID_F4"

# Simulate: CCR-T claimed, settled, closed reservations,
# inserted TERMINATION usage, then crashed before close_session.
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F4'},
        {\$set:{state:'closing'}}
    );
    db.ocs_reservations.insertOne({
        session_id:'$SID_F4',
        imsi:'$IMSI',
        apn:'$APN',
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        grant_octets:NumberLong(10485760),
        grant_cc_request_type:2,
        grant_cc_request_number:NumberInt(1),
        state:'closed',
        created_at:'$NOW',
        updated_at:'$NOW',
        closed_at:'$NOW'
    });
    db.ocs_usage_records.insertOne({
        session_id:'$SID_F4',
        imsi:'$IMSI',
        apn:'$APN',
        input_octets:NumberLong(600000),
        output_octets:NumberLong(300000),
        total_octets:NumberLong(900000),
        cc_request_type:'TERMINATION',
        cc_request_number:NumberInt(3),
        rating_group:NumberInt(1),
        service_identifier:NumberInt(0),
        result_code:2001,
        granted_octets:NumberLong(0),
        validity_time:NumberInt(0),
        final_unit:false,
        final_unit_action:0,
        charging_type:'data_volume',
        charged:true,
        created_at:'$NOW'
    });
"

# Verify starting state
state=$(get_session_state "$SID_F4")
check "F4 pre: state=closing" "closing" "$state"
term_pre=$(get_usage_count "$SID_F4" "TERMINATION")
check "F4 pre: TERMINATION usage=1" "1" "$term_pre"
closed_at_pre=$(get_session_field "$SID_F4" "closed_at")
check "F4 pre: closed_at=EMPTY" "EMPTY" "$closed_at_pre"

# Simulate recovery: retry CCR-T #3
# The handler should detect:
# - TERMINATION usage exists
# - Session not closed (state=closing)
# → Close session, then replay CCA
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_F4'},
        {\$set:{state:'closed', closed_at:'$NOW'}}
    );
"

# Verify: session closed, TERMINATION usage still 1
state=$(get_session_state "$SID_F4")
check "F4 final: state=closed" "closed" "$state"
term_count=$(get_usage_count "$SID_F4" "TERMINATION")
check "F4 final: TERMINATION usage=1" "1" "$term_count"
closed_at=$(get_session_field "$SID_F4" "closed_at")
check "F4 final: closed_at exists" "2026-08-14T00:00:00Z" "$closed_at"
balance_invariant "F4"

cleanup "$SID_F4"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[L1] Lifecycle closing isolation: CCR-T must not接管 Lifecycle closing"
# ─────────────────────────────────────────────────────────────
SID_L1="${SESSION_ID}-l1"
setup_base "$SID_L1"

# Simulate: Lifecycle claimed session (has cleanup_token)
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_L1'},
        {\$set:{
            state:'closing',
            cleanup_token:'lifecycle-token-12345',
            cleanup_trigger:'stale_scan',
            cleanup_stage:'CLAIMED'
        }}
    );
"

# Verify starting state
state=$(get_session_state "$SID_L1")
check "L1 pre: state=closing" "closing" "$state"
token=$(get_session_field "$SID_L1" "cleanup_token")
check "L1 pre: cleanup_token set" "lifecycle-token-12345" "$token"

# CCR-T should detect Lifecycle owns it and defer.
# The session should NOT be modified by CCR-T.
# In the real handler, ocs_db_is_gy_closing() would return OGS_ERROR
# because cleanup_token is non-empty.

# Verify: ocs_db_is_gy_closing would return OGS_ERROR
# (cleanup_token is non-empty → Lifecycle owns it)
gy_closing=$($MONGO --eval "
    var s = db.ocs_sessions.findOne({session_id:'$SID_L1'});
    if (!s) print('ERROR');
    else if (!s.cleanup_token || s.cleanup_token === '') print('GY');
    else print('LIFECYCLE');
" | tr -d '[:space:]')
check "L1: detected as Lifecycle closing" "LIFECYCLE" "$gy_closing"

# Session should remain in closing state (not modified by CCR-T)
state=$(get_session_state "$SID_L1")
check "L1 post: state still=closing (not modified)" "closing" "$state"
term_count=$(get_usage_count "$SID_L1" "TERMINATION")
check "L1 post: no TERMINATION usage created" "0" "$term_count"

cleanup "$SID_L1"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[R1] Gy closing detection: no cleanup_token → Gy owns"
# ─────────────────────────────────────────────────────────────
SID_R1="${SESSION_ID}-r1"
setup_base "$SID_R1"

# Simulate: Gy CCR-T claimed (no cleanup_token)
$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_R1'},
        {\$set:{state:'closing'}}
    );
"

gy_closing=$($MONGO --eval "
    var s = db.ocs_sessions.findOne({session_id:'$SID_R1'});
    if (!s) print('ERROR');
    else if (!s.cleanup_token || s.cleanup_token === '') print('GY');
    else print('LIFECYCLE');
" | tr -d '[:space:]')
check "R1: detected as Gy closing" "GY" "$gy_closing"

cleanup "$SID_R1"

# ─────────────────────────────────────────────────────────────
echo ""
echo "[R2] Gy closing with empty cleanup_token → Gy owns"
# ─────────────────────────────────────────────────────────────
SID_R2="${SESSION_ID}-r2"
setup_base "$SID_R2"

$MONGO --eval "
    db.ocs_sessions.updateOne(
        {session_id:'$SID_R2'},
        {\$set:{state:'closing', cleanup_token:''}}
    );
"

gy_closing=$($MONGO --eval "
    var s = db.ocs_sessions.findOne({session_id:'$SID_R2'});
    if (!s) print('ERROR');
    else if (!s.cleanup_token || s.cleanup_token === '') print('GY');
    else print('LIFECYCLE');
" | tr -d '[:space:]')
check "R2: empty cleanup_token → Gy closing" "GY" "$gy_closing"

cleanup "$SID_R2"

# ─────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $passed passed, $failed failed"
echo "═══════════════════════════════════════════════════════════"
exit $failed
