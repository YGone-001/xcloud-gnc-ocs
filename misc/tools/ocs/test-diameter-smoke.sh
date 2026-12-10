#!/bin/bash
# test-diameter-smoke.sh — encoded Diameter smoke for Fast CI.
#
# Gy: real CCR-I/U/T with grant, settlement, termination and retransmission.
# Ro voice: CCR-I/U/T with CC-Time authorisation and settlement.
# Ro SMS: CCR-E event charging with a replayed request number.
#
# This is a selection, not a matrix: the complete Gy matrix stays in
# test-diameter-gy.sh (Full CI). Everything here runs through the production
# handlers via the synthetic peer and the disposable isolated environment.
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
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="$(printenv OCS_DIAMETER_PEER_BIN || true)"
[ -n "$PEER" ] || PEER="$BUILD_DIR/src/ocs/ocs-diameter-peer"
URI="$OCS_TEST_MONGODB_URI"
CASEDIR="$OCS_TEST_WORKDIR/diameter-smoke"
mkdir -p "$CASEDIR"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf "::error title=diameter-smoke::%s\n" "$(printf "%s" "$1" | tr "\n" " ")"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }

[ -x "$PEER" ] || { echo "ABORT: peer binary missing: $PEER" >&2; exit 2; }

mongosh_q() { mongosh "$URI" --quiet --eval "$1" | tr -d "\r"; }

peer_run() { # name imsi sid [peer args...]
    local name="$1" imsi="$2" sid="$3"
    shift 3
    PEER_OUT="$(timeout 120 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$imsi" --apn internet --session "$sid" "$@" 2>&1)"
    PEER_RC=$?
    if [ "$PEER_RC" = 0 ]; then
        pass "$name: peer lifecycle completed"
    else
        fail "$name: peer exit $PEER_RC"
        printf "%s\n" "$PEER_OUT" | sed "s/^/    /" >&2
    fi
}

peer_granted() { # step -> granted units from the RESULT line
    printf "%s\n" "$PEER_OUT" | awk -v s="$1" '$1=="RESULT" && $2==s {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}'
}

balance_field() { # imsi field -> exact integer
    mongosh_q "var b = db.ocs_balances.findOne({imsi:'$1'});
               print(b ? b.$2.toString() : 'missing');"
}
count_docs() { # collection filter-expression
    mongosh_q "print(db.$1.countDocuments($2));"
}
usage_field() { # session type field
    mongosh_q "var u = db.ocs_usage_records.findOne({session_id:'$1',cc_request_type:'$2'});
               print(u && u.$3 !== undefined ? u.$3.toString() : 'missing');"
}

