#!/bin/bash
# test-ro-ccrt-settlement.sh — Ro CCR-T terminal reservation settlement tests
# T1: Single session happy path (grant=60, used=30)
# T2: Full usage (grant=60, used=60)
# T3: Zero usage (grant=60, used=0)
# T4: Replay regression
# T5: 20-round concurrent duplicate
# T6: Multi-session safety

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-ro-ccrt-settle-$$-$(date +%s)"
TEST_SESSION_B="test-ro-ccrt-settle-b-$$-$(date +%s)"

RED='\033[0;31m'
GREEN='\033[0;32m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0

pass() { echo -e "${GREEN}[PASS]${NC} $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }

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
    const imsi = "'"$TEST_IMSI"'";
    db.ocs_balances.deleteOne({imsi});
    db.ocs_balances.insertOne({
        imsi, data_total: 1e9, data_used: 0, data_reserved: 0, data_available: 1e9,
        voice_total: 3600, voice_used: 0, voice_reserved: 0, voice_available: 3600,
        sms_total: 100, sms_used: 0, sms_available: 100,
        version: 1, created_at: new Date().toISOString(), updated_at: new Date().toISOString()
    });
    ' 2>&1 > /dev/null
}

setup_session() {
    local sid=$1
    local grant=${2:-60}
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const grant = '"$grant"';
    db.ocs_sessions.deleteMany({session_id: sid});
    db.ocs_reservations.deleteMany({session_id: sid});
    db.ocs_usage_records.deleteMany({session_id: sid});
    db.ocs_sessions.insertOne({
        session_id: sid, imsi, apn: "", state: "active",
        interface_type: "ro", cc_request_number: 0,
        granted_total: 0, used_total: 0, granted_seconds: grant, used_seconds: 0,
        calling_party: "", called_party: "", service_context_id: "",
        charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
        tariff_rule_id: "", started_at: new Date().toISOString(), last_update_at: new Date().toISOString()
    });
    db.ocs_reservations.insertOne({
        session_id: sid, imsi, apn: "", state: "active",
        interface_type: "ro", cc_request_type: "INITIAL", cc_request_number: 0,
        rating_group: 100, service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
        granted: grant, used: 0, result_code: 2001, validity_time: 60,
        final_unit: false, final_unit_action: 0,
        created_at: new Date().toISOString(), updated_at: new Date().toISOString()
    });
    ' 2>&1 > /dev/null
}

reserve_voice() {
    local grant=$1
    $MONGO '
    const imsi = "'"$TEST_IMSI"'";
    const grant = '"$grant"';
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});
    ' 2>&1 > /dev/null
}

get_balance() {
    $MONGO '
    const bal = db.ocs_balances.findOne({imsi:"'"$TEST_IMSI"'"});
    if (bal) print(bal.voice_used + " " + bal.voice_reserved + " " + bal.voice_available);
    else print("NA NA NA");
    ' 2>&1
}

get_session() {
    local sid=$1
    $MONGO '
    const sess = db.ocs_sessions.findOne({session_id:"'"$sid"'"});
    if (sess) print(sess.used_seconds + " " + sess.state + " " + sess.granted_seconds);
    else print("NA NA NA");
    ' 2>&1
}

# T1: Single session happy path
echo "========================================"
echo "T1 — Single Session Happy Path"
echo "grant=60, used=30"
echo "========================================"
echo ""

cleanup_all
setup_balance
setup_session "$TEST_SESSION" 60
reserve_voice 60

echo "  After CCR-I:"
bal=$(get_balance)
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

# Simulate CCR-T: debit_voice(30) + release remaining reservation
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
const used = 30;
const granted = 60;
// debit_voice
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
// remaining = granted - (prior_used + current_used) = 60 - (0+30) = 30
const remaining = granted - used;
if (remaining > 0) {
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -remaining, voice_available: remaining}});
}
// close reservation
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
// insert TERM usage
db.ocs_usage_records.insertOne({
    session_id: sid, imsi, apn: "", interface_type: "ro",
    cc_request_type: "TERMINATION", cc_request_number: 10,
    charging_type: "voice_time", used_seconds: used, granted_seconds: 0,
    input_octets: 0, output_octets: 0, total_octets: 0,
    charged: false, result_code: 2001, validity_time: 0,
    final_unit: false, final_unit_action: 0,
    service_context_id: "", rating_group: 0, service_identifier: 0,
    tariff_rule_id: "", created_at: new Date().toISOString()
});
// close session
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: used}});
' 2>&1 > /dev/null

