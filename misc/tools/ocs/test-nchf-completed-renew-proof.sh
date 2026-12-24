#!/bin/bash
# test-nchf-completed-renew-proof.sh — DB-layer proof/identity matrix for
# completed-renewal residual admission retirement, plus sibling/other-owner
# preservation. Calls the production helper through ocs-recon-harness on
# synthetic, isolated documents.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ "${OCS_TEST_PROOF_MODE:-}" != "1" ]; then
    out="${TMPDIR:-/tmp}/nchf-completed-renew-proof.out"
    env OCS_TEST_PROOF_MODE=1 OCS_TEST_RESERVATION_INDEX=deploy \
        "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
    rc=$?
    cat "$out"
    exit "$rc"
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
URI="${OCS_TEST_MONGODB_URI}"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/cr-proof-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

IMSI=999000000007200
SID="completed-renew-proof;1"
SID2="completed-renew-neighbor;1"
APN=internet

PASS=0
FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=completed-renew-proof::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }
[ -x "$HARNESS" ] || { echo "ABORT: harness missing: $HARNESS" >&2; exit 2; }

hash_text(){ python3 - "$1" <<'PY'
import hashlib,sys
print(hashlib.sha256(sys.argv[1].encode()).hexdigest())
PY
}
SVC="apn:696e7465726e6574|rg:1001|si:x0"
OP="$(hash_text "gy.mutation|$IMSI|$SID|$SVC|settle|2|1")"
USAGE_ID="$(hash_text "gy.usage|$IMSI|$SID|$SVC|usage|2|1")"
FP="$(hash_text "gy.usagefp|$IMSI|$SID|$SVC|2|1|used:1:400|req:1:1000")"
REQID="$(hash_text "gy.request|$IMSI|$SID|2|1")"
REQFP="$(hash_text "request-fingerprint|$IMSI|$SID|2|1")"
TOKEN="$(hash_text "gy.renew-admit|$SID|$SVC|$OP|$FP" | cut -c1-24)"
OTHER_TOKEN="aaaaaaaaaaaaaaaaaaaaaaab"
CROSS_TOKEN="$(python3 - <<'PYEOF'
import hashlib
print(hashlib.sha256(("gy.renew-admit|completed-renew-proof;1|apn:696e7465726e6574|rg:1002|si:x0|" + "d"*64 + "|" + "e"*64).encode()).hexdigest()[:24])
PYEOF
)"
SRC=111111111111111111111111
TGT=222222222222222222222222
NEI=333333333333333333333333