seed_gy() { # imsi sid plan total grant
    mongosh_q "
        db.ocs_subscribers.deleteMany({imsi:'$1'});
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_sessions.deleteMany({session_id:'$2'});
        db.ocs_reservations.deleteMany({session_id:'$2'});
        db.ocs_usage_records.deleteMany({session_id:'$2'});
        db.ocs_tariff_plans.deleteMany({plan_id:'$3'});
        db.ocs_subscribers.insertOne({imsi:'$1', msisdn:'999000000000',
            status:'active', plan_id:'$3'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong('$4'), data_used:NumberLong(0),
            data_reserved:NumberLong(0), data_available:NumberLong('$4'),
            voice_total:NumberLong(3600), voice_used:NumberLong(0),
            voice_reserved:NumberLong(0), voice_available:NumberLong(3600),
            sms_total:NumberLong(100), sms_used:NumberLong(0),
            sms_available:NumberLong(100), version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'$3',
            quota_per_grant:NumberLong('$5'), validity_time:NumberInt(300),
            rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('$5'), validity_time:NumberInt(300),
                charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

seed_ims() { # imsi plan charging_type unit
    mongosh_q "
        db.ocs_subscribers.deleteMany({imsi:'$1'});
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_sessions.deleteMany({imsi:'$1'});
        db.ocs_reservations.deleteMany({imsi:'$1'});
        db.ocs_usage_records.deleteMany({imsi:'$1'});
        db.ocs_charging_operations.deleteMany({imsi:'$1'});
        db.ocs_tariff_plans.deleteMany({plan_id:'$2'});
        db.ocs_subscribers.insertOne({imsi:'$1', msisdn:'999000000000',
            status:'active', plan_id:'$2'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong(0), data_used:NumberLong(0),
            data_reserved:NumberLong(0), data_available:NumberLong(0),
            voice_total:NumberLong(3600), voice_used:NumberLong(0),
            voice_reserved:NumberLong(0), voice_available:NumberLong(3600),
            sms_total:NumberLong(100), sms_used:NumberLong(0),
            sms_available:NumberLong(100), version:NumberInt(1)});
        db.ocs_tariff_plans.insertOne({plan_id:'$2',
            quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
            rules:[{rule_id:'ims1', apn:'ims', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'$4',
                quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
                charging_type:'$3'}]});
    " >/dev/null 2>&1
}

echo ""
echo "== S1: encoded Gy grant, settlement and termination =="
seed_gy 999000000000961 "smoke-gy;1" plan_smoke_gy 100000000 1000
peer_run gy 999000000000961 "smoke-gy;1" --requested 1000 \
    --update-used 600 --terminate-used 200
eq "$(peer_granted I)" "1000" "S1: CCA-I grants the requested octets"
eq "$(balance_field 999000000000961 data_used)" "800" "S1: settlement charges 600+200"
eq "$(balance_field 999000000000961 data_reserved)" "0" "S1: termination releases the reservation"
eq "$(balance_field 999000000000961 data_available)" "99999200" "S1: available reflects the debit"
eq "$(count_docs ocs_usage_records "{session_id:'smoke-gy;1'}")" "2" "S1: one usage record per update"
eq "$(mongosh_q "var s = db.ocs_sessions.findOne({session_id:'smoke-gy;1'}); print(s.state)")" \
    "closed" "S1: session closed"

echo ""
echo "== S2: retransmission replays without a second debit =="
seed_gy 999000000000962 "smoke-replay;1" plan_smoke_replay 100000000 1000
peer_run replay 999000000000962 "smoke-replay;1" --requested 1000 \
    --update-used 500 --terminate-used 100 --duplicate-update --duplicate-terminate
eq "$(balance_field 999000000000962 data_used)" "600" "S2: duplicate CCR-U and CCR-T do not debit twice"
eq "$(count_docs ocs_usage_records "{session_id:'smoke-replay;1'}")" "2" "S2: duplicates add no usage records"
# A CCR-U without Requested-Service-Unit still grants the plan quota, so the
# lifecycle legitimately writes one reservation for the INITIAL and one for the
# UPDATE. The retransmissions must not add a third.
eq "$(count_docs ocs_gy_allocations "{session_id:'smoke-replay;1'}")" "2" \
    "S2: only the INITIAL and UPDATE grants allocated"
eq "$(count_docs ocs_reservations "{session_id:'smoke-replay;1',state:'settled'}")" "2" \
    "S2: both grants settled, none left active"

echo ""
echo "== S3: rejected authorisation leaves no financial trace =="
mongosh_q "
    db.ocs_subscribers.deleteMany({imsi:'999000000000963'});
    db.ocs_balances.deleteMany({imsi:'999000000000963'});
    db.ocs_sessions.deleteMany({session_id:'smoke-refuse;1'});
    db.ocs_reservations.deleteMany({session_id:'smoke-refuse;1'});
    db.ocs_tariff_plans.deleteMany({plan_id:'plan_smoke_refuse'});
    db.ocs_subscribers.insertOne({imsi:'999000000000963',
        msisdn:'999000000000', status:'active', plan_id:'plan_smoke_refuse'});
    db.ocs_balances.insertOne({imsi:'999000000000963',
        data_total:NumberLong(1000), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(1000),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'plan_smoke_refuse',
        quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
        rules:[{rule_id:'r1', apn:'other', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'octets',
            quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
            charging_type:'data_volume'}]});
" >/dev/null 2>&1
peer_run refuse 999000000000963 "smoke-refuse;1" --requested 1000 --expect-initial 5012
eq "$(balance_field 999000000000963 data_available)" "1000" "S3: refused request does not touch the balance"
eq "$(balance_field 999000000000963 data_reserved)" "0" "S3: refused request reserves nothing"
eq "$(count_docs ocs_reservations "{session_id:'smoke-refuse;1'}")" "0" "S3: refused request creates no reservation"

echo ""
echo "== S4: Ro voice authorisation and settlement =="
seed_ims 999000000000964 plan_smoke_voice voice_time seconds
peer_run voice 999000000000964 "smoke-voice;1" --service-context 32260@3gpp.org \
    --unit time --requested 60 --update-used 30 --terminate-used 10
eq "$(peer_granted I)" "60" "S4: CCA-I grants the requested talk time"
eq "$(balance_field 999000000000964 voice_used)" "40" "S4: voice usage settled 30+10"
eq "$(balance_field 999000000000964 voice_reserved)" "0" "S4: voice reservation released"
eq "$(balance_field 999000000000964 voice_available)" "3560" "S4: voice availability reflects the charge"
eq "$(mongosh_q "var s = db.ocs_sessions.findOne({session_id:'smoke-voice;1'}); print(s.state)")" \
    "closed" "S4: voice session closed"
eq "$(usage_field 'smoke-voice;1' UPDATE charged)" "true" \
    "S4: settled UPDATE is marked charged"
eq "$(usage_field 'smoke-voice;1' UPDATE granted_seconds)" "60" \
    "S4: UPDATE records its new grant"
eq "$(usage_field 'smoke-voice;1' UPDATE settled_reservation_seconds)" "60" \
    "S4: UPDATE records the reservation it settled"
eq "$(usage_field 'smoke-voice;1' UPDATE released_seconds)" "0" \
    "S4: UPDATE does not claim a balance release"
eq "$(usage_field 'smoke-voice;1' UPDATE overuse_seconds)" "0" \
    "S4: UPDATE usage is inside the reservation"
eq "$(usage_field 'smoke-voice;1' TERMINATION charged)" "true" \
    "S4: charged TERMINATION is marked charged"
eq "$(usage_field 'smoke-voice;1' TERMINATION granted_seconds)" "0" \
    "S4: TERMINATION records no new grant"
eq "$(usage_field 'smoke-voice;1' TERMINATION settled_reservation_seconds)" "60" \
    "S4: TERMINATION records the settled reservation"
eq "$(usage_field 'smoke-voice;1' TERMINATION released_seconds)" "50" \
    "S4: TERMINATION records the released remainder"

echo ""
echo "== S4b: zero-used voice termination =="
seed_ims 999000000000964 plan_smoke_voice voice_time seconds
peer_run voice-zero 999000000000964 "smoke-voice-zero;1" \
    --service-context 32260@3gpp.org --unit time --requested 60 --terminate-used 0
eq "$(balance_field 999000000000964 voice_used)" "0" "S4b: zero-used call charges nothing"
eq "$(usage_field 'smoke-voice-zero;1' TERMINATION charged)" "false" \
    "S4b: zero-used termination is not marked charged"
eq "$(usage_field 'smoke-voice-zero;1' TERMINATION settled_reservation_seconds)" "60" \
    "S4b: zero-used termination records the reservation"
eq "$(usage_field 'smoke-voice-zero;1' TERMINATION released_seconds)" "60" \
    "S4b: zero-used termination releases the full grant"

echo ""
echo "== S4c: overage settlement (60 granted, 62 used) =="
seed_ims 999000000000964 plan_smoke_voice voice_time seconds
peer_run voice-over 999000000000964 "smoke-voice-over;1" \
    --service-context 32260@3gpp.org --unit time --requested 60 \
    --update-used 62 --terminate-used 0
eq "$(balance_field 999000000000964 voice_used)" "62" "S4c: overage is debited exactly once"
eq "$(usage_field 'smoke-voice-over;1' UPDATE charged)" "true" \
    "S4c: overage UPDATE is marked charged"
eq "$(usage_field 'smoke-voice-over;1' UPDATE overuse_seconds)" "2" \
    "S4c: overage above the grant is recorded"
eq "$(usage_field 'smoke-voice-over;1' TERMINATION charged)" "false" \
    "S4c: zero-used termination is not charged"

echo ""
echo "== S5: Ro SMS event charging and replay safety =="
seed_ims 999000000000965 plan_smoke_sms sms_event events
peer_run sms 999000000000965 "smoke-sms;1" --service-context 32260@3gpp.org \
    --event --duplicate-event --rating-group 1001 --service-identifier 1
eq "$(balance_field 999000000000965 sms_used)" "1" "S5: one SMS event debited once"
eq "$(balance_field 999000000000965 sms_available)" "99" "S5: availability decreased by one event"
eq "$(count_docs ocs_usage_records "{session_id:'smoke-sms;1'}")" "1" "S5: replay writes no second usage record"

echo ""
echo "== S5b: two legitimate SMS events are independent =="
seed_ims 999000000000965 plan_smoke_sms sms_event events
peer_run sms-a 999000000000965 "smoke-sms-a;1" --service-context 32260@3gpp.org \
    --event --rating-group 1001 --service-identifier 1
peer_run sms-b 999000000000965 "smoke-sms-b;1" --service-context 32260@3gpp.org \
    --event --rating-group 1001 --service-identifier 1
eq "$(balance_field 999000000000965 sms_used)" "2" \
    "S5b: two distinct Session-Ids consume two units"
eq "$(count_docs ocs_usage_records "{imsi:'999000000000965',charging_type:'sms_event'}")" "2" \
    "S5b: two legitimate events keep two Usage rows"

echo ""
echo "diameter smoke: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
