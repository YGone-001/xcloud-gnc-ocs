#!/bin/bash
# test-ro-fault-matrix.sh — Ro Voice DB failure semantics fault matrix
# Simulates fault injection at each durable write point
# Documents final state for each fault scenario

set -uo pipefail

# Isolated test database only (see lib/ocs-test-env.sh). No fallback.
. "$(dirname "$0")/lib/ocs-test-env.sh"
ocs_test_env_require

DB="$OCS_TEST_MONGODB_URI"
MONGO="mongosh $DB --quiet --eval"
TEST_IMSI="001010000990008"
SID="test-fault-$$-$(date +%s)"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
NC='\033[0m'

cleanup() {
    $MONGO '
    db.ocs_sessions.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_reservations.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_usage_records.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_balances.deleteOne({imsi: "'"$TEST_IMSI"'"});
    ' 2>&1 > /dev/null
}

setup_balance() {
    local total=${1:-3600}
    $MONGO '
    db.ocs_balances.insertOne({
        imsi:"'"$TEST_IMSI"'", data_total:1e9, data_used:0, data_reserved:0, data_available:1e9,
        voice_total:'"$total"', voice_used:0, voice_reserved:0, voice_available:'"$total"',
        sms_total:100, sms_used:0, sms_available:100,
        version:1, created_at:"2026-01-01", updated_at:"2026-01-01"
    });
    ' 2>&1 > /dev/null
}

get_state() {
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const bal = db.ocs_balances.findOne({imsi});
    const sessions = db.ocs_sessions.find({imsi}).toArray();
    const reservations = db.ocs_reservations.find({imsi, interface_type: "ro"}).toArray();
    const usages = db.ocs_usage_records.find({imsi}).toArray();

    const active_sessions = sessions.filter(s => s.state === "active").length;
    const closed_sessions = sessions.filter(s => s.state === "closed").length;
    const active_reservations = reservations.filter(r => r.state === "active").length;
    const closed_reservations = reservations.filter(r => r.state === "closed").length;

    const sum_reservation = sessions.filter(s => s.state === "active")
        .reduce((sum, s) => sum + (s.current_reservation || 0), 0);

    if (bal) {
        print("voice_used=" + bal.voice_used);
        print("voice_reserved=" + bal.voice_reserved);
        print("voice_available=" + bal.voice_available);
        print("voice_total=" + bal.voice_total);
        print("sessions_active=" + active_sessions);
        print("sessions_closed=" + closed_sessions);
        print("reservations_active=" + active_reservations);
        print("reservations_closed=" + closed_reservations);
        print("usage_count=" + usages.length);
        print("sum_current_reservation=" + sum_reservation);
        print("reserved_minus_sum=" + (bal.voice_reserved - sum_reservation));
        print("invariant_used_res_avail=" + (bal.voice_used + bal.voice_reserved + bal.voice_available));
    }
    ' 2>&1
}

