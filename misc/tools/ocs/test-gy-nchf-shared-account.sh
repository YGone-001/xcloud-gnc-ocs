#!/bin/bash
# test-gy-nchf-shared-account.sh — real Gy Diameter + Nchf HTTP/2 competitors
# sharing one disposable OCS subscriber balance and ledger.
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
NF=11111111-2222-4333-8444-555555555555
ROOT="$(cd "$HERE/../../.." && pwd)"
PEER="$ROOT/build-isolated/src/ocs/ocs-diameter-peer"
[ -x "$PEER" ] || PEER="$ROOT/build/src/ocs/ocs-diameter-peer"
[ -x "$PEER" ] || { echo "ABORT: ocs-diameter-peer missing" >&2; exit 2; }
TMP="$(mktemp -d "${TMPDIR:-/tmp}/gy-nchf-shared-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=gy-nchf-shared-account::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }

seed(){ # imsi total quota
    local imsi="$1" total="$2" quota="$3" plan="shared_plan_$1"
    m "
    db.ocs_subscribers.deleteMany({imsi:'$imsi'});
    db.ocs_balances.deleteMany({imsi:'$imsi'});
    db.ocs_sessions.deleteMany({imsi:'$imsi'});
    db.ocs_reservations.deleteMany({imsi:'$imsi'});
    db.ocs_usage_records.deleteMany({imsi:'$imsi'});
    db.ocs_gy_allocations.deleteMany({imsi:'$imsi'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$imsi'});
    db.ocs_charging_operations.deleteMany({imsi:'$imsi'});
    db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
    db.ocs_subscribers.insertOne({imsi:'$imsi',msisdn:'999000000000',status:'active',plan_id:'$plan'});
    db.ocs_balances.insertOne({imsi:'$imsi',data_total:NumberLong('$total'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('$total'),voice_total:NumberLong('3600'),voice_used:NumberLong('0'),voice_reserved:NumberLong('0'),voice_available:NumberLong('3600'),sms_total:NumberLong('100'),sms_used:NumberLong('0'),sms_available:NumberLong('100'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'$plan',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r2',apn:'internet',rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r3',apn:'internet',rating_group:NumberInt(1002),service_identifier:NumberInt(1),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r4',apn:'other',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'rv',apn:'ims',rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:'seconds',quota_per_grant:NumberLong('60'),validity_time:NumberInt(300),charging_type:'voice_time'},
      {rule_id:'rs',apn:'ims',rating_group:NumberInt(1002),service_identifier:NumberInt(2),unit:'events',quota_per_grant:NumberLong('1'),validity_time:NumberInt(300),charging_type:'sms_event'}]});
    " >/dev/null 2>&1
}
set_quota(){ local imsi="$1" q="$2" plan="shared_plan_$1"
    m "db.ocs_tariff_plans.updateOne({plan_id:'$plan'},{\$set:{quota_per_grant:NumberLong('$q'),'rules.0.quota_per_grant':NumberLong('$q'),'rules.1.quota_per_grant':NumberLong('$q'),'rules.2.quota_per_grant':NumberLong('$q'),'rules.3.quota_per_grant':NumberLong('$q')}})" >/dev/null
}
snap(){ local imsi="$1"
    m "var b=db.ocs_balances.findOne({imsi:'$imsi'}); var r=db.ocs_reservations.find({imsi:'$imsi',state:'active'}).toArray(); print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+r.length+'/'+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));"
}
active_detail(){ local imsi="$1"
    m "print(db.ocs_reservations.find({imsi:'$imsi',state:'active'}).toArray().sort((a,b)=>String(a.service_key).localeCompare(String(b.service_key))).map(x=>x.service_key+':'+x.reserved_octets+':'+x.granted_octets).join(','));"
}
resv_session(){ local imsi="$1" sid="$2"
    m "var r=db.ocs_reservations.findOne({imsi:'$imsi',session_id:'$sid',state:'active'}); print(r?String(r.reserved_octets)+':'+String(r.granted_octets):'missing');"
}
voice_snap(){ local imsi="$1"
    m "var b=db.ocs_balances.findOne({imsi:'$imsi'}); print(b.voice_used+'/'+b.voice_reserved+'/'+b.voice_available+'/'+(Number(b.voice_used)+Number(b.voice_reserved)+Number(b.voice_available)===Number(b.voice_total)));"
}
sms_snap(){ local imsi="$1"
    m "var b=db.ocs_balances.findOne({imsi:'$imsi'}); print(b.sms_used+'/'+b.sms_available+'/'+(Number(b.sms_used)+Number(b.sms_available)===Number(b.sms_total)));"
}

body(){ # out imsi ts chg pdu seq total req [rg] [dnn] [ul] [dl]
    python3 - "$1" "$2" "$NF" "$3" "$4" "$5" "$6" "$7" "$8" "${9:-1001}" "${10:-internet}" "${11:-}" "${12:-}" <<'PY'
import json,sys
out,imsi,nf,ts,chg,pdu,seq,total,req,rg,dnn,ul,dl=sys.argv[1:14]
unit={"ratingGroup":int(rg),"requestedUnit":{"totalVolume":int(req)}}
if ul or dl:
    unit["usedUnitContainer"]=[{"uplinkVolume":int(ul or 0),"downlinkVolume":int(dl or 0)}]
elif total not in ("-",""):
    unit["usedUnitContainer"]=[{"totalVolume":int(total)}]
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":dnn}}}
json.dump(doc,open(out,"w"))
PY
}
post_to(){ # out base_path body
    curl -sS --http2-prior-knowledge -m 8 -o "$1.body" -D "$1.hdr" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST --data-binary @"$3" "$2"
}
loc_ref_file(){ awk 'tolower($1)=="location:" {print $2}' "$2" | tr -d '\r' | awk -F/ '{print $NF}'; }
json_num(){ # file mode
    python3 - "$1" "$2" <<'PY'
import json,sys
try:
    d=json.load(open(sys.argv[1])); mode=sys.argv[2]
except Exception:
    print(0); raise SystemExit
u=d.get("multipleUnitInformation",[{}])[0]
if mode=="grant": print(int(u.get("grantedUnit",{}).get("totalVolume",0)))
elif mode=="rc": print(int(u.get("resultCode",0)))
elif mode=="fui": print(1 if u.get("finalUnitIndication",{}).get("finalUnitAction")=="TERMINATE" else 0)
elif mode=="cause": print(d.get("cause",""))
else: print(0)
PY
}
peer_grant(){ printf '%s\n' "$1" | sed -n 's/^RESULT I .*granted=\([0-9]*\).*/\1/p' | tail -1; }
gy_peer(){ local imsi="$1" sid="$2"; shift 2
    timeout 60 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$imsi" --apn internet --session "$sid" "$@" 2>&1
}
run_pair(){ local tag="$1" imsi="$2" delay="$3" gy_sid="$4" nbody="$5"
    # delay names the side that arrives second; the first request is asserted
    # to reach the real OCS before the second is released.
    if [ "$delay" = "nchf" ]; then
        gy_peer "$imsi" "$gy_sid" --requested 700 --skip-terminate > "$TMP/$tag-gy.out" 2>&1 &
        local gp=$!
        for _ in $(seq 1 300); do
            grep -aq "session=$gy_sid " "$OCS_TEST_WORKDIR/ocs.log" 2>/dev/null && break
            sleep 0.05
        done
        post_to "$TMP/$tag-n" "$BASE$API" "$nbody" > "$TMP/$tag-n.code"
        wait $gp; GY_RC=$?
        NCHF_RC=0
    else
        post_to "$TMP/$tag-n" "$BASE$API" "$nbody" > "$TMP/$tag-n.code"
        NCHF_RC=$?
        gy_peer "$imsi" "$gy_sid" --requested 700 --skip-terminate > "$TMP/$tag-gy.out" 2>&1
        GY_RC=$?
    fi
}

echo "== 1: simultaneous Nchf Create and Gy Initial, total 1000, policy 700 =="
IMSI=999000000007001
for order in gy-first nchf-first; do
    seed "$IMSI" 1000 700
    if [ "$order" = "gy-first" ]; then TS=2026-12-18T01:00:00Z; CHG=900; PDU=90; delay="nchf"; else TS=2026-12-18T01:10:00Z; CHG=901; PDU=91; delay="gy"; fi
    body "$TMP/c-$order.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 700
    run_pair "init-$order" "$IMSI" "$delay" "gy-init-$order" "$TMP/c-$order.json"
    GYG="$(peer_grant "$(cat "$TMP/init-$order-gy.out")")"
    NC="$(cat "$TMP/init-$order-n.code")"
    NGR="$(json_num "$TMP/init-$order-n.body" grant)"
    REF="$(loc_ref_file 1 "$TMP/init-$order-n.hdr")"
    if [ "$order" = "gy-first" ]; then
        eq "$GYG" "700" "1 $order: Gy first grant 700"
        eq "$NC" "201" "1 $order: Nchf Create accepted with remaining credit"
        eq "$NGR" "300" "1 $order: Nchf partial grant 300"
    else
        eq "$NC" "201" "1 $order: Nchf first Create accepted"
        eq "$NGR" "700" "1 $order: Nchf first grant 700"
        eq "$GYG" "300" "1 $order: Gy partial grant 300"
    fi
    eq "$(snap "$IMSI")" "0/1000/0/2/true" "1 $order: shared balance fully reserved without double promise"
    if [ "$order" = "gy-first" ]; then
        eq "$(resv_session "$IMSI" "gy-init-$order")" "700:700" "1 $order: Gy reservation 700"
        eq "$(resv_session "$IMSI" "chf-$REF")" "300:300" "1 $order: Nchf reservation 300"
    else
        eq "$(resv_session "$IMSI" "gy-init-$order")" "300:300" "1 $order: Gy reservation 300"
        eq "$(resv_session "$IMSI" "chf-$REF")" "700:700" "1 $order: Nchf reservation 700"
    fi
    if [ "$order" = "gy-first" ]; then
        gy_peer "$IMSI" "gy-init-$order" --skip-initial --start-number 1 --terminate-used 420 > "$TMP/$order-gyt.out" 2>&1
        eq "$?" "0" "1 $order: Gy termination used 420"
        eq "$(snap "$IMSI")" "420/300/280/1/true" "1 $order: Gy release preserves Nchf reservation 300"
        REF="$(loc_ref_file 1 "$TMP/init-$order-n.hdr")"
        body "$TMP/r-$order.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 210 0
        CODE="$(post_to "$TMP/$order-nr" "$BASE$API/$REF/release" "$TMP/r-$order.json")"
        eq "$CODE" "204" "1 $order: Nchf Release used 210 accepted"
        eq "$(snap "$IMSI")" "630/0/370/0/true" "1 $order: final used 630 reserved 0 available 370"
    else
        REF="$(loc_ref_file 1 "$TMP/init-$order-n.hdr")"
        body "$TMP/r-$order.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 420 0
        CODE="$(post_to "$TMP/$order-nr" "$BASE$API/$REF/release" "$TMP/r-$order.json")"
        eq "$CODE" "204" "1 $order: Nchf Release used 420 accepted"
        eq "$(snap "$IMSI")" "420/300/280/1/true" "1 $order: Nchf release preserves Gy reservation 300"
        gy_peer "$IMSI" "gy-init-$order" --skip-initial --start-number 1 --terminate-used 210 > "$TMP/$order-gyt.out" 2>&1
        eq "$?" "0" "1 $order: Gy termination used 210"
        eq "$(snap "$IMSI")" "630/0/370/0/true" "1 $order: reverse-order final used 630 available 370"
    fi
done

echo "== 2: renewal carry, partial new credit and zero renewal =="
IMSI=999000000007002
seed "$IMSI" 1000 280
TS=2026-12-18T02:00:00Z; CHG=902; PDU=92
body "$TMP/c2.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c2n" "$BASE$API" "$TMP/c2.json")" "201" "2 Nchf Create grant 280"
REF2="$(loc_ref_file 1 "$TMP/c2n.hdr")"
gy_peer "$IMSI" "gy-renew" --requested 280 --skip-terminate > "$TMP/gy-renew.out" 2>&1
eq "$?" "0" "2 Gy Initial shares remaining credit"
eq "$(snap "$IMSI")" "0/560/440/2/true" "2 both grants reserve 560 on shared account"
set_quota "$IMSI" 100
body "$TMP/u2n.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 50 0
CODE="$(post_to "$TMP/u2n" "$BASE$API/$REF2" "$TMP/u2n.json")"
eq "$CODE" "200" "2 Nchf partial renewal accepted"
eq "$(json_num "$TMP/u2n.body" grant)" "100" "2 Nchf partial renewal advertises 100"
gy_peer "$IMSI" "gy-renew" --skip-initial --start-number 1 --skip-terminate --update-used 100 > "$TMP/gy-u2.out" 2>&1
eq "$?" "0" "2 Gy partial renewal accepted"
eq "$(snap "$IMSI")" "150/410/440/2/true" "2 carried remainders keep used 150 reserved 410"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'chf-$REF2',state:'active'}).reserved_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'chf-$REF2',state:'active'}).granted_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'chf-$REF2',state:'active'}).carried_octets)")" \
   "230 100 230" "2 Nchf renewal carries 230 remainder with 100 new grant"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-renew',state:'active'}).reserved_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-renew',state:'active'}).granted_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-renew',state:'active'}).carried_octets)")" \
   "180 100 180" "2 Gy renewal carries 180 remainder with 100 new grant"
