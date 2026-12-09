#!/bin/bash
# test-diameter-gy.sh — real Diameter Gy integration suite.
#
# Runs against the disposable environment produced by run-recon-isolated.sh in
# explicit Diameter mode (OCS_TEST_DIAMETER_PEER=1). The synthetic peer is the
# TCP responder; the isolated OCS dials it, and the peer then sends CCR-I/U/T
# over the same connection so the production Gy handler is exercised.
#
# Covered: transport, routing, lifecycle, octet interpretation (total /
# directional / combined / contradictory / overflow) and the 64-bit matrix.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

if [ "${OCS_TEST_USAGE_SCHEMA_APPLIED:-}" != "service" ]; then
    echo "ABORT: multi-service Diameter requests require the service-aware schema" >&2
    exit 3
fi

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
PEER="$(printenv OCS_DIAMETER_PEER_BIN || true)"
[ -n "$PEER" ] || PEER="$BUILD_DIR/src/ocs/ocs-diameter-peer"
URI="$OCS_TEST_MONGODB_URI"
CASEDIR="$OCS_TEST_WORKDIR/diameter"
mkdir -p "$CASEDIR"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

if [ ! -x "$PEER" ]; then
    echo "ABORT: peer binary missing: $PEER" >&2
    exit 2
fi

mongosh_q() { mongosh "$URI" --quiet --eval "$1"; }

seed() { # imsi session plan total grant
    local imsi="$1" sid="$2" plan="$3" total="$4" grant="$5"
    mongosh_q "
        db.ocs_subscribers.deleteMany({imsi:'$imsi'});
        db.ocs_balances.deleteMany({imsi:'$imsi'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_charging_operations.deleteMany({imsi:'$imsi'});
        db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
        db.ocs_subscribers.insertOne({imsi:'$imsi', msisdn:'999000000000',
            status:'active', plan_id:'$plan'});
        db.ocs_balances.insertOne({imsi:'$imsi',
            data_total:NumberLong('$total'), data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong('$total'), version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'$plan',
            quota_per_grant:NumberLong('$grant'), validity_time:NumberInt(300),
            rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('$grant'),
                validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

peer_run() { # name imsi sid [peer args...]
    local name="$1" imsi="$2" sid="$3"
    shift 3
    local log="$CASEDIR/$name.log"
    timeout 120 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$imsi" --apn internet --session "$sid" \
        "$@" > "$log" 2>&1
    local rc=$?
    PEER_RC=$rc
    PEER_OUT="$(cat "$log")"
    if [ "$rc" = "0" ]; then
        pass "$name: peer exited 0"
    else
        fail "$name: peer exit $rc"
        echo "$PEER_OUT" | grep -E '^(RESULT|GROUP)' | sed 's/^/    /' >&2
    fi
    return $rc
}

balance() { # imsi -> used reserved available total (exact integers)
    mongosh_q "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b.data_used.toString() + ' ' + b.data_reserved.toString() +
              ' ' + b.data_available.toString() + ' ' +
              b.data_total.toString());
    " | tr -d '\r'
}

session_state() {
    mongosh_q "
        var s = db.ocs_sessions.findOne({session_id:'$1'});
        print(s ? s.state : 'missing');
    " | tr -d '\r'
}

usage_octets() { # session request-type-name -> exact charged octets
    mongosh_q "
        var r = db.ocs_usage_records.aggregate([
            {\$match:{session_id:'$1', cc_request_type:'$2'}},
            {\$group:{_id:null, t:{\$sum:'\$total_octets'}}}]).toArray();
        print(r.length ? r[0].t.toString() : '0');
    " | tr -d '\r'
}

usage_count() {
    mongosh_q "print(db.ocs_usage_records.countDocuments({session_id:'$1'}))" \
        | tr -d '\r'
}

active_reserved() {
    mongosh_q "
        var r = db.ocs_reservations.aggregate([
            {\$match:{imsi:'$1', state:'active'}},
            {\$group:{_id:null, t:{\$sum:'\$reserved_octets'}}}]).toArray();
        print(r.length ? r[0].t.toString() : '0');
    " | tr -d '\r'
}

check_b1() { # imsi
    local diff
    diff="$(mongosh_q "
        var r = db.ocs_balances.aggregate([
            {\$match:{imsi:'$1'}},
            {\$project:{d:{\$subtract:[
                {\$add:['\$data_used','\$data_reserved','\$data_available']},
                '\$data_total']}}}]).toArray();
        print(r[0].d.toString());
    " | tr -d '\r')"
    [ "$diff" = "0" ] && pass "B1 holds for $1" || fail "B1 broken for $1 (delta=$diff)"
}

check_b2() { # imsi
    local bal_reserved sum
    bal_reserved="$(balance "$1" | awk '{print $2}')"
    sum="$(active_reserved "$1")"
    [ "$bal_reserved" = "$sum" ] && pass "B2 holds for $1" \
        || fail "B2 broken for $1 (balance=$bal_reserved rows=$sum)"
}

assert_eq() { # description expected actual
    if [ "$2" = "$3" ]; then
        pass "$1"
    else
        fail "$1 (expected $2, got $3)"
    fi
}

expect_result() { # name step expected
    echo "$PEER_OUT" | grep -q "^RESULT $2 result=$3 " \
        && pass "$1: $2 result $3" \
        || fail "$1: $2 did not return $3"
}

# ── 1. transport ─────────────────────────────────────────────────────
echo ""
echo "== transport / negotiation =="
seed 999000000000931 "diam-transport;1" plan_diam_transport 100000000 1000
peer_run transport 999000000000931 "diam-transport;1" \
    --requested 1000 --update-used 600 --terminate-used 200
assert_eq "peer exited cleanly after the full lifecycle" 0 "$PEER_RC"
echo "$PEER_OUT" | grep -q "^PEER open" \
    && pass "OCS peer reached STATE_OPEN" \
    || fail "OCS peer never reached STATE_OPEN"
expect_result transport I 2001
expect_result transport U 2001
expect_result transport T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000931)"
assert_eq "smoke data_used = 800" 800 "$USED"
assert_eq "smoke data_reserved = 0" 0 "$RES"
assert_eq "smoke data_available = 99999200" 99999200 "$AVAIL"
assert_eq "smoke session closed" closed "$(session_state 'diam-transport;1')"
assert_eq "smoke usage records = 2" 2 "$(usage_count 'diam-transport;1')"
assert_eq "CCR-U usage record holds exactly 600 octets" 600 \
    "$(usage_octets 'diam-transport;1' UPDATE)"
assert_eq "CCR-T usage record holds exactly 200 octets" 200 \
    "$(usage_octets 'diam-transport;1' TERMINATION)"
check_b2 999000000000931
check_b1 999000000000931
check_b2 999000000000931

# ── 2. octet interpretation matrix ───────────────────────────────────
echo ""
echo "== used-unit interpretation =="

octet_case() { # name form update_value expected_used
    local name="$1" form="$2" value="$3" expected="$4"
    local imsi="999000000000932" sid="diam-$name;1" plan="plan_$name"
    seed "$imsi" "$sid" "$plan" 100000000 1000
    peer_run "$name" "$imsi" "$sid" --requested 1000 --used-form "$form" \
        --update-used "$value" --terminate-used 200
    local used res avail total
    read -r used res avail total <<<"$(balance "$imsi")"
    assert_eq "$name: charged $expected octets" "$expected" "$used"
    assert_eq "$name: reservation released" 0 "$res"
    assert_eq "$name: session closed" closed "$(session_state "$sid")"
    check_b1 "$imsi"
    check_b2 "$imsi"
}

octet_case total       total         600 800
octet_case input       input         600 800
octet_case output      output        600 800
octet_case both        both          600 800
octet_case total_input total+input   600 800

# Zero total with a real directional counter must not undercharge.
seed 999000000000955 "diam-zero-total;1" plan_zero_total 100000000 1000
peer_run zero-total 999000000000955 "diam-zero-total;1" --requested 1000 \
    --used-form zero-total --update-used 600 --terminate-used 0
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000955)"
assert_eq "zero total with input counter charges the counter" 600 "$USED"
check_b1 999000000000955

# Deliberately contradictory total/input pair: total must win.
seed 999000000000933 "diam-conflict;1" plan_conflict 100000000 1000
peer_run conflict-real 999000000000933 "diam-conflict;1" --requested 1000 \
    --used-form conflict --update-used 600 --terminate-used 0
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000933)"
assert_eq "conflict: total wins over input (600, not 700)" 600 "$USED"

# ── 3. lifecycle variants ────────────────────────────────────────────
echo ""
echo "== lifecycle =="

seed 999000000000934 "diam-multi;1" plan_multi 100000000 1000
peer_run multi 999000000000934 "diam-multi;1" --requested 1000 \
    --update-used 300 --update-used 300 --terminate-used 200
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000934)"
assert_eq "multiple CCR-U accumulate (300+300+200)" 800 "$USED"

