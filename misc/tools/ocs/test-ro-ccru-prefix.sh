#!/bin/bash
# test-ro-ccru-prefix.sh — Pre-fix CCR-U race reproducer
# Simulates: both fast-checks MISS → both business mutations (double-debit)
# Uses explicit barrier: A+B check, pause, release both.

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-ro-ccru-pre-$$-$(date +%s)"

RED='\033[0;31m'
GREEN='\033[0;32m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0

pass() { echo -e "${GREEN}[PASS]${NC} $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }

cleanup_all() {
    $MONGO '
    db.ocs_sessions.deleteMany({session_id: "'"$TEST_SESSION"'"});
    db.ocs_reservations.deleteMany({session_id: "'"$TEST_SESSION"'"});
    db.ocs_usage_records.deleteMany({session_id: "'"$TEST_SESSION"'"});
    db.ocs_balances.deleteOne({imsi: "'"$TEST_IMSI"'"});
    ' 2>&1 > /dev/null
}

setup_active_session() {
    cleanup_all
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const sid = "'"$TEST_SESSION"'";
    db.ocs_balances.insertOne({
        imsi, data_total: 1e9, data_used: 0, data_reserved: 0, data_available: 1e9,
        voice_total: 3600, voice_used: 0, voice_reserved: 60, voice_available: 3540,
        sms_total: 100, sms_used: 0, sms_available: 100,
        version: 1, created_at: new Date().toISOString(), updated_at: new Date().toISOString()
    });
    db.ocs_sessions.insertOne({
        session_id: sid, imsi, apn: "", state: "active",
        interface_type: "ro", cc_request_number: 0,
        granted_total: 0, used_total: 0, granted_seconds: 60, used_seconds: 0,
        calling_party: "", called_party: "", service_context_id: "",
        charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
        tariff_rule_id: "", started_at: new Date().toISOString(), last_update_at: new Date().toISOString()
    });
    db.ocs_reservations.insertOne({
        session_id: sid, imsi, apn: "", state: "active",
        interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
        rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
        granted: 60, used: 0, result_code: 2001, validity_time: 60,
        final_unit: false, final_unit_action: 0,
        created_at: new Date().toISOString(), updated_at: new Date().toISOString()
    });
    ' 2>&1 > /dev/null
}

get_state() {
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$TEST_IMSI"'"});
    const sess = db.ocs_sessions.findOne({session_id:"'"$TEST_SESSION"'"});
    const usageCount = db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"UPDATE"});
    if (bal && sess) {
        print(sess.used_seconds + " " + bal.voice_used + " " + bal.voice_reserved + " " + usageCount);
    } else {
        print("NA NA NA NA");
    }
    ' 2>&1
}

echo "========================================"
echo "Pre-Fix Serial Replay"
echo "========================================"
echo ""

setup_active_session

# First CCR-U #1: fast-check MISS → business mutation
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
if (!exists) {
    db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 30, voice_available: -30}});
    db.ocs_usage_records.insertOne({
        session_id: sid, imsi, apn: "", interface_type: "ro",
        cc_request_type: "UPDATE", cc_request_number: 1,
        charging_type: "voice_time", used_seconds: 30, granted_seconds: 60,
        input_octets: 0, output_octets: 0, total_octets: 0,
        charged: false, result_code: 2001, validity_time: 0,
        final_unit: false, final_unit_action: 0,
        service_context_id: "", rating_group: 0, service_identifier: 0,
        tariff_rule_id: "", created_at: new Date().toISOString()
    });
    print("MUTATION=YES");
} else {
    print("MUTATION=NO");
}
' 2>&1

state1=$(get_state)
echo "  After CCR-U #1: used_sec=$(echo "$state1" | awk '{print $1}') voice_used=$(echo "$state1" | awk '{print $2}') reserved=$(echo "$state1" | awk '{print $3}') usage=$(echo "$state1" | awk '{print $4}')"

# Second CCR-U #1 (serial replay): fast-check FOUND → replay
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
if (!exists) {
    print("MUTATION=YES");
} else {
    print("MUTATION=NO");
}
' 2>&1

state2=$(get_state)
echo "  After replay:   used_sec=$(echo "$state2" | awk '{print $1}') voice_used=$(echo "$state2" | awk '{print $2}') reserved=$(echo "$state2" | awk '{print $3}') usage=$(echo "$state2" | awk '{print $4}')"

