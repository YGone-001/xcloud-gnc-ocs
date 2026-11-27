#!/usr/bin/env bash
# test-repair-review-closure.sh
# Phase 34.7 Final Safety Closure — Synthetic recommendation assertions
#
# Tests derive_recommendation() logic via synthetic HTTP endpoint
# using ?synthetic=1 to bypass anomaly lookup.
#
# CRITICAL RULE: HIGH_CONFIDENCE MUST NEVER be AUTO_ELIGIBLE
# Only PROVEN + SAFE_AUTO + automatic_allowed + CAS_SINGLE can be AUTO_ELIGIBLE.
# In production DB, PROVEN + AUTO path → PRODUCTION_BLOCKED.
#
# This is a CURRENT_REGRESSION suite.

set -euo pipefail

REPAIR_URL="http://127.0.0.17:9090/repair-review"
METRICS_URL="http://127.0.0.17:9090/metrics"

PASS_COUNT=0
FAIL_COUNT=0
CURRENT_COUNT=0
LAST_JSON=""

pass() {
    PASS_COUNT=$((PASS_COUNT + 1))
    echo "[PASS] $1"
}

fail() {
    FAIL_COUNT=$((FAIL_COUNT + 1))
    echo "[FAIL] $1"
}

current() {
    CURRENT_COUNT=$((CURRENT_COUNT + 1))
}

# synthetic_review: call synthetic endpoint, store JSON
synthetic_review() {
    local desc="$1"
    local params="$2"
    LAST_JSON=$(curl -sf "${REPAIR_URL}?synthetic=1&test_db=xcloud_test&${params}" 2>/dev/null) || {
        fail "$desc — HTTP request failed"
        return 1
    }
    return 0
}

# assert_recommendation: check that LAST_JSON has expected recommendation
assert_recommendation() {
    local desc="$1"
    local expected="$2"
    local actual
    actual=$(echo "$LAST_JSON" | jq -r '.recommendation' 2>/dev/null)
    current
    if [ "$actual" = "$expected" ]; then
        pass "$desc — recommendation=$actual"
    else
        fail "$desc — expected=$expected actual=$actual"
    fi
}

# assert_has_blocked_reason: check LAST_JSON contains a specific blocked_reason
assert_has_blocked_reason() {
    local desc="$1"
    local reason="$2"
    local has
    has=$(echo "$LAST_JSON" | jq -r --arg r "$reason" '.blocked_reasons // [] | map(select(. == $r)) | length' 2>/dev/null)
    current
    if [ "$has" -ge 1 ]; then
        pass "$desc — blocked_reason=$reason present"
    else
        fail "$desc — expected blocked_reason=$reason, got: $(echo "$LAST_JSON" | jq -c '.blocked_reasons // []')"
    fi
}

# assert_no_auto_eligible: HIGH_CONFIDENCE MUST NEVER produce AUTO_ELIGIBLE
assert_no_auto_eligible() {
    local desc="$1"
    local params="$2"
    if ! synthetic_review "$desc" "$params"; then return; fi
    local rec
    rec=$(echo "$LAST_JSON" | jq -r '.recommendation' 2>/dev/null)
    current
    if [ "$rec" != "AUTO_ELIGIBLE" ]; then
        pass "$desc — correctly NOT AUTO_ELIGIBLE (got $rec)"
    else
        fail "$desc — HIGH_CONFIDENCE produced AUTO_ELIGIBLE (VIOLATION)"
    fi
}

# ========== HTTP ENDPOINT ==========
echo "=== Repair-Review Endpoint Check ==="
if curl -sf "$REPAIR_URL" > /dev/null 2>&1; then
    current; pass "repair-review endpoint reachable"
else
    echo "[FATAL] repair-review endpoint not reachable at $REPAIR_URL"
    echo "  Ensure ocsd is running: pgrep -a ocsd"
    exit 1
fi

# ========== TEST 1: PROVEN + SAFE_AUTO + auto_allowed + CAS_SINGLE ==========
# In production DB → PRODUCTION_BLOCKED. In test DB → AUTO_ELIGIBLE.
echo ""
echo "=== Test 1: PROVEN + SAFE_AUTO → AUTO_ELIGIBLE or PRODUCTION_BLOCKED ==="
if synthetic_review "PROVEN+SAFE_AUTO" "action=BALANCE_DELTA&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    rec=$(echo "$LAST_JSON" | jq -r '.recommendation' 2>/dev/null)
    current
    if [ "$rec" = "AUTO_ELIGIBLE" ] || [ "$rec" = "PRODUCTION_APPLY_DISABLED" ]; then
        pass "PROVEN+SAFE_AUTO — recommendation=$rec (context-appropriate)"
    else
        fail "PROVEN+SAFE_AUTO — expected AUTO_ELIGIBLE or PRODUCTION_APPLY_DISABLED, got $rec"
    fi
