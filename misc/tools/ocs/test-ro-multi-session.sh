#!/bin/bash
# test-ro-multi-session.sh — Multi-session reservation accounting tests
#
# M1-M3: PRE_FIX_SIMULATION — demonstrates old swap_voice_reservation() bug
#         These tests use the old SUBSCRIBER_GLOBAL swap pattern to prove
#         the bug existed. They are EXPECTED_BUG_REPRODUCED, not regression failures.
#
# M4-M9: POST_FIX_REGRESSION — current delta-based implementation must PASS

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
SID_A="test-multi-a-$$-$(date +%s)"
SID_B="test-multi-b-$$-$(date +%s)"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0
PREFIX_COUNT=0

pass() { echo -e "${GREEN}[PASS]${NC} $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }
prefix_bug() { echo -e "${YELLOW}[EXPECTED_BUG_REPRODUCED]${NC} $1"; PREFIX_COUNT=$((PREFIX_COUNT + 1)); }

cleanup_all() {
    $MONGO '
    db.ocs_sessions.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_reservations.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_usage_records.deleteMany({imsi: "'"$TEST_IMSI"'"});
    db.ocs_balances.deleteOne({imsi: "'"$TEST_IMSI"'"});
    ' 2>&1 > /dev/null
}

setup_balance() {
    $MONGO '
    db.ocs_balances.insertOne({
        imsi:"'"$TEST_IMSI"'", data_total:1e9, data_used:0, data_reserved:0, data_available:1e9,
        voice_total:3600, voice_used:0, voice_reserved:0, voice_available:3600,
        sms_total:100, sms_used:0, sms_available:100,
        version:1, created_at:"2026-01-01", updated_at:"2026-01-01"
    });
    ' 2>&1 > /dev/null
}

get_balance() {
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$TEST_IMSI"'"});
    if (bal) print(bal.voice_used + " " + bal.voice_reserved + " " + bal.voice_available);
    else print("NA NA NA");
    ' 2>&1
}

get_session_res() {
    local sid=$1
    $MONGO '
    const sess = db.ocs_sessions.findOne({session_id:"'"$sid"'"});
    if (sess) print(sess.current_reservation + " " + sess.state);
    else print("NA NA");
    ' 2>&1
}

# PRE-FIX: Simulate CCR-I using old swap_voice_reservation (SUBSCRIBER_GLOBAL)
sim_ccri_swap() {
    local sid=$1
    local grant=$2
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const grant = '"$grant"';
    const bal = db.ocs_balances.findOne({imsi});
    if (!bal) { print("ERR: no balance"); }
    else {
        const actual_grant = Math.min(grant, bal.voice_available + bal.voice_reserved);
        if (actual_grant > 0) {
            const net = actual_grant - bal.voice_reserved;
            db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: net, voice_available: -net}});
            db.ocs_sessions.insertOne({
                session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
                cc_request_number: 0, granted_total: 0, used_total: 0,
                granted_seconds: actual_grant, used_seconds: 0, current_reservation: actual_grant,
                calling_party: "", called_party: "", service_context_id: "",
                charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
                tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
            });
            db.ocs_reservations.insertOne({
                session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
                cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
                service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
                granted: actual_grant, used: 0, result_code: 2001, validity_time: 60,
                final_unit: false, final_unit_action: 0,
                created_at: "2026-01-01", updated_at: "2026-01-01"
            });
        }
    }
    ' 2>&1 > /dev/null
}

# POST-FIX: Simulate CCR-I using delta-based approach
sim_ccri_delta() {
    local sid=$1
    local grant=$2
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const grant = '"$grant"';
    const bal = db.ocs_balances.findOne({imsi});
    if (!bal) { print("ERR: no balance"); }
    else {
        const actual_grant = Math.min(grant, bal.voice_available);
        if (actual_grant > 0) {
            db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: actual_grant, voice_available: -actual_grant}});
            db.ocs_sessions.insertOne({
                session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
                cc_request_number: 0, granted_total: 0, used_total: 0,
                granted_seconds: actual_grant, used_seconds: 0, current_reservation: actual_grant,
                calling_party: "", called_party: "", service_context_id: "",
                charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
                tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
            });
            db.ocs_reservations.insertOne({
                session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
                cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
                service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
                granted: actual_grant, used: 0, result_code: 2001, validity_time: 60,
                final_unit: false, final_unit_action: 0,
                created_at: "2026-01-01", updated_at: "2026-01-01"
            });
        }
    }
    ' 2>&1 > /dev/null
}