seed 999000000000935 "diam-zero;1" plan_zero 100000000 1000
peer_run zero 999000000000935 "diam-zero;1" --requested 1000 \
    --update-used 0 --terminate-used 0
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000935)"
assert_eq "zero usage charges nothing" 0 "$USED"
assert_eq "zero usage releases the reservation" 0 "$RES"
assert_eq "zero usage session closed" closed "$(session_state 'diam-zero;1')"

seed 999000000000936 "diam-replay;1" plan_replay 100000000 1000
peer_run replay 999000000000936 "diam-replay;1" --requested 1000 \
    --update-used 600 --terminate-used 200 --duplicate-update \
    --duplicate-terminate
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000936)"
assert_eq "duplicate CCR-U/T do not double charge" 800 "$USED"
assert_eq "duplicate CCR-U replay answered 2001" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U-dup result=2001')"
assert_eq "duplicate CCR-T replay answered 2001" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT T-dup result=2001')"
assert_eq "replay keeps two usage records" 2 "$(usage_count 'diam-replay;1')"

# Overuse: report more than the grant.
seed 999000000000937 "diam-overuse;1" plan_overuse 100000000 1000
peer_run overuse 999000000000937 "diam-overuse;1" --requested 1000 \
    --update-used 1500 --terminate-used 0
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000937)"
assert_eq "overuse charges the reported amount" 1500 "$USED"
assert_eq "overuse decrements availability" 99998500 "$AVAIL"
check_b1 999000000000937

# Grant limited by balance.
seed 999000000000938 "diam-exhaust;1" plan_exhaust 500 1000
peer_run exhaust 999000000000938 "diam-exhaust;1" --requested 1000 \
    --update-used 500 --terminate-used 0
expect_result exhaust I 2001
assert_eq "grant capped at available balance (500)" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=500')"

# Unknown session: CCR-U without INITIAL must be refused and change nothing.
seed 999000000000939 "diam-missing;1" plan_missing 100000000 1000
peer_run missing 999000000000939 "diam-missing;1" --skip-initial \
    --skip-terminate --update-used 100 --expect-update 5012
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000939)"
assert_eq "missing session charges nothing" 0 "$USED"
assert_eq "missing session keeps the balance intact" 100000000 "$AVAIL"

# Repeated updates drain the balance down to an explicit zero grant.
seed 999000000000953 "diam-drain;1" plan_drain 1000 400
peer_run drain 999000000000953 "diam-drain;1" --requested 400 \
    --update-used 400 --update-used 400 --update-used 200 --terminate-used 0
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000953)"
assert_eq "drain: all quota charged" 1000 "$USED"
assert_eq "drain: nothing left reserved" 0 "$RES"
assert_eq "drain: availability exhausted" 0 "$AVAIL"
assert_eq "drain: first update granted 400 with a GSU" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U result=2001 granted=400 gsu=1')"
assert_eq "drain: second update granted the remainder (200)" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U result=2001 granted=200')"
# A zero grant is reported by omitting the GSU, not by a zero-valued GSU.
assert_eq "drain: zero grant omits the GSU" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U result=2001 granted=0 gsu=0')"
check_b1 999000000000953
check_b2 999000000000953

# Unsupported charging type must be refused without accounting effects.
seed 999000000000954 "diam-unsupported;1" plan_unsupported 100000 1000
mongosh_q "
    db.ocs_tariff_plans.updateOne({plan_id:'plan_unsupported'},
        {\$set:{'rules.0.charging_type':'voice_time'}});" >/dev/null 2>&1
peer_run unsupported 999000000000954 "diam-unsupported;1" --requested 1000 \
    --skip-terminate --expect-initial 5012
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000954)"
assert_eq "unsupported units: nothing charged" 0 "$USED"
assert_eq "unsupported units: balance intact" 100000 "$AVAIL"

# ── 4. 64-bit matrix through the production handler ──────────────────
echo ""
echo "== 64-bit matrix =="
TOTAL64=100000000000
GRANT64=40000000000
idx=0
for V in 2147483647 2147483648 4294967295 4294967296 4294967297 \
         8589934592 36920333088; do
    idx=$((idx + 1))
    imsi="99900000000094$idx"
    sid="diam-64-$V;1"
    plan="plan_64_$idx"
    seed "$imsi" "$sid" "$plan" "$TOTAL64" "$GRANT64"
    peer_run "64-$V" "$imsi" "$sid" --requested "$GRANT64" \
        --update-used "$V" --terminate-used 0
    assert_eq "64-bit $V: CCA-I granted the exact large GSU" 1 \
        "$(echo "$PEER_OUT" | grep -c "^RESULT I result=2001 granted=$GRANT64 gsu=1")"
    read -r used res avail total <<<"$(balance "$imsi")"
    expected_avail=$((TOTAL64 - V))
    assert_eq "64-bit $V: charged exactly" "$V" "$used"
    assert_eq "64-bit $V: reservation retired" 0 "$res"
    assert_eq "64-bit $V: availability exact" "$expected_avail" "$avail"
    check_b1 "$imsi"
    check_b2 "$imsi"
done

# INT64_MAX is representable end to end.
seed 999000000000951 "diam-int64max;1" plan_int64max \
    9223372036854775807 9223372036854775807
peer_run int64max 999000000000951 "diam-int64max;1" \
    --requested 9223372036854775807 \
    --update-used 9223372036854775807 --terminate-used 0
read -r used res avail total <<<"$(balance 999000000000951)"
assert_eq "INT64_MAX: charged exactly" 9223372036854775807 "$used"
assert_eq "INT64_MAX: reservation retired" 0 "$res"
assert_eq "INT64_MAX: availability is zero" 0 "$avail"
check_b1 999000000000951

# Values above INT64_MAX must be refused without touching the balance.
reject_case() { # name used_value extra_args
    local name="$1" value="$2"
    shift 2
    local imsi="999000000000952" sid="diam-$name;1" plan="plan_$name"
    seed "$imsi" "$sid" "$plan" 1000 1000

    # Stop at the rejected request: no CCR-T may hide a mutation here.
    peer_run "$name-before" "$imsi" "$sid" --requested 1000 \
        --update-used "$value" --expect-update 5004 --skip-terminate "$@"
    local used res avail total
    read -r used res avail total <<<"$(balance "$imsi")"
    assert_eq "$name: rejected update charges nothing" 0 "$used"
    assert_eq "$name: rejected update keeps the reservation" 1000 "$res"
    assert_eq "$name: rejected update leaves availability reserved" 0 "$avail"
    assert_eq "$name: rejected update writes no usage record" 0 \
        "$(usage_count "$sid")"
    assert_eq "$name: reservation still active after the refusal" active \
        "$(mongosh_q "var r=db.ocs_reservations.findOne({session_id:'$sid',state:'active'}); print(r ? r.state : 'missing');" | tr -d '\r')"
    check_b1 "$imsi"

    # Close the session afterwards and verify the refusal was not concealed.
    peer_run "$name-after" "$imsi" "$sid" --skip-initial --terminate-used 0
    read -r used res avail total <<<"$(balance "$imsi")"
    assert_eq "$name: closing does not add a charge" 0 "$used"
    assert_eq "$name: closing releases the reservation" "0 1000" "$res $avail"
    check_b1 "$imsi"
}

reject_case int64max_plus_one 9223372036854775808
reject_case uint64max 18446744073709551615
reject_case directional_overflow 0 --used-form overflow --terminate-form total

# ── 5. deterministic tariff rule selection ───────────────────────────
echo ""
echo "== rating rule selection =="

