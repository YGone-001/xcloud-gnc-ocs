#!/bin/bash
# test-chf-foundation.sh — isolated Nchf_ConvergedCharging foundation.
#
# Exercises the real HTTP/2 SBI listener with encoded ChargingDataRequest
# bodies against a disposable MongoDB and a private ocsd. Verifies:
#   * Create/Update/Release financial effects through the OCS engine
#   * durable Create reference and retransmission replay (no double debit)
#   * payload conflict, stale sequence, released resource
#   * request validation, media type, method, size limit, unknown resource
#   * no granted unit without a durable reservation
#
# Requires OCS_TEST_CHF=1 so the runner generates an isolated CHF listener.
set -uo pipefail

if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API="/nchf-convergedcharging/v3/chargingdata"
IMSI="999000000005500"
NF_NAME="11111111-2222-4333-8444-555555555555"
TS="2026-12-14T00:00:00Z"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=chf-foundation::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

TMP="$(mktemp -d "${TMPDIR:-/tmp}/chf-test-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
CODE=""
LOCATION=""

seed() {
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'chf_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'chf_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'chf_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'chf1', apn:'internet', rating_group:NumberInt(1001),
          unit:'octets', quota_per_grant:NumberLong('1000'),
          validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

balance() {
    m "const b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print([b.data_used,b.data_reserved,b.data_available].join(' '));"
}

# body <seq> <used> <requested> [options]
# options: no-used, time-only, dup-rg, huge, no-units
body() {
    python3 - "$IMSI" "$NF_NAME" "$1" "$2" "$3" "${4:-}" <<'PY' > "$TMP/body.json"
import json, sys
imsi, nf, seq, used, requested, opt = sys.argv[1:7]
units = []
if opt == "no-units":
    pass
elif opt == "dup-rg":
    units = [{"ratingGroup": 1001, "requestedUnit": {"totalVolume": 100}},
             {"ratingGroup": 1001, "requestedUnit": {"totalVolume": 100}}]
else:
    unit = {"ratingGroup": 1001}
    if opt != "no-used":
        if opt == "time-only":
            unit["usedUnitContainer"] = [{"time": 60}]
        else:
            unit["usedUnitContainer"] = [
                {"totalVolume": int(used), "localSequenceNumber": 1}]
    if opt != "huge":
        unit["requestedUnit"] = {"totalVolume": int(requested)}
    else:
        unit["requestedUnit"] = {"totalVolume": 9007199254740993}
    units = [unit]
doc = {
    "invocationTimeStamp": "TIMESTAMP",
    "invocationSequenceNumber": int(seq),
    "subscriberIdentifier": "imsi-" + imsi,
    "nfConsumerIdentification": {
        "nFName": nf, "nodeFunctionality": "SMF"},
    "multipleUnitUsage": units,
    "pDUSessionChargingInformation": {
        "chargingId": 424242,
        "pduSessionInformation": {
            "pduSessionID": 7,
            "dnnId": "internet",
            "networkSlicingInfo": {"sNSSAI": {"sst": 1, "sd": "000001"}}}},
}
doc["invocationTimeStamp"] = "TIMESTAMP"
print(json.dumps(doc))
PY
    sed -i "s/TIMESTAMP/$TS/" "$TMP/body.json"
}

post() { # path file
    CODE="$(curl -sS --http2-prior-knowledge -m 10 -o "$TMP/out.json" \
        -D "$TMP/headers.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST \
        --data-binary @"$2" "$BASE$1")"
    LOCATION="$(awk 'tolower($1)=="location:" {print $2}' "$TMP/headers.txt" | tr -d '\r')"
}

post_raw() { # path raw data [content-type]
    CODE="$(curl -sS --http2-prior-knowledge -m 10 -o "$TMP/out.json" \
        -w '%{http_code}' -H "Content-Type: ${3:-application/json}" -X POST \
        --data-binary "$2" "$BASE$1")"
}