seed_mode(){ # mode
    local mode="$1"
    python3 - "$mode" "$IMSI" "$SID" "$SID2" "$APN" "$SVC" "$OP" "$USAGE_ID" \
        "$FP" "$REQID" "$REQFP" "$TOKEN" "$OTHER_TOKEN" "$SRC" "$TGT" \
        "$NEI" "$CROSS_TOKEN" > "$TMP/seed.js" <<'PY'
import copy,json,sys
(mode,imsi,sid,sid2,apn,svc,op,uid,fp,reqid,reqfp,token,other,src,tgt,
 nei,cross)=sys.argv[1:18]
now="2026-12-24T00:00:00Z"

def js(v):
    if isinstance(v, dict) and set(v.keys())=={"$oid"}:
        return 'ObjectId("%s")' % v["$oid"]
    if isinstance(v, bool):
        return "true" if v else "false"
    if v is None:
        return "null"
    if isinstance(v, (int,float)):
        return str(v)
    if isinstance(v, str):
        return json.dumps(v)
    if isinstance(v, list):
        return "[" + ",".join(js(x) for x in v) + "]"
    if isinstance(v, dict):
        return "{" + ",".join(json.dumps(k)+":"+js(x) for k,x in v.items()) + "}"
    raise SystemExit("bad type")

source={
 "_id":{"$oid":src},"session_id":sid,"imsi":imsi,"apn":apn,
 "service_key":svc,"charging_type":"data_volume",
 "grant_cc_request_type":"INITIAL","grant_cc_request_number":0,
 "reserved_octets":1000,"used_octets":400,"released_octets":0,
 "overuse_octets":0,"granted_octets":1000,"result_code":2001,
 "validity_time":300,"final_unit":False,"final_unit_action":0,
 "rating_group":1001,"service_identifier":0,
 "rating_group_present":True,"service_identifier_present":False,
 "tariff_rule_id":"r1","state":"settled","settle_state":"settled",
 "settle_protocol":5,"settle_operation_id":op,
 "settle_usage_fingerprint":fp,"settle_used":400,"settle_debit":400,
 "settle_reserved":1000,"settle_released":-400,"settle_overuse":0,
 "settle_fence":1,"settle_token":src,"renew_granted_octets":1000,
 "renew_carried_octets":600,"renew_target_reserved_octets":1000,
 "renew_target_reservation_id":tgt,"renew_operation_id":op,
 "renew_usage_fingerprint":fp,"settled_at":now,"created_at":now,
 "updated_at":now}
target={
 "_id":{"$oid":tgt},"session_id":sid,"imsi":imsi,"apn":apn,
 "service_key":svc,"charging_type":"data_volume",
 "grant_cc_request_type":"UPDATE","grant_cc_request_number":1,
 "reserved_octets":1000,"granted_octets":1000,"carried_octets":600,
 "used_octets":0,"released_octets":0,"overuse_octets":0,
 "result_code":2001,"validity_time":300,"final_unit":False,
 "final_unit_action":0,"rating_group":1001,"service_identifier":0,
 "rating_group_present":True,"service_identifier_present":False,
 "tariff_rule_id":"r1","state":"active",
 "renew_source_reservation_id":src,"renew_operation_id":op,
 "renew_usage_fingerprint":fp,"renew_source_used_octets":400,
 "renew_source_reserved_octets":1000,"created_at":now,
 "updated_at":now,"settled_at":None}
group={
 "service_key":svc,"rating_group":1001,"service_identifier":0,
 "rg_present":True,"si_present":False,"rule_id":"r1",
 "charging_type":"data_volume","unit":"octets","mutation_id":op,
 "usage_id":uid,"usage_fingerprint":fp,"outcome_note":"",
 "requested_octets":1000,"requested_present":True,"used_octets":400,
 "used_present":True,"granted_octets":1000,"validity_time":300,
 "final_unit":0,"final_unit_action":0,"result_code":2001,
 "settled_used":400,"settled_debit":400,"held_octets":0,
 "hold_target_reservation_id":"","settled_overuse":0,"service_state":2}
outcome={
 "_id":reqid,"fingerprint":reqfp,"session_id":sid,"imsi":imsi,
 "apn":apn,"cc_request_type":2,"cc_request_number":1,
 "cca_result":2001,"state":1,"created_at":now,"updated_at":now,
 "groups":[group]}
usage={
 "_id":{"$oid":"444444444444444444444444"},"session_id":sid,
 "imsi":imsi,"apn":apn,"cc_request_type":"UPDATE",
 "cc_request_number":1,"input_octets":0,"output_octets":0,
 "total_octets":400,"charging_type":"data_volume","charged":True,
 "result_code":2001,"granted_octets":1000,"validity_time":300,
 "final_unit":False,"final_unit_action":0,"rating_group":1001,
 "service_identifier":0,"rating_group_present":True,
 "service_identifier_present":False,"tariff_rule_id":"r1",
 "service_key":svc,"created_at":now}
archive={
 "_id":src,"imsi":imsi,"apn":apn,"session_id":sid,
 "service_key":svc,"operation_id":src,"reservation_id":src,
 "kind":"settle","fence":1,"terminal_state":"settled",
 "used_octets":400,"debit_octets":400,"released_octets":0,
 "protocol":3,"archived_at":now}
balance={
 "imsi":imsi,"data_total":100000,"data_used":400,
 "data_reserved":1000,"data_available":98600,"version":1,
 "mutation_seq":1,"gy_fence":{src:1},"gy_receipts":{},
 "settle_tokens":[]}
session={
 "session_id":sid,"imsi":imsi,"apn":apn,"state":"active",
 "admission_count":1,"admissions":{token:{"at":1766476800,
 "instance":"seed-old"}},"created_at":now,"updated_at":now}
neighbor_session=None
neighbor_resv=None
usage2=None
extra_docs=[]

# mode mutations
def valid_receipt_doc():
    return {"token":src,"protocol":5,
      "operation_id":op,"usage_fingerprint":fp,"renew_target":tgt,
      "renew_reserved":1000,"renew_granted":1000,"renew_carried":600,
      "fence":1,"debit":400,"reserved":1000,"released":-400,"used":400}
if mode=="locator-valid":
    session["admissions"][token]["request_id"]=reqid
elif mode=="locator-malformed":
    session["admissions"][token]["request_id"]="not-a-hex-request-id"
elif mode=="locator-missing-outcome":
    session["admissions"][token]["request_id"]="f"*64
elif mode=="locator-other-request":
    session["admissions"][token]["request_id"]="f"*64
    other_req=copy.deepcopy(outcome)
    other_req["_id"]="f"*64
    other_req["fingerprint"]="9"*64
    other_req["groups"][0]["service_key"]="apn:696e7465726e6574|rg:1002|si:x0"
    other_req["groups"][0]["mutation_id"]="9"*64
    other_req["groups"][0]["usage_fingerprint"]="8"*64
    extra_docs.append(("ocs_gy_request_outcomes", other_req))
elif mode=="no-token-historical":
    session={"session_id":sid,"imsi":imsi,"apn":apn,"state":"closed",
      "admission_count":0,"admissions":{},"created_at":now,"updated_at":now}
    balance={"imsi":imsi,"data_total":100000,"data_used":0,
      "data_reserved":0,"data_available":100000,"version":1,
      "mutation_seq":1,"gy_fence":{},"gy_receipts":{},"settle_tokens":[]}
    source=None; target=None; usage=None; archive=None
elif mode=="valid-receipt":
    archive=None
    balance["gy_receipts"]={src:valid_receipt_doc()}
    balance["settle_tokens"]=[src]
elif mode=="bad-receipt":
    r=valid_receipt_doc(); r["protocol"]=3
    balance["gy_receipts"]={src:r}
    balance["settle_tokens"]=[src]
elif mode in ("receipt-renew-reserved-mismatch",
              "receipt-held-nonzero","receipt-hold-target",
              "receipt-fence-mismatch","receipt-amount-mismatch",
              "receipt-archive-conflict"):
    r=valid_receipt_doc()
    if mode=="receipt-renew-reserved-mismatch": r["renew_reserved"]=999
    elif mode=="receipt-held-nonzero": r["held"]=1
    elif mode=="receipt-hold-target": r["hold_target"]=tgt
    elif mode=="receipt-fence-mismatch": r["fence"]=9
    elif mode=="receipt-amount-mismatch": r["debit"]=399
    balance["gy_receipts"]={src:r}
    balance["settle_tokens"]=[src]
    if mode!="receipt-archive-conflict":
        archive=None
    else:
        archive["used_octets"]=399
elif mode=="missing-archive":
    archive=None
elif mode=="missing-source":
    source=None
elif mode=="missing-target":
    target=None
elif mode=="target-amount-mismatch":
    target["reserved_octets"]=999
elif mode=="target-state-released":
    target["state"]="released"
elif mode=="target-service-mismatch":
    target["service_key"]="apn:696e7465726e6574|rg:1002|si:x0"
elif mode=="source-protocol3":
    source["settle_protocol"]=3
elif mode=="source-fp-mismatch":
    source["settle_usage_fingerprint"]="f"*64
elif mode=="source-released-mismatch":
    source["released_octets"]=1
elif mode=="fence-mismatch":
    balance["gy_fence"]={src:9}
elif mode=="archive-used-mismatch":
    archive["used_octets"]=399
elif mode=="archive-fence-mismatch":
    archive["fence"]=9
elif mode=="archive-identity-mismatch":
    archive["operation_id"]="f"*64
elif mode=="ledger-inconsistent":
    balance["data_available"]=98601
elif mode=="ledger-reserved-short":
    balance["data_reserved"]=999
    balance["data_available"]=98601
elif mode=="usage-missing":
    usage=None
elif mode=="usage-duplicate":
    usage2=dict(usage)
    usage2["_id"]={"$oid":"555555555555555555555555"}
elif mode=="usage-amount-mismatch":
    usage["total_octets"]=399
elif mode=="outcome-pending":
    outcome["state"]=0; outcome["cca_result"]=0
elif mode=="outcome-quarantine":
    outcome["state"]=3
elif mode=="outcome-rejected":
    outcome["state"]=1; outcome["cca_result"]=5012
    outcome["groups"][0]["result_code"]=5012
elif mode=="outcome-group-result":
    outcome["groups"][0]["result_code"]=5012
elif mode=="outcome-group-fp":
    outcome["groups"][0]["usage_fingerprint"]="e"*64
elif mode=="outcome-group-service":
    outcome["groups"][0]["service_key"]="apn:696e7465726e6574|rg:1002|si:x0"
elif mode=="admission-other-token":
    session["admissions"]={other:{"at":1766476800,"instance":"other"}}
elif mode=="admission-count-mismatch":
    session["admission_count"]=2
elif mode=="extra-other-token":
    session["admissions"][other]={"at":1766476801,"instance":"other-live"}
    session["admission_count"]=2
elif mode=="cross-service-other-token":
    session["admissions"][cross]={"at":1766476802,
      "instance":"other-service-inflight"}
    session["admission_count"]=2
elif mode=="neighbor-session":
    balance["data_reserved"]=2000
    balance["data_available"]=97600
    neighbor_session={"session_id":sid2,"imsi":imsi,"apn":apn,
      "state":"active","admission_count":0,"admissions":{},
      "created_at":now,"updated_at":now}
    neighbor_resv={"_id":{"$oid":nei},"session_id":sid2,"imsi":imsi,
      "apn":apn,"service_key":svc,"charging_type":"data_volume",
      "grant_cc_request_type":"INITIAL","grant_cc_request_number":0,
      "reserved_octets":1000,"granted_octets":1000,"used_octets":100,
      "released_octets":0,"overuse_octets":0,"result_code":2001,
      "validity_time":300,"final_unit":False,"final_unit_action":0,
      "rating_group":1001,"service_identifier":0,
      "rating_group_present":True,"service_identifier_present":False,
      "tariff_rule_id":"r1","state":"active","created_at":now,
      "updated_at":now}
elif mode not in ("valid","only-request-match","only-request-mismatch","cross-service-other-token","locator-valid","locator-malformed","locator-missing-outcome","locator-other-request","valid-receipt","bad-receipt","receipt-renew-reserved-mismatch","receipt-held-nonzero","receipt-hold-target","receipt-fence-mismatch","receipt-amount-mismatch","receipt-archive-conflict","archive-fence-mismatch","archive-identity-mismatch","no-token-historical"):
    raise SystemExit("unknown mode "+mode)

print('db.ocs_subscribers.deleteMany({imsi:"%s"});'%imsi)
for c in ["ocs_balances","ocs_sessions","ocs_reservations","ocs_usage_records",
          "ocs_gy_allocations","ocs_gy_request_outcomes",
          "ocs_gy_operation_archive"]:
    print('db.%s.deleteMany({imsi:"%s"});'%(c,imsi))
print('db.ocs_subscribers.insertOne({imsi:"%s",msisdn:"999000000000",status:"active",plan_id:"proof_plan"});'%imsi)
print('db.ocs_tariff_plans.deleteMany({plan_id:"proof_plan"});')
print('db.ocs_tariff_plans.insertOne({plan_id:"proof_plan",quota_per_grant:NumberLong(1000),validity_time:300,rules:[{rule_id:"r1",apn:"internet",rating_group:1001,unit:"octets",quota_per_grant:NumberLong(1000),validity_time:300,charging_type:"data_volume"}]});')
def ins(coll, doc):
    if doc is not None:
        print('db.%s.insertOne(%s);'%(coll, js(doc)))
ins("ocs_balances",balance)
ins("ocs_sessions",session)
ins("ocs_sessions",neighbor_session)
ins("ocs_reservations",source)
ins("ocs_reservations",target)
ins("ocs_reservations",neighbor_resv)
ins("ocs_gy_request_outcomes",outcome)
ins("ocs_usage_records",usage)
ins("ocs_usage_records",usage2)
ins("ocs_gy_operation_archive",archive)
for coll,doc in extra_docs:
    ins(coll,doc)
PY
    mongosh "$URI" --quiet --file "$TMP/seed.js" >/dev/null 2>"$TMP/seed.err" || {
        echo "seed failed for $mode" >&2; cat "$TMP/seed.err" >&2; return 1; }
}