seed_with_rules() { # imsi session plan total rules-array
    local imsi="$1" sid="$2" plan="$3" total="$4" rules="$5"
    mongosh_q "
        db.ocs_subscribers.deleteMany({imsi:'$imsi'});
        db.ocs_balances.deleteMany({imsi:'$imsi'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
        db.ocs_subscribers.insertOne({imsi:'$imsi', msisdn:'999000000000',
            status:'active', plan_id:'$plan'});
        db.ocs_balances.insertOne({imsi:'$imsi',
            data_total:NumberLong('$total'), data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong('$total'), version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'$plan',
            quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
            rules: $rules});
    " >/dev/null 2>&1
}

rule_id_of() { # session
    mongosh_q "
        var r = db.ocs_reservations.findOne({session_id:'$1'});
        print(r && r.tariff_rule_id ? r.tariff_rule_id : 'missing');
    " | tr -d '\r'
}

reservations_of() { # session
    mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'$1'}))" \
        | tr -d '\r'
}

RULES_A='[{rule_id:"rate_low",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(5000),validity_time:NumberInt(300),
    charging_type:"free",priority:NumberInt(5)},
   {rule_id:"rate_high",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(777),validity_time:NumberInt(300),
    charging_type:"data_volume",priority:NumberInt(9)}]'
RULES_B='[{rule_id:"rate_high",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(777),validity_time:NumberInt(300),
    charging_type:"data_volume",priority:NumberInt(9)},
   {rule_id:"rate_low",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(5000),validity_time:NumberInt(300),
    charging_type:"free",priority:NumberInt(5)}]'

AMBIG='[{rule_id:"amb_a",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(300),charging_type:"data_volume",
    priority:NumberInt(1)},
   {rule_id:"amb_b",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(900),charging_type:"data_volume",
    priority:NumberInt(1)}]'
seed_with_rules 999000000000983 "rate-amb;1" plan_rate_amb 100000000 "$AMBIG"
peer_run rate-amb 999000000000983 "rate-amb;1" --requested 5000 \
    --expect-initial 5012 --skip-terminate
assert_eq "D3: ambiguous configuration is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "D3: refusal creates no reservation" 0 \
    "$(reservations_of 'rate-amb;1')"
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000983)"
assert_eq "D3: refusal mutates nothing" "0 0 100000000" "$USED $RES $AVAIL"

RG_ONLY='[{rule_id:"rg_other",apn:"internet",rating_group:NumberInt(2002),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(500),charging_type:"data_volume"}]'
seed_with_rules 999000000000984 "rate-rg;1" plan_rate_rg 100000000 "$RG_ONLY"
peer_run rate-rg 999000000000984 "rate-rg;1" --requested 5000 \
    --expect-initial 5012 --skip-terminate
assert_eq "D4: explicit Rating-Group mismatch is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "D4: mismatch creates no reservation" 0 \
    "$(reservations_of 'rate-rg;1')"

# CCR-U after the tariff rule disappeared: usage must still be settled.
seed_with_rules 999000000000985 "rate-u;1" plan_rate_u 100000000 "$RULES_A"
peer_run rate-u-open 999000000000985 "rate-u;1" --requested 1000 \
    --skip-terminate
expect_result rate-u-open I 2001
mongosh_q "db.ocs_tariff_plans.updateOne({plan_id:'plan_rate_u'},
    {\$set:{rules:[]}});" >/dev/null 2>&1
peer_run rate-u-close 999000000000985 "rate-u;1" --skip-initial \
    --update-used 600 --terminate-used 0
assert_eq "D5: CCR-U without a rule still answers 2001" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U result=2001 granted=0 gsu=0')"
expect_result rate-u-close T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000985)"
assert_eq "D5: reported usage is still charged" 600 "$USED"
assert_eq "D5: reservation settled once" 0 "$RES"
assert_eq "D5: session closed" closed "$(session_state 'rate-u;1')"
check_b1 999000000000985

# CCR-T after the tariff rule disappeared: final usage must still be settled.
seed_with_rules 999000000000986 "rate-t;1" plan_rate_t 100000000 "$RULES_A"
peer_run rate-t-open 999000000000986 "rate-t;1" --requested 1000 \
    --skip-terminate
expect_result rate-t-open I 2001
mongosh_q "db.ocs_tariff_plans.deleteMany({plan_id:'plan_rate_t'});" \
    >/dev/null 2>&1
peer_run rate-t-close 999000000000986 "rate-t;1" --skip-initial \
    --mscc "1001:1:1000:300"
expect_result rate-t-close T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance 999000000000986)"
assert_eq "D6: CCR-T settles without a selectable rule" 300 "$USED"
assert_eq "D6: no quota remains reserved" 0 "$RES"
check_b1 999000000000986

# ── 6. multi-MSCC decoding and explicit refusal ──────────────────────
echo ""
echo "== multi-service request decoding =="

mscc_case() { # name imsi sid groups-json-expect status-assert...
    : # placeholder for readability; cases are written inline below
}

seed_exec() { # imsi sid plan rules total
    local imsi="$1" sid="$2" plan="$3" rules="$4" total="$5"
    mongosh_q "
        db.ocs_subscribers.deleteMany({imsi:'$imsi'});
        db.ocs_balances.deleteMany({imsi:'$imsi'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_gy_request_outcomes.deleteMany({session_id:'$sid'});
        db.ocs_subscribers.insertOne({imsi:'$imsi', msisdn:'999000000000',
            status:'active', plan_id:'$plan'});
        db.ocs_balances.insertOne({imsi:'$imsi',
            data_total:NumberLong('$total'), data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong('$total'), version:NumberInt(1)});
        db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
        db.ocs_tariff_plans.insertOne({plan_id:'$plan',
            quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
            rules: $rules});
    " >/dev/null 2>&1
}

resv_count() { mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'$1'}))" | tr -d '\r'; }
active_resv_count() { mongosh_q "
    print(db.ocs_reservations.countDocuments({session_id:'$1',
        state:'active'}));" | tr -d '\r'; }
resv_sum() { mongosh_q "
    var r=db.ocs_reservations.aggregate([{\$match:{session_id:'$1',state:'active'}},
        {\$group:{_id:null,t:{\$sum:'\$reserved_octets'}}}]).toArray();
    print(r.length ? r[0].t.toString() : '0');" | tr -d '\r'; }
outcome_field() { mongosh_q "
    var o=db.ocs_gy_request_outcomes.findOne({session_id:'$1'});
    print(o ? String(o['$2']) : 'missing');" | tr -d '\r'; }

TWO_RULES='[{rule_id:"r1",apn:"internet",rating_group:NumberInt(1001),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(1000),validity_time:NumberInt(300),
    charging_type:"data_volume"},
   {rule_id:"r2",apn:"internet",rating_group:NumberInt(1002),
    service_identifier:NumberInt(1),unit:"octets",
    quota_per_grant:NumberLong(700),validity_time:NumberInt(300),
    charging_type:"data_volume"}]'

echo ""
echo "== E1: two-service lifecycle =="
IMSI_E=999000000000994
seed_exec "$IMSI_E" "exec2;1" plan_exec2 "$TWO_RULES" 100000
peer_run exec2-i "$IMSI_E" "exec2;1" --requested 1000 \
    --mscc "1001:1:1000:100" --mscc "1002:1:700:100" \
    --skip-terminate --expect-groups 2
assert_eq "E1: CCR-I succeeded" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^RESULT I result=2001 granted=[0-9]+ .*groups=2')"
assert_eq "E1: both grants match the rule policy" 2 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=(1001|1002) si=1 result=2001 granted=(1000|700) gsu=1')"
assert_eq "E1: two reservations exist" 2 "$(resv_count 'exec2;1')"
assert_eq "E1: reserved equals the sum of grants" 1700 "$(resv_sum 'exec2;1')"
assert_eq "E1: outcome is completed" 1 "$(outcome_field 'exec2;1' state)"

peer_run exec2-u "$IMSI_E" "exec2;1" --skip-initial \
    --mscc "1001:1:1000:100" --mscc "1002:1:700:100" \
    --skip-terminate --expect-groups 2
assert_eq "E1: CCR-U succeeded" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^RESULT U result=2001 .*groups=2')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_E")"
assert_eq "E1: CCR-U settled the reported usage" 200 "$USED"
assert_eq "E1: CCR-U renewed both reservations" 1700 "$RES"

peer_run exec2-t "$IMSI_E" "exec2;1" --skip-initial \
    --mscc "1001:1:1000:100" --mscc "1002:1:700:100" --expect-groups 1
assert_eq "E1: CCR-T succeeded" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT T result=2001 ')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_E")"
assert_eq "E1: final usage settled once" 400 "$USED"
assert_eq "E1: no reservation remains active" 0 "$RES"
# CCR-I writes no usage record (legacy parity); U and T write one per service.
assert_eq "E1: usage record per service for U and T" 4 \
    "$(usage_count 'exec2;1')"
check_b1 "$IMSI_E"

echo ""
echo "== E2: three services share one balance =="
IMSI3=999000000000995
THREE='[{rule_id:"r1",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(1000),charging_type:"data_volume"},
   {rule_id:"r2",apn:"internet",rating_group:NumberInt(1002),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(700),charging_type:"data_volume"},
   {rule_id:"r3",apn:"internet",rating_group:NumberInt(1003),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(300),charging_type:"data_volume"}]'