jget() { python3 -c "
import json,sys
try:
    d=json.load(open('$TMP/out.json'))
except Exception:
    print('PARSE_ERROR'); sys.exit(0)
cur=d
for p in sys.argv[1].split('.'):
    if isinstance(cur,list):
        cur=cur[int(p)]
    else:
        cur=cur.get(p)
    if cur is None:
        print('MISSING'); sys.exit(0)
print(cur)
" "$1"; }

info() { curl -sS -m 5 "$OCS_TEST_OCS_HTTP/chf-info"; }
jinfo() { python3 -c "
import json,sys
d=json.load(sys.stdin)['chf_info']
cur=d
for p in sys.argv[1].split('.'):
    if isinstance(cur,list):
        cur=cur[int(p)]
    else:
        cur=cur.get(p) if isinstance(cur,dict) else None
    if cur is None:
        print('MISSING'); sys.exit(0)
print(cur)
" "$1"; }

seed

# ── configuration / listener identity ───────────────────────────────
eq "$(info | jinfo enabled)" "True" "chf-info reports the service enabled"
eq "$(info | jinfo started)" "True" "chf-info reports the listener started"
eq "$(info | jinfo apiVersionInUri)" "v3" "Nchf API version is v3"
eq "$(info | jinfo nfProfile.nfType)" "CHF" "NF profile advertises CHF"
eq "$(info | jinfo nfProfile.nfServices.0.serviceName)" \
   "nchf-convergedcharging" "NF profile advertises the Nchf service"

# ── create ──────────────────────────────────────────────────────────
body 0 0 1000
post "$API" "$TMP/body.json"
eq "$CODE" "201" "Create accepted"
case "$LOCATION" in
    "$API"/*) pass "Create returns a Location for the new resource" ;;
    *) fail "Create Location header (got '$LOCATION')" ;;
esac
REF="${LOCATION##*/}"
eq "$(jget multipleUnitInformation.0.resultCode)" "2001" "Create unit result 2001"
eq "$(jget multipleUnitInformation.0.grantedUnit.totalVolume)" "1000" \
   "Create grants the resolved quota"
eq "$(balance)" "0 1000 9000" "Create reserves quota once"

# same body: durable replay, same reference, no second reservation
post "$API" "$TMP/body.json"
eq "$CODE" "201" "Create retransmission replays"
eq "${LOCATION##*/}" "$REF" "Create retransmission returns the same reference"
eq "$(balance)" "0 1000 9000" "Create retransmission does not reserve again"

# same identity, different requested volume: conflict, no financial effect
body 0 0 2000
post "$API" "$TMP/body.json"
eq "$CODE" "400" "Create payload conflict refused"
eq "$(jget cause)" "REQUEST_IDENTITY_CONFLICT" "Create conflict cause"
eq "$(balance)" "0 1000 9000" "Create conflict leaves balances untouched"

# ── update ──────────────────────────────────────────────────────────
body 1 400 1000
post "$API/$REF" "$TMP/body.json"
eq "$CODE" "200" "Update accepted"
eq "$(jget multipleUnitInformation.0.resultCode)" "2001" "Update unit result 2001"
eq "$(jget multipleUnitInformation.0.grantedUnit.totalVolume)" "1000" \
   "Update grants a fresh quota"
eq "$(balance)" "400 1000 8600" "Update settles 400 and reserves 1000"

post "$API/$REF" "$TMP/body.json"
eq "$CODE" "200" "Update retransmission replays"
eq "$(balance)" "400 1000 8600" "Update retransmission does not debit again"

# stale invocation (older number, different payload) must not settle
body 0 500 1000
post "$API/$REF" "$TMP/body.json"
eq "$CODE" "400" "Stale invocation refused"
eq "$(jget cause)" "STALE_INVOCATION_SEQUENCE_NUMBER" "Stale sequence cause"
eq "$(balance)" "400 1000 8600" "Stale invocation has no financial effect"

# ── release ─────────────────────────────────────────────────────────
body 2 0 0
post "$API/$REF/release" "$TMP/body.json"
eq "$CODE" "204" "Release accepted"
eq "$(balance)" "400 0 9600" "Release returns the unused reservation"
eq "$(m "print(db.ocs_sessions.findOne({session_id:'chf-$REF'}).state)")" \
   "closed" "Release closes the charging session"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'chf-$REF',state:'active'}))")" \
   "0" "Release leaves no active reservation"