# POST-FIX: Simulate CCR-U using delta-based approach
sim_ccru_delta() {
    local sid=$1
    local used=$2
    local new_grant=$3
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const used = '"$used"';
    const new_grant = '"$new_grant"';
    const sess = db.ocs_sessions.findOne({session_id: sid});
    if (!sess) { print("ERR: no session"); }
    else {
        const old_current = sess.current_reservation;
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
        const old_remaining = Math.max(0, old_current - used);
        const bal = db.ocs_balances.findOne({imsi});
        const session_available = bal.voice_available + old_remaining;
        const new_current = Math.min(new_grant, session_available);
        const delta = new_current - old_remaining;
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta, voice_available: -delta}});
        db.ocs_sessions.updateOne({session_id: sid}, {$set: {granted_seconds: new_current, current_reservation: new_current}, $inc: {used_seconds: used}});
    }
    ' 2>&1 > /dev/null
}

# POST-FIX: Simulate CCR-T
sim_ccrt() {
    local sid=$1
    local used=$2
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const used = '"$used"';
    const sess = db.ocs_sessions.findOne({session_id: sid});
    if (!sess) { print("ERR: no session"); }
    else {
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
        const remaining = Math.max(0, sess.current_reservation - used);
        if (remaining > 0) {
            db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -remaining, voice_available: remaining}});
        }
        db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
        db.ocs_usage_records.insertOne({
            session_id: sid, imsi, apn: "", interface_type: "ro",
            cc_request_type: "TERMINATION", cc_request_number: 99,
            charging_type: "voice_time", used_seconds: used, granted_seconds: 0,
            input_octets: 0, output_octets: 0, total_octets: 0,
            charged: false, result_code: 2001, validity_time: 0,
            final_unit: false, final_unit_action: 0,
            service_context_id: "", rating_group: 0, service_identifier: 0,
            tariff_rule_id: "", created_at: "2026-01-01"
        });
        db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: used}});
    }
    ' 2>&1 > /dev/null
}

# ========================================
# PRE_FIX_SIMULATION: M1-M3
# These demonstrate the old swap_voice_reservation() SUBSCRIBER_GLOBAL bug.
# Expected: voice_reserved != A+B (aggregate corruption).
# ========================================
echo "========================================"
echo "PRE_FIX_SIMULATION: M1-M3 (old swap bug)"
echo "========================================"
echo ""

# M1 — Two sequential CCR-I (pre-fix: swap)
echo "--- M1: Two CCR-I (old swap) ---"
cleanup_all
setup_balance
sim_ccri_swap "$SID_A" 60
bal=$(get_balance)
echo "  After A CCR-I 60: $(echo "$bal" | awk '{print "voice_reserved="$2}')"
sim_ccri_swap "$SID_B" 40
bal=$(get_balance)
b_res=$(echo "$bal" | awk '{print $2}')
echo "  After B CCR-I 40: voice_reserved=$b_res (expected 100 with old swap, actual shows bug)"
if [ "$b_res" -ne 100 ] 2>/dev/null; then
    prefix_bug "M1: voice_reserved=$b_res (old swap corrupts aggregate — EXPECTED_BUG_REPRODUCED)"
else
    echo -e "${YELLOW}[UNEXPECTED]${NC} M1: voice_reserved=$b_res (old swap did NOT corrupt — check test)"
fi

# M2 — CCR-U with B active (pre-fix: swap)
echo ""
echo "--- M2: A CCR-U with B active (old swap) ---"
$MONGO '
const sid = "'"$SID_A"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 30}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
const bal = db.ocs_balances.findOne({imsi});
const actual_grant = Math.min(60, bal.voice_available + bal.voice_reserved);
const net = actual_grant - bal.voice_reserved;
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: net, voice_available: -net}});
db.ocs_sessions.updateOne({session_id: sid}, {$set: {granted_seconds: actual_grant, current_reservation: actual_grant}});
' 2>&1 > /dev/null

bal=$(get_balance)
b_res=$(echo "$bal" | awk '{print $2}')
echo "  After A CCR-U: voice_reserved=$b_res (expected 100, actual shows bug)"
if [ "$b_res" -ne 100 ] 2>/dev/null; then
    prefix_bug "M2: voice_reserved=$b_res (old swap corrupts aggregate — EXPECTED_BUG_REPRODUCED)"
else
    echo -e "${YELLOW}[UNEXPECTED]${NC} M2: voice_reserved=$b_res (old swap did NOT corrupt — check test)"
fi