seed_exec "$IMSI3" "exec3;1" plan_exec3 "$THREE" 100000
peer_run exec3 "$IMSI3" "exec3;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --mscc "1003:1:300:0" \
    --skip-terminate --expect-groups 3
assert_eq "E2: three independent grants" 3 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[0-2] rg=100[123] si=1 result=2001 granted=[0-9]+ gsu=1')"
assert_eq "E2: three reservations exist" 3 "$(resv_count 'exec3;1')"
assert_eq "E2: reserved equals the sum" 2000 "$(resv_sum 'exec3;1')"

echo ""
echo "== E3: same RG, different Service-Identifier =="
IMSI_S=999000000000996
SAME_RG='[{rule_id:"s1",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(400),charging_type:"data_volume"},
   {rule_id:"s2",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(2),unit:"octets",quota_per_grant:NumberLong(600),charging_type:"data_volume"}]'
seed_exec "$IMSI_S" "exec-si;1" plan_exec_si "$SAME_RG" 100000
peer_run exec-si "$IMSI_S" "exec-si;1" --requested 1000 \
    --mscc "1001:1:400:0" --mscc "1001:2:600:0" \
    --skip-terminate --expect-groups 2
assert_eq "E3: both SI grants use their own rule" 2 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=1001 si=[12] result=2001 granted=(400|600) gsu=1')"
assert_eq "E3: two reservations for the same RG" 2 "$(resv_count 'exec-si;1')"

echo ""
echo "== E4: reordered services allocate identically =="
IMSI_R=999000000000997
seed_exec "$IMSI_R" "exec-order-a;1" plan_exec_oa "$TWO_RULES" 100000
peer_run order-a "$IMSI_R" "exec-order-a;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate --expect-groups 2
A_SUM="$(resv_sum 'exec-order-a;1')"
seed_exec "$IMSI_R" "exec-order-b;1" plan_exec_ob "$TWO_RULES" 100000
peer_run order-b "$IMSI_R" "exec-order-b;1" --requested 1000 \
    --mscc "1002:1:700:0" --mscc "1001:1:1000:0" --skip-terminate --expect-groups 2
B_SUM="$(resv_sum 'exec-order-b;1')"
assert_eq "E4: wire order does not change allocation" "$A_SUM" "$B_SUM"
assert_eq "E4: both orders reserve the same total" 1700 "$B_SUM"

echo ""
echo "== E5: shared balance is insufficient =="
IMSI_I=999000000000998
seed_exec "$IMSI_I" "exec-ins;1" plan_exec_ins "$TWO_RULES" 1500
peer_run exec-ins "$IMSI_I" "exec-ins;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate --expect-groups 2
assert_eq "E5: allocation stops at the available balance" 1500 \
    "$(resv_sum 'exec-ins;1')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_I")"
assert_eq "E5: available balance is exactly zero" 0 "$AVAIL"
assert_eq "E5: reserved equals the allocated total" 1500 "$RES"
check_b1 "$IMSI_I"

echo ""
echo "== E6: explicit zero grant policy =="
IMSI_Z=999000000000999
ZERO='[{rule_id:"z1",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(1000),charging_type:"data_volume"},
   {rule_id:"z2",apn:"internet",rating_group:NumberInt(1002),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(0),charging_type:"data_volume"}]'
seed_exec "$IMSI_Z" "exec-zero;1" plan_exec_zero "$ZERO" 100000
peer_run exec-zero "$IMSI_Z" "exec-zero;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate --expect-groups 2
assert_eq "E6: zero-grant service gets no GSU" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=1002 si=1 result=2001 granted=0 gsu=0')"
assert_eq "E6: only one reservation exists" 1 "$(resv_count 'exec-zero;1')"

echo ""
echo "== E7: identical retransmission replays without mutation =="
IMSI_P=999000000001001
seed_exec "$IMSI_P" "exec-replay;1" plan_exec_replay "$TWO_RULES" 100000
peer_run replay-a "$IMSI_P" "exec-replay;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate --expect-groups 2
RES_A="$(resv_sum 'exec-replay;1')"
peer_run replay-b "$IMSI_P" "exec-replay;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate --expect-groups 2
assert_eq "E7: replay answers success" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^RESULT I result=2001 .*groups=2')"
assert_eq "E7: replay grants the committed values" 2 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] .*granted=(1000|700) gsu=1')"
assert_eq "E7: replay creates no extra reservation" 2 "$(resv_count 'exec-replay;1')"
assert_eq "E7: replay does not change the balance" "$RES_A" "$(resv_sum 'exec-replay;1')"

echo ""
echo "== E8: conflicting payload reusing the request identity =="
peer_run replay-conflict "$IMSI_P" "exec-replay;1" --requested 1000 \
    --mscc "1001:1:2000:0" --mscc "1002:1:700:0" \
    --expect-initial 5012 --skip-terminate
assert_eq "E8: conflicting reuse is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "E8: conflicting reuse mutates nothing" "$RES_A" "$(resv_sum 'exec-replay;1')"

echo ""
echo "== E9: refusal cases =="
IMSI_X=999000000001002
seed_exec "$IMSI_X" "exec-bad;1" plan_exec_bad "$TWO_RULES" 100000
peer_run bad-dup "$IMSI_X" "exec-bad;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1001:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_eq "E9: duplicate identity refused" 0 "$(resv_count 'exec-bad;1')"
peer_run bad-zero "$IMSI_X" "exec-bad;1" --requested 1000 \
    --mscc "0:1:1000:0" --mscc "1002:1:700:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_eq "E9: explicit zero RG refused" 0 "$(resv_count 'exec-bad;1')"
# UINT32_MAX is a valid Unsigned32 identifier: the group is rated like any
# other, and only an unknown service is refused (per group, not truncated).
peer_run bad-uint "$IMSI_X" "exec-bad;1" --requested 1000 \
    --mscc "4294967295:1:1000:0" --mscc "1002:1:700:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_eq "E9: unknown UINT32_MAX service is refused at group level" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=4294967295 .*result=5012')"
assert_eq "E9: the known service is still authorized" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=1002 .*result=2001')"
assert_eq "E9: only the known service holds a reservation" 1 \
    "$(resv_count 'exec-bad;1')"
assert_eq "E9: the high identifier is persisted exactly" 4294967295 \
    "$(mongosh_q "var o=db.ocs_gy_request_outcomes.findOne({session_id:'exec-bad;1'}); var g=(o?o.groups:[]).filter(function(x){return String(x.rating_group)==='4294967295'}); print(g.length ? String(g[0].rating_group) : 'missing');" | tr -d '\r')"

# ── 7. unified execution: changing service sets ─────────────────────
echo ""
echo "== service-set continuity =="

IMSI_C=999000000001003
seed_exec "$IMSI_C" "set-growth;1" plan_set_growth "$TWO_RULES" 100000
peer_run set-i1 "$IMSI_C" "set-growth;1" --requested 1000 \
    --mscc "1001:1:1000:0" --skip-terminate --expect-groups 1
assert_eq "C1: one-service CCR-I grants through the unified engine" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^RESULT I result=2001 granted=1000 .*groups=1')"
assert_eq "C1: reservation uses the service key" 1 "$(resv_count 'set-growth;1')"
peer_run set-u2 "$IMSI_C" "set-growth;1" --skip-initial \
    --mscc "1001:1:1000:100" --mscc "1002:1:700:0" \
    --skip-terminate --expect-groups 2
assert_eq "C1: service addition authorizes both groups" 2 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=(1001|1002) .*result=2001 granted=(1000|700) gsu=1')"
assert_eq "C1: added service has its own reservation" 2 \
    "$(active_resv_count 'set-growth;1')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_C")"
assert_eq "C1: only the reported service is charged" 100 "$USED"
assert_eq "C1: both services hold quota" 1700 "$RES"
peer_run set-t2 "$IMSI_C" "set-growth;1" --skip-initial \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --expect-groups 1
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_C")"
assert_eq "C1: termination settles both services" 0 "$RES"
assert_eq "C1: no usage is synthesized for the silent group" 100 "$USED"
check_b1 "$IMSI_C"

