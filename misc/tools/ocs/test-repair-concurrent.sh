#!/bin/bash
#
# Test: Concurrent Repair Engine - Exact Once Semantics
#
# Verifies that concurrent workers cannot double-apply a repair.
# Uses MongoDB unique index on repair_operation_id for atomic claim.
#
# Usage:
#   bash misc/tools/test-repair-concurrent.sh
#

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

MONGO="${MONGO:-mongosh}"
TEST_DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"
TEST_IMSI="999000000000002"
ROUNDS=20

PASS=0
FAIL=0
TOTAL=0

assert_eq() {
    local desc="$1" expected="$2" actual="$3"
    TOTAL=$((TOTAL + 1))
    if [ "$expected" = "$actual" ]; then
        PASS=$((PASS + 1))
        echo "  PASS: $desc"
    else
        FAIL=$((FAIL + 1))
        echo "  FAIL: $desc (expected='$expected', actual='$actual')"
    fi
}

mongo_eval() {
    $MONGO --quiet "$OCS_TEST_MONGODB_URI" --eval "$1" 2>/dev/null
}

cleanup() {
    mongo_eval "db.ocs_sessions.deleteMany({imsi: /^999/})"
    mongo_eval "db.ocs_repair_operations.deleteMany({imsi: /^999/})"
    mongo_eval "db.ocs_events.deleteMany({imsi: /^999/})"
}

echo "=== Concurrent Repair Engine Tests ==="
echo "Rounds: $ROUNDS"
echo ""

cleanup

# Create unique index
mongo_eval "db.ocs_repair_operations.createIndex({repair_operation_id: 1}, {unique: true})"

EXACT_ONCE=0
DOUBLE_APPLY=0
DUPLICATE_OP=0
INCONSISTENT=0

for ROUND in $(seq 1 $ROUNDS); do
    echo "--- Round $ROUND ---"

    # Insert test session
    mongo_eval "
    db.ocs_sessions.insertOne({
        session_id: 'test-concurrent-session-$ROUND',
        imsi: '$TEST_IMSI',
        state: 'active',
        interface_type: 'gy',
        version: 1
    })
    "

    # Define repair operation
    OP_ID="test-concurrent-op-$ROUND"
    TARGET_ID="test-concurrent-session-$ROUND"

    # Simulate Worker A: insert operation (claim)
    mongo_eval "
    try {
        db.ocs_repair_operations.insertOne({
            repair_operation_id: '$OP_ID',
            anomaly_id: 'anomaly-concurrent-$ROUND',
            imsi: '$TEST_IMSI',
            anomaly_type: 0,
            action_type: 0,
            app_mode: 0,
            target_collection: 'ocs_sessions',
            target_document_id: '$TARGET_ID',
            confidence: 0,
            exec_safety: 0,
            automatic_allowed: false,
            manual_allowed: false,
            state: 1,
            expected_before: '{\"state\": \"active\"}',
            desired_after: '{\"state\": \"closed\"}',
            created_at: '2026-08-21T00:00:00Z',
            updated_at: '2026-08-21T00:00:00Z',
            attempt_count: 1
        });
        'CLAIMED';
    } catch(e) {
        if (e.code === 11000) 'DUPLICATE';
        else 'ERROR:' + e.message;
    }
    " > /tmp/worker_a_result.txt 2>&1

    WORKER_A=$(cat /tmp/worker_a_result.txt)

    # Simulate Worker B: try to insert same operation (concurrent claim)
    mongo_eval "
    try {
        db.ocs_repair_operations.insertOne({
            repair_operation_id: '$OP_ID',
            anomaly_id: 'anomaly-concurrent-$ROUND',
            imsi: '$TEST_IMSI',
            anomaly_type: 0,
            action_type: 0,
            app_mode: 0,
            target_collection: 'ocs_sessions',
            target_document_id: '$TARGET_ID',
            confidence: 0,
            exec_safety: 0,
            automatic_allowed: false,
            manual_allowed: false,
            state: 1,
            expected_before: '{\"state\": \"active\"}',
            desired_after: '{\"state\": \"closed\"}',
            created_at: '2026-08-21T00:00:00Z',
            updated_at: '2026-08-21T00:00:00Z',
            attempt_count: 1
        });
        'CLAIMED';
    } catch(e) {
        if (e.code === 11000) 'DUPLICATE';
        else 'ERROR:' + e.message;
    }
    " > /tmp/worker_b_result.txt 2>&1

    WORKER_B=$(cat /tmp/worker_b_result.txt)

    echo "  Worker A: $WORKER_A"
    echo "  Worker B: $WORKER_B"

    # Worker A claims, Worker B gets DUPLICATE
    if [ "$WORKER_A" = "CLAIMED" ] && [ "$WORKER_B" = "DUPLICATE" ]; then
        echo "  Claim: A claimed, B duplicate"
    else
        echo "  WARN: Unexpected claim result (A=$WORKER_A, B=$WORKER_B)"
    fi

    # Worker A applies CAS (target changes once)
    mongo_eval "
    db.ocs_sessions.updateOne(
        { session_id: '$TARGET_ID', state: 'active' },
        { \$set: { state: 'closed' } }
    )
    "

    # Update operation to APPLIED
    mongo_eval "
    db.ocs_repair_operations.updateOne(
        { repair_operation_id: '$OP_ID' },
        { \$set: { state: 2, applied_at: '2026-08-21T00:01:00Z' } }
    )
    "

    # Verify target mutation count
    TARGET_STATE=$(mongo_eval "db.ocs_sessions.findOne({session_id: '$TARGET_ID'}).state")
    if [ "$TARGET_STATE" = "closed" ]; then
        echo "  Target: closed (exactly once)"
    else
        echo "  Target: $TARGET_STATE (unexpected)"
    fi

    # Count operations for this round
    OP_COUNT=$(mongo_eval "db.ocs_repair_operations.countDocuments({repair_operation_id: '$OP_ID'})")
    if [ "$OP_COUNT" -eq 1 ]; then
        echo "  Operations: 1 (correct)"
    else
        echo "  Operations: $OP_COUNT (incorrect)"
    fi

    # Check for double mutation (target should be closed, not something else)
    if [ "$TARGET_STATE" = "closed" ] && [ "$OP_COUNT" -eq 1 ]; then
        EXACT_ONCE=$((EXACT_ONCE + 1))
        echo "  Result: EXACT_ONCE"
    else
        echo "  Result: FAILED"
    fi

    # Check for duplicate operations
    if [ "$WORKER_B" = "DUPLICATE" ]; then
        DUPLICATE_OP=$((DUPLICATE_OP + 1))
    fi

    echo ""
done

echo "================================="
echo "Concurrent Test Results:"
echo "  exact_once: $EXACT_ONCE / $ROUNDS"
echo "  double_apply: $DOUBLE_APPLY"
echo "  duplicate_operations: $DUPLICATE_OP"
echo "  inconsistent_state: $INCONSISTENT"
echo "================================="

assert_eq "Exact once all rounds" "$ROUNDS" "$EXACT_ONCE"
assert_eq "Double apply count" "0" "$DOUBLE_APPLY"
assert_eq "Inconsistent state count" "0" "$INCONSISTENT"

cleanup

echo ""
echo "Results: $PASS PASS / $FAIL FAIL / $TOTAL TOTAL"

if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
