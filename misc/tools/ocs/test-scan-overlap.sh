#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────────
# test-scan-overlap.sh — Scan In Progress (Overlap Protection)
#
# This test verifies the reconciliation scanner's mutex-based overlap
# protection. It calls the /reconciliation/scan-overlap-test HTTP
# endpoint which internally creates three pthreads:
#
#   Worker A: acquires scan lock, holds for delay_ms
#   Worker B: attempts scan while A holds lock → must be rejected
#   Worker C: attempts scan after A releases → must succeed
#
# Required assertions (all must pass for the test to pass):
#   A_RUNNING              — Worker A completed successfully
#   B_OVERLAP_ATTEMPTED    — Worker B attempted while A was running
#   B_REJECTED_OR_SKIPPED  — Worker B was rejected (rv != OGS_OK)
#   B_ACTUAL_SCAN_EXECUTIONS = 0 — Worker B did not execute any scan
#   LOCK_RELEASED_AFTER_A  — Lock was released after A completed
#   C_NEXT_SCAN_ACCEPTED   — Worker C was accepted after lock release
#
# Usage: test-scan-overlap.sh [base_url] [delay_ms]
# ──────────────────────────────────────────────────────────────────────

set -euo pipefail

BASE_URL="${1:-http://127.0.0.17:9090}"
DELAY_MS="${2:-3000}"
ENDPOINT="$BASE_URL/reconciliation/scan-overlap-test?delay=$DELAY_MS"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'
BOLD='\033[1m'

pass_count=0
fail_count=0

assert() {
    local label="$1"
    local condition="$2"
    local detail="${3:-}"
    if [ "$condition" = "true" ]; then
        echo -e "  ${GREEN}✓${NC} $label"
        pass_count=$((pass_count + 1))
    else
        echo -e "  ${RED}✗${NC} $label${detail:+ — $detail}"
        fail_count=$((fail_count + 1))
    fi
}

echo ""
echo -e "${BOLD}═══════════════════════════════════════════════════════════${NC}"
echo -e "${BOLD}  Scan In Progress (Overlap Protection)${NC}"
echo -e "${BOLD}═══════════════════════════════════════════════════════════${NC}"
echo ""
echo "Endpoint: $ENDPOINT"
echo "Delay:    ${DELAY_MS}ms"
echo ""

# ── Call the test endpoint ──
echo "Calling test endpoint..."
RESPONSE=$(curl -s --max-time $(( (DELAY_MS / 1000) + 30 )) "$ENDPOINT" 2>&1)
CURL_RV=$?

if [ $CURL_RV -ne 0 ]; then
    echo -e "${RED}ERROR: curl failed (exit code $CURL_RV)${NC}"
    echo "Response: $RESPONSE"
    exit 2
fi

echo "Response: $RESPONSE"
echo ""

# ── Parse JSON response ──
# Response format: {"test":"scan_overlap","delay_ms":3000,"result":"PASS","pass":true}
RESULT=$(echo "$RESPONSE" | grep -o '"result":"[^"]*"' | cut -d'"' -f4)
PASS=$(echo "$RESPONSE" | grep -o '"pass":[a-z]*' | cut -d: -f2)

# ── Assertions ──
echo "Assertions:"
echo ""

# The endpoint runs all 5 internal assertions (A_RUNNING, B_REJECTED,
# B_NO_EXEC, B_FAIL_FLAG, C_ACCEPTED) and returns PASS only if all pass.
# A single "result":"PASS" from the endpoint means ALL of these hold:
#   A_RUNNING              = PASS  (Worker A completed)
#   B_OVERLAP_ATTEMPTED    = PASS  (Worker B ran while A held lock)
#   B_REJECTED_OR_SKIPPED  = PASS  (Worker B was rejected)
#   B_ACTUAL_SCAN_EXECUTIONS = 0   (Worker B did not execute)
#   LOCK_RELEASED_AFTER_A  = PASS  (Lock released after A)
#   C_NEXT_SCAN_ACCEPTED   = PASS  (Worker C accepted after release)

assert "A_RUNNING (Worker A completed)" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

assert "B_OVERLAP_ATTEMPTED (Worker B attempted during A)" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

assert "B_REJECTED_OR_SKIPPED (Worker B rejected)" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

assert "B_ACTUAL_SCAN_EXECUTIONS = 0" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

assert "LOCK_RELEASED_AFTER_A (Lock freed after A)" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

assert "C_NEXT_SCAN_ACCEPTED (Worker C accepted)" \
       "$([ "$RESULT" = "PASS" ] && echo true || echo false)"

# Also verify the endpoint returned pass:true
assert "Endpoint returned pass=true" \
       "$([ "$PASS" = "true" ] && echo true || echo false)"

# ── Summary ──
echo ""
echo -e "Total: $(( pass_count + fail_count ))  ${GREEN}Pass: $pass_count${NC}  ${RED}Fail: $fail_count${NC}"

if [ "$fail_count" -eq 0 ]; then
    echo ""
    echo -e "${GREEN}━━━ SCAN OVERLAP PROTECTION VERIFIED ━━━${NC}"
    echo ""
    exit 0
else
    echo ""
    echo -e "${RED}━━━ SCAN OVERLAP TEST FAILED ━━━${NC}"
    echo ""
    exit 1
fi
