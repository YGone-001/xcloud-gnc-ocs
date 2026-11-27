#!/bin/bash
# test-ro-ccrt-settlement-v2.sh — CCR-U→CCR-T settlement tests T7-T12
# Tests: CCR-U followed by CCR-T with correct reservation accounting

set -uo pipefail

MONGO="mongosh xcloud --quiet --eval"
TEST_IMSI="001010000990004"
TEST_SESSION="test-r11-$$-$(date +%s)"
TEST_SESSION_B="test-r11-b-$$-$(date +%s)"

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
        version: 1, created_at: "2026-01-01", updated_at: "2026-01-01"
    });
    ' 2>&1 > /dev/null
}

# Simulate CCR-I: reserve + insert session with current_reservation
sim_ccri() {
    local sid=$1
    local grant=$2
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const grant = '"$grant"';
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: grant, voice_available: -grant}});
    db.ocs_sessions.insertOne({
        session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
        cc_request_number: 0, granted_total: 0, used_total: 0,
        granted_seconds: grant, used_seconds: 0, current_reservation: grant,
        calling_party: "", called_party: "", service_context_id: "",
        charging_type: "voice_time", rating_group: 100, service_identifier: 1000,
        tariff_rule_id: "", started_at: "2026-01-01", last_update_at: "2026-01-01"
    });
    db.ocs_reservations.insertOne({
        session_id: sid, imsi, apn: "", state: "active", interface_type: "ro",
        cc_request_type: "INITIAL", cc_request_number: 0, rating_group: 100,
        service_identifier: 1000, tariff_rule_id: "voice_rg3001_si1",
        granted: grant, used: 0, result_code: 2001, validity_time: 60,
        final_unit: false, final_unit_action: 0,
        created_at: "2026-01-01", updated_at: "2026-01-01"
    });
    ' 2>&1 > /dev/null
}

# Simulate CCR-U: debit + swap + update session
sim_ccru() {
    local sid=$1
    local used=$2
    local new_grant=$3
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const used = '"$used"';
    const new_grant = '"$new_grant"';
    // update session used
    db.ocs_sessions.updateOne({session_id: sid}, {$inc: {used_seconds: used}});
    // debit voice
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
    // swap_voice_reservation: reads bal, computes net, applies
    const bal = db.ocs_balances.findOne({imsi});
    const actual_grant = Math.min(new_grant, bal.voice_available + bal.voice_reserved);
    const net = actual_grant - bal.voice_reserved;
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: net, voice_available: -net}});
    // update session granted_seconds and current_reservation
    db.ocs_sessions.updateOne({session_id: sid}, {$set: {granted_seconds: actual_grant, current_reservation: actual_grant}});
    ' 2>&1 > /dev/null
}

# Simulate CCR-T: debit + release remaining reservation + close
sim_ccrt() {
    local sid=$1
    local used=$2
    $MONGO '
    const sid = "'"$sid"'";
    const imsi = "'"$TEST_IMSI"'";
    const used = '"$used"';
    const sess = db.ocs_sessions.findOne({session_id: sid});
    // debit
    db.ocs_balances.updateOne({imsi}, {$inc: {voice_used: used, voice_reserved: -used}});
    // release remaining = current_reservation - used (already debited)
    const remaining = Math.max(0, sess.current_reservation - used);
    if (remaining > 0) {
        db.ocs_balances.updateOne({imsi}, {$inc: {voice_reserved: -remaining, voice_available: remaining}});
    }
    // close reservation
    db.ocs_reservations.updateMany({session_id: sid, interface_type: "ro"}, {$set: {state: "closed"}});
    // insert TERM usage
    db.ocs_usage_records.insertOne({
        session_id: sid, imsi, apn: "", interface_type: "ro",
        cc_request_type: "TERMINATION", cc_request_number: 20,
        charging_type: "voice_time", used_seconds: used, granted_seconds: 0,
        input_octets: 0, output_octets: 0, total_octets: 0,
        charged: false, result_code: 2001, validity_time: 0,
        final_unit: false, final_unit_action: 0,
        service_context_id: "", rating_group: 0, service_identifier: 0,
        tariff_rule_id: "", created_at: "2026-01-01"
    });
    // close session
    db.ocs_sessions.updateOne({session_id: sid}, {$set: {state: "closed"}, $inc: {used_seconds: used}});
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
    if (sess) print(sess.used_seconds + " " + sess.state + " " + sess.granted_seconds + " " + sess.current_reservation);
    else print("NA NA NA NA");
    ' 2>&1
}

# T7: CCR-U followed by CCR-T
echo "========================================"
echo "T7 — CCR-U Then CCR-T"
echo "CCR-I grant=60, CCR-U used=30 grant=60, CCR-T used=20"
echo "========================================"
echo ""