body "$TMP/r2n.json" "$IMSI" "$TS" "$CHG" "$PDU" 2 30 0
eq "$(post_to "$TMP/r2n" "$BASE$API/$REF2/release" "$TMP/r2n.json")" "204" "2 Nchf release final 30"
gy_peer "$IMSI" "gy-renew" --skip-initial --start-number 2 --terminate-used 80 > "$TMP/gy-t2.out" 2>&1
eq "$?" "0" "2 Gy termination final 80"
eq "$(snap "$IMSI")" "260/0/740/0/true" "2 final accounting 260 used 740 available"

echo "== 2b: zero renewal and FUI hold/carry coexistence =="
IMSI=999000000007003
seed "$IMSI" 1000 280
TS=2026-12-18T02:10:00Z; CHG=903; PDU=93
body "$TMP/c3.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c3n" "$BASE$API" "$TMP/c3.json")" "201" "2b Nchf Create"
REF3="$(loc_ref_file 1 "$TMP/c3n.hdr")"
gy_peer "$IMSI" "gy-zero" --requested 280 --skip-terminate > "$TMP/gy-zero.out" 2>&1
eq "$(snap "$IMSI")" "0/560/440/2/true" "2b shared reservations"
set_quota "$IMSI" 0
body "$TMP/u3n.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 100 0
CODE="$(post_to "$TMP/u3n" "$BASE$API/$REF3" "$TMP/u3n.json")"
eq "$CODE" "200" "2b Nchf zero renewal creates hold"
eq "$(json_num "$TMP/u3n.body" fui)" "1" "2b Nchf zero renewal carries FUI TERMINATE"
eq "$(m "print(String(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'active'}).reserved_octets))")" \
   "180" "2b Nchf HOLD keeps 180"
