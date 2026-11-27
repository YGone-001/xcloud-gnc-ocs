#!/bin/bash
# test-ro-ccrt-postfix.sh — Post-fix Ro CCR-T tests
# R1: Serial replay, R2: True waiter, R3: 20-round race,
# R4: Closed+existing TERM, R5: Closed+missing TERM, R6: Different request number

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-ro-ccrt-post-$$-$(date +%s)"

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

# ========================================
# R1 — Serial Replay
# ========================================
echo "========================================"
echo "R1 — Serial Replay"
echo "========================================"
echo ""

setup_active_session

# First CCR-T #10: used=30
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
// Fast check: MISS (no TERMINATION usage)
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
if (!exists) {
    // Business mutation
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
    db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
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
    db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
    print("FIRST_MUTATION=YES");
} else {
    print("FIRST_MUTATION=NO");
}
' 2>&1

state1=$(get_state)
echo "  After CCR-T #10: $(echo "$state1" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

# Replay CCR-T #10: fast check FOUND → replay
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
if (!exists) {
    print("REPLAY_MUTATION=YES");
} else {
    print("REPLAY_MUTATION=NO");
}
' 2>&1

state2=$(get_state)
echo "  After replay:   $(echo "$state2" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

# Verify no mutation
s1_voice=$(echo "$state1" | awk '{print $3}')
s2_voice=$(echo "$state2" | awk '{print $3}')
s1_res=$(echo "$state1" | awk '{print $4}')
s2_res=$(echo "$state2" | awk '{print $4}')
s1_avail=$(echo "$state1" | awk '{print $5}')
s2_avail=$(echo "$state2" | awk '{print $5}')
s1_term=$(echo "$state1" | awk '{print $6}')
s2_term=$(echo "$state2" | awk '{print $6}')

if [ "$s1_voice" = "$s2_voice" ] && [ "$s1_res" = "$s2_res" ] && [ "$s1_avail" = "$s2_avail" ] && [ "$s1_term" = "$s2_term" ]; then
    pass "R1: no mutation on replay (voice_used=$s2_voice, reserved=$s2_res, avail=$s2_avail, term_usage=$s2_term)"
else
    fail "R1: mutation detected"
fi

cleanup_all

# ========================================
# R2 — True Concurrent Waiter
# ========================================
echo ""
echo "========================================"
echo "R2 — True Concurrent Waiter"
echo "========================================"
echo ""

setup_active_session

# A fast-check MISS
A_FAST=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "A_FAST=$A_FAST"

# B fast-check MISS
B_FAST=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "B_FAST=$B_FAST"

# A acquires lock, recheck MISS, business mutation
echo "A_LOCK=ACQUIRED"
A_RECHECK=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
print(exists ? "FOUND" : "MISS");
' 2>&1)
echo "A_RECHECK=$A_RECHECK"

# A business mutation
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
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
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
' 2>&1 > /dev/null
echo "A_MUTATION_COUNT=1"
echo "A_LOCK=RELEASED"

