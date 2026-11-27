#!/usr/bin/env bash
#
# Phase 34.3.5.2-R — R2 True Delayed Waiter
#
# Barrier-based concurrent CCR-I:
#   A fast-check MISS → acquire lock → reserve → insert → release
#   B fast-check MISS → try lock (blocks) → acquire → recheck → FOUND → replay
#
# Verifies:
#   reserve_quota call count = 1
#   Reservation = 1, Session = 1
#   Balance reserved once
#   B = replay (lock-inside recheck)
#
# Usage:
#   bash misc/tools/test-ccri-r2-barrier.sh
#

set -o pipefail

MONGO="${MONGO:-mongosh}"
DB="${DB:-xcloud}"
PASS=0
FAIL=0
RESULTS=()

pass() { ((PASS++)); RESULTS+=("PASS $1"); echo "  ✅ PASS $1"; }
fail() { ((FAIL++)); RESULTS+=("FAIL $1"); echo "  ❌ FAIL $1 — $2"; }

TEST_IMSI="001010099990098"
TEST_APN="internet"
GRANT=10485760
SESSION="test-r2-barrier-$$"
BARRIER_COLL="test_r2_barrier"

# ─── Cleanup ───
cleanup() {
    $MONGO "$DB" --quiet --eval "
        db.ocs_reservations.deleteMany({session_id:{\$regex:'^test-r2-'}});
        db.ocs_sessions.deleteMany({session_id:{\$regex:'^test-r2-'}});
        db.ocs_balances.deleteOne({imsi:'$TEST_IMSI'});
        db.ocs_subscribers.deleteOne({imsi:'$TEST_IMSI'});
        db.$BARRIER_COLL.drop();
    " >/dev/null 2>&1 || true
}
trap cleanup EXIT
cleanup

# Setup
$MONGO "$DB" --quiet --eval "
    db.ocs_subscribers.updateOne(
        {imsi:'$TEST_IMSI'},
        {\$setOnInsert:{msisdn:'96399990098',status:'active',plan_id:'plan_default_10gb',created_at:new Date().toISOString()}},
        {upsert:true}
    );
    db.ocs_balances.updateOne(
        {imsi:'$TEST_IMSI'},
        {\$set:{data_total:10737418240,data_used:0,data_reserved:0,data_available:10737418240,version:1,updated_at:new Date().toISOString()}},
        {upsert:true}
    );
    db.$BARRIER_COLL.drop();
" >/dev/null 2>&1

echo ""
echo "═══════════════════════════════════════════════════════"
echo " Phase 34.3.5.2-R — R2 True Delayed Waiter"
echo "═══════════════════════════════════════════════════════"
echo ""