gy_peer "$IMSI" "gy-zero" --skip-initial --start-number 1 --skip-terminate --update-used 50 > "$TMP/gy-z2.out" 2>&1
eq "$?" "0" "2b Gy zero renewal accepted"
eq "$(snap "$IMSI")" "150/410/440/2/true" "2b both peers keep their own remainders (410 reserved)"
eq "$(m "print(String(db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-zero',state:'active'}).reserved_octets))")" \
   "230" "2b Gy carries 230 remainder with zero new grant"
body "$TMP/c3x.json" "$IMSI" "2026-12-18T02:11:00Z" 933 103 0 - 200
CODE="$(post_to "$TMP/c3x" "$BASE$API" "$TMP/c3x.json")"
eq "$CODE" "201" "2b new session gets no positive credit while both remainders reserved"
eq "$(json_num "$TMP/c3x.body" grant)" "0" "2b new session grant zero"
eq "$(snap "$IMSI")" "150/410/440/2/true" "2b new session reserves nothing"
body "$TMP/r3n.json" "$IMSI" "$TS" "$CHG" "$PDU" 2 50 0
eq "$(post_to "$TMP/r3n" "$BASE$API/$REF3/release" "$TMP/r3n.json")" "204" "2b Nchf release final 50"
eq "$(snap "$IMSI")" "200/230/570/1/true" "2b Nchf release leaves Gy remainder intact"
gy_peer "$IMSI" "gy-zero" --skip-initial --start-number 2 --terminate-used 30 > "$TMP/gy-z3.out" 2>&1
eq "$(snap "$IMSI")" "230/0/770/0/true" "2b final balance after Gy termination"

echo "== 3: Nchf HOLD isolation and exhaustion / different service keys =="
IMSI=999000000007004
seed "$IMSI" 1000 700
TS=2026-12-18T03:00:00Z; CHG=904; PDU=94
body "$TMP/c4.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 700
eq "$(post_to "$TMP/c4n" "$BASE$API" "$TMP/c4.json")" "201" "3 Nchf Create 700"
REF4="$(loc_ref_file 1 "$TMP/c4n.hdr")"
set_quota "$IMSI" 0
body "$TMP/u4n.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 500 0
eq "$(post_to "$TMP/u4n" "$BASE$API/$REF4" "$TMP/u4n.json")" "200" "3 Nchf Update 500 creates HOLD 200"
set_quota "$IMSI" 500
gy_peer "$IMSI" "gy-hold" --requested 500 --skip-terminate > "$TMP/gy-hold.out" 2>&1
eq "$?" "0" "3 Gy create beside pending HOLD accepted"
eq "$(peer_grant "$(cat "$TMP/gy-hold.out")")" "300" "3 Gy grant bounded to available 300 (HOLD protected)"
eq "$(snap "$IMSI")" "500/500/0/2/true" "3 HOLD 200 + Gy 300 reserved, nothing available"
gy_peer "$IMSI" "gy-hold" --skip-initial --start-number 1 --skip-terminate --update-used 100 > "$TMP/gy-hold-u.out" 2>&1
eq "$?" "0" "3 Gy update beside HOLD accepted"
eq "$(snap "$IMSI")" "600/400/0/2/true" "3 Gy renewal preserves HOLD and carries remaining 200"
eq "$(m "print(String(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'active'}).reserved_octets))")" \
   "200" "3 HOLD still exactly 200 after Gy renewal"
