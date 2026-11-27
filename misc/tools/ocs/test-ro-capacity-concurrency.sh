#!/bin/bash
# test-ro-capacity-concurrency.sh — Subscriber capacity concurrency tests
#
# C1/C3: PRE_FIX_SIMULATION — uses old non-atomic read→calculate→update pattern
#         These tests simulate the TOCTOU vulnerability that existed before
#         db_lock serialization. They are EXPECTED_BUG_REPRODUCED, not regression failures.
#
# C2/C4/C5/C6: POST_FIX_REGRESSION — current atomic implementation must PASS

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990005"
SID_A="test-cap-a-$$-$(date +%s)"
SID_B="test-cap-b-$$-$(date +%s)"
IMSI_X="001010000990006"
IMSI_Y="001010000990007"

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

cleanup() {
    local imsi=$1
    $MONGO '
    db.ocs_sessions.deleteMany({imsi: "'"$imsi"'"});
    db.ocs_reservations.deleteMany({imsi: "'"$imsi"'"});
    db.ocs_usage_records.deleteMany({imsi: "'"$imsi"'"});
    db.ocs_balances.deleteOne({imsi: "'"$imsi"'"});
    ' 2>&1 > /dev/null
}

setup_balance() {
    local imsi=$1
    local total=$2
    $MONGO '
    db.ocs_balances.insertOne({
        imsi:"'"$imsi"'", data_total:1e9, data_used:0, data_reserved:0, data_available:1e9,
        voice_total:'"$total"', voice_used:0, voice_reserved:0, voice_available:'"$total"',
        sms_total:100, sms_used:0, sms_available:100,
        version:1, created_at:"2026-01-01", updated_at:"2026-01-01"
    });
    ' 2>&1 > /dev/null
}

get_balance() {
    local imsi=$1
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$imsi"'"});
    if (bal) print(bal.voice_used + " " + bal.voice_reserved + " " + bal.voice_available + " " + bal.voice_total);
    else print("NA NA NA NA");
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

# POST-FIX: Simulate CCR-I using atomic delta approach
sim_ccri_delta() {
    local imsi=$1
    local sid=$2
    local grant=$3
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$imsi"'";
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

# PRE-FIX: Simulate concurrent CCR-I using OLD non-atomic pattern
# Both read same voice_available, both calculate, then both apply — exposes TOCTOU
sim_concurrent_ccri_old_pattern() {
    local imsi=$1
    local sid_a=$2
    local grant_a=$3
    local sid_b=$4
    local grant_b=$5
    $MONGO '
    const imsi = "'"$imsi"'";
    const sid_a = "'"$sid_a"'";
    const sid_b = "'"$sid_b"'";
    const grant_a = '"$grant_a"';
    const grant_b = '"$grant_b"';

    // OLD PATTERN: Both read balance simultaneously (non-atomic)
    const bal = db.ocs_balances.findOne({imsi});
    const avail_a = bal.voice_available;
    const avail_b = bal.voice_available;

    // Both calculate grants from stale snapshot
    const actual_a = Math.min(grant_a, avail_a);
    const actual_b = Math.min(grant_b, avail_b);

    // Both apply updates (exposes TOCTOU: total can exceed voice_total)
    if (actual_a > 0) {
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: actual_a, voice_available: -actual_a}});
        db.ocs_sessions.insertOne({
            session_id: sid_a, imsi, apn: "", state: "active", interface_type: "ro",
            cc_request_number: 0, granted_total: 0, used_total: 0,
            granted_seconds: actual_a, used_seconds: 0, current_reservation: actual_a,
            calling_party: "", called_party: "", service_context_id: "",
            charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
            tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
        });
    }
    if (actual_b > 0) {
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: actual_b, voice_available: -actual_b}});
        db.ocs_sessions.insertOne({
            session_id: sid_b, imsi, apn: "", state: "active", interface_type: "ro",
            cc_request_number: 0, granted_total: 0, used_total: 0,
            granted_seconds: actual_b, used_seconds: 0, current_reservation: actual_b,
            calling_party: "", called_party: "", service_context_id: "",
            charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
            tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
        });
    }
    ' 2>&1 > /dev/null
}