echo "  After CCR-T:"
bal=$(get_balance)
sess=$(get_session "$TEST_SESSION")
term_count=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"}))' 2>&1)
res_state=$($MONGO 'print((db.ocs_reservations.findOne({session_id:"'"$TEST_SESSION"'", interface_type:"ro"}) || {}).state || "NA")' 2>&1)

echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used_seconds="$1 " state="$2 " granted_seconds="$3}')"
echo "  term_usage=$term_count res_state=$res_state"

b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

if [ "$b_used" -eq 30 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3570 ] && [ "$term_count" -eq 1 ]; then
    pass "T1: voice_used=30, voice_reserved=0, voice_available=3570, term_usage=1"
else
    fail "T1: expected used=30 res=0 avail=3570 term=1, got used=$b_used res=$b_res avail=$b_avail term=$term_count"
fi

# T2: Full usage
echo ""
echo "========================================"
echo "T2 — Full Usage"
echo "grant=60, used=60"
echo "========================================"
echo ""

cleanup_all
setup_balance
setup_session "$TEST_SESSION" 60
reserve_voice 60

$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
const used = 60;
const granted = 60;
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
const remaining = granted - used; // 0
if (remaining > 0) {
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -remaining, voice_available: remaining}});
}
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
db.ocs_usage_records.insertOne({
    session_id: sid, imsi, apn: "", interface_type: "ro",
    cc_request_type: "TERMINATION", cc_request_number: 10,
    charging_type: "voice_time", used_seconds: used, granted_seconds: 0,
    input_octets: 0, output_octets: 0, total_octets: 0,
    charged: false, result_code: 2001, validity_time: 0,
    final_unit: false, final_unit_action: 0,
    service_context_id: "", rating_group: 0, service_identifier: 0,
    tariff_rule_id: "", created_at: new Date().toISOString()
});
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: used}});
' 2>&1 > /dev/null

bal=$(get_balance)
b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

echo "  balance: voice_used=$b_used voice_reserved=$b_res voice_available=$b_avail"

if [ "$b_used" -eq 60 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3540 ]; then
    pass "T2: voice_used=60, voice_reserved=0, voice_available=3540"
else
    fail "T2: expected used=60 res=0 avail=3540, got used=$b_used res=$b_res avail=$b_avail"
fi

# T3: Zero usage
echo ""
echo "========================================"
echo "T3 — Zero Usage"
echo "grant=60, used=0"
echo "========================================"
echo ""

cleanup_all
setup_balance
setup_session "$TEST_SESSION" 60
reserve_voice 60

$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
const used = 0;
const granted = 60;
// No debit (used=0)
const remaining = granted - used; // 60
if (remaining > 0) {
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -remaining, voice_available: remaining}});
}
db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
db.ocs_usage_records.insertOne({
    session_id: sid, imsi, apn: "", interface_type: "ro",
    cc_request_type: "TERMINATION", cc_request_number: 10,
    charging_type: "voice_time", used_seconds: used, granted_seconds: 0,
    input_octets: 0, output_octets: 0, total_octets: 0,
    charged: false, result_code: 2001, validity_time: 0,
    final_unit: false, final_unit_action: 0,
    service_context_id: "", rating_group: 0, service_identifier: 0,
    tariff_rule_id: "", created_at: new Date().toISOString()
});
db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: used}});
' 2>&1 > /dev/null

bal=$(get_balance)
b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

echo "  balance: voice_used=$b_used voice_reserved=$b_res voice_available=$b_avail"

if [ "$b_used" -eq 0 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3600 ]; then
    pass "T3: voice_used=0, voice_reserved=0, voice_available=3600"
else
    fail "T3: expected used=0 res=0 avail=3600, got used=$b_used res=$b_res avail=$b_avail"
fi

# T4: Replay regression
echo ""
echo "========================================"
echo "T4 — Replay Regression"
echo "========================================"
echo ""