post "$API/$REF/release" "$TMP/body.json"
eq "$CODE" "204" "Release retransmission replays"
eq "$(balance)" "400 0 9600" "Release retransmission has no financial effect"

body 3 0 0
post "$API/$REF/release" "$TMP/body.json"
eq "$CODE" "410" "New Release on a released resource refused"
eq "$(jget cause)" "CHARGING_DATA_RESOURCE_RELEASED" "Released resource cause"

body 4 0 1000
post "$API/$REF" "$TMP/body.json"
eq "$CODE" "410" "Update on a released resource refused"
eq "$(balance)" "400 0 9600" "Released resource keeps its last accounting"

# ── validation and transport ────────────────────────────────────────
post_raw "$API" '{"broken":'
eq "$CODE" "400" "Malformed JSON refused"
eq "$(jget cause)" "INVALID_JSON" "Malformed JSON cause"

body 0 0 1000 no-units
post "$API" "$TMP/body.json"
eq "$CODE" "400" "Missing multipleUnitUsage refused"
eq "$(jget cause)" "MULTIPLE_UNIT_USAGE_REQUIRED" "Missing units cause"

body 0 0 1000 dup-rg
post "$API" "$TMP/body.json"
eq "$CODE" "400" "Duplicate rating group refused"
eq "$(jget cause)" "DUPLICATE_RATING_GROUP" "Duplicate rating group cause"

body 0 60 0 time-only
post "$API" "$TMP/body.json"
eq "$CODE" "400" "Time-only unit refused as unsupported"
eq "$(jget cause)" "TIME_OR_SERVICE_UNIT_NOT_SUPPORTED" "Time-only cause"

body 0 0 0 huge
post "$API" "$TMP/body.json"
eq "$CODE" "400" "Volume beyond exact integer range refused"

post_raw "$API" '{}' 'text/plain'
eq "$CODE" "415" "Non-JSON media type refused"

CODE="$(curl -sS --http2-prior-knowledge -m 10 -o /dev/null -w '%{http_code}' \
    -X GET "$BASE$API")"
eq "$CODE" "405" "Non-POST method refused"

CODE="$(curl -sS --http2-prior-knowledge -m 10 -o /dev/null -w '%{http_code}' \
    "$BASE/nchf-convergedcharging/v3/unknown")"
eq "$CODE" "404" "Unknown resource refused"

python3 -c "print('{\"pad\":\"' + 'a'*70000 + '\"}')" > "$TMP/big.json"
post_raw "$API" "@$TMP/big.json"
eq "$CODE" "413" "Oversized request refused"

# unknown subscriber: no session, no balance movement
body 0 0 1000
python3 - "$TMP/body.json" "$TMP/unknown.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
d["subscriberIdentifier"]="imsi-999000000005599"
json.dump(d,open(sys.argv[2],"w"))
PY
post "$API" "$TMP/unknown.json"
eq "$CODE" "404" "Unknown subscriber refused"

CODE="$(curl -sS --http2-prior-knowledge -m 10 -o /dev/null -w '%{http_code}' \
    -H 'Content-Type: application/json' -X POST --data-binary @"$TMP/body.json" \
    "$BASE$API/0123456789abcdef0123456789abcdef")"
eq "$CODE" "404" "Unknown ChargingDataRef refused"
eq "$(balance)" "400 0 9600" "Unknown subscriber creates no balance movement"

# ── invariant ───────────────────────────────────────────────────────
eq "$(m "const b=db.ocs_balances.findOne({imsi:'$IMSI'});
      print(Number(b.data_used) + Number(b.data_reserved) +
            Number(b.data_available) == Number(b.data_total));")" \
   "true" "Balance invariant holds after every path"

echo
echo "chf-foundation: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0