#!/bin/bash
# test-gy-multi-exec.sh — multi-service financial execution, crash recovery
# and whole-request replay at the repository level.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

if [ "${OCS_TEST_USAGE_SCHEMA_APPLIED:-}" != "service" ]; then
    echo "ABORT: multi-service execution requires the service-aware Usage schema" >&2
    exit 3
fi

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
URI="$OCS_TEST_MONGODB_URI"
WORK="$OCS_TEST_WORKDIR/multi-exec"
mkdir -p "$WORK"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1"; }

wait_hook() {
    local i
    for i in $(seq 1 200); do
        grep -q "^HOOK $2$" "$1" 2>/dev/null && return 0
        sleep 0.05
    done
    return 1
}

seed() { # imsi session total
    m "
        db.ocs_subscribers.deleteMany({imsi:'$1'});
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_reservations.deleteMany({session_id:'$2'});
        db.ocs_usage_records.deleteMany({session_id:'$2'});
        db.ocs_gy_request_outcomes.deleteMany({session_id:'$2'});
        db.ocs_tariff_plans.deleteMany({plan_id:'plan_mx'});
        db.ocs_subscribers.insertOne({imsi:'$1', msisdn:'999000000000',
            status:'active', plan_id:'plan_mx'});
        db.ocs_balances.insertOne({imsi:'$1', data_total:NumberLong('$3'),
            data_used:NumberLong(0), data_reserved:NumberLong(0),
            data_available:NumberLong('$3'), version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'plan_mx',
            quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
            rules:[
              {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),
               service_identifier:NumberInt(1),unit:'octets',
               quota_per_grant:NumberLong(1000),charging_type:'data_volume'},
              {rule_id:'r2',apn:'internet',rating_group:NumberInt(1002),
               service_identifier:NumberInt(1),unit:'octets',
               quota_per_grant:NumberLong(700),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

reserved_sum() { m "
    var r=db.ocs_reservations.aggregate([{\$match:{session_id:'$1',
        state:'active'}},{\$group:{_id:null,t:{\$sum:'\$reserved_octets'}}}])
        .toArray();
    print(r.length ? r[0].t.toString() : '0');" | tr -d '\r'; }
resv_count() { m "print(db.ocs_reservations.countDocuments({session_id:'$1'}))" | tr -d '\r'; }
outcome_state() { m "
    var o=db.ocs_gy_request_outcomes.findOne({session_id:'$1'});
    print(o ? String(o.state) : 'missing');" | tr -d '\r'; }
assert_eq() { [ "$2" = "$3" ] && pass "$1" || fail "$1 (expected $2, got $3)"; }

IMSI=999000000000991
SPEC="1001:1:1000:0,1002:1:700:0"

echo ""
echo "== M1/M2: crash after the first grant, resume, no duplicate =="
seed "$IMSI" "mx-crash;1" 100000
rm -f "$WORK/m1.fifo"; mkfifo "$WORK/m1.fifo"
"$HARNESS" gy-exec-multi "$IMSI" "mx-crash;1" internet "$SPEC" \
    > "$WORK/m1-retry.log" 2>&1
assert_eq "M2: retry completed the interrupted request" 1 \
    "$(grep -c '^EXEC rc=0 groups=2 result=2001 state=1' "$WORK/m1-retry.log")"
assert_eq "M2: exactly two reservations after recovery" 2 "$(resv_count 'mx-crash;1')"
assert_eq "M2: the committed grant was not duplicated" 1700 "$(reserved_sum 'mx-crash;1')"
assert_eq "M2: outcome completed" 1 "$(outcome_state 'mx-crash;1')"
echo "== M3: crash after both grants, before outcome completion =="
seed "$IMSI" "mx-final;1" 100000
rm -f "$WORK/m3.fifo"; mkfifo "$WORK/m3.fifo"
"$HARNESS" gy-exec-multi "$IMSI" "mx-final;1" internet "$SPEC" \
    before-outcome-finish < "$WORK/m3.fifo" > "$WORK/m3.log" 2>&1 &
W3=$!
exec 7>"$WORK/m3.fifo"
wait_hook "$WORK/m3.log" before-outcome-finish \
    && pass "M3: both grants committed before the crash" \
    || fail "M3: never reached before-outcome-finish"
kill -9 "$W3" 2>/dev/null
exec 7>&-
wait "$W3" 2>/dev/null
assert_eq "M3: outcome still in progress" 0 "$(outcome_state 'mx-final;1')"
"$HARNESS" gy-exec-multi "$IMSI" "mx-final;1" internet "$SPEC" \
    > "$WORK/m3-retry.log" 2>&1
assert_eq "M3: recovery completes without new grants" 1700 "$(reserved_sum 'mx-final;1')"
assert_eq "M3: exactly two reservations" 2 "$(resv_count 'mx-final;1')"

echo ""
echo "== M4: identical replay does not mutate =="
BEFORE="$(reserved_sum 'mx-final;1')"
"$HARNESS" gy-exec-multi "$IMSI" "mx-final;1" internet "$SPEC" \
    > "$WORK/m4.log" 2>&1
assert_eq "M4: repeated execution keeps the allocation" "$BEFORE" "$(reserved_sum 'mx-final;1')"

echo ""
echo "== M5: conflicting payload reusing the request identity =="
"$HARNESS" gy-exec-multi "$IMSI" "mx-final;1" internet \
    "1001:1:2000:0,1002:1:700:0" > "$WORK/m5.log" 2>&1
grep -q "^EXEC rc=2 " "$WORK/m5.log" \
    && pass "M5: conflict classified" || fail "M5: conflict not detected"
assert_eq "M5: conflict mutates nothing" 1700 "$(reserved_sum 'mx-final;1')"

echo ""
echo "== M6: canonical allocation under a shared balance =="
seed "$IMSI" "mx-ins;1" 1500
"$HARNESS" gy-exec-multi "$IMSI" "mx-ins;1" internet "$SPEC" \
    > "$WORK/m6.log" 2>&1
assert_eq "M6: allocation is exactly the available balance" 1500 "$(reserved_sum 'mx-ins;1')"
m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
   print(b.data_available.toString())" | tr -d '\r' > "$WORK/m6.avail"
assert_eq "M6: available balance is zero" 0 "$(cat "$WORK/m6.avail")"
B1="$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    print(b.data_used.add(b.data_reserved).add(b.data_available)
        .equals(b.data_total)?'ok':'bad');" | tr -d '\r')"
assert_eq "M6: B1 conservation holds" ok "$B1"

echo ""
echo "gy multi-service execution: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
