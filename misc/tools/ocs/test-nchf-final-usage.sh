#!/bin/bash
# test-nchf-final-usage.sh — Nchf termination hold, final-usage settlement and
# identity-aware release qualification against the real isolated OCS/CHF.
set -uo pipefail
if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    if [ -z "${OCS_TEST_USAGE_SCHEMA:-}" ]; then
        OCS_TEST_USAGE_SCHEMA=service
    fi
    exec env OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 \
        OCS_TEST_USAGE_SCHEMA="$OCS_TEST_USAGE_SCHEMA" \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
NF=11111111-2222-4333-8444-555555555555
TMP="$(mktemp -d "${TMPDIR:-/tmp}/nchf-final-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=nchf-final-usage::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }

seed(){ # imsi total grant
    local imsi="$1" total="$2" grant="$3" plan="plan_$1"
    m "
    db.ocs_subscribers.deleteMany({imsi:'$imsi'});
    db.ocs_balances.deleteMany({imsi:'$imsi'});
    db.ocs_sessions.deleteMany({imsi:'$imsi'});
    db.ocs_reservations.deleteMany({imsi:'$imsi'});
    db.ocs_usage_records.deleteMany({imsi:'$imsi'});
    db.ocs_gy_allocations.deleteMany({imsi:'$imsi'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$imsi'});
    db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
    db.ocs_subscribers.insertOne({imsi:'$imsi',msisdn:'999000000000',status:'active',plan_id:'$plan'});
    db.ocs_balances.insertOne({imsi:'$imsi',data_total:NumberLong('$total'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('$total'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'$plan',quota_per_grant:NumberLong('$grant'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('$grant'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r2',apn:'internet',rating_group:NumberInt(1002),unit:'octets',quota_per_grant:NumberLong('$grant'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

zero_plan(){ # imsi
    local plan="plan_$1"
    m "db.ocs_tariff_plans.updateOne({plan_id:'$plan'},{\$set:{quota_per_grant:NumberLong('0'),'rules.0.quota_per_grant':NumberLong('0'),'rules.1.quota_per_grant':NumberLong('0')}})" >/dev/null
}

body(){ # out imsi seq total requested rg pdu chg ts ul dl
    local out="$1" imsi="$2" seq="$3" total="$4" req="$5" rg="$6" pdu="$7" chg="$8" ts="$9" ul="${10:-}" dl="${11:-}"
    python3 - "$out" "$imsi" "$NF" "$seq" "$total" "$req" "$rg" "$pdu" "$chg" "$ts" "$ul" "$dl" <<'PY'
import json,sys
out,imsi,nf,seq,total,req,rg,pdu,chg,ts,ul,dl=sys.argv[1:13]
unit={"ratingGroup":int(rg),"requestedUnit":{"totalVolume":int(req)}}
u={}
if ul not in ("","0") or dl not in ("","0"):
    u["uplinkVolume"]=int(ul); u["downlinkVolume"]=int(dl)
    unit["usedUnitContainer"]=[u]
elif total not in ("-",):
    u["totalVolume"]=int(total)
    unit["usedUnitContainer"]=[u]
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}

body_multi(){ # out imsi seq used1 used2 req rg1 rg2 pdu chg ts
    local out="$1" imsi="$2" seq="$3" u1="$4" u2="$5" req="$6" rg1="$7" rg2="$8" pdu="$9" chg="${10}" ts="${11}"
    python3 - "$out" "$imsi" "$NF" "$seq" "$u1" "$u2" "$req" "$rg1" "$rg2" "$pdu" "$chg" "$ts" <<'PY'
import json,sys
out,imsi,nf,seq,u1,u2,req,rg1,rg2,pdu,chg,ts=sys.argv[1:13]
units=[]
for rg,u in ((int(rg1),int(u1)),(int(rg2),int(u2))):
    g={"ratingGroup":rg,"requestedUnit":{"totalVolume":int(req)}}
    if u>0:
        g["usedUnitContainer"]=[{"totalVolume":u,"localSequenceNumber":1}]
    units.append(g)
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":units,
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}

post(){ # path file -> echoes HTTP code; response body in TMP/out.json; headers TMP/h.txt
    curl -sS --http2-prior-knowledge -m 8 -o "$TMP/out.json" \
        -D "$TMP/h.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST \
        --data-binary @"$2" "$BASE$1"
}

loc_ref(){
    awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'
}

snap(){ # imsi -> prints used reserved avail active_res
    local imsi="$1"
    m "
    const b=db.ocs_balances.findOne({imsi:'$imsi'});
    const r=db.ocs_reservations.find({imsi:'$imsi',state:'active'}).toArray();
    print(b.data_used+' '+b.data_reserved+' '+b.data_available+' '+r.length+' '+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));
    "
}

# Case 1: 1800 grant, 1575 update, zero+FUI, release 80UL+104DL -> debit 1759, return 41
IMSI=999000000006001
seed "$IMSI" 10000 1800
body "$TMP/c1-create.json" "$IMSI" 0 - 1800 1001 7 701 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c1-create.json")"
eq "$CODE" "201" "case1 create 201"
REF="$(loc_ref)"
eq "${#REF}" "32" "case1 create location ref"
zero_plan "$IMSI"
body "$TMP/c1-update.json" "$IMSI" 1 1575 0 1001 7 701 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c1-update.json")"
eq "$CODE" "200" "case1 update 200 zero+FUI"
grep -q 'finalUnitAction' "$TMP/out.json" && ! grep -q 'grantedUnit' "$TMP/out.json" \
    && pass "case1 update response zero grant + TERMINATE" \
    || fail "case1 update response did not withhold grant with FUI"
eq "$(snap "$IMSI")" "1575 225 8200 1 true" "case1 after update holds unspent 225"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'active',reserved_octets:225}))")" "1" \
   "case1 bounded HOLD reservation active 225"
UPDATE_HOLD="$(m "print(db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:2}).groups[0].held_octets.toString())")"
eq "$UPDATE_HOLD" "225" "case1 outcome records held 225"
HOLD_TARGET="$(m "print(db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:2}).groups[0].hold_target_reservation_id.toString())")"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'})._id.toString())")" "$HOLD_TARGET" \
   "case1 outcome links hold reservation"
RESV_SRC="$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'INITIAL'}).settle_state)")"
eq "$RESV_SRC" "settled" "case1 source reservation settled with hold plan"

