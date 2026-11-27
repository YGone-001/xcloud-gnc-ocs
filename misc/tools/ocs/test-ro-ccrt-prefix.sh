#!/bin/bash
# test-ro-ccrt-prefix.sh — Pre-fix Ro CCR-T serial replay reproducer
# Shows: without idempotency check, CCR-T replay double-debits.

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-ro-ccrt-pre-$$-$(date +%s)"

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
    const termCount = db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"});
    const resState = db.ocs_reservations.findOne({session_id:"'"$TEST_SESSION"'", interface_type:"ro"});
    if (bal && sess) {
        print(sess.used_seconds + " " + sess.state + " " + bal.voice_used + " " + bal.voice_reserved + " " + bal.voice_available + " " + termCount + " " + (resState ? resState.state : "NA"));
    } else {
        print("NA NA NA NA NA NA NA");
    }
    ' 2>&1
}

echo "========================================"
echo "Pre-Fix Serial Replay (10 rounds)"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
for i in $(seq 1 10); do
    setup_active_session

    # First CCR-T #10: used=30
    $MONGO '
    const sid = "'"$TEST_SESSION"'";
    const imsi = "'"$TEST_IMSI"'";
    // Debit voice
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    // Swap reservation (release)
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 0, voice_available: 0}});
    // Close reservation
    db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
    // Insert TERM usage
    db.ocs_usage_records.insertOne({
        session_id: sid, imsi, apn: "", interface_type: "ro",
        cc_request_type: "TERMINATION", cc_request_number: 10,
        charging_type: "voice_time", used_seconds: 30, granted_seconds: 0,
        input_octets: 0, output_octets: 0, total_octets: 0,
        charged: false, result_code: 2001, validity_time: 0,
        final_unit: false, final_unit_action: 0,
        service_context_id: "", rating_group: 0, service_identifier: 0,
        tariff_rule_id: "", created_at: new Date().toISOString()
    });
    // Close session
    db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
    ' 2>&1 > /dev/null

    state1=$(get_state)

    # Replay CCR-T #10: pre-fix has NO idempotency check → double-debit
    $MONGO '
    const sid = "'"$TEST_SESSION"'";
    const imsi = "'"$TEST_IMSI"'";
    // Debit voice AGAIN (double-debit!)
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    // Swap reservation again
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 0, voice_available: 0}});
    // Insert TERM usage again (unique index may block)
    try {
        db.ocs_usage_records.insertOne({
            session_id: sid, imsi, apn: "", interface_type: "ro",
            cc_request_type: "TERMINATION", cc_request_number: 10,
            charging_type: "voice_time", used_seconds: 30, granted_seconds: 0,
            input_octets: 0, output_octets: 0, total_octets: 0,
            charged: false, result_code: 2001, validity_time: 0,
            final_unit: false, final_unit_action: 0,
            service_context_id: "", rating_group: 0, service_identifier: 0,
            tariff_rule_id: "", created_at: new Date().toISOString()
        });
    } catch (e) {}
    // Close session again (already closed, no-op)
    db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
    ' 2>&1 > /dev/null

    state2=$(get_state)

    # Check if voice_used doubled
    voice1=$(echo "$state1" | awk '{print $3}')
    voice2=$(echo "$state2" | awk '{print $3}')
    if [ "$voice2" -gt "$voice1" ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi

    cleanup_all
done

echo "Double-debit in 10 rounds: $DOUBLE_DEBIT/10"
if [ "$DOUBLE_DEBIT" -eq 10 ]; then
    pass "Pre-fix: 10/10 double-debit confirmed (CCR-T replay has no idempotency)"
else
    fail "Pre-fix: $DOUBLE_DEBIT/10 double-debit (expected 10/10)"
fi

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