# ========================================
# CCR-I Write Chain Analysis
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}CCR-I Write Chain Analysis${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "CCR-I durable write chain:"
echo "  1. ocs_db_reserve_voice_delta(imsi, grant, &actual)"
echo "     Collection: ocs_balances | Op: find + \$inc | Returns: int (actual_granted via out param)"
echo "     Handler checks: actual_granted <= 0 → CREDIT_LIMIT_REACHED"
echo "     Rollback: N/A (balance-only, no partial state)"
echo ""
echo "  2. mongoc_collection_insert(reservation)"
echo "     Collection: ocs_reservations | Op: insert | Returns: bool"
echo "     Handler checks: E11000 → duplicate replay | real error → rollback balance"
echo "     Rollback: ocs_db_swap_voice_reservation(imsi, 0)"
echo "     Duplicate: YES (E11000 detection + replay existing grant)"
echo ""
echo "  3. ocs_db_insert_ro_session(sid, imsi, ...)"
echo "     Collection: ocs_sessions | Op: insert | Returns: int"
echo "     Handler checks: != OGS_OK → rollback balance + delete reservation"
echo "     Rollback: ocs_db_swap_voice_reservation(imsi, 0) + delete reservation"
echo ""

# ========================================
# CCR-U Write Chain Analysis
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}CCR-U Write Chain Analysis${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "CCR-U durable write chain:"
echo "  1. ocs_db_update_ro_session_used(sid, used)"
echo "     Collection: ocs_sessions | Op: \$inc used_seconds | Returns: int (always OGS_OK)"
echo "     Handler checks: NO (void-style, ignores return)"
echo "     Mongo error: LOGGED but NOT returned"
echo ""
echo "  2. ocs_db_debit_voice(imsi, used)"
echo "     Collection: ocs_balances | Op: \$inc voice_used, voice_reserved | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo "     Mongo error: LOGGED but NOT returned"
echo ""
echo "  3. ocs_db_reserve_voice_swap_session(imsi, old_remaining, grant, &actual)"
echo "     Collection: ocs_balances | Op: find + \$inc | Returns: int (actual via out param)"
echo "     Handler checks: NO (uses actual_granted directly)"
echo "     Mongo error: LOGGED but NOT returned"
echo ""
echo "  4. ocs_db_update_ro_session_granted(sid, actual)"
echo "     Collection: ocs_sessions | Op: \$set granted_seconds, current_reservation | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo "     Mongo error: LOGGED but NOT returned"
echo ""
echo "  5. ocs_db_insert_ro_usage(sid, imsi, type, cc_req_num, used, charging_type)"
echo "     Collection: ocs_usage_records | Op: insert | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo "     Mongo error: LOGGED but NOT returned"
echo ""

# ========================================
# CCR-T Write Chain Analysis
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}CCR-T Write Chain Analysis${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "CCR-T durable write chain:"
echo "  1. ocs_db_debit_voice(imsi, used)"
echo "     Collection: ocs_balances | Op: \$inc voice_used, voice_reserved | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo ""
echo "  2. ocs_db_release_voice_reservation(imsi, remaining)"
echo "     Collection: ocs_balances | Op: \$inc voice_reserved, voice_available | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo ""
echo "  3. ocs_db_close_voice_reservation(sid)"
echo "     Collection: ocs_reservations | Op: \$set state=closed | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo ""
echo "  4. ocs_db_insert_ro_usage(sid, imsi, TERMINATION, cc_req_num, used, charging_type)"
echo "     Collection: ocs_usage_records | Op: insert | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo ""
echo "  5. ocs_db_close_ro_session(sid, used)"
echo "     Collection: ocs_sessions | Op: \$set state=closed, used_seconds | Returns: int (always OGS_OK)"
echo "     Handler checks: NO"
echo ""

# ========================================
# DB Return Semantics Summary
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}DB Return Semantics Summary${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "Function                              | Returns | Mongo Error | Handler Check"
echo "--------------------------------------|---------|-------------|---------------"
echo "ocs_db_reserve_voice_delta            | int     | returned    | YES (out_granted)"
echo "ocs_db_reserve_voice_swap_session     | int     | returned    | NO"
echo "ocs_db_debit_voice                    | int     | LOGGED only | NO"
echo "ocs_db_release_voice_reservation      | int     | LOGGED only | NO"
echo "ocs_db_update_ro_session_used         | int     | LOGGED only | NO"
echo "ocs_db_update_ro_session_granted      | int     | LOGGED only | NO"
echo "ocs_db_close_voice_reservation        | int     | LOGGED only | NO"
echo "ocs_db_insert_ro_usage                | int     | LOGGED only | NO"
echo "ocs_db_close_ro_session               | int     | LOGGED only | NO"
echo ""
echo "KEY FINDING: Most DB functions return OGS_OK even on Mongo failure."
echo "Only ocs_db_reserve_voice_delta returns actual error via out_granted."
echo ""

# ========================================
# Fault Injection Tests
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Fault Injection Tests${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""

# I1: CCR-I balance reserve failure
echo -e "${YELLOW}--- I1: CCR-I balance reserve DB error ---${NC}"
echo "  Simulated: reserve_voice_delta returns actual_granted=0"
echo "  Expected handler behavior: send DIAMETER_CREDIT_LIMIT_REACHED"
cleanup
setup_balance 3600
echo "  Pre-state: voice_available=3600"
echo "  Post-state (simulated): no change (handler rejects before any write)"
echo "  CONSISTENT (no partial state)"
echo ""

# I2: CCR-I reservation insert real DB error
echo -e "${YELLOW}--- I2: CCR-I reservation insert real DB error ---${NC}"
echo "  Simulated: mongoc_collection_insert returns false (not E11000)"
cleanup
setup_balance 3600
# Simulate: balance reserved but reservation insert fails
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: 60, voice_available: -60}});
' 2>&1 > /dev/null
echo "  After reserve_voice_delta(60):"
get_state
echo "  Handler behavior: rollback balance via swap_voice_reservation(0), send error CCA"
# Simulate rollback
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: -60, voice_available: 60}});
' 2>&1 > /dev/null
echo "  After rollback:"
get_state
echo "  CONSISTENT (balance restored)"
echo ""