body "$TMP/c1-release.json" "$IMSI" 2 - 0 1001 7 701 2026-12-17T06:00:00Z 80 104
CODE="$(post "$API/$REF/release" "$TMP/c1-release.json")"
eq "$CODE" "204" "case1 release 184 accepted"
eq "$(snap "$IMSI")" "1759 0 8241 0 true" "case1 total debit 1759, returned 41, zero outstanding"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).used_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).released_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).settle_debit)")" \
   "184 41 184" "case1 HOLD receipt debit 184 release 41"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "2" \
   "case1 update and termination usage rows persisted"
eq "$(m "print(db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:3}).cca_result)")" "2001" \
   "case1 release outcome 2001"

# Replay same Release: no duplicate debit
CODE="$(post "$API/$REF/release" "$TMP/c1-release.json")"
eq "$CODE" "204" "case1 release replay idempotent"
eq "$(snap "$IMSI")" "1759 0 8241 0 true" "case1 replay produces no second debit"

# Changed payload under same identity -> conflict
body "$TMP/c1-release-bad.json" "$IMSI" 2 185 0 1001 7 701 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c1-release-bad.json")"
eq "$CODE" "400" "case1 changed payload same identity rejected"
eq "$(snap "$IMSI")" "1759 0 8241 0 true" "case1 conflict leaves balance unchanged"

# Case 2: zero tail => debit 1575, release 225
IMSI=999000000006002
seed "$IMSI" 10000 1800
body "$TMP/c2-create.json" "$IMSI" 0 - 1800 1001 7 702 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c2-create.json")"; REF="$(loc_ref)"
eq "$CODE" "201" "case2 create 201"
zero_plan "$IMSI"
body "$TMP/c2-update.json" "$IMSI" 1 1575 0 1001 7 702 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c2-update.json")"
eq "$CODE" "200" "case2 update 200"
eq "$(snap "$IMSI")" "1575 225 8200 1 true" "case2 hold 225 before release"
body "$TMP/c2-release.json" "$IMSI" 2 0 0 1001 7 702 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c2-release.json")"
eq "$CODE" "204" "case2 release zero accepted"
eq "$(snap "$IMSI")" "1575 0 8425 0 true" "case2 zero tail debit 1575 release 225"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).hold_state)")" \
   "final_usage_settled" "case2 zero tail finalizes hold"

