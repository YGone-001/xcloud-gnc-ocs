#!/bin/bash
# test-chf-crash-recovery.sh — real daemon crash inside an Nchf Create.
#
# The isolated daemon is started with OCS_TEST_FAULT_POINT=after-service-grant;
# the HTTP/2 Create reaches the grant boundary, the daemon exits without a
# shutdown path, the test inspects the durable state, starts a fresh daemon on
# the same disposable database, retransmits the same Create and releases the
# session. The financial effect must happen exactly once.
#
# Invoked as:
#   OCS_TEST_CHF=1 OCS_TEST_FAULT_POINT=after-service-grant \
#   OCS_TEST_FAULT_ACTION=crash ./test-chf-crash-recovery.sh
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
OCSD="$ROOT/install-isolated/bin/ocsd"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"
IMSI="999000000005700"
NF_NAME="11111111-2222-4333-8444-555555555555"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=chf-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

TMP="$(mktemp -d "${TMPDIR:-/tmp}/chf-crash-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

seed() {
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'chf_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'chf_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'chf_crash_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'c1', apn:'internet', rating_group:NumberInt(1001),
          unit:'octets', quota_per_grant:NumberLong('1000'),
          validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

balance() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+
             b.data_available.toString());"
}

body() { # seq used requested
    python3 - "$IMSI" "$NF_NAME" "$1" "$2" "$3" <<'PY' > "$TMP/body.json"
import json, sys
imsi, nf, seq, used, requested = sys.argv[1:6]
unit = {"ratingGroup": 1001,
        "requestedUnit": {"totalVolume": int(requested)}}
if int(used):
    unit["usedUnitContainer"] = [{"totalVolume": int(used),
                                  "localSequenceNumber": 1}]
doc = {
    "invocationTimeStamp": "2026-12-14T00:00:00Z",
    "invocationSequenceNumber": int(seq),
    "subscriberIdentifier": "imsi-" + imsi,
    "nfConsumerIdentification": {
        "nFName": nf, "nodeFunctionality": "SMF"},
    "multipleUnitUsage": [unit],
    "pDUSessionChargingInformation": {
        "chargingId": 777001,
        "pduSessionInformation": {
            "pduSessionID": 9,
            "dnnId": "internet"}},
}
print(json.dumps(doc))
PY
}

post() { # path file -> http code, headers in $TMP/headers.txt
    curl -sS --http2-prior-knowledge -m 6 -o "$TMP/out.json" \
        -D "$TMP/headers.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST \
        --data-binary @"$2" "$BASE$1" 2>"$TMP/curl.err"
}

daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }

stop_daemon() {
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 60); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
    return 1
}

start_daemon() {
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE "$OCSD" -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && \
            curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 && \
            return 0
        sleep 0.25
    done
    return 1
}

seed
body 0 0 1000

CODE="$(post "$API" "$TMP/body.json")"
[ "$CODE" = "000" ] && pass "Create died with the daemon" \
    || fail "Create unexpectedly completed (http=$CODE)"

for _ in $(seq 1 100); do
    [ -s "$MARKER" ] && break
    sleep 0.1
done
if grep -q "point=after-service-grant" "$MARKER" 2>/dev/null; then
    pass "Grant boundary failpoint reached"
else
    fail "Failpoint marker missing ($(cat "$MARKER" 2>/dev/null | tr '\n' ' '))"
fi

stop_daemon && pass "Crashed daemon is gone" || fail "A daemon still runs"

echo "  interrupted state: balance=$(balance) \
resv=$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))") \
alloc=$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI'}))") \
outcome=$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")"

eq "$(balance)" "0 1000 9000" "Interrupted grant is durably reserved once"

start_daemon && pass "Fresh daemon started on the same database" \
    || fail "Restarted daemon did not become ready"

CODE="$(post "$API" "$TMP/body.json")"
eq "$CODE" "201" "Create retransmission after recovery replays"
eq "$(balance)" "0 1000 9000" "Recovery does not reserve twice"

LOCATION="$(awk 'tolower($1)=="location:" {print $2}' "$TMP/headers.txt" | tr -d '\r')"
REF="${LOCATION##*/}"
eq "${#REF}" "32" "Replayed Create returns the durable reference"

body 1 400 0
CODE="$(post "$API/$REF/release" "$TMP/body.json")"
eq "$CODE" "204" "Release after recovery accepted"
eq "$(balance)" "400 0 9600" "Exactly one 400-octet debit and full release"

eq "$(m "print(db.ocs_sessions.countDocuments({imsi:'$IMSI'}))")" "1" \
   "One charging session"
eq "$(m "print(db.ocs_sessions.findOne({imsi:'$IMSI'}).state)")" "closed" \
   "Charging session closed"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI'}))")" "1" \
   "One reservation for one committed grant"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'settled'}))")" "1" \
   "The reservation is settled"
eq "$(m "print(db.ocs_gy_allocations.countDocuments({imsi:'$IMSI',state:'committed'}))")" "1" \
   "One committed allocation intent"
eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI',state:{\$gte:1}}))")" "2" \
   "Create and Release each have one completed outcome"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "1" \
   "Release usage evidence persisted once"

echo
echo "chf-crash-recovery: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0