IMSI_C2=999000000001004
seed_exec "$IMSI_C2" "set-shrink;1" plan_set_shrink "$TWO_RULES" 100000
peer_run shrink-i2 "$IMSI_C2" "set-shrink;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" \
    --skip-terminate --expect-groups 2
peer_run shrink-u1 "$IMSI_C2" "set-shrink;1" --skip-initial \
    --mscc "1001:1:1000:50" --skip-terminate --expect-groups 1
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_C2")"
assert_eq "C2: omitted service keeps its reservation" 1700 "$RES"
assert_eq "C2: reported service is settled" 50 "$USED"
peer_run shrink-t2 "$IMSI_C2" "set-shrink;1" --skip-initial \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --expect-groups 1
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_C2")"
assert_eq "C2: explicit termination closes every reservation" 0 "$RES"
check_b1 "$IMSI_C2"

echo ""

# ── 8. session-level (No-MSCC) requests ──────────────────────────────
echo ""
echo "== session-level (No-MSCC) requests =="

resv_field() { # session rg si field
    mongosh_q "
        var r = db.ocs_reservations.find({session_id:'$1',
            rating_group:NumberLong('$2'),
            service_identifier:NumberLong('$3')})
            .sort({created_at:-1}).limit(1).toArray();
        print(r.length ? String(r[0]['$4']) : 'missing');
    " | tr -d '\r'
}

usage_used_rg() { # session rg
    mongosh_q "
        var r = db.ocs_usage_records.aggregate([
            {\$match:{session_id:'$1', rating_group:NumberLong('$2')}},
            {\$group:{_id:null,t:{\$sum:'\$total_octets'}}}]).toArray();
        print(r.length ? r[0].t.toString() : '0');
    " | tr -d '\r'
}

GENERIC_RULE='[{rule_id:"generic",apn:"internet",
    rating_group:NumberLong(0),service_identifier:NumberLong(0),
    unit:"octets",quota_per_grant:NumberLong(500),
    validity_time:NumberInt(300),charging_type:"data_volume"}]'

echo ""
echo "== F1: No-MSCC lifecycle on the session-level identity =="
IMSI_N=999000000002001
seed_exec "$IMSI_N" "nomscc;1" plan_nomscc "$GENERIC_RULE" 100000
peer_run nomscc "$IMSI_N" "nomscc;1" --requested 500 --no-mscc \
    --update-used 200 --terminate-used 100
expect_result nomscc I 2001
expect_result nomscc U 2001
expect_result nomscc T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_N")"
assert_eq "F1: session-level usage is charged exactly" 300 "$USED"
assert_eq "F1: session-level reservation retired" 0 "$RES"
assert_eq "F1: session closed" closed "$(session_state 'nomscc;1')"
assert_eq "F1: reservation carries the absent-identity key" \
    "apn:696e7465726e6574|rg:x0|si:x0" \
    "$(resv_field 'nomscc;1' 0 0 service_key)"
assert_eq "F1: no Rating-Group presence flag is invented" false \
    "$(resv_field 'nomscc;1' 0 0 rating_group_present)"
assert_eq "F1: no Service-Identifier presence flag is invented" false \
    "$(resv_field 'nomscc;1' 0 0 service_identifier_present)"
assert_eq "F1: two usage records (U and T)" 2 "$(usage_count 'nomscc;1')"
check_b1 "$IMSI_N"
check_b2 "$IMSI_N"

echo ""
echo "== F2: No-MSCC CCR-U is attributed to the only active reservation =="
IMSI_A=999000000002002
seed_exec "$IMSI_A" "nomscc-att;1" plan_nomscc_att "$TWO_RULES" 100000
peer_run att-i "$IMSI_A" "nomscc-att;1" --requested 1000 \
    --mscc "1001:1:1000:0" --skip-terminate --expect-groups 1
peer_run att-u "$IMSI_A" "nomscc-att;1" --skip-initial --no-mscc-u \
    --update-used 300 --skip-terminate
expect_result att-u U 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_A")"
assert_eq "F2: usage settled against the recorded identity" 300 "$USED"
assert_eq "F2: the same service is re-authorized" 1000 "$RES"
assert_eq "F2: exactly one active reservation remains" 1 \
    "$(active_resv_count 'nomscc-att;1')"
assert_eq "F2: the settled row keeps its real Rating-Group" 1001 \
    "$(resv_field 'nomscc-att;1' 1001 1 rating_group)"
check_b1 "$IMSI_A"

echo ""
echo "== F3: No-MSCC CCR-U on a multi-service session is refused =="
IMSI_M=999000000002003
seed_exec "$IMSI_M" "nomscc-multi;1" plan_nomscc_multi "$TWO_RULES" 100000
peer_run nm-i "$IMSI_M" "nomscc-multi;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate \
    --expect-groups 2
peer_run nm-u "$IMSI_M" "nomscc-multi;1" --skip-initial --no-mscc-u \
    --update-used 100 --skip-terminate --expect-update 5012
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_M")"
assert_eq "F3: refused usage charges nothing" 0 "$USED"
assert_eq "F3: both service reservations remain" 1700 "$RES"
assert_eq "F3: no reservation was closed by the refusal" 2 \
    "$(active_resv_count 'nomscc-multi;1')"
check_b1 "$IMSI_M"

echo ""
echo "== F4: No-MSCC termination releases a multi-service session =="
peer_run nm-t "$IMSI_M" "nomscc-multi;1" --skip-initial --no-mscc-t \
    --terminate-used 0
expect_result nm-t T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_M")"
assert_eq "F4: termination releases every reservation" 0 "$RES"
assert_eq "F4: no active reservation remains" 0 \
    "$(active_resv_count 'nomscc-multi;1')"
assert_eq "F4: termination without usage charges nothing" 0 "$USED"
assert_eq "F4: session closed by the session-level termination" closed \
    "$(session_state 'nomscc-multi;1')"
check_b1 "$IMSI_M"
check_b2 "$IMSI_M"

echo ""
echo "== F5: No-MSCC termination reporting usage on several services is refused =="
IMSI_R=999000000002004
seed_exec "$IMSI_R" "nomscc-refuse;1" plan_nomscc_refuse "$TWO_RULES" 100000
peer_run nr-i "$IMSI_R" "nomscc-refuse;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate \
    --expect-groups 2
peer_run nr-t "$IMSI_R" "nomscc-refuse;1" --skip-initial --no-mscc-t \
    --terminate-used 50 --expect-terminate 5012
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_R")"
assert_eq "F5: unattributable usage is not charged" 0 "$USED"
assert_eq "F5: reservations are untouched by the refusal" 1700 "$RES"
check_b1 "$IMSI_R"
peer_run nr-close "$IMSI_R" "nomscc-refuse;1" --skip-initial \
    --mscc-t "1001:1:0:0" --mscc-t "1002:1:0:0" --terminate-used 0
expect_result nr-close T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_R")"
assert_eq "F5: explicit termination releases both" 0 "$RES"

echo ""
echo "== F6: termination listing one service releases the others =="
IMSI_S=999000000002005
THREE_RULES='[{rule_id:"r1",apn:"internet",rating_group:NumberLong(1001),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(1000),charging_type:"data_volume"},
   {rule_id:"r2",apn:"internet",rating_group:NumberLong(1002),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(700),charging_type:"data_volume"},
   {rule_id:"r3",apn:"internet",rating_group:NumberLong(1003),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(300),charging_type:"data_volume"}]'
seed_exec "$IMSI_S" "nomscc-subset;1" plan_nomscc_subset "$THREE_RULES" 100000
peer_run ns-i "$IMSI_S" "nomscc-subset;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --mscc "1003:1:300:0" \
    --skip-terminate --expect-groups 3
assert_eq "F6: three reservations allocated" 2000 "$(resv_sum 'nomscc-subset;1')"
peer_run ns-t "$IMSI_S" "nomscc-subset;1" --skip-initial \
    --mscc-t "1001:1:0:0" --terminate-used 0
expect_result ns-t T 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_S")"
assert_eq "F6: unlisted services release their quota" 0 "$RES"
assert_eq "F6: no stranded active reservation" 0 \
    "$(active_resv_count 'nomscc-subset;1')"
assert_eq "F6: availability equals the whole balance" 100000 "$AVAIL"
check_b1 "$IMSI_S"
check_b2 "$IMSI_S"