# Case 3: exact remaining 225 => debit 1800, release 0
IMSI=999000000006003
seed "$IMSI" 10000 1800
body "$TMP/c3-create.json" "$IMSI" 0 - 1800 1001 7 703 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c3-create.json")"; REF="$(loc_ref)"
zero_plan "$IMSI"
body "$TMP/c3-update.json" "$IMSI" 1 1575 0 1001 7 703 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c3-update.json")"
eq "$CODE" "200" "case3 update 200"
body "$TMP/c3-release.json" "$IMSI" 2 225 0 1001 7 703 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c3-release.json")"
eq "$CODE" "204" "case3 release exact 225 accepted"
eq "$(snap "$IMSI")" "1800 0 8200 0 true" "case3 exact remaining debited 1800 released 0"

# Case 4: excess one byte (226) -> bounded overuse from available, no negative
IMSI=999000000006004
seed "$IMSI" 10000 1800
body "$TMP/c4-create.json" "$IMSI" 0 - 1800 1001 7 704 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c4-create.json")"; REF="$(loc_ref)"
zero_plan "$IMSI"
body "$TMP/c4-update.json" "$IMSI" 1 1575 0 1001 7 704 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c4-update.json")"
eq "$CODE" "200" "case4 update 200"
body "$TMP/c4-release.json" "$IMSI" 2 226 0 1001 7 704 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c4-release.json")"
eq "$CODE" "204" "case4 release excess 226 accepted with bounded overuse"
eq "$(snap "$IMSI")" "1801 0 8199 0 true" "case4 excess 1 charged from available, invariant true"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).overuse_octets.toString())")" \
   "1" "case4 overuse recorded 1"

# Case 4b: excess with zero available -> fail closed, no negative availability
IMSI=999000000006005
seed "$IMSI" 1800 1800
body "$TMP/c4b-create.json" "$IMSI" 0 - 1800 1001 7 705 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c4b-create.json")"; REF="$(loc_ref)"
eq "$CODE" "201" "case4b create 201"
zero_plan "$IMSI"
body "$TMP/c4b-update.json" "$IMSI" 1 1575 0 1001 7 705 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c4b-update.json")"
eq "$CODE" "200" "case4b update 200"
eq "$(snap "$IMSI")" "1575 225 0 1 true" "case4b hold with zero available"
body "$TMP/c4b-release.json" "$IMSI" 2 226 0 1001 7 705 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c4b-release.json")"
eq "$CODE" "500" "case4b excess with zero available fails closed"
AVAIL="$(m "print(db.ocs_balances.findOne({imsi:'$IMSI'}).data_available.toString())")"
eq "$AVAIL" "0" "case4b availability never negative"
eq "$(snap "$IMSI")" "1575 225 0 1 true" "case4b hold intact after refused tail"
eq "$(m "print(db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:3}).groups[0].outcome_note)")" "uncovered_overuse" "case4b uncovered overuse visible"

# Case 5: unmatched positive tail (no active reservation, no matching receipt)
IMSI=999000000006006
seed "$IMSI" 10000 1800
body "$TMP/c5-create.json" "$IMSI" 0 - 1800 1001 7 706 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c5-create.json")"; REF="$(loc_ref)"
eq "$CODE" "201" "case5 create 201"
zero_plan "$IMSI"
body "$TMP/c5-update.json" "$IMSI" 1 1800 0 1001 7 706 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c5-update.json")"
eq "$CODE" "200" "case5 update consumes full grant"
eq "$(snap "$IMSI")" "1800 0 8200 0 true" "case5 no hold remainder after full use"
body "$TMP/c5-release.json" "$IMSI" 2 1 0 1001 7 706 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c5-release.json")"
eq "$CODE" "500" "case5 unmatched positive tail refused"
eq "$(snap "$IMSI")" "1800 0 8200 0 true" "case5 unmatched tail leaves balance unchanged"
eq "$(m "print(db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:3}).groups[0].outcome_note)")" \
   "unmatched_positive_tail" "case5 unresolved tail outcome visible"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI',cc_request_type:3}))")" "0" \
   "case5 unmatched tail not recorded as settled usage"
CODE="$(post "$API/$REF/release" "$TMP/c5-release.json")"
eq "$CODE" "500" "case5 unresolved tail replay remains refused"
eq "$(snap "$IMSI")" "1800 0 8200 0 true" "case5 unresolved replay balance unchanged"

