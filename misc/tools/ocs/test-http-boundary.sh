#!/bin/bash
# test-http-boundary.sh — production HTTP boundary regression on an isolated OCS.
#
# Run through run-recon-isolated.sh. Fixtures exist in the configured test
# database and in a decoy database inside the same disposable instance, so a
# database switch would be visible as different data rather than an empty body.
#
# Covers: single-subscriber reconciliation, global scan, anomaly list, anomaly
# detail, history, single-anomaly review, IMSI-scoped review, the removed
# synthetic route, the removed scan-overlap route and the absence of /tmp hooks.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT_DIR="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT_DIR/build"

BASE="$(ocs_test_env_http)"
DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"
DECOY="ocs_boundary_decoy"
IMSI="999000000000931"
MAIN_A="fixture-main-anomaly-a"
MAIN_B="fixture-main-anomaly-b"
DECOY_A="fixture-decoy-anomaly-a"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

fixture() {   # fixture <db> <anomaly_id>
    mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
        var d = db.getSiblingDB('$1');
        d.ocs_reconciliation_anomalies.replaceOne(
            { anomaly_id: '$2' },
            { anomaly_id: '$2', type: 37, severity_base: 3,
              severity_effective: 3, stabilization_state: 0,
              imsi: '$IMSI', session_id: '', reservation_id: '', extra_key: '',
              status: 0, age_seconds: 60,
              first_seen_at: '2026-12-01T00:00:00Z',
              last_seen_at: '2026-12-01T00:01:00Z',
              observation_count: 2, consecutive_scans: 2,
              resolution_missing_scans: 0, resolved_at: '',
              reopened_count: 0, first_scan_id: 's1', last_scan_id: 's2' },
            { upsert: true });
    " >/dev/null 2>&1
}

fixture "$DB" "$MAIN_A"
fixture "$DB" "$MAIN_B"
fixture "$DECOY" "$DECOY_A"

# A live inconsistency that the per-subscriber reconciliation evaluates from
# balance data (sms_total != sms_used + sms_available).
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.getSiblingDB('$DB').ocs_balances.replaceOne(
        { imsi: '$IMSI' },
        { imsi: '$IMSI', sms_total: 10, sms_used: 5, sms_available: 4,
          data_total: 100, data_used: 10, data_reserved: 0, data_available: 90,
          voice_total: 100, voice_used: 10, voice_reserved: 0,
          voice_available: 90 },
        { upsert: true });
" >/dev/null 2>&1

json() { curl -s -m 10 "$1"; }

r="$(json "$BASE/repair-review?anomaly-id=$MAIN_A")"
echo "$r" | jq -e '.review_id' >/dev/null 2>&1 \
    && pass "review for a test-database anomaly is generated" \
    || fail "review for a test-database anomaly (got: $r)"

r2="$(json "$BASE/repair-review?anomaly-id=$MAIN_A&test_db=$DECOY")"
[ "$(echo "$r" | jq -r '.review_id')" = "$(echo "$r2" | jq -r '.review_id')" ] \
    && pass "test_db parameter does not change the review result" \
    || fail "test_db changed the review result"

r="$(json "$BASE/repair-review?anomaly-id=$DECOY_A&test_db=$DECOY")"
[ "$(echo "$r" | jq -r '.error // ""')" = "anomaly_not_found" ] \
    && pass "decoy-only anomaly is not found (parameter ignored)" \
    || fail "decoy anomaly was reachable (got: $r)"

n="$(json "$BASE/repair-review?imsi=$IMSI&test_db=$DECOY" | jq -r '.reviews | length')"
[ "$n" = "2" ] \
    && pass "IMSI-scoped review lists the configured database (2 reviews)" \
    || fail "IMSI-scoped review count (got $n, expected 2)"

h="$(json "$BASE/reconciliation/history?imsi=$IMSI&test_db=$DECOY")"
[ "$(echo "$h" | jq -r '.total')" = "2" ] \
    && pass "history count comes from the configured database" \
    || fail "history count (got $(echo "$h" | jq -r '.total'), expected 2)"
echo "$h" | jq -e --arg a "$DECOY_A" '[.history[].anomaly_id] | index($a) | not' >/dev/null \
    && pass "history contains no decoy records" \
    || fail "history exposed decoy records"

c_plain="$(json "$BASE/reconciliation?imsi=$IMSI" | jq -r '.reconciliation.summary.anomaly_count_total')"
c="$(json "$BASE/reconciliation?imsi=$IMSI&test_db=$DECOY" | jq -r '.reconciliation.summary.anomaly_count_total')"
if [ "$c" = "$c_plain" ] && [ "$c" -ge 1 ]; then
    pass "single-subscriber reconciliation uses the configured database ($c anomalies, parameter ignored)"
else
    fail "single-subscriber reconciliation (plain=$c_plain with-param=$c, expected equal and >=1)"
fi

t="$(json "$BASE/reconciliation/anomalies?test_db=$DECOY" | jq -r '.total')"
[ "$t" = "2" ] \
    && pass "anomaly list uses the configured database (total 2)" \
    || fail "anomaly list total (got $t, expected 2)"

sc="$(json "$BASE/reconciliation/scan?test_db=$DECOY")"
subs="$(echo "$sc" | jq -r '.global_scan.subscribers_total // -1')"
expect_subs="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.getSiblingDB('$DB').ocs_subscribers.countDocuments({}))" | tr -d '\r')"
[ "$subs" = "$expect_subs" ] \
    && pass "global scan reads the configured database ($subs subscribers)" \
    || fail "global scan subscribers (got $subs, expected $expect_subs)"

s="$(json "$BASE/repair-review?synthetic=1&test_db=$DECOY&action=BALANCE_DELTA&confidence=PROVEN&exec_safety=SAFE_AUTO")"
echo "$s" | jq -e '.usage' >/dev/null 2>&1 \
    && pass "synthetic review is not available over HTTP" \
    || fail "synthetic route answered with a review (got: $s)"

code="$(curl -s -o /dev/null -w '%{http_code}' -m 3 "$BASE/reconciliation/scan-overlap-test" || true)"
[ "$code" != "200" ] \
    && pass "scan-overlap test route is not served (http $code)" \
    || fail "scan-overlap test route is still served"

printf '30000\n' > /tmp/ocs_test_scan_delay_ms
start=$(date +%s)
json "$BASE/reconciliation/scan" >/dev/null
elapsed=$(( $(date +%s) - start ))
if [ "$elapsed" -lt 10 ] && [ -f /tmp/ocs_test_scan_delay_ms ]; then
    pass "scan ignores /tmp control files (finished in $elapsed s)"
else
    fail "scan responded to /tmp control files ($elapsed s)"
fi
rm -f /tmp/ocs_test_scan_delay_ms

if [ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ]; then
    "$BUILD_DIR/src/ocs/ocs-recon-harness" scan-overlap >/dev/null 2>&1 \
        && pass "scan overlap guard still rejects concurrent scans" \
        || fail "scan overlap guard regression"
fi

mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "db.getSiblingDB('$DECOY').dropDatabase()" >/dev/null 2>&1

echo ""
echo "http boundary: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