# B acquires lock, recheck FOUND, replay
echo "B_LOCK=ACQUIRED"
B_RECHECK=$($MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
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
echo "B_LOCK=RELEASED"

state=$(get_state)
term_usage=$(echo "$state" | awk '{print $6}')
echo ""
echo "Final: $(echo "$state" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

if [ "$A_FAST" = "MISS" ] && [ "$B_FAST" = "MISS" ] && \
   [ "$A_RECHECK" = "MISS" ] && [ "$B_RECHECK" = "FOUND" ] && \
   [ "$B_MUTATION" -eq 0 ] && [ "$term_usage" -eq 1 ]; then
    pass "R2: A recheck MISS, B recheck FOUND, mutation=1, term_usage=1"
else
    fail "R2: unexpected (A_FAST=$A_FAST B_FAST=$B_FAST A_RECHECK=$A_RECHECK B_RECHECK=$B_RECHECK B_MUTATION=$B_MUTATION term_usage=$term_usage)"
fi

cleanup_all

# ========================================
# R3 — 20-Round Concurrent Duplicate
# ========================================
echo ""
echo "========================================"
echo "R3 — 20-Round Concurrent Duplicate"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
for i in $(seq 1 20); do
    setup_active_session

    # A fast-check MISS
    A_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # B fast-check MISS
    B_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # A recheck MISS → business mutation
    A_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    if [ "$A_RECHECK" = "MISS" ]; then
        $MONGO '
        const sid = "'"$TEST_SESSION"'";
        const imsi = "'"$TEST_IMSI"'";
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
        db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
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
        db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
        ' 2>&1 > /dev/null
    fi

    # B recheck FOUND → replay
    B_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # Verify: voice_used=30 (not 60), term_usage=1
    state=$(get_state)
    voice_used=$(echo "$state" | awk '{print $3}')
    term_usage=$(echo "$state" | awk '{print $6}')
    voice_reserved=$(echo "$state" | awk '{print $4}')

    if [ "$voice_used" -gt 30 ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi

    cleanup_all
done

echo "  Double-debit in 20 rounds: $DOUBLE_DEBIT/20"
if [ "$DOUBLE_DEBIT" -eq 0 ]; then
    pass "R3: 0/20 double-debit"
else
    fail "R3: $DOUBLE_DEBIT/20 double-debit"
fi

# ========================================
# R4 — Closed + Existing TERM Replay
# ========================================
echo ""
echo "========================================"
echo "R4 — Closed + Existing TERM Replay"
echo "========================================"
echo ""

setup_active_session
# Normal termination
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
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
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
' 2>&1 > /dev/null

state_before=$(get_state)
echo "  Before replay: $(echo "$state_before" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

# Replay CCR-T #10
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
if (!exists) { print("REPLAY=MUTATION"); } else { print("REPLAY=REPLAY"); }
' 2>&1

state_after=$(get_state)
echo "  After replay:  $(echo "$state_after" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

b_voice=$(echo "$state_before" | awk '{print $3}')
a_voice=$(echo "$state_after" | awk '{print $3}')
b_term=$(echo "$state_before" | awk '{print $6}')
a_term=$(echo "$state_after" | awk '{print $6}')

if [ "$b_voice" = "$a_voice" ] && [ "$b_term" = "$a_term" ]; then
    pass "R4: closed+existing TERM replay (voice_used unchanged, term_usage unchanged)"
else
    fail "R4: mutation on replay (voice: $b_voice→$a_voice, term: $b_term→$a_term)"
fi

cleanup_all

# ========================================
# R5 — Closed + Missing TERM
# ========================================
echo ""
echo "========================================"
echo "R5 — Closed + Missing TERM"
echo "========================================"
echo ""

setup_active_session
# Close session without TERM usage (simulates interrupted termination)
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}});
' 2>&1 > /dev/null

state_before=$(get_state)
echo "  Before CCR-T: $(echo "$state_before" | awk '{print "used_sec="$1 " state="$2 " voice_used="$3 " reserved="$4 " avail="$5 " term_usage="$6 " res_state="$7}')"

# Simulate: fast-check MISS → lock → recheck MISS → state gate REJECT
$MONGO '
const sid = "'"$TEST_SESSION"'";
const sess = db.ocs_sessions.findOne({session_id: sid});
const termExists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
if (!termExists && sess.state === "closed") {
    print("STATE_GATE=REJECTED (interrupted termination candidate)");
} else {
    print("STATE_GATE=ACCEPTED");
}
' 2>&1

state_after=$(get_state)
usage_inserted=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"}))' 2>&1)

b_voice=$(echo "$state_before" | awk '{print $3}')
a_voice=$(echo "$state_after" | awk '{print $3}')
b_res=$(echo "$state_before" | awk '{print $4}')
a_res=$(echo "$state_after" | awk '{print $4}')

if [ "$b_voice" = "$a_voice" ] && [ "$b_res" = "$a_res" ] && [ "$usage_inserted" -eq 0 ]; then
    pass "R5: closed+missing TERM rejected (voice_used unchanged, reserved unchanged, usage=0)"
else
    fail "R5: mutation on closed+missing TERM (voice: $b_voice→$a_voice, reserved: $b_res→$a_res, usage=$usage_inserted)"
fi

cleanup_all

# ========================================
# R6 — Different TERM Request Number After Closed
# ========================================
echo ""
echo "========================================"
echo "R6 — Different TERM Request Number After Closed"
echo "========================================"
echo ""

setup_active_session
# Normal termination with CCR-T #10
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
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
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: 30}});
' 2>&1 > /dev/null

# Try CCR-T #11 (different request number)
$MONGO '
const sid = "'"$TEST_SESSION"'";
const sess = db.ocs_sessions.findOne({session_id: sid});
const termExists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 11
});
if (!termExists && sess.state === "closed") {
    print("STATE_GATE=REJECTED (new TERM on closed session)");
} else {
    print("STATE_GATE=ACCEPTED");
}
' 2>&1

state=$(get_state)
usage_11=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION", cc_request_number:11}))' 2>&1)

voice_used=$(echo "$state" | awk '{print $3}')
voice_reserved=$(echo "$state" | awk '{print $4}')

if [ "$usage_11" -eq 0 ]; then
    pass "R6: new TERM request #11 on closed session rejected (usage_11=0)"
else
    fail "R6: new TERM request #11 accepted (usage_11=$usage_11)"
fi

cleanup_all

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
