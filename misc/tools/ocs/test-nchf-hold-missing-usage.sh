#!/bin/bash
# test-nchf-hold-missing-usage.sh — bounded cleanup route for a HOLD whose
# final Release never arrived: stale-session cleanup settles zero usage,
# returns the unspent entitlement and records final_usage_missing evidence.
set -uo pipefail
if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 \
        OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000006200 \
        OCS_TEST_LIFECYCLE_INTERVAL=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
IMSI=999000000006200
NF=11111111-2222-4333-8444-555555555555
TMP="$(mktemp -d "${TMPDIR:-/tmp}/nchf-hold-XXXXXX")"
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
daemon_pids(){ pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon(){
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 50); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
    return 1
}
start_daemon(){
    ( cd "$ROOT/install-isolated/bin"         && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION              -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER              -u OCS_TEST_FAULT_RELEASE "$OCSD" -c "$YAML"              >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 &&             curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 &&             return 0
        sleep 0.25
    done
    return 1
}

trap 'rm -rf "$TMP"' EXIT
PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){ echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }
seed(){
 m "
 db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
 db.ocs_balances.deleteMany({imsi:'$IMSI'});
 db.ocs_sessions.deleteMany({imsi:'$IMSI'});
 db.ocs_reservations.deleteMany({imsi:'$IMSI'});
 db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
 db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
 db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
 db.ocs_tariff_plans.deleteMany({plan_id:'nchf_hold_plan'});
 db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000000000',status:'active',plan_id:'nchf_hold_plan'});
 db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong('10000'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10000'),version:NumberInt(1)});
 db.ocs_tariff_plans.insertOne({plan_id:'nchf_hold_plan',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),rules:[
   {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
 " >/dev/null 2>&1
}
body(){
 python3 - "$1" "$IMSI" "$NF" "$2" "$3" "$4" <<'PY'
import json,sys
out,imsi,nf,seq,total,req=sys.argv[1:7]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if total not in ("-",""):
    unit["usedUnitContainer"]=[{"totalVolume":int(total)}]
doc={"invocationTimeStamp":"2026-12-17T06:00:00Z","invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":712,
        "pduSessionInformation":{"pduSessionID":12,"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}
post(){
 curl -sS --http2-prior-knowledge -m 8 -o "$TMP/out.json" -D "$TMP/h.txt" -w '%{http_code}' \
   -H 'Content-Type: application/json' -X POST --data-binary @"$2" "$BASE$1"
}
loc_ref(){ awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'; }
seed
body "$TMP/create.json" 0 - 1800
eq "$(post "$API" "$TMP/create.json")" "201" "create accepted"
REF="$(loc_ref)"
eq "${#REF}" "32" "create reference obtained"
m "db.ocs_tariff_plans.updateOne({plan_id:'nchf_hold_plan'},{\$set:{quota_per_grant:NumberLong('0'),'rules.0.quota_per_grant':NumberLong('0')}})" >/dev/null
body "$TMP/update.json" 1 1575 0
eq "$(post "$API/$REF" "$TMP/update.json")" "200" "update creates HOLD 225"
eq "$(m "print(db.ocs_balances.findOne({imsi:'$IMSI'}).data_used+' '+db.ocs_balances.findOne({imsi:'$IMSI'}).data_reserved+' '+db.ocs_balances.findOne({imsi:'$IMSI'}).data_available)")" \
   "1575 225 8200" "hold outstanding before cleanup"
# Do not send Release. Backdate the session record and restart the daemon
# so the enabled startup lifecycle scan performs the bounded cleanup.
stop_daemon && pass "daemon stopped before stale-scan restart" || fail "daemon still running"
OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
m "db.ocs_sessions.updateMany({imsi:'$IMSI'},{\$set:{started_at:'$OLD',last_update_at:'$OLD'}})" >/dev/null
start_daemon && pass "daemon restarted for startup lifecycle scan" || fail "restarted daemon not ready"
CLOSED=0
for _ in $(seq 1 40); do
    st="$(m "print(db.ocs_sessions.findOne({imsi:'$IMSI'}).state)")"
    if [ "$st" = "closed" ]; then CLOSED=1; break; fi
    sleep 0.5
done
eq "$CLOSED" "1" "stale session closed by bounded lifecycle cleanup"
eq "$(m "print(db.ocs_balances.findOne({imsi:'$IMSI'}).data_used+' '+db.ocs_balances.findOne({imsi:'$IMSI'}).data_reserved+' '+db.ocs_balances.findOne({imsi:'$IMSI'}).data_available)")" \
   "1575 0 8425" "missing final report returns unspent 225 without extra debit"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).state+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).hold_state+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).final_usage_missing)")" \
   "settled released_without_final_usage true" "HOLD records missing-final-usage evidence"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'active'}))")" "0" \
   "no outstanding reservation after cleanup"
echo "nchf-hold-missing-usage: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
