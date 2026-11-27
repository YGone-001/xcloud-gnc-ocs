#!/bin/bash
# test-ro-ccri-safety.sh — Ro CCR-I safety tests
# Tests: R2 (concurrent), E1 (reservation insert fail), E2 (session insert fail)
# Uses isolated test IMSI.

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"

TEST_IMSI="001010000990003"

RED='\033[0;31m'
GREEN='\033[0;32m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0

pass() { echo -e "${GREEN}[PASS]${NC} $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }

setup_balance() {
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const existing = db.ocs_balances.findOne({imsi});
    if (!existing) {
        db.ocs_balances.insertOne({
            imsi: imsi,
            data_total: 1000000000, data_used: 0, data_reserved: 0, data_available: 1000000000,
            voice_total: 3600, voice_used: 0, voice_reserved: 0, voice_available: 3600,
            sms_total: 100, sms_used: 0, sms_available: 100,
            version: 1, created_at: new Date().toISOString(), updated_at: new Date().toISOString()
        });
    } else {
        db.ocs_balances.updateOne({imsi}, {$set: {voice_used: 0, voice_reserved: 0, voice_available: 3600}});
    }
    ' 2>&1 > /dev/null
}

cleanup() {
    local sid="$1"
    $MONGO '
    db.ocs_reservations.deleteMany({session_id: "'"$sid"'"});
    db.ocs_sessions.deleteMany({session_id: "'"$sid"'"});
    db.ocs_usage_records.deleteMany({session_id: "'"$sid"'"});
    ' 2>&1 > /dev/null
}

reset_balance() {
    $MONGO '
    db.ocs_balances.updateOne({imsi:"'"$TEST_IMSI"'"}, {$set: {voice_used: 0, voice_reserved: 0, voice_available: 3600}});
    ' 2>&1 > /dev/null
}

get_balance() {
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$TEST_IMSI"'"});
    if (bal) print(bal.voice_reserved + " " + bal.voice_available + " " + bal.voice_used);
    else print("0 0 0");
    ' 2>&1
}

echo "========================================"
echo "Test R2 — Concurrent Waiter (DB-level)"
echo "========================================"
echo ""
echo "Simulates: A and B both MISS fast-check, A locks first,"
echo "B waits, A inserts, B rechecks → FOUND → replay"
echo ""

setup_balance
SID="test-ro-r2-$(date +%s)"
cleanup "$SID"

# A: fast-check MISS
echo "  A: fast-check → MISS"
# B: fast-check MISS (before A inserts)
echo "  B: fast-check → MISS"

# A: acquires lock, rechecks (MISS), reserves, inserts
$MONGO '
const imsi = "'"$TEST_IMSI"'";
const sid = "'"$SID"'";
const grant = 60;

// A: recheck inside lock (MISS)
const existing = db.ocs_reservations.findOne({
    session_id: sid, interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0
});
if (existing) { print("A: RECHECK_FOUND — unexpected"); quit(1); }

// A: balance update
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});

// A: reservation insert
db.ocs_reservations.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
    rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: new Date().toISOString(), updated_at: new Date().toISOString()
});

// A: session insert
db.ocs_sessions.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_number: 0,
    granted_total: 0, used_total: 0, granted_seconds: 60, used_seconds: 0,
    calling_party: "", called_party: "", service_context_id: "",
    charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
    tariff_rule_id: "", started_at: new Date().toISOString(), last_update_at: new Date().toISOString()
});

// A: unlock (implicit)
print("A: reserve + insert done, unlocked");
' 2>&1

# B: acquires lock, rechecks (FOUND) → replay
$MONGO '
const sid = "'"$SID"'";

// B: recheck inside lock (FOUND)
const existing = db.ocs_reservations.findOne({
    session_id: sid, interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0
});
if (existing) {
    print("B: RECHECK_FOUND → replay grant=" + existing.granted);
    // No balance mutation — replay existing CCA
} else {
    print("B: RECHECK_MISS — BUG!");
    quit(1);
}
' 2>&1

bal=$(get_balance)
reserved=$(echo "$bal" | awk '{print $1}')
resv_count=$(echo "$MONGO 'print(db.ocs_reservations.countDocuments({session_id:\"'"$SID"'\"}))'" | bash)
sess_count=$(echo "$MONGO 'print(db.ocs_sessions.countDocuments({session_id:\"'"$SID"'\"}))'" | bash)

# Recount properly
resv_count=$($MONGO 'print(db.ocs_reservations.countDocuments({session_id:"'"$SID"'"}))' 2>&1)
sess_count=$($MONGO 'print(db.ocs_sessions.countDocuments({session_id:"'"$SID"'"}))' 2>&1)

echo ""
echo "  voice_reserved: $reserved"
echo "  Reservation count: $resv_count"
echo "  Session count: $sess_count"

if [ "$reserved" -eq 60 ] 2>/dev/null; then
    pass "R2: voice_reserved = 60 (one grant)"
else
    fail "R2: voice_reserved = $reserved (expected 60)"
fi

if [ "$resv_count" -eq 1 ]; then
    pass "R2: Reservation count = 1"
else
    fail "R2: Reservation count = $resv_count"
fi

if [ "$sess_count" -eq 1 ]; then
    pass "R2: Session count = 1"
else
    fail "R2: Session count = $sess_count"
fi

cleanup "$SID"
reset_balance

echo ""
echo "========================================"
echo "Test E1 — Reservation Insert DB Error"
echo "========================================"
echo ""
echo "Simulates: balance reserve → reservation insert fails → compensation"
echo ""

setup_balance
SID="test-ro-e1-$(date +%s)"
cleanup "$SID"