body "$TMP/r4n.json" "$IMSI" "$TS" "$CHG" "$PDU" 2 50 0
eq "$(post_to "$TMP/r4n" "$BASE$API/$REF4/release" "$TMP/r4n.json")" "204" "3 Nchf release final 50"
eq "$(snap "$IMSI")" "650/200/150/1/true" "3 HOLD settlement leaves Gy reservation 200 untouched"
gy_peer "$IMSI" "gy-hold" --skip-initial --start-number 2 --terminate-used 20 > "$TMP/gy-hold-t.out" 2>&1
eq "$(snap "$IMSI")" "670/0/330/0/true" "3 final shared balance 670/0/330"

echo "== 4: different service identities / accounts / namespace collision =="
IMSI=999000000007005
seed "$IMSI" 1000 280
TS=2026-12-18T04:00:00Z; CHG=905; PDU=95
body "$TMP/c5a.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280 1001 internet
eq "$(post_to "$TMP/c5an" "$BASE$API" "$TMP/c5a.json")" "201" "4 Nchf RG1001 create"
REF5="$(loc_ref_file 1 "$TMP/c5an.hdr")"
gy_peer "$IMSI" "gy-rg2" --rating-group 1002 --requested 280 --skip-terminate > "$TMP/gy-rg2.out" 2>&1
eq "$?" "0" "4 Gy RG1002 create"
body "$TMP/c5b.json" "$IMSI" "2026-12-18T04:01:00Z" 915 96 0 - 280 1001 other
eq "$(post_to "$TMP/c5bn" "$BASE$API" "$TMP/c5b.json")" "201" "4 Nchf different DNN other create"
REF5B="$(loc_ref_file 1 "$TMP/c5bn.hdr")"
eq "$(snap "$IMSI")" "0/840/160/3/true" "4 three service-key reservations share one account"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'active'})+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-rg2',state:'active'}).rating_group+' '+db.ocs_reservations.findOne({imsi:'$IMSI',session_id:'gy-rg2',state:'active'}).reserved_octets)")" "3 1002 280" \
   "4 reservations identified independently by APN/RG"