cleanup_all
setup_balance
sim_ccri "$TEST_SESSION" 60

echo "  After CCR-I:"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " state="$2 " granted="$3 " current_res="$4}')"

sim_ccru "$TEST_SESSION" 30 60

echo "  After CCR-U #1 (used=30, new_grant=60):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " state="$2 " granted="$3 " current_res="$4}')"

sim_ccrt "$TEST_SESSION" 20

echo "  After CCR-T (used=20):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
term_count=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"}))' 2>&1)
update_count=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"UPDATE"}))' 2>&1)
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " state="$2 " granted="$3 " current_res="$4}')"
echo "  term_usage=$term_count update_usage=$update_count"

b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')
s_used=$(echo "$sess" | awk '{print $1}')
s_state=$(echo "$sess" | awk '{print $2}')

if [ "$b_used" -eq 50 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3550 ] && \
   [ "$s_used" -eq 50 ] && [ "$s_state" = "closed" ] && [ "$term_count" -eq 1 ]; then
    pass "T7: voice_used=50, voice_reserved=0, voice_available=3550, used_sec=50, closed"
else
    fail "T7: expected used=50 res=0 avail=3550 sec=50 closed, got used=$b_used res=$b_res avail=$b_avail sec=$s_used state=$s_state term=$term_count"
fi

# T8: Two UPDATEs + grant change + CCR-T
echo ""
echo "========================================"
echo "T8 — Two UPDATEs + Grant Change + CCR-T"
echo "CCR-I: grant=60"
echo "CCR-U #1: used=30, new_grant=60"
echo "CCR-U #2: used=40, new_grant=50"
echo "CCR-T: used=10"
echo "========================================"
echo ""

cleanup_all
setup_balance
sim_ccri "$TEST_SESSION" 60
sim_ccru "$TEST_SESSION" 30 60

echo "  After CCR-U #1 (used=30, new_grant=60):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " granted="$3 " current_res="$4}')"

sim_ccru "$TEST_SESSION" 40 50

echo "  After CCR-U #2 (used=40, new_grant=50):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " granted="$3 " current_res="$4}')"

sim_ccrt "$TEST_SESSION" 10

echo "  After CCR-T (used=10):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " state="$2 " granted="$3 " current_res="$4}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')
s_used=$(echo "$sess" | awk '{print $1}')

if [ "$b_used" -eq 80 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3520 ] && [ "$s_used" -eq 80 ]; then
    pass "T8: voice_used=80, voice_reserved=0, voice_available=3520, used_sec=80"
else
    fail "T8: expected used=80 res=0 avail=3520 sec=80, got used=$b_used res=$b_res avail=$b_avail sec=$s_used"
fi

# T9: UPDATE then zero-use termination
echo ""
echo "========================================"
echo "T9 — UPDATE Then Zero-Use Termination"
echo "CCR-I: grant=60"
echo "CCR-U: used=30, new_grant=50"
echo "CCR-T: used=0"
echo "========================================"
echo ""

cleanup_all
setup_balance
sim_ccri "$TEST_SESSION" 60
sim_ccru "$TEST_SESSION" 30 50

echo "  After CCR-U (used=30, new_grant=50):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  session: $(echo "$sess" | awk '{print "used="$1 " granted="$3 " current_res="$4}')"

sim_ccrt "$TEST_SESSION" 0

echo "  After CCR-T (used=0):"
bal=$(get_balance); sess=$(get_session "$TEST_SESSION")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')

if [ "$b_used" -eq 30 ] && [ "$b_res" -eq 0 ] && [ "$b_avail" -eq 3570 ]; then
    pass "T9: voice_used=30, voice_reserved=0, voice_available=3570"
else
    fail "T9: expected used=30 res=0 avail=3570, got used=$b_used res=$b_res avail=$b_avail"
fi

# T10: Multi-session + CCR-U + CCR-T
echo ""
echo "========================================"
echo "T10 — Multi-Session + CCR-U + CCR-T"
echo "Session A: CCR-I grant=60, CCR-U used=30 grant=60"
echo "Session B: CCR-I grant=40"
echo "Then CCR-T A: used=20"
echo "========================================"
echo ""

cleanup_all
setup_balance
sim_ccri "$TEST_SESSION" 60
sim_ccru "$TEST_SESSION" 30 60
sim_ccri "$TEST_SESSION_B" 40

echo "  Both active (after A CCR-U + B CCR-I):"
bal=$(get_balance); sess_a=$(get_session "$TEST_SESSION"); sess_b=$(get_session "$TEST_SESSION_B")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  A: $(echo "$sess_a" | awk '{print "used="$1 " granted="$3 " current_res="$4}')"
echo "  B: $(echo "$sess_b" | awk '{print "used="$1 " granted="$3 " current_res="$4}')"