snap(){ # tag
    mongosh "$URI" --quiet --eval '
    var imsi="'"$IMSI"'";
    var b=db.ocs_balances.findOne({imsi:imsi});
    var ss=db.ocs_sessions.find({imsi:imsi}).toArray();
    var rs=db.ocs_reservations.find({imsi:imsi}).toArray();
    var os=db.ocs_gy_request_outcomes.find({imsi:imsi}).toArray();
    var us=db.ocs_usage_records.find({imsi:imsi}).toArray();
    var ars=db.ocs_gy_operation_archive.find({imsi:imsi}).toArray();
    function keys(o){return Object.keys(o||{}).sort();}
    function num(x){return x===undefined||x===null?"":String(x);}
    var sum=0; us.forEach(function(x){sum+=Number(x.total_octets||0);});
    print(JSON.stringify({
      bal:{used:num(b.data_used),reserved:num(b.data_reserved),
           available:num(b.data_available),total:num(b.data_total),
           fence_keys:keys(b.gy_fence),receipt_keys:keys(b.gy_receipts),
           settle_tokens:(b.settle_tokens||[]).slice().sort()},
      sessions:ss.map(function(x){return {session_id:x.session_id,state:x.state,
          admission_count:Number(x.admission_count||0),
          admission_keys:keys(x.admissions),
          admissions:x.admissions||{}};}).sort(function(a,b){return a.session_id<b.session_id?-1:1;}),
      reservations:rs.map(function(x){return {id:String(x._id),
          session_id:x.session_id,state:x.state,
          grant:x.grant_cc_request_type,num:Number(x.grant_cc_request_number),
          reserved:num(x.reserved_octets),granted:num(x.granted_octets),
          carried:num(x.carried_octets),used:num(x.used_octets),
          released:num(x.released_octets),settle_state:x.settle_state||"",
          settle_protocol:Number(x.settle_protocol||0),
          settle_op:x.settle_operation_id||"",settle_fp:x.settle_usage_fingerprint||"",
          renew_op:x.renew_operation_id||"",renew_fp:x.renew_usage_fingerprint||"",
          renew_target:x.renew_target_reservation_id||"",
          renew_source:x.renew_source_reservation_id||"",
          service_key:x.service_key||""};}).sort(function(a,b){return a.id<b.id?-1:1;}),
      outcomes:os.map(function(x){return {id:x._id,type:Number(x.cc_request_type),
          num:Number(x.cc_request_number),state:Number(x.state),
          cca:Number(x.cca_result),fp:x.fingerprint||"",
          groups:(x.groups||[]).map(function(g){return {
             service_key:g.service_key||"",mutation_id:g.mutation_id||"",
             usage_id:g.usage_id||"",usage_fingerprint:g.usage_fingerprint||"",
             result_code:Number(g.result_code||0),service_state:Number(g.service_state||0),
             used:num(g.used_octets),granted:num(g.granted_octets),
             requested:num(g.requested_octets)};})};}).sort(function(a,b){return a.id<b.id?-1:1;}),
      usage_count:us.length,usage_sum:String(sum),
      usage:us.map(function(x){return {session_id:x.session_id,
          type:x.cc_request_type,num:Number(x.cc_request_number),
          total:num(x.total_octets),granted:num(x.granted_octets),
          result_code:Number(x.result_code||0),service_key:x.service_key||""};}),
      archive:ars.map(function(x){return {id:String(x._id),
          session_id:x.session_id||"",service_key:x.service_key||"",
          kind:x.kind||"",terminal_state:x.terminal_state||"",
          used:num(x.used_octets),debit:num(x.debit_octets),
          released:num(x.released_octets),fence:num(x.fence)};}).sort(function(a,b){return a.id<b.id?-1:1;})
    }));
    ' > "$TMP/snap-$1.json" 2>/dev/null
}
sval(){ python3 - "$TMP/snap-$1.json" "$2" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); cur=d
for tok in sys.argv[2].split('.'):
    if '[' in tok:
        k,i=tok[:-1].split('['); cur=cur[k][int(i)]
    elif tok=='length' and isinstance(cur,list): cur=len(cur)
    elif tok: cur=cur[tok]