body "$TMP/r5a.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 100 0
eq "$(post_to "$TMP/r5an" "$BASE$API/$REF5/release" "$TMP/r5a.json")" "204" "4 Nchf RG1001 release"
eq "$(snap "$IMSI")" "100/560/340/2/true" "4 release left Gy RG1002 and other DNN reservations"
body "$TMP/r5b.json" "$IMSI" "2026-12-18T04:01:00Z" 915 96 1 60 0 1001 other
eq "$(post_to "$TMP/r5bn" "$BASE$API/$REF5B/release" "$TMP/r5b.json")" "204" "4 Nchf other DNN release"
gy_peer "$IMSI" "gy-rg2" --skip-initial --start-number 1 --rating-group 1002 --service-identifier 1 --terminate-used 40 > "$TMP/gy-rg2t.out" 2>&1
eq "$(snap "$IMSI")" "200/0/800/0/true" "4 all service reservations settled exactly"

IMSI=999000000007006
seed "$IMSI" 1000 280
TS=2026-12-18T04:10:00Z; CHG=906; PDU=97
body "$TMP/c6.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c6n" "$BASE$API" "$TMP/c6.json")" "201" "4 collision baseline Nchf create"
REF6="$(loc_ref_file 1 "$TMP/c6n.hdr")"
eq "$(snap "$IMSI")" "0/280/720/1/true" "4 collision baseline reserved 280"
gy_peer "$IMSI" "chf-$REF6" --requested 280 --skip-terminate > "$TMP/gy-collide.out" 2>&1
GY_RC=$?
[ "$GY_RC" != "0" ] && pass "4 adversarial Gy Session-Id in chf- namespace rejected" || fail "4 adversarial Gy Session-Id was accepted"
eq "$(snap "$IMSI")" "0/280/720/1/true" "4 adversarial Gy request changed no balance/reservation"
body "$TMP/r6.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 0 0
eq "$(post_to "$TMP/r6n" "$BASE$API/$REF6/release" "$TMP/r6.json")" "204" "4 Nchf session still releases normally"
eq "$(snap "$IMSI")" "0/0/1000/0/true" "4 collision isolation final balance"