echo ""
echo "== F7: committed CCR-U replays after the session closed =="
IMSI_L=999000000002006
seed_exec "$IMSI_L" "nomscc-late;1" plan_nomscc_late "$TWO_RULES" 100000
peer_run late "$IMSI_L" "nomscc-late;1" --requested 1000 \
    --update-used 200 --terminate-used 100 \
    --replay-update-after-terminate
expect_result late U 2001
expect_result late U-late 2001
assert_eq "F7: the late duplicate is answered from the outcome" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT U-late result=2001')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_L")"
assert_eq "F7: the late duplicate does not charge again" 300 "$USED"
assert_eq "F7: the late duplicate writes no usage record" 2 \
    "$(usage_count 'nomscc-late;1')"
assert_eq "F7: session stays closed" closed "$(session_state 'nomscc-late;1')"
check_b1 "$IMSI_L"


echo ""
echo "== F8: free service authorization basis =="
IMSI_F=999000000002007
FREE_RULE='[{rule_id:"free1",apn:"internet",
    rating_group:NumberLong(1001),service_identifier:NumberLong(1),
    unit:"octets",quota_per_grant:NumberLong(5000),
    validity_time:NumberInt(300),charging_type:"free"}]'
seed_exec "$IMSI_F" "free;1" plan_free "$FREE_RULE" 100000
peer_run free "$IMSI_F" "free;1" --requested 5000 \
    --update-used 200 --terminate-used 100 --expect-groups 1
expect_result free I 2001
assert_eq "F8: free service advertises the rule grant" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=5000 gsu=1')"
assert_eq "F8: free service carries its validity time" 300 \
    "$(mongosh_q "var o=db.ocs_gy_request_outcomes.findOne({session_id:'free;1', cc_request_type:1}); print(o ? o.groups[0].validity_time : 'missing');" | tr -d '\r')"
assert_eq "F8: free service takes no reservation" 0 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'free;1'}))" | tr -d '\r')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_F")"
assert_eq "F8: free usage is never charged" 0 "$USED"
assert_eq "F8: free usage leaves the balance intact" 100000 "$AVAIL"
assert_eq "F8: reported usage is recorded, not charged" 300 \
    "$(usage_used_rg 'free;1' 1001)"
assert_eq "F8: no free usage record is marked charged" 0 \
    "$(mongosh_q "print(db.ocs_usage_records.countDocuments({session_id:'free;1', charged:true}))" | tr -d '\r')"
assert_eq "F8: two usage records (U and T)" 2 "$(usage_count 'free;1')"
assert_eq "F8: session closed" closed "$(session_state 'free;1')"
check_b1 "$IMSI_F"

# Identical retransmission of the committed CCR-I replays the free grant.
peer_run free-replay "$IMSI_F" "free;1" --requested 5000 --skip-terminate \
    --expect-groups 1
assert_eq "F8: free retransmission replays the committed grant" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=5000 gsu=1')"
assert_eq "F8: free replay writes no extra usage record" 2 \
    "$(usage_count 'free;1')"

# A missing tariff must never silently become a free service.
mongosh_q "db.ocs_tariff_plans.deleteMany({plan_id:'plan_free'});" \
    >/dev/null 2>&1
peer_run free-missing "$IMSI_F" "free-missing;1" --requested 500 \
    --expect-initial 5012 --skip-terminate
assert_eq "F8: missing tariff is refused, never free" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "F8: missing tariff creates no reservation" 0 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'free-missing;1'}))" | tr -d '\r')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_F")"
assert_eq "F8: missing tariff charges nothing" 0 "$USED"



# ── 8b. rejected INITIAL must not create a session ──────────────────
echo ""
echo "== F9: refused INITIAL session lifecycle =="

IMSI_RJ=999000000002010
seed_exec "$IMSI_RJ" "reject-i;1" plan_reject "$TWO_RULES" 100000
mongosh_q "db.ocs_tariff_plans.deleteMany({plan_id:'plan_reject'});" >/dev/null 2>&1
peer_run reject-i "$IMSI_RJ" "reject-i;1" --requested 600 \
    --mscc "1001:1:600:0" --expect-initial 5012 --skip-terminate --expect-groups 1
assert_eq "F9: missing tariff is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "F9: refused INITIAL creates no session row" missing \
    "$(session_state 'reject-i;1')"
assert_eq "F9: refused INITIAL creates no reservation" 0 \
    "$(resv_count 'reject-i;1')"
assert_eq "F9: refusal is kept as outcome evidence" 1 \
    "$(mongosh_q "print(db.ocs_gy_request_outcomes.countDocuments({session_id:'reject-i;1'}))" | tr -d '\r')"

# Identical retransmission of the refused request must not accumulate rows.
peer_run reject-i2 "$IMSI_RJ" "reject-i;1" --requested 600 \
    --mscc "1001:1:600:0" --expect-initial 5012 --skip-terminate --expect-groups 1
assert_eq "F9: refused replay is still refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "F9: refused replay creates no session row" missing \
    "$(session_state 'reject-i;1')"
assert_eq "F9: refused replay keeps one outcome" 1 \
    "$(mongosh_q "print(db.ocs_gy_request_outcomes.countDocuments({session_id:'reject-i;1'}))" | tr -d '\r')"

# Inactive subscriber.
IMSI_IN=999000000002011
seed_exec "$IMSI_IN" "inactive;1" plan_inactive "$TWO_RULES" 100000
mongosh_q "db.ocs_subscribers.updateOne({imsi:'$IMSI_IN'},{\$set:{status:'suspended'}});" >/dev/null 2>&1
peer_run inactive "$IMSI_IN" "inactive;1" --requested 600 \
    --mscc "1001:1:600:0" --expect-initial 5012 --skip-terminate --expect-groups 1
assert_eq "F9: inactive subscriber is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "F9: inactive subscriber gets no session" missing "$(session_state 'inactive;1')"

# No available quota: the contract answers an authorized zero grant with FUI,
# not a refusal. The session exists and holds no reservation.
IMSI_Q=999000000002012
seed_exec "$IMSI_Q" "noquota;1" plan_noquota "$TWO_RULES" 0
peer_run noquota "$IMSI_Q" "noquota;1" --requested 600 \
    --mscc "1001:1:600:0" --expect-initial 2001 --skip-terminate --expect-groups 1
assert_eq "F9: exhausted balance answers zero grant with FUI" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=0')"
assert_eq "F9: zero-quota session exists" active "$(session_state 'noquota;1')"
assert_eq "F9: zero-quota session holds no reservation" 0 "$(resv_count 'noquota;1')"

# Intentional zero grant stays a successful, zero-rated session.
IMSI_Z=999000000002013
ZERO_RULES='[{rule_id:"zero",apn:"internet",rating_group:NumberLong(1001),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(0),charging_type:"data_volume"}]'
seed_exec "$IMSI_Z" "zero;1" plan_zero "$ZERO_RULES" 100000
peer_run zero "$IMSI_Z" "zero;1" --requested 500 \
    --mscc "1001:1:500:0" --expect-initial 2001 --skip-terminate --expect-groups 1
assert_eq "F9: intentional zero grant is accepted" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=0')"
assert_eq "F9: zero grant still creates the session" active "$(session_state 'zero;1')"
assert_eq "F9: zero grant creates no reservation" 0 "$(resv_count 'zero;1')"

# A later legitimate INITIAL on a new session works normally.
seed_exec "$IMSI_RJ" "reject-ok;1" plan_reject_ok "$TWO_RULES" 100000
peer_run reject-ok "$IMSI_RJ" "reject-ok;1" --requested 600 \
    --mscc "1001:1:600:0" --expect-initial 2001 --skip-terminate --expect-groups 1
assert_eq "F9: a valid INITIAL after a refusal succeeds" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=2001 granted=1000')"
assert_eq "F9: the valid session is active" active "$(session_state 'reject-ok;1')"
assert_eq "F9: the valid session holds one reservation" 1 "$(active_resv_count 'reject-ok;1')"
# ── 9. changing service sets on the wire ─────────────────────────────
echo ""
echo "== reordered, reintroduced and retransmitted service sets =="

IMSI_O=999000000002101
seed_exec "$IMSI_O" "set-order;1" plan_set_order "$TWO_RULES" 100000
peer_run order-i "$IMSI_O" "set-order;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate \
    --expect-groups 2