# Case 6: competing reservation during final settlement window
IMSI=999000000006007
seed "$IMSI" 2000 1800
body "$TMP/c6-createA.json" "$IMSI" 0 - 1800 1001 7 707 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c6-createA.json")"; REF_A="$(loc_ref)"
eq "$CODE" "201" "case6 session A create 201"
body "$TMP/c6-createB.json" "$IMSI" 0 - 1800 1001 8 708 2026-12-17T06:01:00Z
CODE="$(post "$API" "$TMP/c6-createB.json")"; REF_B="$(loc_ref)"
eq "$CODE" "201" "case6 session B create 201"
eq "$(snap "$IMSI")" "0 2000 0 2 true" "case6 session B bounded by availability (200)"
zero_plan "$IMSI"
body "$TMP/c6-updateA.json" "$IMSI" 1 1575 0 1001 7 707 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF_A" "$TMP/c6-updateA.json")"
eq "$CODE" "200" "case6 session A update hold"
eq "$(snap "$IMSI")" "1575 425 0 2 true" "case6 session A hold protected alongside B reservation"
body "$TMP/c6-releaseA.json" "$IMSI" 2 184 0 1001 7 707 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF_A/release" "$TMP/c6-releaseA.json")"
eq "$CODE" "204" "case6 session A release 184"
eq "$(snap "$IMSI")" "1759 200 41 1 true" "case6 session B reservation untouched by A settlement"
body "$TMP/c6-releaseB.json" "$IMSI" 1 0 0 1001 8 708 2026-12-17T06:01:00Z
CODE="$(post "$API/$REF_B/release" "$TMP/c6-releaseB.json")"
eq "$CODE" "204" "case6 session B release zero"
eq "$(snap "$IMSI")" "1759 0 241 0 true" "case6 final balance conserves account"

# Case 7: two services (rating groups) on one account
IMSI=999000000006008
seed "$IMSI" 2000 500
body_multi "$TMP/c7-create.json" "$IMSI" 0 0 0 500 1001 1002 9 709 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c7-create.json")"; REF="$(loc_ref)"
eq "$CODE" "201" "case7 two-service create 201"
eq "$(snap "$IMSI")" "0 1000 1000 2 true" "case7 two services reserve on one account"
zero_plan "$IMSI"
body_multi "$TMP/c7-update.json" "$IMSI" 1 300 200 0 1001 1002 9 709 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c7-update.json")"
eq "$CODE" "200" "case7 two-service update 200 zero+FUI"
eq "$(snap "$IMSI")" "500 500 1000 2 true" "case7 two holds retain 200+300 unspent"
body_multi "$TMP/c7-release.json" "$IMSI" 2 100 50 0 1001 1002 9 709 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF/release" "$TMP/c7-release.json")"
eq "$CODE" "204" "case7 two-service final release accepted"
eq "$(snap "$IMSI")" "650 0 1350 0 true" "case7 both services final usage settled once"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'settled'}))")" \
   "2" "case7 both HOLD reservations finalized"

# Case 8: lost final response after commit + restart replay (Release 184)
IMSI=999000000006009
seed "$IMSI" 10000 1800
body "$TMP/c8-create.json" "$IMSI" 0 - 1800 1001 7 710 2026-12-17T06:00:00Z
CODE="$(post "$API" "$TMP/c8-create.json")"; REF="$(loc_ref)"
zero_plan "$IMSI"
body "$TMP/c8-update.json" "$IMSI" 1 1575 0 1001 7 710 2026-12-17T06:00:00Z
CODE="$(post "$API/$REF" "$TMP/c8-update.json")"
eq "$CODE" "200" "case8 update hold 200"
body "$TMP/c8-release.json" "$IMSI" 2 - 0 1001 7 710 2026-12-17T06:00:00Z 80 104
CODE="$(post "$API/$REF/release" "$TMP/c8-release.json")"
eq "$CODE" "204" "case8 release first commit 204"
# Simulate lost response: retry same committed request after balance commit.
CODE="$(post "$API/$REF/release" "$TMP/c8-release.json")"
eq "$CODE" "204" "case8 release replay after lost response 204"
eq "$(snap "$IMSI")" "1759 0 8241 0 true" "case8 lost response replay does not double debit"

echo
echo "nchf-final-usage: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