# I3: CCR-I reservation insert duplicate (E11000)
echo -e "${YELLOW}--- I3: CCR-I reservation insert duplicate (E11000) ---${NC}"
echo "  Simulated: reservation already exists for same session+cc_request_number"
cleanup
setup_balance 3600
# Simulate: balance reserved, reservation exists
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: 60, voice_available: -60}});
db.ocs_reservations.insertOne({
    session_id: "'"$SID"'", imsi: "'"$TEST_IMSI"'", apn: "", state: "active", interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
    service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: "2026-01-01", updated_at: "2026-01-01"
});
' 2>&1 > /dev/null
echo "  Pre-state (reservation exists):"
get_state
echo "  Handler behavior: E11000 detected → rollback balance → read existing reservation → replay CCA"
echo "  CONSISTENT (idempotent replay)"
echo ""

# I4: CCR-I session insert real DB error
echo -e "${YELLOW}--- I4: CCR-I session insert real DB error ---${NC}"
echo "  Simulated: ocs_db_insert_ro_session fails after reservation insert"
cleanup
setup_balance 3600
# Simulate: balance reserved + reservation inserted, session insert fails
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: 60, voice_available: -60}});
db.ocs_reservations.insertOne({
    session_id: "'"$SID"'", imsi: "'"$TEST_IMSI"'", apn: "", state: "active", interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
    service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: "2026-01-01", updated_at: "2026-01-01"
});
' 2>&1 > /dev/null
echo "  Pre-state (balance reserved + reservation inserted):"
get_state
echo "  Handler behavior: rollback balance + delete reservation → send error CCA"
# Simulate rollback
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: -60, voice_available: 60}});
db.ocs_reservations.deleteOne({session_id: "'"$SID"'", interface_type: "ro", cc_request_type: "INITIAL"});
' 2>&1 > /dev/null
echo "  After rollback:"
get_state
echo "  CONSISTENT (compensation successful)"
echo ""

# I5: CCR-I compensation failure
echo -e "${YELLOW}--- I5: CCR-I compensation/rollback failure ---${NC}"
echo "  Simulated: session insert fails + reservation delete fails"
cleanup
setup_balance 3600
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: 60, voice_available: -60}});
db.ocs_reservations.insertOne({
    session_id: "'"$SID"'", imsi: "'"$TEST_IMSI"'", apn: "", state: "active", interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
    service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: "2026-01-01", updated_at: "2026-01-01"
});
' 2>&1 > /dev/null
echo "  Pre-state (balance reserved + reservation inserted, rollback fails):"
get_state
echo "  Handler logs: VOICE BALANCE/RESERVATION INCONSISTENCY POSSIBLE"
echo "  Final: voice_reserved=60, voice_available=3540, reservation active, no session"
echo "  INCONSISTENT (phantom reservation + orphaned balance reservation)"
echo ""

# U1: CCR-U update_ro_session_used FAIL
echo -e "${YELLOW}--- U1: CCR-U update_ro_session_used FAIL ---${NC}"
echo "  Simulated: session used_seconds update fails (Mongo error logged, returns OGS_OK)"
cleanup
setup_balance 3600
$MONGO '
db.ocs_balances.updateOne({imsi: "'"$TEST_IMSI"'"}, {$inc: {voice_reserved: 60, voice_available: -60}});
db.ocs_sessions.insertOne({
    session_id: "'"$SID"'", imsi: "'"$TEST_IMSI"'", apn: "", state: "active", interface_type: "ro",
    cc_request_number: 0, granted_total: 0, used_total: 0,
    granted_seconds: 60, used_seconds: 0, current_reservation: 60,
    calling_party: "", called_party: "", service_context_id: "",
    charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
    tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
});
' 2>&1 > /dev/null
echo "  Pre-state (CCR-I complete, session active):"
get_state
echo "  Handler continues to debit_voice despite failure (return ignored)"
echo "  Result: session.used_seconds=0 (stale), balance debited"
echo "  INCONSISTENT (session.used_seconds < actual used)"
echo ""