peer_run order-u "$IMSI_O" "set-order;1" --skip-initial --update-used 0 \
    --mscc-u "1002:1:700:50" --mscc-u "1001:1:1000:100" \
    --skip-terminate --expect-groups 2
expect_result order-u U 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_O")"
assert_eq "G1: both services settle in canonical order" 150 "$USED"
assert_eq "G1: per-service settlement uses its own units" 100 \
    "$(usage_used_rg 'set-order;1' 1001)"
assert_eq "G1: the reordered service keeps its own usage" 50 \
    "$(usage_used_rg 'set-order;1' 1002)"
assert_eq "G1: both services re-authorized" 1700 "$RES"

echo ""
echo "== G2: omission, retransmission and reintroduction =="
IMSI_T=999000000002102
seed_exec "$IMSI_T" "set-reintro;1" plan_set_reintro "$THREE_RULES" 100000
peer_run ri-i "$IMSI_T" "set-reintro;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --mscc "1003:1:300:0" \
    --skip-terminate --expect-groups 3
peer_run ri-u1 "$IMSI_T" "set-reintro;1" --skip-initial --update-used 0 \
    --mscc-u "1001:1:1000:100" --skip-terminate \
    --expect-groups 1 --duplicate-update
expect_result ri-u1 U 2001
expect_result ri-u1 U-dup 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_T")"
assert_eq "G2: one service settled, duplicate replayed once" 100 "$USED"
assert_eq "G2: omitted services keep their reservations" 2000 "$RES"
assert_eq "G2: duplicate created no extra usage record" 1 \
    "$(usage_count 'set-reintro;1')"
peer_run ri-u2 "$IMSI_T" "set-reintro;1" --skip-initial --start-number 1 \
    --update-used 0 \
    --mscc-u "1001:1:1000:100" --mscc-u "1002:1:700:0" --mscc-u "1003:1:300:0" \
    --skip-terminate --expect-groups 3
expect_result ri-u2 U 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_T")"
assert_eq "G2: reintroduced services settle their own usage" 200 "$USED"
assert_eq "G2: reintroduced service keeps one reservation" 1 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'set-reintro;1', rating_group:NumberLong('1003'), state:'active'}))" | tr -d '\r')"
assert_eq "G2: all three services re-authorized" 2000 "$RES"
check_b1 "$IMSI_T"

echo ""
echo "== G3: conflicting reuse of a committed CCR-U after a set change =="
IMSI_X2=999000000002103
seed_exec "$IMSI_X2" "set-conflict;1" plan_set_conflict "$TWO_RULES" 100000
peer_run sc-i "$IMSI_X2" "set-conflict;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate \
    --expect-groups 2
peer_run sc-u "$IMSI_X2" "set-conflict;1" --skip-initial --update-used 0 \
    --mscc-u "1001:1:1000:100" --skip-terminate --expect-groups 1
expect_result sc-u U 2001
peer_run sc-bad "$IMSI_X2" "set-conflict;1" --skip-initial --update-used 0 \
    --mscc-u "1001:1:1000:999" --skip-terminate --expect-update 5012
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_X2")"
assert_eq "G3: conflicting reuse charges nothing more" 100 "$USED"
assert_eq "G3: conflicting reuse keeps both reservations" 1700 "$RES"

echo ""
echo "== G4: two services followed by three services =="
IMSI_23=999000000002104
seed_exec "$IMSI_23" "set-2to3;1" plan_set_2to3 "$THREE_RULES" 100000
peer_run s23-i "$IMSI_23" "set-2to3;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:700:0" --skip-terminate \
    --expect-groups 2
assert_eq "G4: two services allocated" 1700 "$(resv_sum 'set-2to3;1')"
peer_run s23-u "$IMSI_23" "set-2to3;1" --skip-initial --update-used 0 \
    --mscc-u "1001:1:1000:100" --mscc-u "1002:1:700:50" \
    --mscc-u "1003:1:300:0" --skip-terminate --expect-groups 3
expect_result s23-u U 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_23")"
assert_eq "G4: three services authorized after growth" 2000 "$RES"
assert_eq "G4: only the reported services are charged" 150 "$USED"
assert_eq "G4: the new service owns a reservation" 1 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'set-2to3;1', rating_group:NumberLong('1003'), state:'active'}))" | tr -d '\r')"
assert_eq "G4: three active reservations" 3 \
    "$(active_resv_count 'set-2to3;1')"
check_b1 "$IMSI_23"


# ── 10. Unsigned32 identifier boundaries ─────────────────────────────
echo ""
echo "== Unsigned32 identifier boundaries =="

uint32_case() { # name rg suffix
    local name="$1" rg="$2"
    local imsi="9990000000022$3" sid="u32-$name;1" plan="plan_u32_$3"
    local rules
    rules="[{rule_id:'u32',apn:'internet',rating_group:NumberLong('$rg'),
        service_identifier:NumberLong(1),unit:'octets',
        quota_per_grant:NumberLong(600),validity_time:NumberInt(300),
        charging_type:'data_volume'}]"
    seed_exec "$imsi" "$sid" "$plan" "$rules" 100000
    peer_run "u32-$name" "$imsi" "$sid" --requested 600 \
        --mscc "$rg:1:600:0" --skip-terminate --expect-groups 1
    assert_eq "U32 $name: CCR-I grants the rule quota" 1 \
        "$(echo "$PEER_OUT" | grep -cE '^RESULT I result=2001 granted=600 .*groups=1')"
    assert_eq "U32 $name: identifier is echoed unchanged" 1 \
        "$(echo "$PEER_OUT" | grep -cE "^GROUP idx=0 rg=$rg si=1 result=2001 granted=600 gsu=1")"
    assert_eq "U32 $name: reservation stores the exact value" "$rg" \
        "$(resv_field "$sid" "$rg" 1 rating_group)"
    assert_eq "U32 $name: service key carries the exact value" 1 \
        "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'$sid', service_key:/rg:$rg\|/}))" | tr -d '\r')"
    peer_run "u32-$name-u" "$imsi" "$sid" --skip-initial \
        --mscc "$rg:1:600:100" --skip-terminate --expect-groups 1
    expect_result "u32-$name-u" U 2001
    read -r used res avail total <<<"$(balance "$imsi")"
    assert_eq "U32 $name: reported usage settled" 100 "$used"
    assert_eq "U32 $name: quota re-authorized at the same identity" 600 "$res"
    peer_run "u32-$name-t" "$imsi" "$sid" --skip-initial \
        --mscc-t "$rg:1:0:100" --terminate-used 100
    expect_result "u32-$name-t" T 2001
    read -r used res avail total <<<"$(balance "$imsi")"
    assert_eq "U32 $name: final usage charged exactly" 200 "$used"
    assert_eq "U32 $name: reservation closed" 0 "$res"
    check_b1 "$imsi"
    check_b2 "$imsi"
}

uint32_case int32max_plus_one 2147483648 01
uint32_case uint32max_minus_one 4294967294 02
uint32_case uint32max 4294967295 03

echo ""
echo "== high-bit identifiers cannot collide with low ones =="
IMSI_H=999000000002301
HIGH_RULES='[{rule_id:"low",apn:"internet",rating_group:NumberLong(1),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(300),charging_type:"data_volume"},
   {rule_id:"high",apn:"internet",rating_group:NumberLong(2147483649),service_identifier:NumberLong(1),unit:"octets",quota_per_grant:NumberLong(400),charging_type:"data_volume"}]'
seed_exec "$IMSI_H" "u32-collide;1" plan_u32_collide "$HIGH_RULES" 100000
peer_run u32-collide "$IMSI_H" "u32-collide;1" --requested 700 \
    --mscc "1:1:300:0" --mscc "2147483649:1:400:0" --skip-terminate \
    --expect-groups 2
assert_eq "H1: the low identifier keeps its own grant" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=1 si=1 result=2001 granted=300 gsu=1')"
assert_eq "H1: the high identifier keeps its own grant" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=2147483649 si=1 result=2001 granted=400 gsu=1')"
assert_eq "H1: two distinct service keys, no collision" 2 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'u32-collide;1'}))" | tr -d '\r')"
assert_eq "H1: reserved total equals both grants" 700 "$(resv_sum 'u32-collide;1')"
check_b1 "$IMSI_H"

echo ""
echo "== absent identifiers remain distinct from explicit zero =="
IMSI_AB=999000000002302
seed_exec "$IMSI_AB" "u32-absent;1" plan_u32_absent "$GENERIC_RULE" 100000
peer_run u32-absent "$IMSI_AB" "u32-absent;1" --requested 500 \
    --mscc "x:x:500:0" --skip-terminate --expect-groups 1
