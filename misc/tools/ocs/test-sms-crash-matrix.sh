#!/bin/bash
# test-sms-crash-matrix.sh — Ro SMS EVENT daemon crash boundaries.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CASES="${OCS_SMS_CRASH_CASES:-before-claim
after-claim
after-sms-debit
after-sms-usage
after-sms-complete-state
after-sms-complete
recover-interrupt}"
FAILED=0; TOTAL=0; N=0; ROWS=""
for POINT in $CASES; do
    N=$((N + 1)); START=$(date +%s)
    echo ""
    echo "::group::SMS crash $POINT"
    if [ "$POINT" = "recover-interrupt" ]; then
        RUN_POINT=after-sms-usage
        CASE_ENV="OCS_TEST_SMS_CASE=recover-interrupt"
    else
        RUN_POINT="$POINT"
        CASE_ENV=""
    fi
    if env OCS_TEST_DIAMETER_PEER=1 OCS_TEST_FAULT_POINT="$RUN_POINT" \
        OCS_TEST_FAULT_ACTION=crash $CASE_ENV \
        "$HERE/run-recon-isolated.sh" "$HERE/test-sms-daemon-crash.sh"; then
        RESULT=PASS
    else
        RESULT=FAIL; FAILED=$((FAILED + 1))
    fi
    ELAPSED=$(( $(date +%s) - START )); TOTAL=$((TOTAL + ELAPSED))
    ROWS="$ROWS| $POINT | $RESULT | ${ELAPSED}s |\n"
    echo "::endgroup::"
    echo "$RESULT  $POINT (${ELAPSED}s)"
done
echo ""
echo "SMS crash matrix: cases=$N failed=$FAILED duration=${TOTAL}s"
printf '%b' "$ROWS" | sed '/^$/d'
[ "$FAILED" = "0" ] || exit 1