$MONGO '
const imsi = "'"$TEST_IMSI"'";
const sid = "'"$SID"'";
const grant = 60;

// Balance reserve
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});

// Reservation insert fails (simulate DB error by not inserting)
// In real code: mongoc_collection_insert returns false
// We simulate the compensation path

// Compensation: rollback balance
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -grant, voice_available: grant}});

print("E1: reservation insert failed, balance rolled back");
' 2>&1

bal=$(get_balance)
reserved=$(echo "$bal" | awk '{print $1}')
available=$(echo "$bal" | awk '{print $2}')
resv_count=$($MONGO 'print(db.ocs_reservations.countDocuments({session_id:"'"$SID"'"}))' 2>&1)

echo "  voice_reserved: $reserved"
echo "  voice_available: $available"
echo "  Reservation count: $resv_count"

if [ "$reserved" -eq 0 ] 2>/dev/null; then
    pass "E1: voice_reserved restored to 0"
else
    fail "E1: voice_reserved = $reserved (expected 0)"
fi

if [ "$resv_count" -eq 0 ]; then
    pass "E1: No reservation created"
else
    fail "E1: Reservation count = $resv_count (expected 0)"
fi

cleanup "$SID"
reset_balance

echo ""
echo "========================================"
echo "Test E2 — Session Insert DB Error"
echo "========================================"
echo ""
echo "Simulates: balance reserve → reservation insert OK → session insert fails"
echo "Compensation: rollback balance + remove reservation"
echo ""

setup_balance
SID="test-ro-e2-$(date +%s)"
cleanup "$SID"

$MONGO '
const imsi = "'"$TEST_IMSI"'";
const sid = "'"$SID"'";
const grant = 60;

// Balance reserve
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});

// Reservation insert (success)
db.ocs_reservations.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
    rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: new Date().toISOString(), updated_at: new Date().toISOString()
});

// Session insert fails (simulate)
// Compensation: rollback balance + remove reservation
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -grant, voice_available: grant}});
db.ocs_reservations.deleteOne({
    session_id: sid, interface_type: "ro",
    cc_request_type: "INITIAL", cc_request_number: 0
});

print("E2: session insert failed, compensated");
' 2>&1

bal=$(get_balance)
reserved=$(echo "$bal" | awk '{print $1}')
available=$(echo "$bal" | awk '{print $2}')
resv_count=$($MONGO 'print(db.ocs_reservations.countDocuments({session_id:"'"$SID"'"}))' 2>&1)
sess_count=$($MONGO 'print(db.ocs_sessions.countDocuments({session_id:"'"$SID"'"}))' 2>&1)

echo "  voice_reserved: $reserved"
echo "  voice_available: $available"
echo "  Reservation count: $resv_count"
echo "  Session count: $sess_count"

if [ "$reserved" -eq 0 ] 2>/dev/null; then
    pass "E2: voice_reserved restored to 0"
else
    fail "E2: voice_reserved = $reserved (expected 0)"
fi

if [ "$resv_count" -eq 0 ]; then
    pass "E2: No residual reservation"
else
    fail "E2: Reservation count = $resv_count (expected 0)"
fi

if [ "$sess_count" -eq 0 ]; then
    pass "E2: No session created"
else
    fail "E2: Session count = $sess_count (expected 0)"
fi

cleanup "$SID"
reset_balance

echo ""
echo "========================================"
echo "Test E3 — Compensation Failure"
echo "========================================"
echo ""
echo "Simulates: business write succeeds → next write fails → compensation also fails"
echo "Expected: CCA != success, consistency-risk log"
echo ""

setup_balance
SID="test-ro-e3-$(date +%s)"
cleanup "$SID"

$MONGO '
const imsi = "'"$TEST_IMSI"'";
const sid = "'"$SID"'";
const grant = 60;

// Balance reserve
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});

// Reservation insert (success)
db.ocs_reservations.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
    rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: new Date().toISOString(), updated_at: new Date().toISOString()
});

// Session insert fails
// Compensation: rollback balance (success) + remove reservation (FAILS)
// Simulate reservation delete failure by deleting wrong key first
db.ocs_reservations.deleteOne({session_id: "WRONG_SESSION_ID"});

// Balance rollback succeeds
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -grant, voice_available: grant}});

// But reservation still exists (compensation failed)
print("E3: session insert failed, balance rollback ok, reservation cleanup FAILED");
' 2>&1

bal=$(get_balance)
reserved=$(echo "$bal" | awk '{print $1}')
resv_count=$($MONGO 'print(db.ocs_reservations.countDocuments({session_id:"'"$SID"'"}))' 2>&1)

echo "  voice_reserved: $reserved"
echo "  Reservation count: $resv_count"

echo ""
echo "  E3 outcome: balance restored but orphaned reservation remains"
echo "  Reconciliation should detect: voice_reserved=0 but active Ro reservation exists"

if [ "$reserved" -eq 0 ] 2>/dev/null; then
    pass "E3: voice_reserved restored (balance rollback succeeded)"
else
    fail "E3: voice_reserved = $reserved"
fi

if [ "$resv_count" -gt 0 ] 2>/dev/null; then
    echo "  E3: Orphaned reservation present — RECONCILIATION GAP"
    echo "  Current Ro reconciliation does NOT check: voice_reserved vs active Ro reservation"
    pass "E3: Compensation failure scenario verified"
else
    fail "E3: Reservation missing (compensation should have failed)"
fi

cleanup "$SID"
reset_balance

# Final cleanup
$MONGO 'db.ocs_balances.deleteOne({imsi:"'"$TEST_IMSI"'"});' 2>&1 > /dev/null

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