if isinstance(cur,bool): print('true' if cur else 'false')
elif cur is None: print('null')
elif isinstance(cur,(dict,list)): print(json.dumps(cur,sort_keys=True,separators=(',',':')))
else: print(cur)
PY
}
same_snap(){ # tag1 tag2 label
    if python3 - "$TMP/snap-$1.json" "$TMP/snap-$2.json" <<'PY'
import json,sys
a=json.load(open(sys.argv[1])); b=json.load(open(sys.argv[2]))
sys.exit(0 if a==b else 1)
PY
    then pass "$3"; else
        fail "$3 (durable snapshot changed)"
        diff <(python3 -m json.tool "$TMP/snap-$1.json") \
             <(python3 -m json.tool "$TMP/snap-$2.json") | head -40 || true
    fi
}

run_recover(){ # only_request(optional '-' means none)
    local only="$1"
    if [ "$only" = "-" ]; then only=""; fi
    OUT="$(timeout 30 "$HARNESS" completed-renew-recover "$IMSI" "$SID" "$APN" "$only" 2>&1)"
    RC="$?"
    if [ -z "$(printf '%s\n' "$OUT" | awk '$1=="RECOVER"')" ]; then
        echo "HARNESS_DEBUG rc=$RC out=$OUT" >&2
    fi
    awk '$1=="RECOVER"{for(i=1;i<=NF;i++) if($i ~ /^rc=/){sub("rc=","",$i); print $i}}' <<EOF
$OUT
EOF
}