expect_result u32-absent I 2001
assert_eq "A1: absent identifiers match the generic rule" 500 \
    "$(resv_sum 'u32-absent;1')"
assert_eq "A1: the key records both identifiers as absent" \
    "apn:696e7465726e6574|rg:x0|si:x0" \
    "$(resv_field 'u32-absent;1' 0 0 service_key)"
peer_run u32-zero "$IMSI_AB" "u32-absent;1" --requested 500 \
    --mscc "0:1:500:0" --expect-initial 5012 --skip-terminate \
    --expect-groups 1
assert_eq "A2: explicit zero Rating-Group is refused" 1 \
    "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
assert_eq "A2: the refusal creates no extra reservation" 1 \
    "$(mongosh_q "print(db.ocs_reservations.countDocuments({session_id:'u32-absent;1'}))" | tr -d '\r')"

echo ""
echo "== invalid configuration never becomes a silent default =="
IMSI_CFG=999000000002303
for pair in "negative:-1:2147483649" "overflow:4294967296:4294967295"; do
    label="$(echo "$pair" | cut -d: -f1)"
    rg_cfg="$(echo "$pair" | cut -d: -f2)"
    rg_req="$(echo "$pair" | cut -d: -f3)"
    seed_exec "$IMSI_CFG" "u32-cfg-$label;1" "plan_cfg_$label" \
        "[{rule_id:'bad',apn:'internet',rating_group:NumberLong($rg_cfg),
           service_identifier:NumberLong(1),unit:'octets',
           quota_per_grant:NumberLong(500),charging_type:'data_volume'}]" \
        100000
    peer_run "u32-cfg-$label" "$IMSI_CFG" "u32-cfg-$label;1" \
        --requested 500 --mscc "$rg_req:1:500:0" \
        --expect-initial 5012 --skip-terminate --expect-groups 1
    assert_eq "C-$label: invalid configuration is refused" 1 \
        "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
    read -r used res avail total <<<"$(balance "$IMSI_CFG")"
    assert_eq "C-$label: refusal mutates nothing" "0 0 100000" "$used $res $avail"
done

# ── 11. historical reservations without service keys ─────────────────
echo ""
echo "== historical reservation compatibility =="

IMSI_HIST=999000000002401
seed_exec "$IMSI_HIST" "hist;1" plan_hist "$TWO_RULES" 100000
mongosh_q "
    db.ocs_sessions.insertOne({session_id:'hist;1', imsi:'$IMSI_HIST',
        apn:'internet', state:'active', interface_type:'gy',
        cc_request_number:NumberInt(0), granted_total:NumberLong(1000),
        used_total:NumberLong(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), started_at:'2026-01-01T00:00:00Z',
        last_update_at:'2026-01-01T00:00:00Z'});
    db.ocs_reservations.insertOne({session_id:'hist;1', imsi:'$IMSI_HIST',
        apn:'internet', charging_type:'data_volume',
        grant_cc_request_type:'INITIAL',
        grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong(1000), used_octets:NumberLong(0),
        released_octets:NumberLong(0), overuse_octets:NumberLong(0),
        granted_octets:NumberLong(1000), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false,
        final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), tariff_rule_id:'r1',
        state:'active', created_at:'2026-01-01T00:00:00Z',
        updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.updateOne({imsi:'$IMSI_HIST'},
        {\$inc:{data_available:NumberLong(-1000),
                data_reserved:NumberLong(1000)}});
" >/dev/null 2>&1
peer_run hist-u "$IMSI_HIST" "hist;1" --skip-initial \
    --mscc "1001:1:1000:300" --skip-terminate --expect-groups 1
expect_result hist-u U 2001
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_HIST")"
assert_eq "H2: usage settled through the legacy exact match" 300 "$USED"
assert_eq "H2: the legacy row was settled by its _id" settled \
    "$(mongosh_q "var r=db.ocs_reservations.find({session_id:'hist;1'}).sort({created_at:1}).limit(1).toArray(); print(r.length ? r[0].state : 'missing');" | tr -d '\r')"
check_b1 "$IMSI_HIST"

IMSI_AMB=999000000002402
seed_exec "$IMSI_AMB" "hist-amb;1" plan_hist_amb "$TWO_RULES" 100000
mongosh_q "
    db.ocs_sessions.insertOne({session_id:'hist-amb;1', imsi:'$IMSI_AMB',
        apn:'internet', state:'active', interface_type:'gy',
        cc_request_number:NumberInt(0), granted_total:NumberLong(1000),
        used_total:NumberLong(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), started_at:'2026-01-01T00:00:00Z',
        last_update_at:'2026-01-01T00:00:00Z'});
    for (var i = 0; i < 2; i++) {
        db.ocs_reservations.insertOne({session_id:'hist-amb;1',
            imsi:'$IMSI_AMB', apn:'internet', charging_type:'data_volume',
            grant_cc_request_type:'INITIAL',
            grant_cc_request_number:NumberInt(i),
            reserved_octets:NumberLong(500), used_octets:NumberLong(0),
            granted_octets:NumberLong(500), result_code:NumberInt(2001),
            validity_time:NumberInt(300), final_unit:false,
            final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
            service_identifier:NumberLong(1), tariff_rule_id:'r1',
            state:'active', created_at:'2026-01-01T00:00:0' + i + 'Z',
            updated_at:'2026-01-01T00:00:0' + i + 'Z'});
    }
    db.ocs_balances.updateOne({imsi:'$IMSI_AMB'},
        {\$inc:{data_available:NumberLong(-1000),
                data_reserved:NumberLong(1000)}});
" >/dev/null 2>&1
peer_run hist-amb "$IMSI_AMB" "hist-amb;1" --skip-initial \
    --mscc "1001:1:1000:300" --skip-terminate --expect-update 5012 \
    --expect-groups 1
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_AMB")"
assert_eq "H3: ambiguous legacy history is not charged" 0 "$USED"
assert_eq "H3: ambiguous legacy reservations are untouched" 1000 "$RES"
check_b1 "$IMSI_AMB"

echo ""
echo "== H4: request committed before whole-request outcomes existed =="
IMSI_LR=999000000002403
seed_exec "$IMSI_LR" "hist-replay;1" plan_hist_replay "$TWO_RULES" 100000
mongosh_q "
    db.ocs_sessions.insertOne({session_id:'hist-replay;1', imsi:'$IMSI_LR',
        apn:'internet', state:'active', interface_type:'gy',
        cc_request_number:NumberInt(0), granted_total:NumberLong(1000),
        used_total:NumberLong(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), started_at:'2026-01-01T00:00:00Z',
        last_update_at:'2026-01-01T00:00:00Z'});
    db.ocs_reservations.insertOne({session_id:'hist-replay;1',
        imsi:'$IMSI_LR', apn:'internet', charging_type:'data_volume',
        service_key:'apn:696e7465726e6574|rg:1001|si:1',
        grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong(1000), used_octets:NumberLong(0),
        granted_octets:NumberLong(1000), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false,
        final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), rating_group_present:true,
        service_identifier_present:true, tariff_rule_id:'r1',
        state:'active', created_at:'2026-01-01T00:00:00Z',
        updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.updateOne({imsi:'$IMSI_LR'},
        {\$inc:{data_available:NumberLong(-1000),
                data_reserved:NumberLong(1000)}});
    db.ocs_usage_records.insertOne({session_id:'hist-replay;1',
        imsi:'$IMSI_LR', apn:'internet', cc_request_type:'UPDATE',
        cc_request_number:NumberInt(0), total_octets:NumberLong(100),
        charging_type:'data_volume', charged:true,
        rating_group:NumberLong(1001), service_identifier:NumberLong(1),
        created_at:'2026-01-01T00:00:00Z'});
" >/dev/null 2>&1
peer_run hist-replay "$IMSI_LR" "hist-replay;1" --skip-initial \
    --mscc "1001:1:1000:100" --skip-terminate --expect-update 5012
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_LR")"
assert_eq "H4: re-execution of a legacy-committed CCR-U is refused" 0 "$USED"
assert_eq "H4: the refusal keeps the reservation intact" 1000 "$RES"
assert_eq "H4: the refusal writes no new usage record" 1 \
    "$(usage_count 'hist-replay;1')"
check_b1 "$IMSI_LR"


echo ""
echo "diameter gy: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