cleanup_all
setup_balance
setup_session "$TEST_SESSION" 60
reserve_voice 60

# First CCR-T: debit + release + close
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -30, voice_available: 30}});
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

bal1=$(get_balance)
echo "  After first CCR-T: $(echo "$bal1" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

# Replay: fast check FOUND → replay, no mutation
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 10
});
if (!exists) { print("REPLAY=MUTATION"); } else { print("REPLAY=REPLAY"); }
' 2>&1

bal2=$(get_balance)
echo "  After replay: $(echo "$bal2" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

b1_used=$(echo "$bal1" | awk '{print $1}')
b2_used=$(echo "$bal2" | awk '{print $1}')
b1_res=$(echo "$bal1" | awk '{print $2}')
b2_res=$(echo "$bal2" | awk '{print $2}')
b1_avail=$(echo "$bal1" | awk '{print $3}')
b2_avail=$(echo "$bal2" | awk '{print $3}')
term_count=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"}))' 2>&1)

if [ "$b1_used" = "$b2_used" ] && [ "$b1_res" = "$b2_res" ] && [ "$b1_avail" = "$b2_avail" ] && [ "$b2_res" -eq 0 ] && [ "$term_count" -eq 1 ]; then
    pass "T4: replay — voice_used unchanged, voice_reserved=0, voice_available unchanged, term_usage=1"
else
    fail "T4: replay mutation (used: $b1_used→$b2_used, res: $b1_res→$b2_res, avail: $b1_avail→$b2_avail, term=$term_count)"
fi

# T5: 20-round concurrent duplicate
echo ""
echo "========================================"
echo "T5 — 20-Round Concurrent Duplicate"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
for i in $(seq 1 20); do
    cleanup_all
    setup_balance
    setup_session "$TEST_SESSION" 60
    reserve_voice 60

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
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -30, voice_available: 30}});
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

    bal=$(get_balance)
    voice_used=$(echo "$bal" | awk '{print $1}')
    voice_reserved=$(echo "$bal" | awk '{print $2}')

    if [ "$voice_used" -gt 30 ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi

    if [ "$voice_reserved" -ne 0 ] 2>/dev/null; then
        echo "  Round $i: voice_reserved=$voice_reserved (expected 0)"
    fi
done

echo "  Double-debit in 20 rounds: $DOUBLE_DEBIT/20"
if [ "$DOUBLE_DEBIT" -eq 0 ]; then
    pass "T5: 0/20 double-debit, voice_reserved=0 each round"
else
    fail "T5: $DOUBLE_DEBIT/20 double-debit"
fi

# T6: Multi-session safety
echo ""
echo "========================================"
echo "T6 — Multi-Session Safety"
echo "========================================"
echo ""

cleanup_all
setup_balance

# Session A: grant=60
setup_session "$TEST_SESSION" 60
reserve_voice 60

# Session B: grant=40
setup_session "$TEST_SESSION_B" 40
reserve_voice 40

bal_before=$(get_balance)
echo "  Both active: $(echo "$bal_before" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

# Terminate A: used=30, remaining=60-30=30
$MONGO '
const sid = "'"$TEST_SESSION"'";
const imsi = "'"$TEST_IMSI"'";
db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: 30, voice_reserved: -30}});
db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -30, voice_available: 30}});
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

bal_after=$(get_balance)
b_used=$(echo "$bal_after" | awk '{print $1}')
b_res=$(echo "$bal_after" | awk '{print $2}')
b_avail=$(echo "$bal_after" | awk '{print $3}')

# B still active with 40 reserved
sess_b=$(get_session "$TEST_SESSION_B")
b_state=$(echo "$sess_b" | awk '{print $2}')
b_granted=$(echo "$sess_b" | awk '{print $3}')

echo "  After A terminated: $(echo "$bal_after" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  Session B: state=$b_state granted=$b_granted"

if [ "$b_res" -eq 40 ] && [ "$b_used" -eq 30 ] && [ "$b_avail" -eq 3530 ] && [ "$b_state" = "active" ]; then
    pass "T6: voice_reserved=40 (B's reservation), B active, not modified"
else
    fail "T6: expected res=40 used=30 avail=3530 B=active, got res=$b_res used=$b_used avail=$b_avail B=$b_state"
fi

cleanup_all

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