fi

# ========== TEST 2: HIGH_CONFIDENCE + SAFE_AUTO → MUST NOT AUTO_ELIGIBLE ==========
echo ""
echo "=== Test 2: HIGH_CONFIDENCE + SAFE_AUTO → NOT AUTO_ELIGIBLE (CRITICAL) ==="
assert_no_auto_eligible "HIGH+SAFE_AUTO+auto_allowed" "action=BALANCE_DELTA&confidence=HIGH&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"
# Should have HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO reason
if [ -n "$LAST_JSON" ]; then
    assert_has_blocked_reason "HIGH+SAFE_AUTO blocked_reason" "HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO"
fi

# ========== TEST 3: HIGH_CONFIDENCE + SAFE_AUTO, no manual_allowed = NO_SAFE_REPAIR ==========
echo ""
echo "=== Test 3: HIGH + SAFE_AUTO, no manual → NO_SAFE_REPAIR ==="
assert_no_auto_eligible "HIGH+SAFE_AUTO-no_manual" "action=BALANCE_DELTA&confidence=HIGH&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=false"
if [ -n "$LAST_JSON" ]; then
    assert_recommendation "HIGH+SAFE_AUTO+no_manual" "NO_SAFE_REPAIR"
    assert_has_blocked_reason "HIGH+SAFE_AUTO+no_manual blocked" "MANUAL_NOT_ALLOWED"
fi

# ========== TEST 4: HIGH_CONFIDENCE + SAFE_MANUAL → MANUAL_REVIEW_REQUIRED ==========
echo ""
echo "=== Test 4: HIGH + SAFE_MANUAL → MANUAL_REVIEW_REQUIRED ==="
if synthetic_review "HIGH+SAFE_MANUAL" "action=BALANCE_DELTA&confidence=HIGH&exec_safety=SAFE_MANUAL&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "HIGH+SAFE_MANUAL" "MANUAL_REVIEW_REQUIRED"
fi

# ========== TEST 5: PROVEN + SAFE_MANUAL → MANUAL_REVIEW_REQUIRED ==========
echo ""
echo "=== Test 5: PROVEN + SAFE_MANUAL → MANUAL_REVIEW_REQUIRED ==="
if synthetic_review "PROVEN+SAFE_MANUAL" "action=BALANCE_DELTA&confidence=PROVEN&exec_safety=SAFE_MANUAL&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "PROVEN+SAFE_MANUAL" "MANUAL_REVIEW_REQUIRED"
fi

# ========== TEST 6: AMBIGUOUS + NOT_SAFE → NO_SAFE_REPAIR ==========
echo ""
echo "=== Test 6: AMBIGUOUS + NOT_SAFE → NO_SAFE_REPAIR ==="
if synthetic_review "AMBIGUOUS+NOT_SAFE" "action=BALANCE_DELTA&confidence=AMBIGUOUS&exec_safety=NOT_SAFE&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "AMBIGUOUS+NOT_SAFE" "NO_SAFE_REPAIR"
fi

# ========== TEST 7: PROVEN + SAFE_AUTO + NO_SAFE_REPAIR action = NO_SAFE_REPAIR ==========
echo ""
echo "=== Test 7: PROVEN + SAFE_AUTO + NO_SAFE_REPAIR action → NO_SAFE_REPAIR ==="
if synthetic_review "NO_SAFE_REPAIR action" "action=NO_SAFE_REPAIR&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "NO_SAFE_REPAIR action type" "NO_SAFE_REPAIR"
fi

# ========== TEST 8: JSON structure with nested objects ==========
echo ""
echo "=== Test 8: JSON nested structure ==="
if synthetic_review "nested structure" "action=BALANCE_DELTA&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    current
    # Check nested fields
    pa_has=$(echo "$LAST_JSON" | jq -r '.proposed_action | has("action_type") and has("app_mode") and has("target_collection") and has("target_document_id")' 2>/dev/null)
    ev_has=$(echo "$LAST_JSON" | jq -r '.evidence | has("confidence") and has("exec_safety")' 2>/dev/null)
    if [ "$pa_has" = "true" ] && [ "$ev_has" = "true" ]; then
        pass "JSON nested structure — proposed_action and evidence complete"
    else
        fail "JSON nested structure — proposed_action=$pa_has evidence=$ev_has"
    fi
