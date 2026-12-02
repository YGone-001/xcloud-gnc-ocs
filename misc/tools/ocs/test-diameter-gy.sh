#!/bin/bash
# test-diameter-gy.sh — real Diameter Gy lifecycle against the isolated OCS.
#
# STATUS: EXPERIMENTAL / NOT PASSING. The peer establishes CER/CEA and can build
# CCR-I/U/T, but the single-connection handshake with the isolated OCS is not yet
# stabilised (see reports/SYNTHETIC-DIAMETER-GY-PEER-STATUS.md). Not wired to CI.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

PEER="$HERE/../../../build/src/ocs/ocs-diameter-peer"
IMSI="999000000000930"
PLAN="default_plan"
SESS="gy-peer-test;1"
PASS=0; FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_subscribers.deleteMany({imsi: '$IMSI'});
    db.ocs_balances.deleteMany({imsi: '$IMSI'});
    db.ocs_sessions.deleteMany({session_id: '$SESS'});
    db.ocs_reservations.deleteMany({session_id: '$SESS'});
    db.ocs_usage_records.deleteMany({session_id: '$SESS'});
    db.ocs_tariff_plans.deleteMany({plan_id: '$PLAN'});
    db.ocs_subscribers.insertOne({imsi: '$IMSI', status: 'active', plan_id: '$PLAN'});
    db.ocs_balances.insertOne({imsi: '$IMSI',
        data_total: NumberLong(100000000), data_used: NumberLong(0),
        data_reserved: NumberLong(0), data_available: NumberLong(100000000)});
    db.ocs_tariff_plans.insertOne({plan_id: '$PLAN', quota_per_grant: NumberLong(1000),
        validity_time: 300, rules: [{rule_id: 'peer_test_rule', apn: 'internet',
        rating_group: NumberLong(1001), service_identifier: NumberLong(1),
        unit: 'octets', quota_per_grant: NumberLong(1000), validity_time: 300,
        charging_type: 'data_volume'}]});
" >/dev/null 2>&1

OUT="$("$PEER" "$OCS_TEST_DIAMETER_PEER_CONF" "$OCS_TEST_DIAMETER_OCS_ID" "$OCS_TEST_DIAMETER_PORT" "$IMSI" internet "$SESS" 1000 600 2>&1)"
RC=$?
echo "$OUT"
[ "$RC" = "0" ] && pass "peer lifecycle returned success" \
                 || fail "peer lifecycle rc=$RC"
echo "$OUT" | grep -q "CCA type=1 result=2001 granted=1000" \
    && pass "CCA-I granted 1000" || fail "CCA-I mismatch"
echo "$OUT" | grep -q "CCA type=2 result=2001" \
    && pass "CCA-U accepted" || fail "CCA-U mismatch"
echo "$OUT" | grep -q "CCA type=3 result=2001" \
    && pass "CCA-T accepted" || fail "CCA-T mismatch"

read -r USED RES AVAIL < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI'});
    print(Number(b.data_used), Number(b.data_reserved), Number(b.data_available));
" | tr -d '\r')
[ "$USED" = "600" ] && pass "data_used=600" || fail "data_used=$USED"
[ "$RES" = "0" ] && pass "data_reserved released" || fail "data_reserved=$RES"
[ "$AVAIL" = "99999400" ] && pass "data_available decremented once" \
                          || fail "data_available=$AVAIL"
ST="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_sessions.findOne({session_id:'$SESS'}).state)" | tr -d '\r')"
[ "$ST" = "closed" ] && pass "session closed" || fail "session state=$ST"

echo ""
echo "diameter gy: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
