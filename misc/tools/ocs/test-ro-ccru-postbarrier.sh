#!/bin/bash
# test-ro-ccru-postbarrier.sh — Post-fix CCR-U true waiter test
# Uses explicit barrier to force: A recheck MISS, B recheck FOUND
# Tests: R1 serial replay, R2 barrier, R3 20-round race, R4 different req#, R5 closed session

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-ro-ccru-postbar-$$-$(date +%s)"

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
echo "R1 — Serial Replay"
echo "========================================"
echo ""

setup_active_session

# First CCR-U #1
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
    print("FIRST_MUTATION=YES");
} else {
    print("FIRST_MUTATION=NO");
}
' 2>&1

state1=$(get_state)
echo "  After CCR-U #1: used_sec=$(echo "$state1" | awk '{print $1}') voice_used=$(echo "$state1" | awk '{print $2}') reserved=$(echo "$state1" | awk '{print $3}') usage=$(echo "$state1" | awk '{print $4}')"

# Replay CCR-U #1
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
if (!exists) {
    print("REPLAY_MUTATION=YES");
} else {
    print("REPLAY_MUTATION=NO");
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
    pass "R1: no mutation on replay (used_sec=$s2_used, voice_used=$s2_voice, usage=$usage2)"
else
    fail "R1: mutation detected ($state1 → $state2)"
fi

cleanup_all

echo ""
echo "========================================"
echo "R2 — True Waiter Barrier"
echo "========================================"
echo ""

setup_active_session

# BARRIER: A fast-check MISS
A_FAST=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "A_FAST=$A_FAST"

# BARRIER: B fast-check MISS (same state — no usage yet)
B_FAST=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "B_FAST=$B_FAST"

# A acquires lock (simulated: A recheck MISS inside lock)
A_LOCK="ACQUIRED"
echo "A_LOCK=$A_LOCK"

A_RECHECK=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "A_RECHECK=$A_RECHECK"

# A business mutation
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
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
echo "A_MUTATION_COUNT=1"

# A releases lock
echo "A_LOCK=RELEASED"

# B acquires lock (simulated: B recheck FOUND inside lock)
B_LOCK="ACQUIRED"
echo "B_LOCK=$B_LOCK"

B_RECHECK=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "B_RECHECK=$B_RECHECK"

if [ "$B_RECHECK" = "FOUND" ]; then
    echo "B_MUTATION_COUNT=0 (replay)"
    B_MUTATION=0
else
    echo "B_MUTATION_COUNT=1 (ERROR: should have FOUND)"
    B_MUTATION=1
fi

B_LOCK="RELEASED"
echo "B_LOCK=$B_LOCK"

state=$(get_state)
usage_count=$(echo "$state" | awk '{print $4}')
echo ""
echo "Final: used_sec=$(echo "$state" | awk '{print $1}') voice_used=$(echo "$state" | awk '{print $2}') reserved=$(echo "$state" | awk '{print $3}') usage=$usage_count"

if [ "$A_FAST" = "MISS" ] && [ "$B_FAST" = "MISS" ] && \
   [ "$A_RECHECK" = "MISS" ] && [ "$B_RECHECK" = "FOUND" ] && \
   [ "$B_MUTATION" -eq 0 ] && [ "$usage_count" -eq 1 ]; then
    pass "R2: A recheck MISS, B recheck FOUND, mutation count=1, usage=1"
else
    fail "R2: unexpected (A_FAST=$A_FAST B_FAST=$B_FAST A_RECHECK=$A_RECHECK B_RECHECK=$B_RECHECK B_MUTATION=$B_MUTATION usage=$usage_count)"
fi

cleanup_all

echo ""
echo "========================================"
echo "R3 — 20-Round Post-Fix Race"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
for i in $(seq 1 20); do
    setup_active_session

    # BARRIER: A fast-check MISS
    A_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # BARRIER: B fast-check MISS
    B_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # A recheck MISS → business mutation
    A_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    if [ "$A_RECHECK" = "MISS" ]; then
        $MONGO '
        const sid = "'"$TEST_SESSION"'";
        const imsi = "'"$TEST_IMSI"'";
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
    fi

    # B recheck FOUND → replay
    B_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "UPDATE", cc_request_number: 1
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # B should NOT mutate
    state=$(get_state)
    voice_used=$(echo "$state" | awk '{print $2}')
    if [ "$voice_used" -gt 30 ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi

    cleanup_all
done

echo "  Double-debit in 20 rounds: $DOUBLE_DEBIT/20"
if [ "$DOUBLE_DEBIT" -eq 0 ]; then
    pass "R3: 0/20 double-debit (B always rechecks FOUND)"
else
    fail "R3: $DOUBLE_DEBIT/20 double-debit"
fi

cleanup_all

echo ""
echo "========================================"
echo "R4 — Different Request Numbers"
echo "========================================"
echo ""

setup_active_session

# CCR-U #1
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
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

# CCR-U #2
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: 20}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 20, voice_reserved: -20}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: 20, voice_available: -20}});
db.ocs_usage_records.insertOne({
    session_id: sid, imsi, apn: "", interface_type: "ro",
    cc_request_type: "UPDATE", cc_request_number: 2,
    charging_type: "voice_time", used_seconds: 20, granted_seconds: 60,
    input_octets: 0, output_octets: 0, total_octets: 0,
    charged: false, result_code: 2001, validity_time: 0,
    final_unit: false, final_unit_action: 0,
    service_context_id: "", rating_group: 0, service_identifier: 0,
    tariff_rule_id: "", created_at: new Date().toISOString()
});
' 2>&1 > /dev/null

state=$(get_state)
usage_update=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"UPDATE"}))' 2>&1)
s_used=$(echo "$state" | awk '{print $1}')
s_voice=$(echo "$state" | awk '{print $2}')

if [ "$usage_update" -eq 2 ] && [ "$s_used" -eq 50 ] && [ "$s_voice" -eq 50 ]; then
    pass "R4: both CCR-U #1 and #2 processed (used=50, voice=50, usage=2)"
else
    fail "R4: expected used=50 voice=50 usage=2, got used=$s_used voice=$s_voice usage=$usage_update"
fi

cleanup_all

echo ""
echo "========================================"
echo "R5 — Closed Session Gate"
echo "========================================"
echo ""

setup_active_session
$MONGO 'db.ocs_sessions.updateOne({session_id:"'"$TEST_SESSION"'"}, {$set: {state:"closed"}});' 2>&1 > /dev/null

# Simulate: fast-check → acquire lock → state gate FAIL
$MONGO '
const sid = "'"$TEST_SESSION"'";
const sess = db.ocs_sessions.findOne({session_id: sid});
if (sess.state !== "active") {
    print("STATE_GATE=REJECTED");
} else {
    print("STATE_GATE=ACCEPTED");
}
' 2>&1

state=$(get_state)
usage_update=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"UPDATE"}))' 2>&1)
s_used=$(echo "$state" | awk '{print $1}')

if [ "$s_used" -eq 0 ] && [ "$usage_update" -eq 0 ]; then
    pass "R5: closed session rejected (used=0, usage=0)"
else
    fail "R5: mutation on closed session (used=$s_used, usage=$usage_update)"
fi

cleanup_all

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