profile_reset(){
    m "db.setProfilingLevel(0); try{db.system.profile.drop()}catch(e){}; db.setProfilingLevel(2);" >/dev/null 2>&1
}
profile_count(){ # js expression returning number
    mongosh "$URI" --quiet --eval "$1" | tr -d '\r' | tail -1
}
profile_plan(){ # collection filter-js
    mongosh "$URI" --quiet --eval '
    var ns=db.getName()+"."+'"$1"';
    var p=db.system.profile.find({ns:ns,op:{$in:["query","command"]}}).sort({ts:-1}).toArray();
    var hit=p.filter(function(x){return "$2" ? true : true;});
    if(!p.length){print("NONE");quit();}
    print(p[0].planSummary||"");
    ' | tr -d '\r' | tail -1
}

negative_case(){ # mode label [expected_count] [expected_key]
    local mode="$1" label="$2" exp_count="${3:-1}" exp_key="${4:-$TOKEN}"
    seed_mode "$mode" || { fail "$label seed"; return; }
    snap before
    rec="$(run_recover -)"
    snap after
    eq "$rec" "12" "$label refuses with recovery-pending"
    same_snap before after "$label leaves every durable record unchanged"
    eq "$(sval after sessions[0].admission_count)" "$exp_count" "$label keeps exact token count"
    eq "$(sval after sessions[0].admission_keys[0])" "$exp_key" "$label keeps exact token key"
}