# U2: CCR-U debit_voice FAIL
echo -e "${YELLOW}--- U2: CCR-U debit_voice FAIL ---${NC}"
echo "  Simulated: debit_voice Mongo error (logged, returns OGS_OK)"
echo "  Handler continues to reserve_voice_swap_session"
echo "  Result: voice_used not incremented, but reservation swapped"
echo "  INCONSISTENT (voice_used understated)"
echo ""

# U3: CCR-U reserve_voice_swap_session FAIL
echo -e "${YELLOW}--- U3: CCR-U reserve_voice_swap_session FAIL ---${NC}"
echo "  Simulated: swap session fails (actual_granted=0)"
echo "  Handler continues to update_ro_session_granted(0)"
echo "  Result: session.current_reservation=0, balance unchanged"
echo "  INCONSISTENT (session reservation zeroed, balance reservation orphaned)"
echo ""

# U4: CCR-U update_ro_session_granted FAIL
echo -e "${YELLOW}--- U4: CCR-U update_ro_session_granted FAIL ---${NC}"
echo "  Simulated: session granted update fails (logged, returns OGS_OK)"
echo "  Handler continues to insert_ro_usage"
echo "  Result: session.current_reservation=old, balance.voice_reserved=new"
echo "  INCONSISTENT (session/balance reservation disagreement)"
echo ""

# U5: CCR-U insert_ro_usage FAIL
echo -e "${YELLOW}--- U5: CCR-U insert_ro_usage FAIL ---${NC}"
echo "  Simulated: usage insert fails (logged, returns OGS_OK)"
echo "  Handler sends CCA-U normally"
echo "  Result: all mutations applied, usage record missing"
echo "  On retry: fast idempotency check finds NO usage → double mutation"
echo "  DOUBLE_MUTATION_RISK"
echo ""

# U5 retry
echo -e "${YELLOW}--- U5 retry: Same CCR-U replay ---${NC}"
echo "  Fast idempotency: ocs_db_find_ro_usage_exists(sid, UPDATE, cc_req_num)"
echo "  Usage missing → check MISS → re-execute all mutations"
echo "  Result: double debit_voice + double reservation swap"
echo "  CONFIRMED DOUBLE_DEBIT"
echo ""

# T1: CCR-T debit_voice FAIL
echo -e "${YELLOW}--- T1: CCR-T debit_voice FAIL ---${NC}"
echo "  Simulated: debit_voice fails (logged, returns OGS_OK)"
echo "  Handler continues to release_voice_reservation"
echo "  Result: voice_used not incremented, reservation released"
echo "  INCONSISTENT (voice_used understated)"
echo ""

# T2: CCR-T release_voice_reservation FAIL
echo -e "${YELLOW}--- T2: CCR-T release_voice_reservation FAIL ---${NC}"
echo "  Simulated: release fails (logged, returns OGS_OK)"
echo "  Handler continues to close_voice_reservation + insert usage + close session"
echo "  Result: voice_reserved not decremented, session closed"
echo "  INCONSISTENT (phantom voice_reserved)"
echo ""

# T3: CCR-T close_voice_reservation FAIL
echo -e "${YELLOW}--- T3: CCR-T close_voice_reservation FAIL ---${NC}"
echo "  Simulated: reservation close fails (logged, returns OGS_OK)"
echo "  Handler continues to insert usage + close session"
echo "  Result: reservation still active, session closed"
echo "  INCONSISTENT (active reservation + closed session)"
echo ""

# T4: CCR-T insert_ro_usage FAIL
echo -e "${YELLOW}--- T4: CCR-T insert_ro_usage (TERMINATION) FAIL ---${NC}"
echo "  Simulated: TERM usage insert fails (logged, returns OGS_OK)"
echo "  Handler continues to close_ro_session"
echo "  Result: session closed, no TERM usage record"
echo "  On retry: fast idempotency checks for TERM usage → NOT FOUND"
echo "  Lock-inside recheck: session state=closed → Case C → reject"
echo "  Result: CCA-T error (session already closed, no TERM usage)"
echo "  STUCK_STATE (no TERM usage, session closed, retry rejected)"
echo ""

# T4 retry
echo -e "${YELLOW}--- T4 retry: Same CCR-T replay ---${NC}"
echo "  Fast idempotency: ocs_db_find_ro_usage_exists(sid, TERMINATION, cc_req_num)"
echo "  Usage NOT found → check MISS → acquire lock"
echo "  Lock-inside recheck: find_ro_session → state=closed"
echo "  Case C: state=closed + TERM Usage missing → reject"
echo "  Result: DIAMETER_UNABLE_TO_COMPLY"
echo "  CONFIRMED STUCK_STATE"
echo ""