IMSI_A=999000000007007; IMSI_B=999000000007008
seed "$IMSI_A" 1000 280; seed "$IMSI_B" 700 280
TS=2026-12-18T04:20:00Z; CHG=907; PDU=98
body "$TMP/c7a.json" "$IMSI_A" "$TS" "$CHG" "$PDU" 0 - 280
body "$TMP/c7b.json" "$IMSI_B" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c7an" "$BASE$API" "$TMP/c7a.json")" "201" "4 account A create"
REF7A="$(loc_ref_file 1 "$TMP/c7an.hdr")"
eq "$(post_to "$TMP/c7bn" "$BASE$API" "$TMP/c7b.json")" "201" "4 account B create"
REF7B="$(loc_ref_file 1 "$TMP/c7bn.hdr")"
gy_peer "$IMSI_A" "acct-a-sid" --requested 200 --skip-terminate > "$TMP/gy-a.out" 2>&1
gy_peer "$IMSI_B" "acct-b-sid" --requested 200 --skip-terminate > "$TMP/gy-b.out" 2>&1
eq "$(snap "$IMSI_A")" "0/560/440/2/true" "4 account A isolated (Nchf280+Gy280)"
eq "$(snap "$IMSI_B")" "0/560/140/2/true" "4 account B isolated (Nchf280+Gy280)"
body "$TMP/r7a.json" "$IMSI_A" "$TS" "$CHG" "$PDU" 1 100 0
body "$TMP/r7b.json" "$IMSI_B" "$TS" "$CHG" "$PDU" 1 50 0
eq "$(post_to "$TMP/r7an" "$BASE$API/$REF7A/release" "$TMP/r7a.json")" "204" "4 account A Nchf release"
eq "$(post_to "$TMP/r7bn" "$BASE$API/$REF7B/release" "$TMP/r7b.json")" "204" "4 account B Nchf release"
eq "$(snap "$IMSI_A")" "100/280/620/1/true" "4 account A independent"
eq "$(snap "$IMSI_B")" "50/280/370/1/true" "4 account B independent"
gy_peer "$IMSI_A" "acct-a-sid" --skip-initial --start-number 1 --terminate-used 20 > /dev/null 2>&1
gy_peer "$IMSI_B" "acct-b-sid" --skip-initial --start-number 1 --terminate-used 10 > /dev/null 2>&1
eq "$(snap "$IMSI_A")" "120/0/880/0/true" "4 account A final"
eq "$(snap "$IMSI_B")" "60/0/640/0/true" "4 account B final"
# A second subscriber reusing an existing Session-Id is refused before any effect.
IMSI_C=999000000009009
seed "$IMSI_C" 1000 280
gy_peer "$IMSI_C" "acct-a-sid" --requested 280 --skip-terminate > "$TMP/gy-c.out" 2>&1
GY_RC=$?
[ "$GY_RC" != "0" ] && pass "4 cross-account Gy Session-Id reuse rejected" || fail "4 cross-account Gy Session-Id reuse accepted"
eq "$(snap "$IMSI_C")" "0/0/1000/0/true" "4 refused Session-Id writes no reservation/balance"