echo "== completed-renew proof matrix =="
echo "harness_sha256=$(sha256sum "$HARNESS" | awk '{print $1}')"
echo "token=$TOKEN request=$REQID"

# Positive full proof and retirement.
seed_mode valid || fail "valid seed"
snap valid-before
profile_reset
rec="$(run_recover -)"
PROF_OUT_POINT="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter._id": {$exists:true}}).count())')"
PROF_OUT_ANY="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes"}).count())')"
PROF_RES_SCAN="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}).count())')"
PROF_RES_PLAN="$(mongosh "$URI" --quiet --eval '
    var p=db.system.profile.findOne({ns:db.getName()+".ocs_reservations",
        "command.filter.grant_cc_request_type":"UPDATE"});
    print(p&&p.planSummary||"NONE");' | tr -d '\r' | tail -1)"
snap valid-after
eq "$rec" "0" "valid: helper returns OGS_OK"
eq "$(sval valid-after sessions[0].admission_count)" "0" "valid: exact token count retired"
eq "$(sval valid-after sessions[0].admission_keys)" "[]" "valid: no admission key remains"
eq "$(sval valid-after bal.used)" "400" "valid: funds used unchanged"
eq "$(sval valid-after bal.reserved)" "1000" "valid: funds reserved unchanged"
eq "$(sval valid-after bal.available)" "98600" "valid: funds available unchanged"
eq "$(sval valid-after bal.fence_keys)" "[]" "valid: hot fence retired"
eq "$(sval valid-after bal.receipt_keys)" "[]" "valid: no receipt remains"
eq "$PROF_OUT_POINT" "1" "valid: legacy discovery resolves owner with one outcome _id point query"
eq "$PROF_OUT_ANY" "1" "valid: no second outcome scan for legacy discovery"
eq "$PROF_RES_SCAN" "1" "valid: legacy discovery performs one bounded indexed page query"
case "$PROF_RES_PLAN" in *IXSCAN*) pass "valid: legacy discovery uses deployed index IXSCAN";; *) fail "valid: legacy discovery plan is $PROF_RES_PLAN not IXSCAN";; esac
cmp_json(){ python3 - "$TMP/snap-$1.json" "$TMP/snap-$2.json" "$3" <<'PY'
import json,sys
a=json.load(open(sys.argv[1])); b=json.load(open(sys.argv[2]))
for k in a:
    if k in ("bal","sessions"): continue
    if a[k]!=b[k]:
        print("DIFF",sys.argv[3],k); sys.exit(1)
sys.exit(0)
PY
}
cmp_json valid-before valid-after "valid: reservations/outcomes/usage/archive unchanged" \
    && pass "valid: reservations/outcomes/usage/archive unchanged" \
    || fail "valid: durable proof objects changed"

# New immutable owner locator: exact point lookup, no legacy reservation scan.
seed_mode locator-valid || fail "locator-valid seed"
snap loc-before
profile_reset
rec="$(run_recover -)"
LOC_OUT_POINT="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter._id": {$exists:true}}).count())')"
LOC_OUT_ANY="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes"}).count())')"
LOC_RES_SCAN="$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}).count())')"
LOC_PLAN="$(mongosh "$URI" --quiet --eval '
    var p=db.system.profile.findOne({ns:db.getName()+".ocs_gy_request_outcomes",
        "command.filter._id":{$exists:true}});
    print(p&&p.planSummary||"NONE");' | tr -d '\r' | tail -1)"