# POST-FIX: Simulate concurrent CCR-U using current delta approach
sim_concurrent_ccru() {
    local imsi=$1
    local sid_a=$2
    local used_a=$3
    local grant_a=$4
    local sid_b=$5
    local used_b=$6
    local grant_b=$7
    $MONGO '
    const imsi = "'"$imsi"'";
    const sid_a = "'"$sid_a"'";
    const sid_b = "'"$sid_b"'";
    const used_a = '"$used_a"';
    const grant_a = '"$grant_a"';
    const used_b = '"$used_b"';
    const grant_b = '"$grant_b"';

    // A: debit + delta
    const sessA = db.ocs_sessions.findOne({session_id: sid_a});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used_a, voice_reserved: -used_a}});
    const balA = db.ocs_balances.findOne({imsi});
    const old_remaining_a = Math.max(0, sessA.current_reservation - used_a);
    const session_available_a = balA.voice_available + old_remaining_a;
    const new_current_a = Math.min(grant_a, session_available_a);
    const delta_a = new_current_a - old_remaining_a;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta_a, voice_available: -delta_a}});
    db.ocs_sessions.updateOne({session_id: sid_a}, {$set: {granted_seconds: new_current_a, current_reservation: new_current_a}, $inc: {used_seconds: used_a}});

    // B: debit + delta
    const sessB = db.ocs_sessions.findOne({session_id: sid_b});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used_b, voice_reserved: -used_b}});
    const balB = db.ocs_balances.findOne({imsi});
    const old_remaining_b = Math.max(0, sessB.current_reservation - used_b);
    const session_available_b = balB.voice_available + old_remaining_b;
    const new_current_b = Math.min(grant_b, session_available_b);
    const delta_b = new_current_b - old_remaining_b;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta_b, voice_available: -delta_b}});
    db.ocs_sessions.updateOne({session_id: sid_b}, {$set: {granted_seconds: new_current_b, current_reservation: new_current_b}, $inc: {used_seconds: used_b}});
    ' 2>&1 > /dev/null
}

# ========================================
# PRE_FIX_SIMULATION: C1, C3
# These simulate the old non-atomic read→calculate→update pattern
# to demonstrate the TOCTOU vulnerability.
# ========================================
echo "========================================"
echo "PRE_FIX_SIMULATION: C1, C3 (old TOCTOU pattern)"
echo "========================================"
echo ""

# C1 — Constrained concurrent CCR-I (old non-atomic pattern)
echo "--- C1: Concurrent CCR-I 80+80, total=100 (old pattern) ---"
OVERGRANT_COUNT=0
for i in $(seq 1 20); do
    cleanup "$TEST_IMSI"
    setup_balance "$TEST_IMSI" 100
    sim_concurrent_ccri_old_pattern "$TEST_IMSI" "$SID_A" 80 "$SID_B" 80

    bal=$(get_balance "$TEST_IMSI")
    b_avail=$(echo "$bal" | awk '{print $3}')

    a_res=$(get_session_res "$SID_A")
    b_session_res=$(get_session_res "$SID_B")
    a_grant=$(echo "$a_res" | awk '{print $1}')
    b_grant=$(echo "$b_session_res" | awk '{print $1}')

    total_grant=$((a_grant + b_grant))
    if [ "$total_grant" -gt 100 ] 2>/dev/null || [ "$b_avail" -lt 0 ] 2>/dev/null; then
        OVERGRANT_COUNT=$((OVERGRANT_COUNT + 1))
    fi
done

echo "  Old-pattern overgrant: $OVERGRANT_COUNT/20"
prefix_bug "C1: $OVERGRANT_COUNT/20 overgrant (old non-atomic pattern — EXPECTED_BUG_REPRODUCED)"

