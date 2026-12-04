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

ROOT="$(cd "$HERE/../../.." && pwd)"
PEER="$(printenv OCS_DIAMETER_PEER_BIN || true)"
[ -n "$PEER" ] || PEER="$ROOT/build/src/ocs/ocs-diameter-peer"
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
    [ "$rc" = "0" ] && pass "$name: peer exited 0" \
                    || fail "$name: peer exit $rc"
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
    --terminate-used 300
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

seed_multi() { # imsi session plan
    seed "$1" "$2" "$3" 100000000 1000
}

assert_refused() { # name answer-groups
    local name="$1" want_groups="$2"
    assert_eq "$name: request-level 5012" 1 \
        "$(echo "$PEER_OUT" | grep -c '^RESULT I result=5012 ')"
    assert_eq "$name: $want_groups answer groups" 1 \
        "$(echo "$PEER_OUT" | grep -c "groups=$want_groups\$")"
    assert_eq "$name: every group refuses quota" "$want_groups" \
        "$(echo "$PEER_OUT" | grep -c '^GROUP .*granted=0 gsu=0')"
}

IMSI_M=999000000000992
seed_multi "$IMSI_M" "multi-2;1" plan_multi_2
peer_run multi-2 "$IMSI_M" "multi-2;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-2 2
assert_eq "M1: group order and identity echoed" 2 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[01] rg=(1001|1002) si=1 result=5012')"
assert_eq "M1: each group has its own rating decision" 2 \
    "$(grep -c "service group rating: imsi=$IMSI_M order=[01]" \
        "$OCS_TEST_WORKDIR/ocs.log" 2>/dev/null || true)"
assert_eq "M1: no reservation created" 0 "$(reservations_of 'multi-2;1')"
assert_eq "M1: no usage recorded" 0 "$(usage_count 'multi-2;1')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_M")"
assert_eq "M1: balance untouched" "0 0 100000000" "$USED $RES $AVAIL"

seed_multi "$IMSI_M" "multi-3;1" plan_multi_3
peer_run multi-3 "$IMSI_M" "multi-3;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:1000:0" --mscc "1003:1:1000:0" \
    --expect-initial 5012 --expect-groups 3 --skip-terminate
assert_refused multi-3 3
assert_eq "M2: three groups decoded in order" 3 \
    "$(echo "$PEER_OUT" | grep -cE '^GROUP idx=[0-2] rg=100[123] si=1')"

seed_multi "$IMSI_M" "multi-same-rg;1" plan_multi_same_rg
peer_run multi-same-rg "$IMSI_M" "multi-same-rg;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1001:2:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-same-rg 2
assert_eq "M3: same RG with different SI is decoded as two groups" 1 \
    "$(echo "$PEER_OUT" | grep -c '^GROUP idx=1 rg=1001 si=2 result=5012')"

seed_multi "$IMSI_M" "multi-order;1" plan_multi_order
peer_run multi-order "$IMSI_M" "multi-order;1" --requested 1000 \
    --mscc "1002:1:1000:0" --mscc "1001:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-order 2
assert_eq "M4: first answer group follows the request order" 1 \
    "$(echo "$PEER_OUT" | grep -c '^GROUP idx=0 rg=1002 si=1')"

seed_multi "$IMSI_M" "multi-dup;1" plan_multi_dup
peer_run multi-dup "$IMSI_M" "multi-dup;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1001:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-dup 2
assert_eq "M5: duplicate identity is refused" 0 "$(reservations_of 'multi-dup;1')"

seed_multi "$IMSI_M" "multi-conflict;1" plan_multi_conflict
peer_run multi-conflict "$IMSI_M" "multi-conflict;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1001:1:2000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-conflict 2
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_M")"
assert_eq "M6: conflicting duplicate units leave the balance untouched" \
    "0 0 100000000" "$USED $RES $AVAIL"

seed_multi "$IMSI_M" "multi-noag;1" plan_multi_noag
peer_run multi-noag "$IMSI_M" "multi-noag;1" --requested 1000 \
    --mscc "x:1:1000:0" --mscc "1002:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-noag 2
assert_eq "M7: missing Rating-Group is decoded, not invented" 1 \
    "$(echo "$PEER_OUT" | grep -c '^GROUP idx=0 rg=-1 si=1 result=5012')"

seed_multi "$IMSI_M" "multi-zero;1" plan_multi_zero
peer_run multi-zero "$IMSI_M" "multi-zero;1" --requested 1000 \
    --mscc "0:1:1000:0" --mscc "1002:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-zero 2

seed_multi "$IMSI_M" "multi-uint;1" plan_multi_uint
peer_run multi-uint "$IMSI_M" "multi-uint;1" --requested 1000 \
    --mscc "4294967295:1:1000:0" --mscc "1002:1:1000:0" \
    --expect-initial 5012 --expect-groups 2 --skip-terminate
assert_refused multi-uint 2
assert_eq "M9: UINT32_MAX is echoed without truncation" 1 \
    "$(echo "$PEER_OUT" | grep -c '^GROUP idx=0 rg=4294967295 si=1')"

seed_multi "$IMSI_M" "multi-many;1" plan_multi_many
peer_run multi-many "$IMSI_M" "multi-many;1" --requested 1000 \
    --mscc "1001:1:1000:0" --mscc "1002:1:1000:0" --mscc "1003:1:1000:0" \
    --mscc "1004:1:1000:0" --mscc "1005:1:1000:0" --mscc "1006:1:1000:0" \
    --mscc "1007:1:1000:0" --mscc "1008:1:1000:0" --mscc "1009:1:1000:0" \
    --expect-initial 5012 --expect-groups 8 --skip-terminate
assert_refused multi-many 8
assert_eq "M10: excessive group count creates no reservation" 0 \
    "$(reservations_of 'multi-many;1')"

# A single group still follows the accepted single-service path.
seed_multi "$IMSI_M" "multi-single;1" plan_multi_single
peer_run multi-single "$IMSI_M" "multi-single;1" --requested 1000 \
    --mscc "1001:1:1000:0" --expect-groups 1
assert_eq "M11: one group keeps the single-service grant" 1 \
    "$(echo "$PEER_OUT" | grep -cE '^RESULT I result=2001 granted=1000 .*groups=1')"
assert_eq "M11: the session closes through the single-service path" closed \
    "$(session_state 'multi-single;1')"
read -r USED RES AVAIL TOTAL <<<"$(balance "$IMSI_M")"
assert_eq "M11: zero usage leaves the balance intact" "0 0 100000000" \
    "$USED $RES $AVAIL"
check_b1 "$IMSI_M"

echo ""
echo "diameter gy: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
