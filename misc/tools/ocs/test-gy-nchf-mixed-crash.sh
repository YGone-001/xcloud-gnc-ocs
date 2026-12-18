#!/bin/bash
# test-gy-nchf-mixed-crash.sh — mixed-protocol crash recovery on one account.
#
# Nchf Update renewal, Gy Update renewal, and Nchf termination HOLD each crash
# the isolated OCS after the durable settlement/outcome-group boundary while a
# peer session remains active. A fresh OCS resumes the same request exactly
# once and the peer reservation stays untouched.
set -uo pipefail
if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 OCS_TEST_DIAMETER_PEER=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
IMSI=999000000006600
NF=11111111-2222-4333-8444-555555555555
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="$OCS_TEST_WORKDIR"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
PEER="$ROOT/build-isolated/src/ocs/ocs-diameter-peer"
[ -x "$PEER" ] || PEER="$ROOT/build/src/ocs/ocs-diameter-peer"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/gy-nchf-crash-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){ echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }
daemon_pids(){ pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon(){ local p; for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 50); do [ -z "$(daemon_pids)" ] && return 0; sleep 0.1; done; return 1; }
start_ready(){ local i; for i in $(seq 1 100); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && \
            curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 && return 0
        sleep 0.2; done; return 1; }
start_normal(){
    ( cd "$ROOT/install-isolated/bin" && setsid env -u OCS_TEST_FAULT_POINT \
        -u OCS_TEST_FAULT_ACTION -u OCS_TEST_FAULT_SKIP \
        -u OCS_TEST_FAULT_MARKER -u OCS_TEST_FAULT_RELEASE \
        ./ocsd -c "$YAML" >> "$WORK/ocs-restart.out" 2>&1 ) &
    start_ready
}
start_crash(){
    rm -f "$TMP/fault.marker"
    ( cd "$ROOT/install-isolated/bin" && setsid env \
        OCS_TEST_FAULT_POINT=after-service-settle OCS_TEST_FAULT_ACTION=crash \
        OCS_TEST_FAULT_MARKER="$TMP/fault.marker" OCS_TEST_FAULT_SKIP=0 \
        ./ocsd -c "$YAML" >> "$WORK/ocs-crash.out" 2>&1 ) &
    start_ready
}
snap(){ m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); var r=db.ocs_reservations.find({imsi:'$IMSI',state:'active'}).toArray(); print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+r.length+'/'+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));"; }
resv(){ m "var r=db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'$1',state:'active'}); print(r?String(r.reserved_octets)+':'+String(r.granted_octets)+':'+String(r.carried_octets||0):'missing');"; }