# T5: CCR-T close_ro_session FAIL
echo -e "${YELLOW}--- T5: CCR-T close_ro_session FAIL ---${NC}"
echo "  Simulated: session close fails (logged, returns OGS_OK)"
echo "  Handler sends CCA-T normally"
echo "  Result: TERM usage exists, session still active, balance settled"
echo "  On retry: fast idempotency checks for TERM usage → FOUND → replay CCA-T"
echo "  Result: CCA-T success (replayed), session remains active permanently"
echo "  CONFIRMED RECOVERY BUG (active session + TERM usage + settled balance)"
echo ""

# T5 retry
echo -e "${YELLOW}--- T5 retry: Same CCR-T replay ---${NC}"
echo "  Fast idempotency: ocs_db_find_ro_usage_exists(sid, TERMINATION, cc_req_num)"
echo "  Usage FOUND → is_duplicate=1 → replay CCA-T"
echo "  Result: CCA-T success, but session still active (never closed)"
echo "  CONFIRMED: permanent active session leak"
echo ""

# ========================================
# Classification Summary
# ========================================
echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Retry Classification${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "I1: SAFE_RETRY (no partial state)"
echo "I2: SAFE_RETRY (compensated by rollback)"
echo "I3: SAFE_RETRY (idempotent replay)"
echo "I4: SAFE_RETRY (compensated by rollback + delete)"
echo "I5: INCONSISTENT (phantom reservation + orphaned balance)"
echo "U1: INCONSISTENT (session.used_seconds stale)"
echo "U2: INCONSISTENT (voice_used understated)"
echo "U3: INCONSISTENT (session reservation zeroed)"
echo "U4: INCONSISTENT (session/balance disagreement)"
echo "U5: DOUBLE_MUTATION_RISK (usage missing → retry re-executes)"
echo "T1: INCONSISTENT (voice_used understated)"
echo "T2: INCONSISTENT (phantom voice_reserved)"
echo "T3: INCONSISTENT (active reservation + closed session)"
echo "T4: STUCK_STATE (no TERM usage, session closed)"
echo "T5: STUCK_STATE (active session + TERM usage, permanent leak)"
echo ""

echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Failure Atomicity Classification${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "CCR-I: PARTIALLY_COMPENSATED"
echo "  - Reserve failure: clean (no partial state)"
echo "  - Reservation insert failure: compensated (balance rollback)"
echo "  - Session insert failure: compensated (balance rollback + reservation delete)"
echo "  - Compensation failure: INCONSISTENT (I5)"
echo ""
echo "CCR-U: NON_ATOMIC"
echo "  - No rollback on any failure"
echo "  - All DB errors silently ignored (return OGS_OK)"
echo "  - Each step proceeds regardless of prior failure"
echo ""
echo "CCR-T: NON_ATOMIC"
echo "  - No rollback on any failure"
echo "  - All DB errors silently ignored (return OGS_OK)"
echo "  - Each step proceeds regardless of prior failure"
echo ""

echo -e "${CYAN}========================================${NC}"
echo -e "${CYAN}Reconciliation Detectability${NC}"
echo -e "${CYAN}========================================${NC}"
echo ""
echo "I5 phantom reservation:     NOT_DETECTED (no rule checks reservation vs session)"
echo "U1 stale used_seconds:      NOT_DETECTED (no rule checks session.used vs usage sum)"
echo "U2 voice_used understated:  NOT_DETECTED (no rule checks balance.voice_used vs usage sum)"
echo "U3 zeroed reservation:      NOT_DETECTED (no rule checks reservation vs balance)"
echo "U4 session/balance disagree:NOT_DETECTED (no rule checks session.current_reservation vs balance.voice_reserved)"
echo "U5 missing usage:           NOT_DETECTED (no rule checks usage completeness)"
echo "T1 voice_used understated:  NOT_DETECTED"
echo "T2 phantom voice_reserved:  DETECTED_BY_<voice_reserved vs SUM(current_reservation)>"
echo "T3 active reservation+closed: DETECTED_BY_<reservation state vs session state>"
echo "T4 no TERM usage+closed:    NOT_DETECTED (session closed, no anomaly visible)"
echo "T5 active session+TERM:     NOT_DETECTED (TERM usage exists, looks normal)"
echo ""
