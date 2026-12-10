#!/bin/bash
# test-ro-crash-matrix.sh — Ro voice durable boundaries.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CASES="${OCS_RO_CRASH_CASES:-after-voice-debit:update
after-voice-swap:update
after-voice-usage:update
after-voice-debit:term
after-voice-usage:term}"
FAILED=0; TOTAL=0; N=0; ROWS=""
for CASE in $CASES; do
    IFS=: read -r POINT SHAPE <<< "$CASE"
    N=$((N + 1)); START=$(date +%s)
    echo ""
    echo "::group::Ro crash $POINT ($SHAPE)"
    if OCS_TEST_DIAMETER_PEER=1 OCS_TEST_FAULT_POINT="$POINT" \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_RO_SHAPE="$SHAPE" \
        "$HERE/run-recon-isolated.sh" "$HERE/test-ro-crash-recovery.sh"; then
        RESULT=PASS
    else
        RESULT=FAIL; FAILED=$((FAILED + 1))
    fi
    ELAPSED=$(( $(date +%s) - START )); TOTAL=$((TOTAL + ELAPSED))
    ROWS="$ROWS| $POINT | $SHAPE | $RESULT | ${ELAPSED}s |\n"
    echo "::endgroup::"
    echo "$RESULT  $POINT ($SHAPE, ${ELAPSED}s)"
done
echo ""
echo "Ro crash matrix: cases=$N failed=$FAILED duration=${TOTAL}s"
printf '%b' "$ROWS" | sed '/^$/d'
[ "$FAILED" = "0" ] || exit 1