fi

# ========== TEST 9: RESERVATION_STATE + PROVEN + SAFE_AUTO ==========
echo ""
echo "=== Test 9: RESERVATION_STATE type ==="
if synthetic_review "RESERVATION_STATE" "action=RESERVATION_STATE&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    rec=$(echo "$LAST_JSON" | jq -r '.recommendation' 2>/dev/null)
    current
    if [ "$rec" = "AUTO_ELIGIBLE" ] || [ "$rec" = "PRODUCTION_APPLY_DISABLED" ]; then
        pass "RESERVATION_STATE — recommendation=$rec"
    else
        fail "RESERVATION_STATE — expected AUTO_ELIGIBLE or PRODUCTION_APPLY_DISABLED, got $rec"
    fi
fi

# ========== TEST 10: SESSION_STATE + HIGH + SAFE_MANUAL → MANUAL ==========
echo ""
echo "=== Test 10: SESSION_STATE + HIGH + SAFE_MANUAL ==="
if synthetic_review "SESSION_STATE" "action=SESSION_STATE&confidence=HIGH&exec_safety=SAFE_MANUAL&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "SESSION_STATE+HIGH+SAFE_MANUAL" "MANUAL_REVIEW_REQUIRED"
fi

# ========== TEST 11: METADATA_ONLY → NO_SAFE_REPAIR ==========
echo ""
echo "=== Test 11: METADATA_ONLY action → NO_SAFE_REPAIR ==="
if synthetic_review "METADATA_ONLY" "action=METADATA_ONLY&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    assert_recommendation "METADATA_ONLY action" "NO_SAFE_REPAIR"
fi

# ========== TEST 12: JSON structure completeness ==========
echo ""
echo "=== Test 12: JSON structure completeness ==="
if synthetic_review "structure check" "action=BALANCE_DELTA&confidence=PROVEN&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"; then
    current
    # Check all required top-level fields
    missing=0
    for field in review_id anomaly_id anomaly_type anomaly_status imsi \
                 evidence proposed_action automatic_allowed manual_allowed \
                 recommendation blocked_reasons; do
        has=$(echo "$LAST_JSON" | jq -r --arg f "$field" 'has($f)' 2>/dev/null)
        if [ "$has" != "true" ]; then
            echo "  missing field: $field"
            missing=$((missing + 1))
        fi
    done
    if [ "$missing" = "0" ]; then
        pass "JSON structure — all required top-level fields present"
    else
        fail "JSON structure — $missing fields missing"
    fi
fi

# ========== TEST 13: HIGH_CONFIDENCE + SAFE_AUTO with all action types ==========
echo ""
echo "=== Test 13: HIGH+SAFE_AUTO across action types (none should be AUTO_ELIGIBLE) ==="
for act in BALANCE_DELTA SESSION_STATE RESERVATION_STATE; do
    assert_no_auto_eligible "HIGH+SAFE_AUTO+$act" "action=$act&confidence=HIGH&exec_safety=SAFE_AUTO&app_mode=CAS_SINGLE&automatic_allowed=true&manual_allowed=true"
done

# ========== TEST 14: Production guard — NO_SAFE approve blocked ==========
echo ""
echo "=== Test 14: Production guard — NO_SAFE approve blocked ==="
# In production, approve should be blocked regardless
if synthetic_review "NO_SAFE in prod" "action=NO_SAFE_REPAIR&confidence=AMBIGUOUS&exec_safety=NOT_SAFE&app_mode=CAS_SINGLE&automatic_allowed=false&manual_allowed=false"; then
    rec=$(echo "$LAST_JSON" | jq -r '.recommendation' 2>/dev/null)
    current
    if [ "$rec" = "NO_SAFE_REPAIR" ]; then
        pass "NO_SAFE_REPAIR correctly not auto-eligible in production"
    else
        fail "NO_SAFE_REPAIR — expected NO_SAFE_REPAIR, got $rec"
    fi
fi

# ========== SUMMARY ==========
echo ""
echo "=============================="
echo "PASS=$PASS_COUNT"
echo "FAIL=$FAIL_COUNT"
echo "CURRENT=$CURRENT_COUNT"
echo "=============================="

if [ "$FAIL_COUNT" -gt 0 ]; then
    echo "FAILED"
    exit 1
else
    echo "ALL_SUITE_PASS"
    exit 0
fi