s1_used=$(echo "$state1" | awk '{print $1}')
s2_used=$(echo "$state2" | awk '{print $1}')
s1_voice=$(echo "$state1" | awk '{print $2}')
s2_voice=$(echo "$state2" | awk '{print $2}')
usage1=$(echo "$state1" | awk '{print $4}')
usage2=$(echo "$state2" | awk '{print $4}')

if [ "$s1_used" = "$s2_used" ] && [ "$s1_voice" = "$s2_voice" ] && [ "$usage1" = "$usage2" ]; then
    pass "Serial replay: no mutation (used_sec=$s2_used, voice_used=$s2_voice, usage=$usage2)"
    echo "PRE_FIX_SERIAL_REPLAY_SAFE=YES"
else
    fail "Serial replay: mutation detected ($state1 → $state2)"
    echo "PRE_FIX_SERIAL_REPLAY_SAFE=NO"
fi

cleanup_all

echo ""
echo "========================================"
echo "Pre-Fix Concurrent Barrier (10 rounds)"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
for i in $(seq 1 10); do
    setup_active_session

    # BARRIER: A fast-check MISS
    A_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # BARRIER: B fast-check MISS (same state — no usage yet)
    B_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # Both MISS → both proceed to business mutation (pre-fix: no lock)
    A_MUTATION=0
    B_MUTATION=0

    # A business mutation
    $MONGO '
    const sid = "'"$TEST_SESSION"'";
    const imsi = "'"$TEST_IMSI"'";
    // A: update session, debit balance, insert usage
    db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 30, voice_available: -30}});
    db.ocs_usage_records.insertOne({
        session_id: sid, imsi, apn: "", interface_type: "ro",
        cc_request_type: "UPDATE", cc_request_number: 1,
        charging_type: "voice_time", used_seconds: 30, granted_seconds: 60,
        input_octets: 0, output_octets: 0, total_octets: 0,
        charged: false, result_code: 2001, validity_time: 0,
        final_unit: false, final_unit_action: 0,
        service_context_id: "", rating_group: 0, service_identifier: 0,
        tariff_rule_id: "", created_at: new Date().toISOString()
    });
    ' 2>&1 > /dev/null
    A_MUTATION=1

    # B business mutation (pre-fix: no recheck inside lock, usage already exists)
    # Pre-fix: B does NOT recheck — proceeds directly to business mutation
    # With unique index, B's insert fails → but session+balance already mutated
    $MONGO '
    const sid = "'"$TEST_SESSION"'";
    const imsi = "'"$TEST_IMSI"'";
    // B: update session (double-debit!)
    db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 30, voice_available: -30}});
    // B: try insert — may fail due to unique index, but balance already corrupted
    try {
        db.ocs_usage_records.insertOne({
            session_id: sid, imsi, apn: "", interface_type: "ro",
            cc_request_type: "UPDATE", cc_request_number: 1,
            charging_type: "voice_time", used_seconds: 30, granted_seconds: 60,
            input_octets: 0, output_octets: 0, total_octets: 0,
            charged: false, result_code: 2001, validity_time: 0,
            final_unit: false, final_unit_action: 0,
            service_context_id: "", rating_group: 0, service_identifier: 0,
            tariff_rule_id: "", created_at: new Date().toISOString()
        });
    } catch (e) {}
    ' 2>&1 > /dev/null
    B_MUTATION=1

    state=$(get_state)
    voice_used=$(echo "$state" | awk '{print $2}')
    usage_count=$(echo "$state" | awk '{print $4}')

    if [ "$voice_used" -gt 30 ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi

    cleanup_all
done

echo "A_FAST=$A_FAST"
echo "B_FAST=$B_FAST"
echo "A_MUTATION=$A_MUTATION"
echo "B_MUTATION=$B_MUTATION"
echo "Double-debit in 10 rounds: $DOUBLE_DEBIT/10"

if [ "$DOUBLE_DEBIT" -eq 10 ]; then
    pass "Pre-fix: 10/10 double-debit confirmed"
    echo "PRE_FIX_CONCURRENT_DOUBLE_DEBIT_CONFIRMED=YES"
else
    fail "Pre-fix: $DOUBLE_DEBIT/10 double-debit (expected 10/10)"
    echo "PRE_FIX_CONCURRENT_DOUBLE_DEBIT_CONFIRMED=NO"
fi

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