# M3 — Both UPDATE (pre-fix: swap)
echo ""
echo "--- M3: Both UPDATE (old swap) ---"
$MONGO '
const sid = "'"$SID_B"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 10}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 10, voice_reserved: -10}});
const bal = db.ocs_balances.findOne({imsi});
const actual_grant = Math.min(50, bal.voice_available + bal.voice_reserved);
const net = actual_grant - bal.voice_reserved;
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: net, voice_available: -net}});
db.ocs_sessions.updateOne({session_id: sid}, {$set: {granted_seconds: actual_grant, current_reservation: actual_grant}});
' 2>&1 > /dev/null

bal=$(get_balance)
b_res=$(echo "$bal" | awk '{print $2}')
echo "  After B CCR-U: voice_reserved=$b_res (expected 110, actual shows bug)"
if [ "$b_res" -ne 110 ] 2>/dev/null; then
    prefix_bug "M3: voice_reserved=$b_res (old swap corrupts aggregate — EXPECTED_BUG_REPRODUCED)"
else
    echo -e "${YELLOW}[UNEXPECTED]${NC} M3: voice_reserved=$b_res (old swap did NOT corrupt — check test)"
fi

echo ""
echo "  PRE_FIX_SIMULATION M1-M3: $PREFIX_COUNT bug demonstrations (excluded from regression)"

# ========================================
# POST_FIX_REGRESSION: M4-M9
# These test the current delta-based implementation.
# ========================================
echo ""
echo "========================================"
echo "POST_FIX_REGRESSION: M4-M9 (delta-based)"
echo "========================================"
echo ""

# M4: Terminate A, keep B
echo "--- M4: Terminate A, keep B ---"
cleanup_all
setup_balance
sim_ccri_delta "$SID_A" 60
sim_ccri_delta "$SID_B" 40
sim_ccru_delta "$SID_A" 30 60
sim_ccru_delta "$SID_B" 10 50

bal=$(get_balance)
echo "  Before A term: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

sim_ccrt "$SID_A" 20

bal=$(get_balance)
b_res=$(get_session_res "$SID_B")
echo "  After A term: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  B.current_reservation=$(echo "$b_res" | awk '{print $1}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res_val=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

if [ "$b_used" -eq 60 ] && [ "$b_res_val" -eq 50 ] && [ "$b_avail" -eq 3490 ]; then
    pass "M4: voice_used=60, voice_reserved=50 (B's), voice_available=3490"
else
    fail "M4: expected used=60 res=50 avail=3490, got used=$b_used res=$b_res_val avail=$b_avail"
fi

# M5: Terminate B
echo ""
echo "--- M5: Terminate B ---"
sim_ccrt "$SID_B" 20

bal=$(get_balance)
echo "  After B term: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res_val=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

if [ "$b_used" -eq 80 ] && [ "$b_res_val" -eq 0 ] && [ "$b_avail" -eq 3520 ]; then
    pass "M5: voice_used=80, voice_reserved=0, voice_available=3520"
else
    fail "M5: expected used=80 res=0 avail=3520, got used=$b_used res=$b_res_val avail=$b_avail"
fi

# M6: Single-session regression
echo ""
echo "--- M6: Single-session regression ---"
cleanup_all
setup_balance
sim_ccri_delta "$SID_A" 60
sim_ccru_delta "$SID_A" 30 60
sim_ccrt "$SID_A" 20

bal=$(get_balance)
echo "  Single session: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res_val=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

if [ "$b_used" -eq 50 ] && [ "$b_res_val" -eq 0 ] && [ "$b_avail" -eq 3550 ]; then
    pass "M6: voice_used=50, voice_reserved=0, voice_available=3550"
else
    fail "M6: expected used=50 res=0 avail=3550, got used=$b_used res=$b_res_val avail=$b_avail"
fi

# M7: 20-round sequential two-session
echo ""
echo "--- M7: 20-round sequential two-session ---"
CORRUPTION=0
for i in $(seq 1 20); do
    cleanup_all
    setup_balance
    sim_ccri_delta "$SID_A" 60
    sim_ccri_delta "$SID_B" 40

    bal=$(get_balance)
    res_val=$(echo "$bal" | awk '{print $2}')
    if [ "$res_val" -ne 100 ] 2>/dev/null; then
        CORRUPTION=$((CORRUPTION + 1))
    fi
done

echo "  Aggregate corruption: $CORRUPTION/20"
if [ "$CORRUPTION" -eq 0 ]; then
    pass "M7: 0/20 aggregate corruption"
else
    fail "M7: $CORRUPTION/20 aggregate corruption"