echo "== 5: exhaustion isolation in both directions =="
IMSI=999000000007009
seed "$IMSI" 280 280
TS=2026-12-18T05:00:00Z; CHG=908; PDU=99
body "$TMP/c8.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c8n" "$BASE$API" "$TMP/c8.json")" "201" "5 Nchf first reserves all 280"
REF8="$(loc_ref_file 1 "$TMP/c8n.hdr")"
gy_peer "$IMSI" "gy-empty" --requested 280 --skip-terminate > "$TMP/gy-empty.out" 2>&1
eq "$(peer_grant "$(cat "$TMP/gy-empty.out")")" "0" "5 Nchf-first: Gy receives zero grant"
eq "$(snap "$IMSI")" "0/280/0/1/true" "5 Nchf-first: Gy adds no reservation/negative balance"
body "$TMP/r8.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 280 0
eq "$(post_to "$TMP/r8n" "$BASE$API/$REF8/release" "$TMP/r8.json")" "204" "5 Nchf release exhausts account"
eq "$(snap "$IMSI")" "280/0/0/0/true" "5 true disposable depletion 280/0/0"

IMSI=999000000007010
seed "$IMSI" 280 280
TS=2026-12-18T05:10:00Z; CHG=909; PDU=100
gy_peer "$IMSI" "gy-full" --requested 280 --skip-terminate > "$TMP/gy-full.out" 2>&1
eq "$(peer_grant "$(cat "$TMP/gy-full.out")")" "280" "5 Gy first reserves all 280"
body "$TMP/c9.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
CODE="$(post_to "$TMP/c9n" "$BASE$API" "$TMP/c9.json")"
eq "$CODE" "201" "5 Gy-first: Nchf Create has no positive grant"
eq "$(json_num "$TMP/c9n.body" grant)" "0" "5 Gy-first: Nchf grant is zero"
eq "$(snap "$IMSI")" "0/280/0/1/true" "5 Gy-first: Nchf adds no reservation"
gy_peer "$IMSI" "gy-full" --skip-initial --start-number 1 --terminate-used 280 > "$TMP/gy-fullt.out" 2>&1
eq "$(snap "$IMSI")" "280/0/0/0/true" "5 Gy-first true depletion 280/0/0"

echo "== 6: duplicate replay on shared account, Ro unit isolation =="
IMSI=999000000007011
seed "$IMSI" 1000 280
TS=2026-12-18T06:00:00Z; CHG=910; PDU=101
body "$TMP/c10.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c10n" "$BASE$API" "$TMP/c10.json")" "201" "6 Create"
REF10="$(loc_ref_file 1 "$TMP/c10n.hdr")"
body "$TMP/u10.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 100 0
eq "$(post_to "$TMP/u10n" "$BASE$API/$REF10" "$TMP/u10.json")" "200" "6 Update"
body "$TMP/r10.json" "$IMSI" "$TS" "$CHG" "$PDU" 2 50 0
eq "$(post_to "$TMP/r10n" "$BASE$API/$REF10/release" "$TMP/r10.json")" "204" "6 Release"
eq "$(post_to "$TMP/r10nr" "$BASE$API/$REF10/release" "$TMP/r10.json")" "204" "6 Release replay accepted"
eq "$(snap "$IMSI")" "150/0/850/0/true" "6 replay charged each operation once"

