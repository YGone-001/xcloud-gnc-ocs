#!/bin/bash
# test-multi-service-usage.sh — multi-service Usage persistence under production
# schema constraints.
#
# OCS_TEST_USAGE_SCHEMA selects the production-equivalent unique index:
#   service  {session_id, cc_request_type, cc_request_number, service_key}
#   legacy   {session_id, cc_request_type, cc_request_number}
#   both     both indexes (a legacy index still blocks the second service)
#
# With the verified service-aware index a two-service CCR-I/U/T must persist
# one Usage row per service, settle both reservations, debit the total once,
# answer 2001 and replay without duplicates. Every other state (no index,
# legacy, both, partial, wrong key order, extra unique constraint) must refuse
# a new multi-service INITIAL before any financial effect.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    SCHEMA="${OCS_TEST_USAGE_SCHEMA:-service}"
    exec env OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA="$SCHEMA" \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
URI="$OCS_TEST_MONGODB_URI"
IMSI="999000000005400"
SCHEMA="${OCS_TEST_USAGE_SCHEMA_APPLIED:-}"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=multi-service-usage::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

seed() { # session
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'ms_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'ms_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'ms_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[
         {rule_id:'m1', apn:'internet', rating_group:NumberInt(1001),
          service_identifier:NumberInt(1), unit:'octets',
          quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
          charging_type:'data_volume'},
         {rule_id:'m2', apn:'internet', rating_group:NumberInt(1002),
          service_identifier:NumberInt(1), unit:'octets',
          quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
          charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

peer_run() { # session extra...
    local sid="$1"
    shift
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" "$@" 2>&1)"
    PEER_RC=$?
}
result_of() {
    printf '%s\n' "$PEER_OUT" | awk -v s="$1" \
        '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}'
}

balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+b.data_available.toString());"
}

echo ""
echo "== multi-service usage (schema=${SCHEMA:-unset}) =="

if [ "$SCHEMA" = "service" ]; then
    seed "ms-ok;1"
    peer_run "ms-ok;1" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
        --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300
    eq "$PEER_RC" "0" "two-service lifecycle completed"
    eq "$(result_of I)" "2001" "two-service CCR-I authorised"
    eq "$(result_of T)" "2001" "two-service CCR-T settled"
    eq "$(balance_line)" "500 0 9500" "both services charged once (200+300)"
    eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'ms-ok;1'}))")" "2" \
        "one Usage row per service"
    eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'ms-ok;1',rating_group:1001,service_key:{\$exists:true}}))")" "1" \
        "RG 1001 Usage carries its service key"
    eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'ms-ok;1',rating_group:1002}))")" "1" \
        "RG 1002 Usage written"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'ms-ok;1',state:'settled'}))")" "2" \
        "both reservations settled"
    eq "$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'}))")" "2" \
        "both grants committed"
    eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI',state:{\$gte:1}}))")" "2" \
        "INITIAL and TERMINATION outcomes completed"
    eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
           print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
        "true" "balance invariant holds"

    echo ""
    echo "== replay and single-service control =="
    peer_run "ms-ok;1" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
        --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300
    eq "$PEER_RC" "0" "retransmission of the committed request answered"
    eq "$(balance_line)" "500 0 9500" "replay did not debit again"
    eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'ms-ok;1'}))")" "2" \
        "replay added no Usage"

    seed "ms-single;1"
    peer_run "ms-single;1" --requested 1000 --terminate-used 100
    eq "$(result_of I)" "2001" "single-service control still authorised"
    eq "$(balance_line)" "100 0 9900" "single-service control charged once"
elif [ "$SCHEMA" = "legacy" ] || [ "$SCHEMA" = "both" ] ||
     [ "$SCHEMA" = "none" ] || [ "$SCHEMA" = "partial" ] ||
     [ "$SCHEMA" = "wrong_order" ] || [ "$SCHEMA" = "extra_unique" ]; then
    seed "ms-refuse;1"
    peer_run "ms-refuse;1" --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
        --expect-initial 5012 --skip-terminate
    eq "$PEER_RC" "0" "multi-service request was answered, not dropped"
    eq "$(result_of I)" "5012" "multi-service request refused (schema=$SCHEMA)"
    eq "$(balance_line)" "0 0 10000" "refusal moved no money"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'ms-refuse;1'}))")" "0" \
        "refusal created no reservation"
    eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")" "0" \
        "refusal left no outcome to recover"
    eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "0" \
        "refusal wrote no Usage"

    if [ "$SCHEMA" = "legacy" ] || [ "$SCHEMA" = "both" ] ||
       [ "$SCHEMA" = "none" ]; then
        seed "ms-single-legacy;1"
        peer_run "ms-single-legacy;1" --requested 1000 --terminate-used 100
        eq "$(result_of I)" "2001" "single-service still works (schema=$SCHEMA)"
        eq "$(balance_line)" "100 0 9900" "single-service charged once (schema=$SCHEMA)"
    fi
else
    echo "ABORT: OCS_TEST_USAGE_SCHEMA was not applied" >&2
    exit 3
fi

echo ""
echo "multi-service usage: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