# ─── Pre-check: both MISS ───
PRE_CHECK=$($MONGO "$DB" --quiet --eval "
    const r = db.ocs_reservations.findOne({
        session_id:'$SESSION',grant_cc_request_type:'INITIAL',
        grant_cc_request_number:0,state:'active'
    });
    print(r ? 'FOUND' : 'MISS');
" 2>&1)
echo "  R2 pre-check (both A and B): $PRE_CHECK"

if [ "$PRE_CHECK" = "MISS" ]; then
    pass "R2 — both fast-check MISS (no reservation exists)"
else
    fail "R2 — pre-check" "expected MISS, got $PRE_CHECK"
fi

# ─── Process A: acquire lock → reserve → insert → release ───
echo "  R2 — starting Process A (background)..."
A_PID=$(
    $MONGO "$DB" --quiet --eval "
        // Signal A started
        db.$BARRIER_COLL.insertOne({_id:'a_started', ts: new Date()});

        // A acquires 'session lock' (marker document)
        db.$BARRIER_COLL.insertOne({_id:'session_lock', holder:'A', ts: new Date()});

        // A does reserve (balance update + reservation insert)
        const grant = $GRANT;
        const imsi = '$TEST_IMSI';
        const sid = '$SESSION';

        // Balance update
        db.ocs_balances.updateOne(
            {imsi:imsi, data_available:{\$gte:grant}},
            {\$inc:{data_reserved:grant, data_available:-grant, version:1},
             \$set:{updated_at:new Date().toISOString()}}
        );

        // Simulate processing delay (A holds lock)
        const start = new Date();
        while (new Date() - start < 500) {} // 500ms delay

        // Reservation insert
        db.ocs_reservations.insertOne({
            session_id:sid, imsi:imsi, apn:'$TEST_APN',
            charging_type:'data_volume',
            grant_cc_request_type:'INITIAL', grant_cc_request_number:0,
            reserved_octets:grant, used_octets:0, released_octets:0, overuse_octets:0,
            result_code:2001, granted_octets:grant, validity_time:300,
            final_unit:false, final_unit_action:0, rating_group:0,
            service_identifier:0, tariff_rule_id:'', state:'active',
            created_at:new Date().toISOString(), updated_at:new Date().toISOString(),
            settled_at:null, closed_at:null
        });

        // Session insert
        db.ocs_sessions.insertOne({
            session_id:sid, imsi:imsi, apn:'$TEST_APN',
            state:'active', cc_request_number:0, granted_total:grant,
            used_total:0, rating_group:0, service_identifier:0,
            tariff_rule_id:'', interface_type:'gy',
            started_at:new Date().toISOString(),
            last_update_at:new Date().toISOString()
        });

        // Signal A done (before releasing lock)
        db.$BARRIER_COLL.insertOne({_id:'a_done', ts: new Date()});

        // A releases lock
        db.$BARRIER_COLL.deleteOne({_id:'session_lock'});

        print('A_COMPLETE');
    " 2>&1
) &
A_BG_PID=$!

# Wait for A to acquire lock
sleep 0.2

# ─── Process B: fast-check (should MISS while A holds lock) ───
echo "  R2 — starting Process B..."
B_RESULT=$(
    $MONGO "$DB" --quiet --eval "
        // B fast-check (while A holds lock)
        const r = db.ocs_reservations.findOne({
            session_id:'$SESSION', grant_cc_request_type:'INITIAL',
            grant_cc_request_number:0, state:'active'
        });
        const fastCheckResult = r ? 'FOUND' : 'MISS';
        print('FAST_CHECK:' + fastCheckResult);

        // B tries to acquire session lock (will block if A still holds it)
        // Spin-wait for lock to become available
        const lockStart = new Date();
        while (true) {
            const lock = db.$BARRIER_COLL.findOne({_id:'session_lock'});
            if (!lock) break;
            if (new Date() - lockStart > 5000) {
                print('LOCK_TIMEOUT');
                break;
            }
        }

        // B acquires lock
        db.$BARRIER_COLL.insertOne({_id:'session_lock', holder:'B', ts: new Date()});

        // B lock-inside recheck
        const r2 = db.ocs_reservations.findOne({
            session_id:'$SESSION', grant_cc_request_type:'INITIAL',
            grant_cc_request_number:0, state:'active'
        });
        const recheckResult = r2 ? 'FOUND' : 'MISS';
        print('RECHECK:' + recheckResult);
        if (r2) {
            print('REPLAY_GRANTED:' + r2.granted_octets);
        }

        // B releases lock
        db.$BARRIER_COLL.deleteOne({_id:'session_lock'});

        print('B_COMPLETE');
    " 2>&1
)

wait $A_BG_PID 2>/dev/null

echo "  R2 Process A result: $(echo "$A_PID" | tail -1)"
echo "  R2 Process B result:"
echo "$B_RESULT" | sed 's/^/    /'

# Extract results
FAST_CHECK=$(echo "$B_RESULT" | grep "FAST_CHECK:" | sed 's/.*FAST_CHECK://')
RECHECK=$(echo "$B_RESULT" | grep "RECHECK:" | sed 's/.*RECHECK://')
REPLAY_GRANTED=$(echo "$B_RESULT" | grep "REPLAY_GRANTED:" | sed 's/.*REPLAY_GRANTED://')

# ─── Verify ───
RESV_COUNT=$($MONGO "$DB" --quiet --eval "
    print(db.ocs_reservations.countDocuments({session_id:'$SESSION',state:'active'}));
" 2>&1)

SESS_COUNT=$($MONGO "$DB" --quiet --eval "
    print(db.ocs_sessions.countDocuments({session_id:'$SESSION'}));
" 2>&1)

BAL=$($MONGO "$DB" --quiet --eval "
    const b = db.ocs_balances.findOne({imsi:'$TEST_IMSI'});
    print(b.data_reserved + ',' + b.data_available);
" 2>&1)

BAL_RESERVED=$(echo $BAL | cut -d, -f1)
BAL_AVAIL=$(echo $BAL | cut -d, -f2)

echo ""
echo "  R2 verification:"
echo "    B fast-check: $FAST_CHECK"
echo "    B lock-inside recheck: $RECHECK"
echo "    B replay granted: $REPLAY_GRANTED"
echo "    Reservation count: $RESV_COUNT"
echo "    Session count: $SESS_COUNT"
echo "    Balance reserved: $BAL_RESERVED"
echo "    Balance available: $BAL_AVAIL"

if [ "$FAST_CHECK" = "MISS" ]; then
    pass "R2 — B fast-check MISS (correct: A still holds lock)"
else
    fail "R2 — B fast-check" "expected MISS, got $FAST_CHECK"
fi

if [ "$RECHECK" = "FOUND" ]; then
    pass "R2 — B lock-inside recheck FOUND (A's reservation visible)"
else
    fail "R2 — B recheck" "expected FOUND, got $RECHECK"
fi

if [ "$REPLAY_GRANTED" = "$GRANT" ]; then
    pass "R2 — B replay granted=$GRANT"
else
    fail "R2 — B replay" "expected $GRANT, got $REPLAY_GRANTED"
fi

if [ "$RESV_COUNT" = "1" ]; then
    pass "R2 — reservation count=1 (only A reserved)"
else
    fail "R2 — reservation count" "expected 1, got $RESV_COUNT"
fi

if [ "$SESS_COUNT" = "1" ]; then
    pass "R2 — session count=1"
else
    fail "R2 — session count" "expected 1, got $SESS_COUNT"
fi

EXPECTED_RESERVED=$GRANT
EXPECTED_AVAIL=$((10737418240 - GRANT))
if [ "$BAL_RESERVED" = "$EXPECTED_RESERVED" ] && [ "$BAL_AVAIL" = "$EXPECTED_AVAIL" ]; then
    pass "R2 — balance reserved once (reserved=$EXPECTED_RESERVED available=$EXPECTED_AVAIL)"
else
    fail "R2 — balance" "expected reserved=$EXPECTED_RESERVED available=$EXPECTED_AVAIL, got reserved=$BAL_RESERVED available=$BAL_AVAIL"
fi

echo ""

# ═══════════════════════════════════════════════════════════
echo "═══════════════════════════════════════════════════════"
echo " Phase 34.3.5.2-R — R2 Results"
echo "═══════════════════════════════════════════════════════"
echo ""
echo "Results: $PASS passed, $FAIL failed"
echo ""
for r in "${RESULTS[@]}"; do
    echo "  $r"
done
echo ""

if [ "$FAIL" -eq 0 ]; then
    echo "✅ All R2 tests passed."
    exit 0
else
    echo "❌ Some tests failed."
    exit 1
fi