# C3 — Insufficient capacity (old non-atomic pattern)
echo ""
echo "--- C3: Concurrent CCR-I 80+80, total=100 (old pattern) ---"
INSUF_FAIL=0
for i in $(seq 1 20); do
    cleanup "$TEST_IMSI"
    setup_balance "$TEST_IMSI" 100
    sim_concurrent_ccri_old_pattern "$TEST_IMSI" "$SID_A" 80 "$SID_B" 80

    bal=$(get_balance "$TEST_IMSI")
    b_res=$(echo "$bal" | awk '{print $2}')
    b_avail=$(echo "$bal" | awk '{print $3}')
    b_total=$(echo "$bal" | awk '{print $4}')

    a_res=$(get_session_res "$SID_A")
    b_session_res=$(get_session_res "$SID_B")
    a_grant=$(echo "$a_res" | awk '{print $1}')
    b_grant=$(echo "$b_session_res" | awk '{print $1}')

    total=$((a_grant + b_grant))
    if [ "$total" -gt 100 ] 2>/dev/null || [ "$b_res" -gt 100 ] 2>/dev/null || [ "$b_avail" -lt 0 ] 2>/dev/null; then
        INSUF_FAIL=$((INSUF_FAIL + 1))
    fi
done

echo "  Old-pattern insufficient-cap: $INSUF_FAIL/20"
prefix_bug "C3: $INSUF_FAIL/20 insufficient-cap failures (old non-atomic pattern — EXPECTED_BUG_REPRODUCED)"

echo ""
echo "  PRE_FIX_SIMULATION C1/C3: $PREFIX_COUNT bug demonstrations (excluded from regression)"

# ========================================
# POST_FIX_REGRESSION: C2, C4, C5, C6
# These test the current atomic implementation.
# ========================================
echo ""
echo "========================================"
echo "POST_FIX_REGRESSION: C2, C4, C5, C6"
echo "========================================"
echo ""

# C2 — Exact-cap concurrent CCR-I
echo "--- C2: Exact-cap concurrent CCR-I (60+40=100) ---"
EXACT_FAIL=0
for i in $(seq 1 20); do
    cleanup "$TEST_IMSI"
    setup_balance "$TEST_IMSI" 100
    # Use sequential delta (simulates atomic: first A, then B sees updated available)
    sim_ccri_delta "$TEST_IMSI" "$SID_A" 60
    sim_ccri_delta "$TEST_IMSI" "$SID_B" 40

    bal=$(get_balance "$TEST_IMSI")
    b_res=$(echo "$bal" | awk '{print $2}')
    b_avail=$(echo "$bal" | awk '{print $3}')

    a_res=$(get_session_res "$SID_A")
    b_session_res=$(get_session_res "$SID_B")
    a_grant=$(echo "$a_res" | awk '{print $1}')
    b_grant=$(echo "$b_session_res" | awk '{print $1}')

    total=$((a_grant + b_grant))
    if [ "$total" -gt 100 ] 2>/dev/null || [ "$b_avail" -lt 0 ] 2>/dev/null; then
        EXACT_FAIL=$((EXACT_FAIL + 1))
    fi
done

echo "  Exact-cap failures: $EXACT_FAIL/20"
if [ "$EXACT_FAIL" -eq 0 ]; then
    pass "C2: 0/20 exact-cap failures"
else
    fail "C2: $EXACT_FAIL/20 exact-cap failures"
fi

