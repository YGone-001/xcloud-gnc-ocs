#!/bin/bash
# test-ro-ccri-idempotency.sh — Ro CCR-I idempotency tests
# Uses isolated test IMSI to avoid production mutation.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MONGO="mongosh xcloud --quiet --eval"

# Test IMSI — not in production
TEST_IMSI="001010000990003"
TEST_SESSION_BASE="test-ro-ccri-$$"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0

pass() { echo -e "${GREEN}[PASS]${NC} $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }

# Setup: ensure test IMSI has voice balance
setup_test_balance() {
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

# Cleanup test data
cleanup_test() {
    local sid="$1"
    $MONGO '
    db.ocs_reservations.deleteMany({session_id: "'"$sid"'"});
    db.ocs_sessions.deleteMany({session_id: "'"$sid"'"});
    db.ocs_usage_records.deleteMany({session_id: "'"$sid"'"});
    ' 2>&1 > /dev/null
}

# Get voice balance
get_voice_balance() {
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$TEST_IMSI"'"});
    if (bal) {
        print(bal.voice_reserved + " " + bal.voice_available + " " + bal.voice_used);
    } else {
        print("0 0 0");
    }
    ' 2>&1
}

# Reset voice balance to known state
reset_voice_balance() {
    $MONGO '
    db.ocs_balances.updateOne({imsi:"'"$TEST_IMSI"'"}, {$set: {voice_used: 0, voice_reserved: 0, voice_available: 3600}});
    ' 2>&1 > /dev/null
}

# Count reservations for session
count_reservations() {
    local sid="$1"
    $MONGO 'print(db.ocs_reservations.countDocuments({session_id:"'"$sid"'"}))' 2>&1
}

# Count sessions
count_sessions() {
    local sid="$1"
    $MONGO 'print(db.ocs_sessions.countDocuments({session_id:"'"$sid"'"}))' 2>&1
}

echo "========================================"
echo "Pre-Fix Reproducer: Ro CCR-I Double Reserve"
echo "========================================"
echo ""

# Test: CCR-I replay causes double reserve
setup_test_balance
reset_voice_balance

SID="${TEST_SESSION_BASE}-prefix-$(date +%s)"
cleanup_test "$SID"

echo "Pre-fix reproducer: CCR-I #0 then CCR-I #0 replay"
echo ""

# Read initial balance
bal_before=$(get_voice_balance)
reserved_before=$(echo "$bal_before" | awk '{print $1}')
available_before=$(echo "$bal_before" | awk '{print $2}')
echo "  voice_reserved before: $reserved_before"
echo "  voice_available before: $available_before"

# Simulate first CCR-I: swap_voice_reservation(grant=60) + insert reservation
$MONGO '
const imsi = "'"$TEST_IMSI"'";
const sid = "'"$SID"'";
const grant = 60;

// First CCR-I: balance update
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});

// First CCR-I: reservation insert
db.ocs_reservations.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
    rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
    granted: 60, used: 0, result_code: 2001, validity_time: 60,
    final_unit: false, final_unit_action: 0,
    created_at: new Date().toISOString(), updated_at: new Date().toISOString()
});

// First CCR-I: session insert
db.ocs_sessions.insertOne({
    session_id: sid, imsi: imsi, apn: "", state: "active",
    interface_type: "ro", cc_request_number: 0,
    granted_total: 0, used_total: 0, granted_seconds: 60, used_seconds: 0,
    calling_party: "", called_party: "", service_context_id: "",
    charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
    tariff_rule_id: "", started_at: new Date().toISOString(), last_update_at: new Date().toISOString()
});
' 2>&1 > /dev/null

bal_after1=$(get_voice_balance)
reserved_after1=$(echo "$bal_after1" | awk '{print $1}')
available_after1=$(echo "$bal_after1" | awk '{print $2}')
echo "  voice_reserved after 1st: $reserved_after1"
echo "  voice_available after 1st: $available_after1"

# Simulate second CCR-I (replay): swap_voice_reservation(grant=60) again
$MONGO '
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 60, voice_available: -60}});

// Reservation insert will fail with E11000
try {
    db.ocs_reservations.insertOne({
        session_id: "'"$SID"'", imsi: imsi, apn: "", state: "active",
        interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
        rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
        granted: 60, used: 0, result_code: 2001, validity_time: 60,
        final_unit: false, final_unit_action: 0,
        created_at: new Date().toISOString(), updated_at: new Date().toISOString()
    });
} catch(e) {
    // E11000 expected
}
' 2>&1 > /dev/null

bal_after2=$(get_voice_balance)
reserved_after2=$(echo "$bal_after2" | awk '{print $1}')
available_after2=$(echo "$bal_after2" | awk '{print $2}')
resv_count=$(count_reservations "$SID")
sess_count=$(count_sessions "$SID")

echo "  voice_reserved after replay: $reserved_after2"
echo "  voice_available after replay: $available_after2"
echo "  Reservation count: $resv_count"
echo "  Session count: $sess_count"

if [ "$reserved_after2" -gt "$reserved_after1" ] 2>/dev/null; then
    fail "DOUBLE_RESERVE detected: $reserved_after1 → $reserved_after2"
else
    pass "No double-reserve"
fi

cleanup_test "$SID"
reset_voice_balance

echo ""
echo "========================================"
echo "Pre-fix: 10-round stability test"
echo "========================================"
echo ""

DOUBLE_RESERVE_COUNT=0
for i in $(seq 1 10); do
    reset_voice_balance
    SID_R="${TEST_SESSION_BASE}-round${i}-$(date +%s%N)"
    cleanup_test "$SID_R"

    # First CCR-I
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const sid = "'"$SID_R"'";
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 60, voice_available: -60}});
    try {
        db.ocs_reservations.insertOne({
            session_id: sid, imsi: imsi, apn: "", state: "active",
            interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
            rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
            granted: 60, used: 0, result_code: 2001, validity_time: 60,
            final_unit: false, final_unit_action: 0,
            created_at: new Date().toISOString(), updated_at: new Date().toISOString()
        });
    } catch(e) {}
    ' 2>&1 > /dev/null

    # Second CCR-I (replay)
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 60, voice_available: -60}});
    try {
        db.ocs_reservations.insertOne({
            session_id: "'"$SID_R"'", imsi: imsi, apn: "", state: "active",
            interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
            rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
            granted: 60, used: 0, result_code: 2001, validity_time: 60,
            final_unit: false, final_unit_action: 0,
            created_at: new Date().toISOString(), updated_at: new Date().toISOString()
        });
    } catch(e) {}
    ' 2>&1 > /dev/null

    reserved=$(get_voice_balance | awk '{print $1}')
    if [ "$reserved" -gt 60 ] 2>/dev/null; then
        DOUBLE_RESERVE_COUNT=$((DOUBLE_RESERVE_COUNT + 1))
    fi

    cleanup_test "$SID_R"
done

echo "  Double-reserve in 10 rounds: $DOUBLE_RESERVE_COUNT/10"
if [ "$DOUBLE_RESERVE_COUNT" -eq 10 ]; then
    pass "Pre-fix reproducer stable: 10/10 double-reserve"
else
    fail "Pre-fix reproducer unstable: $DOUBLE_RESERVE_COUNT/10"
fi

# Final cleanup
reset_voice_balance
$MONGO '
db.ocs_balances.deleteOne({imsi:"'"$TEST_IMSI"'"});
' 2>&1 > /dev/null

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