snap loc-after
eq "$rec" "0" "locator-valid: helper returns OGS_OK"
eq "$(sval loc-after sessions[0].admission_count)" "0" "locator-valid: token retired"
eq "$(sval loc-after bal.fence_keys)" "[]" "locator-valid: hot fence retired"
eq "$(sval loc-after bal.used)" "400" "locator-valid: funds unchanged"
eq "$LOC_OUT_POINT" "1" "locator-valid: exactly one outcome _id point query"
eq "$LOC_OUT_ANY" "1" "locator-valid: no outcome history scan"
eq "$LOC_RES_SCAN" "0" "locator-valid: no legacy reservation scan"
case "$LOC_PLAN" in *IXSCAN*_id*) pass "locator-valid: outcome lookup plan is indexed _id point lookup";; *) fail "locator-valid: outcome plan is $LOC_PLAN not indexed _id";; esac

# Locator negative controls: malformed/missing/mismatched locator must fail closed
# and must not fall back to scanning legacy reservation rows.
negative_case locator-malformed "locator malformed"
negative_case locator-missing-outcome "locator missing outcome target"
negative_case locator-other-request "locator points at another request"
negative_case receipt-renew-reserved-mismatch "receipt target reserved mismatch"
negative_case receipt-held-nonzero "receipt nonzero held"
negative_case receipt-hold-target "receipt nonempty hold target"
negative_case receipt-fence-mismatch "receipt fence mismatch"
negative_case receipt-amount-mismatch "receipt debit mismatch"
negative_case receipt-archive-conflict "receipt present with conflicting archive"
negative_case archive-fence-mismatch "archive fence mismatch"
negative_case archive-identity-mismatch "archive operation identity mismatch"

# Receipt-present positive path.
seed_mode valid-receipt || fail "valid-receipt seed"
snap receipt-before
rec="$(run_recover -)"
snap receipt-after
eq "$rec" "0" "valid-receipt: helper returns OGS_OK"
eq "$(sval receipt-after sessions[0].admission_count)" "0" "valid-receipt: token retired"
eq "$(sval receipt-after bal.receipt_keys)" "[]" "valid-receipt: matching receipt retired"
eq "$(sval receipt-after bal.fence_keys)" "[]" "valid-receipt: fence retired"
eq "$(sval receipt-after bal.used)" "400" "valid-receipt: funds unchanged"
eq "$(sval receipt-after usage_count)" "1" "valid-receipt: Usage count unchanged"
eq "$(sval receipt-after outcomes.length)" "1" "valid-receipt: outcome unchanged"

# No-residual historical COMPLETE fast path needs no history.
seed_mode no-token-historical || fail "no-token seed"
snap hist-before
rec="$(run_recover -)"
snap hist-after
eq "$rec" "0" "historical no-token: fast no-op OK"
same_snap hist-before hist-after "historical no-token: nothing changed without historical proof data"

# only_request_id restrict/mismatch.
seed_mode only-request-match || fail "only-match seed"
snap only-match-before
rec="$(run_recover "$REQID")"
snap only-match-after
eq "$rec" "0" "only-request match: helper returns OGS_OK"
eq "$(sval only-match-after sessions[0].admission_count)" "0" "only-request match: own token retired"
eq "$(sval only-match-after bal.fence_keys)" "[]" "only-request match: fence retired"
cmp_json only-match-before only-match-after "only-request match: financial/proof objects unchanged" \
    && pass "only-request match: financial/proof objects unchanged" \
    || fail "only-request match: objects changed"

seed_mode only-request-mismatch || fail "only-mismatch seed"
snap only-mis-before
rec="$(run_recover "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff")"
snap only-mis-after
eq "$rec" "12" "only-request mismatch: stays pending"
same_snap only-mis-before only-mis-after "only-request mismatch: nothing changed"