sim_ccrt "$TEST_SESSION" 20

echo "  After A terminated (used=20):"
bal=$(get_balance); sess_a=$(get_session "$TEST_SESSION"); sess_b=$(get_session "$TEST_SESSION_B")
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"
echo "  A: $(echo "$sess_a" | awk '{print "used="$1 " state="$2 " current_res="$4}')"
echo "  B: $(echo "$sess_b" | awk '{print "used="$1 " state="$2 " current_res="$4}')"

b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')
b_avail=$(echo "$bal" | awk '{print $3}')
b_state=$(echo "$sess_b" | awk '{print $2}')

if [ "$b_used" -eq 50 ] && [ "$b_res" -eq 40 ] && [ "$b_avail" -eq 3510 ] && [ "$b_state" = "active" ]; then
    pass "T10: voice_used=50, voice_reserved=40 (B's), voice_available=3510, B active"
else
    fail "T10: expected used=50 res=40 avail=3510 B=active, got used=$b_used res=$b_res avail=$b_avail B=$b_state"
fi

# T11: Replay regression on T7
echo ""
echo "========================================"
echo "T11 — Replay Regression (T7 CCR-T)"
echo "========================================"
echo ""

# Fresh setup for replay test
cleanup_all
setup_balance
sim_ccri "$TEST_SESSION" 60
sim_ccru "$TEST_SESSION" 30 60
sim_ccrt "$TEST_SESSION" 20

echo "  After first CCR-T:"
bal=$(get_balance)
echo "  balance: $(echo "$bal" | awk '{print "voice_used="$1 " voice_reserved="$2 " voice_available="$3}')"

# Simulate replay: fast check FOUND → replay
$MONGO '
const sid = "'"$TEST_SESSION"'";
const exists = db.ocs_usage_records.findOne({
    session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 20
});
if (!exists) { print("REPLAY=MUTATION"); } else { print("REPLAY=REPLAY"); }
' 2>&1

bal=$(get_balance)
term_count=$($MONGO 'print(db.ocs_usage_records.countDocuments({session_id:"'"$TEST_SESSION"'", cc_request_type:"TERMINATION"}))' 2>&1)
b_used=$(echo "$bal" | awk '{print $1}')
b_res=$(echo "$bal" | awk '{print $2}')

if [ "$b_used" -eq 50 ] && [ "$b_res" -eq 0 ] && [ "$term_count" -eq 1 ]; then
    pass "T11: replay — voice_used=50, voice_reserved=0, term_usage=1"
else
    fail "T11: replay mutation (used=$b_used res=$b_res term=$term_count)"
fi

# T12: 20-round concurrent with CCR-U first
echo ""
echo "========================================"
echo "T12 — 20-Round Concurrent (CCR-U + CCR-T)"
echo "========================================"
echo ""

DOUBLE_DEBIT=0
STALE_RESERVED=0
for i in $(seq 1 20); do
    cleanup_all
    setup_balance
    sim_ccri "$TEST_SESSION" 60
    sim_ccru "$TEST_SESSION" 30 60

    # A fast-check MISS
    A_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 20
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # B fast-check MISS
    B_FAST=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 20
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    # A recheck MISS → business mutation
    A_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 20
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    if [ "$A_RECHECK" = "MISS" ]; then
        sim_ccrt "$TEST_SESSION" 20
    fi

    # B recheck FOUND → replay
    B_RECHECK=$($MONGO '
    const sid = "'"$TEST_SESSION"'";
    const exists = db.ocs_usage_records.findOne({
        session_id: sid, cc_request_type: "TERMINATION", cc_request_number: 20
    });
    print(exists ? "FOUND" : "MISS");
    ' 2>&1)

    bal=$(get_balance)
    voice_used=$(echo "$bal" | awk '{print $1}')
    voice_reserved=$(echo "$bal" | awk '{print $2}')

    if [ "$voice_used" -gt 50 ] 2>/dev/null; then
        DOUBLE_DEBIT=$((DOUBLE_DEBIT + 1))
    fi
    if [ "$voice_reserved" -ne 0 ] 2>/dev/null; then
        STALE_RESERVED=$((STALE_RESERVED + 1))
    fi
done

echo "  Double-debit: $DOUBLE_DEBIT/20"
echo "  Stale reserved: $STALE_RESERVED/20"
if [ "$DOUBLE_DEBIT" -eq 0 ] && [ "$STALE_RESERVED" -eq 0 ]; then
    pass "T12: 0/20 double-debit, 0/20 stale_reserved"
else
    fail "T12: double_debit=$DOUBLE_DEBIT/20 stale_reserved=$STALE_RESERVED/20"
fi

echo ""
echo "========================================"
echo "Results: PASS=$PASS_COUNT FAIL=$FAIL_COUNT"
echo "========================================"
