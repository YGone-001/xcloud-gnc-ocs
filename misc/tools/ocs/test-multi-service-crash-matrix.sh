#!/bin/bash
# test-multi-service-crash-matrix.sh — multi-service durable boundaries.
#
# Each case gets its own isolated mongod + daemon because the failpoint is
# armed at daemon start. The case list is intentionally explicit; a new
# boundary must be added here and in the CI registry.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CASES="${OCS_MS_CRASH_CASES:-}"
if [ -z "$CASES" ]; then
    CASES="after-service-grant:initial:0
after-alloc-balance:initial:0
after-service-settle:update:0
after-alloc-balance:update:2
after-session-admit:update:0
after-alloc-commit:update:2
after-service-settle:term:0
after-outcome-finish:term:1"
fi

FAILED=0
DURATION=0
ROWS=""
N=0
for CASE in $CASES; do
    IFS=: read -r POINT SHAPE SKIP <<< "$CASE"
    N=$((N + 1))
    START=$(date +%s)
    echo ""
    echo "::group::$POINT ($SHAPE, skip=$SKIP)"
    if OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA=service \
        OCS_TEST_FAULT_POINT="$POINT" OCS_TEST_FAULT_SKIP="$SKIP" \
        OCS_TEST_MS_CRASH_SHAPE="$SHAPE" \
        "$HERE/run-recon-isolated.sh" "$HERE/test-multi-service-crash-recovery.sh"; then
        RESULT=PASS
    else
        RESULT=FAIL
        FAILED=$((FAILED + 1))
    fi
    ELAPSED=$(( $(date +%s) - START ))
    DURATION=$((DURATION + ELAPSED))
    ROWS="$ROWS| $POINT | $SHAPE | $RESULT | ${ELAPSED}s |\n"
    echo "::endgroup::"
    echo "$RESULT  $POINT ($SHAPE, ${ELAPSED}s)"
done

echo ""
echo "multi-service crash matrix: cases=$N failed=$FAILED duration=${DURATION}s"
printf '%b' "$ROWS" | sed '/^$/d'
[ "$FAILED" = "0" ] || exit 1