# Negative proof matrix.
negative_case missing-source       "missing source reservation"
negative_case missing-target       "missing renewal target"
negative_case target-amount-mismatch "target reserved amount mismatch"
negative_case target-state-released "target invalid lifecycle state"
negative_case target-service-mismatch "target service scope mismatch"
negative_case source-protocol3     "source non-protocol-5"
negative_case source-fp-mismatch   "source fingerprint mismatch"
negative_case source-released-mismatch "archive/source release mismatch"
negative_case missing-archive      "missing receipt and terminal archive"
negative_case bad-receipt          "bad applied receipt proof"
negative_case fence-mismatch       "hot fence identity mismatch"
negative_case archive-used-mismatch "archive usage amount mismatch"
negative_case ledger-inconsistent  "ledger conservation mismatch"
negative_case ledger-reserved-short "ledger target reservation uncovered"
negative_case usage-missing        "missing durable Usage"
negative_case usage-duplicate      "duplicate durable Usage"
negative_case usage-amount-mismatch "Usage amount mismatch"
negative_case outcome-pending      "pending Update outcome"
negative_case outcome-quarantine   "quarantined Update outcome"
negative_case outcome-rejected     "rejected Update outcome"
negative_case outcome-group-result "group rejected result code"
negative_case outcome-group-fp     "group usage fingerprint mismatch"
negative_case outcome-group-service "group service scope mismatch"
negative_case admission-other-token "different admission token owner" 1 "$OTHER_TOKEN"
negative_case admission-count-mismatch "admission count/map inconsistency" 2 "$TOKEN"

# Other owner token in the same session is preserved; only proven own retires.
seed_mode extra-other-token || fail "extra-token seed"
snap extra-before
rec="$(run_recover -)"
snap extra-after
eq "$rec" "12" "extra other token: recovery pending because another token remains"
eq "$(sval extra-after sessions[0].admission_count)" "1" "extra other token: count keeps one"
eq "$(sval extra-after sessions[0].admission_keys[0])" "$OTHER_TOKEN" "extra other token: other owner preserved"
eq "$(sval extra-after bal.used)" "400" "extra other token: funds used unchanged"
eq "$(sval extra-after bal.reserved)" "1000" "extra other token: funds reserved unchanged"
eq "$(sval extra-after bal.available)" "98600" "extra other token: funds available unchanged"
eq "$(sval extra-after bal.fence_keys)" "[]" "extra other token: own fence retired"
eq "$(sval extra-after usage_count)" "1" "extra other token: Usage unchanged"
eq "$(sval extra-after outcomes.length)" "1" "extra other token: outcome unchanged"

# Cross-service/rating token on the same session is preserved; only own retires.
seed_mode cross-service-other-token || fail "cross-service seed"
snap cross-before
rec="$(run_recover -)"
snap cross-after
eq "$rec" "12" "cross-service: pending while other rating token remains"
eq "$(sval cross-after sessions[0].admission_count)" "1" "cross-service: other rating token count"
eq "$(sval cross-after sessions[0].admission_keys[0])" "$CROSS_TOKEN" "cross-service: other rating token preserved"
eq "$(sval cross-after bal.used)" "400" "cross-service: funds used unchanged"
eq "$(sval cross-after bal.reserved)" "1000" "cross-service: funds reserved unchanged"
eq "$(sval cross-after bal.available)" "98600" "cross-service: funds available unchanged"
eq "$(sval cross-after bal.fence_keys)" "[]" "cross-service: own fence retired"
eq "$(sval cross-after outcomes.length)" "1" "cross-service: outcome unchanged"
eq "$(sval cross-after usage_count)" "1" "cross-service: Usage unchanged"

# Separate sibling session on the same account is fully preserved.
seed_mode neighbor-session || fail "neighbor seed"
snap nei-before
rec="$(run_recover -)"
snap nei-after
eq "$rec" "0" "neighbor: main residual token recovered"
eq "$(sval nei-after sessions.length)" "2" "neighbor: both sessions remain"
eq "$(sval nei-after sessions[0].session_id)" "$SID2" "neighbor: sibling session present"
eq "$(sval nei-after sessions[0].state)" "active" "neighbor: sibling session active"
eq "$(sval nei-after sessions[0].admission_count)" "0" "neighbor: sibling admission untouched"
eq "$(sval nei-after bal.used)" "400" "neighbor: funds used unchanged"
eq "$(sval nei-after bal.reserved)" "2000" "neighbor: combined reserved unchanged"
eq "$(sval nei-after bal.available)" "97600" "neighbor: funds available unchanged"
eq "$(sval nei-after reservations.length)" "3" "neighbor: all reservations remain"
python3 - "$TMP/snap-nei-before.json" "$TMP/snap-nei-after.json" <<'PY'
import json,sys
a=json.load(open(sys.argv[1])); b=json.load(open(sys.argv[2]))
pa={r["id"]:r for r in a["reservations"]}
pb={r["id"]:r for r in b["reservations"]}
sys.exit(0 if pa.get(sys.argv[0] if False else "333333333333333333333333")==pb.get("333333333333333333333333") else 1)
PY
[ "$?" = "0" ] && pass "neighbor: sibling reservation byte-equivalent" || fail "neighbor: sibling reservation changed"

echo ""
echo "completed-renew-proof: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ]