IMSI=999000000007012
seed "$IMSI" 1000 280
TS=2026-12-18T06:10:00Z; CHG=911; PDU=102
body "$TMP/c11.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 280
eq "$(post_to "$TMP/c11n" "$BASE$API" "$TMP/c11.json")" "201" "6 Ro case Nchf data create"
REF11="$(loc_ref_file 1 "$TMP/c11n.hdr")"
gy_peer "$IMSI" "gy-ro" --requested 280 --skip-terminate > "$TMP/gy-ro.out" 2>&1
eq "$(snap "$IMSI")" "0/560/440/2/true" "6 Ro case data reservations active"
VO="$TMP/ro-voice.out"
gy_peer "$IMSI" "ro-voice-1" --service-context 32260@3gpp.org --unit time --requested 60 --update-used 20 --terminate-used 10 > "$VO" 2>&1
eq "$?" "0" "6 Ro voice call completed"
eq "$(voice_snap "$IMSI")" "30/0/3570/true" "6 voice debited 30 seconds independently"
eq "$(snap "$IMSI")" "0/560/440/2/true" "6 voice charging did not touch data balance"
SO="$TMP/ro-sms.out"
gy_peer "$IMSI" "ro-sms-1" --service-context 32260@3gpp.org --event --rating-group 1002 --service-identifier 2 > "$SO" 2>&1
eq "$?" "0" "6 Ro SMS event completed"
eq "$(sms_snap "$IMSI")" "1/99/true" "6 SMS debited one event independently"
eq "$(snap "$IMSI")" "0/560/440/2/true" "6 SMS charging did not touch data balance"
body "$TMP/r11.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 10 0
eq "$(post_to "$TMP/r11n" "$BASE$API/$REF11/release" "$TMP/r11.json")" "204" "6 data Nchf release"
gy_peer "$IMSI" "gy-ro" --skip-initial --start-number 1 --terminate-used 10 > /dev/null 2>&1
eq "$(snap "$IMSI")" "20/0/980/0/true" "6 data final accounting unaffected by voice/SMS"
eq "$(voice_snap "$IMSI")" "30/0/3570/true" "6 voice ledger unchanged"
eq "$(sms_snap "$IMSI")" "1/99/true" "6 SMS ledger unchanged"

echo "== 7: repeatable synchronized burst on low-credit shared account =="
SEED=20261218
ITER=8
BOK=0; BFAIL=0
for i in $(seq 1 "$ITER"); do
    IMSI=$((999000000008000 + i))
    seed "$IMSI" 400 300
    TS="$(printf '2026-12-18T07:%02d:00Z' "$i")"; CHG=$((1000 + i)); PDU=$((110 + i))
    body "$TMP/b-$i.json" "$IMSI" "$TS" "$CHG" "$PDU" 0 - 300
    if [ $((i % 2)) = 0 ]; then delay="gy"; else delay="nchf"; fi
    run_pair "burst-$i" "$IMSI" "$delay" "gy-burst-$i" "$TMP/b-$i.json"
    GYG="$(peer_grant "$(cat "$TMP/burst-$i-gy.out")")"
    NC="$(cat "$TMP/burst-$i-n.code")"
    NGR="$(json_num "$TMP/burst-$i-n.body" grant 2>/dev/null || echo 0)"
    SNAP="$(snap "$IMSI")"
    if [ "$NC" = "201" ] && [ "$(( ${GYG:-0} + ${NGR:-0} ))" = "400" ] && [ "$SNAP" = "0/400/0/2/true" ]; then
        BOK=$((BOK + 1))
    else
        BFAIL=$((BFAIL + 1)); fail "7 burst iteration $i gy=${GYG:-none} nchf=${NGR:-none} code=$NC snap=$SNAP"
    fi
    gy_peer "$IMSI" "gy-burst-$i" --skip-initial --start-number 1 --terminate-used $(( i * 5 )) > /dev/null 2>&1
    REFB="$(loc_ref_file 1 "$TMP/burst-$i-n.hdr")"
    body "$TMP/br-$i.json" "$IMSI" "$TS" "$CHG" "$PDU" 1 "$(( i * 2 + 3 ))" 0
    CODE="$(post_to "$TMP/burst-$i-r" "$BASE$API/$REFB/release" "$TMP/br-$i.json")"
    WANT_USED=$(( i * 7 + 3 ))
    SNAP2="$(snap "$IMSI")"
    if [ "$CODE" = "204" ] && [ "$SNAP2" = "$WANT_USED/0/$((400 - WANT_USED))/0/true" ]; then
        BOK=$((BOK + 1))
    else
        BFAIL=$((BFAIL + 1)); fail "7 burst settle iteration $i code=$CODE snap=$SNAP2 want=$WANT_USED/0/$((400 - WANT_USED))/0/true"
    fi
done
eq "$BFAIL" "0" "7 burst seed=$SEED iterations=$ITER concurrency=2 all exact"
echo "BURST seed=$SEED iterations=$ITER concurrency=2 checks_ok=$BOK failures=$BFAIL"

echo
echo "gy-nchf-shared-account: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