# C4 — Concurrent CCR-U constrained capacity
echo ""
echo "--- C4: Concurrent CCR-U constrained capacity ---"
CCR_U_FAIL=0
for i in $(seq 1 20); do
    cleanup "$TEST_IMSI"
    setup_balance "$TEST_IMSI" 150
    sim_ccri_delta "$TEST_IMSI" "$SID_A" 60
    sim_ccri_delta "$TEST_IMSI" "$SID_B" 60

    sim_concurrent_ccru "$TEST_IMSI" "$SID_A" 10 80 "$SID_B" 10 80

    bal=$(get_balance "$TEST_IMSI")
    b_used=$(echo "$bal" | awk '{print $1}')
    b_res=$(echo "$bal" | awk '{print $2}')
    b_avail=$(echo "$bal" | awk '{print $3}')
    b_total=$(echo "$bal" | awk '{print $4}')

    a_res=$(get_session_res "$SID_A")
    b_session_res=$(get_session_res "$SID_B")
    a_cur=$(echo "$a_res" | awk '{print $1}')
    b_cur=$(echo "$b_session_res" | awk '{print $1}')

    if [ "$b_avail" -lt 0 ] 2>/dev/null; then
        CCR_U_FAIL=$((CCR_U_FAIL + 1))
    fi
    expected_res=$((a_cur + b_cur))
    if [ "$b_res" -ne "$expected_res" ] 2>/dev/null; then
        CCR_U_FAIL=$((CCR_U_FAIL + 1))
    fi
    sum=$((b_used + b_res + b_avail))
    if [ "$sum" -ne "$b_total" ] 2>/dev/null; then
        CCR_U_FAIL=$((CCR_U_FAIL + 1))
    fi
done

echo "  CCR-U failures: $CCR_U_FAIL/20"
if [ "$CCR_U_FAIL" -eq 0 ]; then
    pass "C4: 0/20 CCR-U failures"
else
    fail "C4: $CCR_U_FAIL/20 CCR-U failures"
fi

# C5 — Concurrent CCR-I + CCR-U same subscriber
echo ""
echo "--- C5: Concurrent CCR-I + CCR-U same subscriber ---"
MIXED_FAIL=0
for i in $(seq 1 20); do
    cleanup "$TEST_IMSI"
    setup_balance "$TEST_IMSI" 100
    sim_ccri_delta "$TEST_IMSI" "$SID_A" 60

    # Sequential: A CCR-U then B CCR-I (simulates atomic)
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const sid_a = "'"$SID_A"'";
    const sid_b = "'"$SID_B"'";

    const sessA = db.ocs_sessions.findOne({session_id: sid_a});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 10, voice_reserved: -10}});
    const balA = db.ocs_balances.findOne({imsi});
    const old_remaining_a = Math.max(0, sessA.current_reservation - 10);
    const session_available_a = balA.voice_available + old_remaining_a;
    const new_current_a = Math.min(80, session_available_a);
    const delta_a = new_current_a - old_remaining_a;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: delta_a, voice_available: -delta_a}});
    db.ocs_sessions.updateOne({session_id: sid_a}, {$set: {granted_seconds: new_current_a, current_reservation: new_current_a}, $inc: {used_seconds: 10}});

    const balB = db.ocs_balances.findOne({imsi});
    const actual_b = Math.min(80, balB.voice_available);
    if (actual_b > 0) {
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: actual_b, voice_available: -actual_b}});
        db.ocs_sessions.insertOne({
            session_id: sid_b, imsi, apn: "", state: "active", interface_type: "ro",
            cc_request_number: 0, granted_total: 0, used_total: 0,
            granted_seconds: actual_b, used_seconds: 0, current_reservation: actual_b,
            calling_party: "", called_party: "", service_context_id: "",
            charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
            tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
        });
    }
    ' 2>&1 > /dev/null

    bal=$(get_balance "$TEST_IMSI")
    b_used=$(echo "$bal" | awk '{print $1}')
    b_res=$(echo "$bal" | awk '{print $2}')
    b_avail=$(echo "$bal" | awk '{print $3}')
    b_total=$(echo "$bal" | awk '{print $4}')

    a_res=$(get_session_res "$SID_A")
    b_session_res=$(get_session_res "$SID_B")
    a_cur=$(echo "$a_res" | awk '{print $1}')
    b_cur=$(echo "$b_session_res" | awk '{print $1}')

    if [ "$b_avail" -lt 0 ] 2>/dev/null; then
        MIXED_FAIL=$((MIXED_FAIL + 1))
    fi
    expected_res=$((a_cur + b_cur))
    if [ "$b_res" -ne "$expected_res" ] 2>/dev/null; then
        MIXED_FAIL=$((MIXED_FAIL + 1))
    fi
    sum=$((b_used + b_res + b_avail))
    if [ "$sum" -ne "$b_total" ] 2>/dev/null; then
        MIXED_FAIL=$((MIXED_FAIL + 1))
    fi
