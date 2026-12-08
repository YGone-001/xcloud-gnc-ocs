#!/bin/bash
# test-tariff-preflight.sh - read-only compatibility checks for Gy forms.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT="$(cd "$HERE/../../.." && pwd)"
PRE="$ROOT/misc/tools/ocs/ocs-tariff-preflight.sh"
URI="$OCS_TEST_MONGODB_URI"
PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS+1)); }
fail(){ echo "FAIL  $1"; FAIL=$((FAIL+1)); }
m(){ mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

m "
  db.ocs_tariff_plans.deleteMany({});
  db.ocs_subscribers.deleteMany({});
  db.ocs_gy_request_outcomes.deleteMany({});
  db.ocs_tariff_plans.insertOne({plan_id:'p1', status:'active',
    quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
    rules:[{rule_id:'specific',apn:'cmnet',rating_group:NumberLong(1001),
      service_identifier:NumberLong(1),unit:'octets',charging_type:'data_volume',
      quota_per_grant:NumberLong(1000),validity_time:NumberInt(300)}]});
  db.ocs_subscribers.insertOne({imsi:'999000000006001', status:'active', plan_id:'p1'});
  db.ocs_gy_request_outcomes.insertOne({imsi:'999000000006001', apn:'cmnet',
    groups:[{rating_group:NumberLong(0), rg_present:false,
             service_identifier:NumberLong(0), si_present:false}]});
" >/dev/null 2>&1

OUT="$("$PRE" "$URI" 2>&1)"; RC=$?
[ "$RC" != "0" ] && pass "missing generic rule is reported" \
    || fail "missing generic rule was not reported"
echo "$OUT" | grep -q '^FAIL  no rule for generic-absent' && \
    pass "missing form is named explicitly" || fail "missing form not named"

m "db.ocs_tariff_plans.updateOne({plan_id:'p1'},{\$push:{rules:{rule_id:'generic',apn:'cmnet',rating_group:NumberLong(0),service_identifier:NumberLong(0),unit:'octets',charging_type:'data_volume',quota_per_grant:NumberLong(500),validity_time:NumberInt(300),priority:NumberInt(1)}}});" >/dev/null 2>&1
OUT="$("$PRE" "$URI" 2>&1)"; RC=$?
[ "$RC" = "0" ] && pass "generic rule makes the forms compatible" \
    || fail "compatibility not restored: $OUT"

m "db.ocs_tariff_plans.updateOne({plan_id:'p1'},{\$push:{rules:{rule_id:'bad',apn:'cmnet',rating_group:NumberLong(-1),service_identifier:NumberLong(1),unit:'octets',charging_type:'data_volume',quota_per_grant:NumberLong(1)}}});" >/dev/null 2>&1
OUT="$("$PRE" "$URI" 2>&1)"; RC=$?
[ "$RC" != "0" ] && pass "invalid Unsigned32 configuration is refused" \
    || fail "invalid configuration accepted"

echo ""; echo "tariff preflight: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