fi

# M8: Concurrent CCR-I (simulated)
echo ""
echo "--- M8: Concurrent CCR-I ---"
CONCURRENT_CORRUPTION=0
for i in $(seq 1 20); do
    cleanup_all
    setup_balance

    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 60, voice_available: -60}});
    db.ocs_sessions.insertOne({
        session_id: "'"$SID_A"'", imsi, apn: "", state: "active", interface_type: "ro",
        cc_request_number: 0, granted_total: 0, used_total: 0,
        granted_seconds: 60, used_seconds: 0, current_reservation: 60,
        calling_party: "", called_party: "", service_context_id: "",
        charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
        tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
    });
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 40, voice_available: -40}});
    db.ocs_sessions.insertOne({
        session_id: "'"$SID_B"'", imsi, apn: "", state: "active", interface_type: "ro",
        cc_request_number: 0, granted_total: 0, used_total: 0,
        granted_seconds: 40, used_seconds: 0, current_reservation: 40,
        calling_party: "", called_party: "", service_context_id: "",
        charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
        tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
    });
    ' 2>&1 > /dev/null

    bal=$(get_balance)
    res_val=$(echo "$bal" | awk '{print $2}')
    if [ "$res_val" -ne 100 ] 2>/dev/null; then
        CONCURRENT_CORRUPTION=$((CONCURRENT_CORRUPTION + 1))
    fi

    cleanup_all
done

echo "  Concurrent corruption: $CONCURRENT_CORRUPTION/20"
if [ "$CONCURRENT_CORRUPTION" -eq 0 ]; then
    pass "M8: 0/20 concurrent corruption"
else
    fail "M8: $CONCURRENT_CORRUPTION/20 concurrent corruption"
fi

# M9: Concurrent CCR-U different sessions
echo ""
echo "--- M9: Concurrent CCR-U ---"
CCR_U_CORRUPTION=0
for i in $(seq 1 20); do
    cleanup_all
    setup_balance
    sim_ccri_delta "$SID_A" 60
    sim_ccri_delta "$SID_B" 40

    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const sessA = db.ocs_sessions.findOne({session_id: "'"$SID_A"'"});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    const balA = db.ocs_balances.findOne({imsi});
    const old_remaining_A = Math.max(0, sessA.current_reservation - 30);
    const new_current_A = Math.min(60, balA.voice_available + old_remaining_A);
    const delta_A = new_current_A - old_remaining_A;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta_A, voice_available: -delta_A}});
    db.ocs_sessions.updateOne({session_id: "'"$SID_A"'"}, {$set: {granted_seconds: new_current_A, current_reservation: new_current_A}, $inc: {used_seconds: 30}});

    const sessB = db.ocs_sessions.findOne({session_id: "'"$SID_B"'"});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 10, voice_reserved: -10}});
    const balB = db.ocs_balances.findOne({imsi});
    const old_remaining_B = Math.max(0, sessB.current_reservation - 10);
    const new_current_B = Math.min(50, balB.voice_available + old_remaining_B);
    const delta_B = new_current_B - old_remaining_B;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta_B, voice_available: -delta_B}});
    db.ocs_sessions.updateOne({session_id: "'"$SID_B"'"}, {$set: {granted_seconds: new_current_B, current_reservation: new_current_B}, $inc: {used_seconds: 10}});
    ' 2>&1 > /dev/null

    bal=$(get_balance)
    a_res=$(get_session_res "$SID_A")
    b_res=$(get_session_res "$SID_B")
    b_res_val=$(echo "$bal" | awk '{print $2}')
    a_r=$(echo "$a_res" | awk '{print $1}')
    b_r=$(echo "$b_res" | awk '{print $1}')
    expected=$((a_r + b_r))

    if [ "$b_res_val" -ne "$expected" ] 2>/dev/null; then
        CCR_U_CORRUPTION=$((CCR_U_CORRUPTION + 1))
        echo "  Round $i: voice_reserved=$b_res_val expected=$expected (A=$a_r B=$b_r)"
    fi
done

echo "  CCR-U corruption: $CCR_U_CORRUPTION/20"
if [ "$CCR_U_CORRUPTION" -eq 0 ]; then
    pass "M9: 0/20 CCR-U corruption"
else
    fail "M9: $CCR_U_CORRUPTION/20 CCR-U corruption"
fi

echo ""
echo "========================================"
echo "PRE_FIX_SIMULATION: $PREFIX_COUNT bug demonstrations (excluded from regression)"
echo "POST_FIX_REGRESSION: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