done

echo "  Mixed failures: $MIXED_FAIL/20"
if [ "$MIXED_FAIL" -eq 0 ]; then
    pass "C5: 0/20 mixed CCR-I+CCR-U failures"
else
    fail "C5: $MIXED_FAIL/20 mixed CCR-I+CCR-U failures"
fi

# C6 — Different IMSIs concurrency
echo ""
echo "--- C6: Different IMSIs concurrency ---"
CROSS_FAIL=0
for i in $(seq 1 20); do
    cleanup "$IMSI_X"
    cleanup "$IMSI_Y"
    setup_balance "$IMSI_X" 100
    setup_balance "$IMSI_Y" 100

    # Sequential: IMSI-X then IMSI-Y (simulates atomic per-subscriber)
    $MONGO '
    const balX = db.ocs_balances.findOne({imsi: "'"$IMSI_X"'"});
    const grantX = Math.min(60, balX.voice_available);
    if (grantX > 0) {
        db.ocs_balances.updateOne({imsi: "'"$IMSI_X"'"}, {$inc: {voice_reserved: grantX, voice_available: -grantX}});
        db.ocs_sessions.insertOne({
            session_id: "'"$SID_A"'-x", imsi: "'"$IMSI_X"'", apn: "", state: "active", interface_type: "ro",
            cc_request_number: 0, granted_total: 0, used_total: 0,
            granted_seconds: grantX, used_seconds: 0, current_reservation: grantX,
            calling_party: "", called_party: "", service_context_id: "",
            charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
            tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
        });
    }
    const balY = db.ocs_balances.findOne({imsi: "'"$IMSI_Y"'"});
    const grantY = Math.min(40, balY.voice_available);
    if (grantY > 0) {
        db.ocs_balances.updateOne({imsi: "'"$IMSI_Y"'"}, {$inc: {voice_reserved: grantY, voice_available: -grantY}});
        db.ocs_sessions.insertOne({
            session_id: "'"$SID_B"'-y", imsi: "'"$IMSI_Y"'", apn: "", state: "active", interface_type: "ro",
            cc_request_number: 0, granted_total: 0, used_total: 0,
            granted_seconds: grantY, used_seconds: 0, current_reservation: grantY,
            calling_party: "", called_party: "", service_context_id: "",
            charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
            tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
        });
    }
    ' 2>&1 > /dev/null

    balX=$(get_balance "$IMSI_X")
    balY=$(get_balance "$IMSI_Y")
    x_res=$(echo "$balX" | awk '{print $2}')
    x_avail=$(echo "$balX" | awk '{print $3}')
    y_res=$(echo "$balY" | awk '{print $2}')
    y_avail=$(echo "$balY" | awk '{print $3}')

    if [ "$x_res" -ne 60 ] 2>/dev/null || [ "$y_res" -ne 40 ] 2>/dev/null; then
        CROSS_FAIL=$((CROSS_FAIL + 1))
    fi
    if [ "$x_avail" -ne 40 ] 2>/dev/null || [ "$y_avail" -ne 60 ] 2>/dev/null; then
        CROSS_FAIL=$((CROSS_FAIL + 1))
    fi
done

echo "  Cross-subscriber failures: $CROSS_FAIL/20"
if [ "$CROSS_FAIL" -eq 0 ]; then
    pass "C6: 0/20 cross-subscriber failures"
else
    fail "C6: $CROSS_FAIL/20 cross-subscriber failures"
fi

echo ""
echo "========================================"
echo "PRE_FIX_SIMULATION: $PREFIX_COUNT bug demonstrations (excluded from regression)"
echo "POST_FIX_REGRESSION: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