seed(){ local total="$1" quota="$2"
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_charging_operations.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'mixed_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000000000',status:'active',plan_id:'mixed_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong('$total'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('$total'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'mixed_crash_plan',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r2',apn:'internet',rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}
set_quota(){ local q="$1"
    m "db.ocs_tariff_plans.updateOne({plan_id:'mixed_crash_plan'},{\$set:{quota_per_grant:NumberLong('$q'),'rules.0.quota_per_grant':NumberLong('$q'),'rules.1.quota_per_grant':NumberLong('$q')}})" >/dev/null
}
body(){ # out seq total req
    python3 - "$1" "$IMSI" "$NF" "$2" "$3" "$4" <<'PY'
import json,sys
out,imsi,nf,seq,total,req=sys.argv[1:7]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if total not in ("-",""):
    unit["usedUnitContainer"]=[{"totalVolume":int(total)}]
doc={"invocationTimeStamp":"2026-12-18T08:00:00Z","invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":660,
        "pduSessionInformation":{"pduSessionID":66,"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}
post(){ curl -sS --http2-prior-knowledge -m 8 -o "$TMP/out.json" -D "$TMP/h.txt" -w '%{http_code}' -H 'Content-Type: application/json' -X POST --data-binary @"$2" "$BASE$1" 2>/dev/null; }
loc_ref(){ awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'; }
gy_peer(){ local sid="$1"; shift
    timeout 60 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" "$@" 2>&1
}
wait_crash(){ local p="$1" i
    for i in $(seq 1 100); do
        [ -s "$TMP/fault.marker" ] && grep -q "point=$p" "$TMP/fault.marker" && break
        sleep 0.05
    done
    stop_daemon || true
    grep -q "point=$p" "$TMP/fault.marker" 2>/dev/null
}

echo "== A: Nchf Update renewal crash while Gy session active =="
seed 1000 300
body "$TMP/c.json" 0 - 300
CODE="$(post "$API" "$TMP/c.json")"
eq "$CODE" "201" "A Nchf Create 300"
REF="$(loc_ref 1)"
gy_peer "gy-crash-a" --requested 300 --skip-terminate > "$TMP/gy-a.out" 2>&1
eq "$?" "0" "A Gy session active on shared account"
eq "$(snap)" "0/600/400/2/true" "A both reservations active"
stop_daemon && start_crash && pass "A OCS armed for crash at renewal boundary" || fail "A crash daemon not ready"
body "$TMP/u.json" 1 100 0
CODE="$(post "$API/$REF" "$TMP/u.json")"
[ "$CODE" != "201" ] && [ "$CODE" != "200" ] && pass "A Nchf Update died before response" || fail "A Update unexpectedly completed ($CODE)"
wait_crash after-service-settle && pass "A aNchf renewal crash point reached" || fail "A crash marker missing"
eq "$(snap)" "100/600/300/2/true" "A intermediate balance invariant and two active reservations"
eq "$(resv gy-crash-a)" "300:300:0" "A Gy reservation untouched by Nchf crash"
eq "$(resv "chf-$REF")" "300:300:200" "A renewed Nchf reservation committed once"
start_normal && pass "A fresh OCS started for recovery" || fail "A fresh OCS not ready"
CODE="$(post "$API/$REF" "$TMP/u.json")"
eq "$CODE" "200" "A Nchf Update replay completed"
eq "$(snap)" "100/600/300/2/true" "A replay did not double debit or reserve"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',session_id:'chf-$REF',state:'active'}))")" "1" "A single active Nchf reservation after replay"

echo "== B: Gy Update renewal crash while Nchf session active =="
stop_daemon && start_crash && pass "B OCS armed for Gy renewal crash" || fail "B crash daemon not ready"
GY_OUT="$(gy_peer gy-crash-a --skip-initial --start-number 1 --skip-terminate --update-used 50)"
eq "$(snap)" "150/600/250/2/true" "B intermediate Gy renewal mutation invariant"
wait_crash after-service-settle && pass "B Gy renewal crash point reached" || fail "B crash marker missing"
eq "$(resv gy-crash-a)" "300:300:250" "B Gy reservation renewed once with carry"
eq "$(resv "chf-$REF")" "300:300:200" "B Nchf reservation untouched by Gy crash"
start_normal && pass "B fresh OCS started for recovery" || fail "B fresh OCS not ready"
GY_OUT="$(gy_peer gy-crash-a --skip-initial --start-number 1 --skip-terminate --update-used 50)"
eq "$?" "0" "B Gy Update replay completed"
eq "$(snap)" "150/600/250/2/true" "B Gy replay did not double debit"
body "$TMP/r.json" 2 30 0
eq "$(post "$API/$REF/release" "$TMP/r.json")" "204" "B Nchf release final 30"
gy_peer gy-crash-a --skip-initial --start-number 2 --terminate-used 20 > "$TMP/gy-at.out" 2>&1
eq "$?" "0" "B Gy termination final 20"
eq "$(snap)" "200/0/800/0/true" "B final shared-account conservation after mixed crash recovery"

echo "== C: Nchf termination HOLD crash while Gy session active =="
seed 1000 300
body "$TMP/cc.json" 0 - 300
eq "$(post "$API" "$TMP/cc.json")" "201" "C Nchf Create 300"
REFC="$(loc_ref 1)"
gy_peer gy-crash-c --requested 300 --skip-terminate > "$TMP/gy-c.out" 2>&1
eq "$?" "0" "C Gy session active"
set_quota 0
stop_daemon && start_crash && pass "C OCS armed for HOLD crash" || fail "C crash daemon not ready"
body "$TMP/uc.json" 1 100 0
CODE="$(post "$API/$REFC" "$TMP/uc.json")"
wait_crash after-service-settle && pass "C HOLD crash point reached" || fail "C crash marker missing"
eq "$(m "print(String(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).reserved_octets))")" "200" "C HOLD 200 committed before crash"
eq "$(resv gy-crash-c)" "300:300:0" "C Gy reservation untouched by Nchf HOLD crash"
start_normal && pass "C fresh OCS started for recovery" || fail "C fresh OCS not ready"
CODE="$(post "$API/$REFC" "$TMP/uc.json")"
eq "$CODE" "200" "C HOLD Update replay completed"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'active'}))")" "1" "C still one HOLD after replay"
eq "$(snap)" "100/500/400/2/true" "C intermediate account invariant"
body "$TMP/rc.json" 2 50 0
eq "$(post "$API/$REFC/release" "$TMP/rc.json")" "204" "C Nchf release final 50"
eq "$(resv gy-crash-c)" "300:300:0" "C Gy reservation survives Nchf HOLD release"
eq "$(snap)" "150/300/550/1/true" "C balance after Nchf HOLD release"
gy_peer gy-crash-c --skip-initial --start-number 1 --terminate-used 20 > "$TMP/gy-ct.out" 2>&1
eq "$(snap)" "170/0/830/0/true" "C final balance after Gy release"

echo
echo "gy-nchf-mixed-crash: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
