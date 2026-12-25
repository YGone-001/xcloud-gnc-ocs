#!/bin/bash
# test-nchf-legacy-cursor-reentry.sh — isolated OCS/CHF qualification for
# exact per-legacy-token admission discovery progress, pending owner hints,
# cold-reentry, late evidence, token-set changes, strict budget accounting,
# and conservative v1 progress compatibility (C01–C05/C08).
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ALL_CASES="baseline-c91-ab-releasefail candidate-ab-releasefail candidate-ab-prooffail late-evidence-exhausted scope-token-change progress-write-before-query-fail progress-write-after-query-fail"
if [ "${OCS_TEST_REENTRY_MODE:-}" != "1" ]; then
    CASES="${OCS_TEST_REENTRY_CASES:-$ALL_CASES}"
    FAILED=0
    for name in $CASES; do
        echo "::group::legacy-cursor-reentry $name"
        out="${TMPDIR:-/tmp}/nchf-reentry-$name.out"
        env OCS_TEST_CHF=1 OCS_TEST_USAGE_SCHEMA=service \
            OCS_TEST_RESERVATION_INDEX=deploy OCS_TEST_REENTRY_MODE=1 \
            OCS_TEST_REENTRY_CASE="$name" \
            "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'legacy-cursor-reentry: passed=' "$out" &&
           ! grep -q 'legacy-cursor-reentry:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "legacy-cursor-reentry: cases=$(echo $CASES | wc -w) failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="${OCS_TEST_MONGODB_URI}"
BASE="${OCS_TEST_CHF_URL}"
API=/nchf-convergedcharging/v3/chargingdata
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
CAND_BIN="${OCS_CANDIDATE_BIN:-$ROOT/install-isolated/bin/ocsd}"
OLD_BIN="${OCS_OLD_BIN:-$ROOT/install/bin/ocsd}"
C91_BIN="${OCS_C91_BIN:-/tmp/xcloud-ocs-c91c953/install-isolated/bin/ocsd}"
LEGACY_BIN="${OCS_LEGACY_BIN:-/tmp/xcloud-ocs-long-baseline/install-isolated/bin/ocsd}"
CASE="${OCS_TEST_REENTRY_CASE:-candidate-ab-releasefail}"
IMSI="999000000007400"
NF="11111111-2222-4333-8444-555555555555"
TS="2026-12-24T00:00:00Z"
CHG=910001
PDU=72
TOTAL=100000
U_PER=100
TAIL=60
PLAN=1000

PASS=0
FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=long-session-discovery::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
haslog(){ if grep -aq -- "$1" "$2" 2>/dev/null; then pass "$3"; else fail "$3"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

cleanup_script(){
    local p
    for p in $(pgrep -f -- "ocsd -c $YAML" 2>/dev/null); do
        kill -TERM "$p" 2>/dev/null
    done
    sleep 0.2
    for p in $(pgrep -f -- "ocsd -c $YAML" 2>/dev/null); do
        kill -KILL "$p" 2>/dev/null
    done
}
trap cleanup_script EXIT
daemon_pids(){ pgrep -f -- "ocsd -c $YAML" 2>/dev/null; }
stop_daemon(){
    local p i
    for p in $(daemon_pids); do kill -TERM "$p" 2>/dev/null; done
    for i in $(seq 1 80); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.05
    done
    for p in $(daemon_pids); do kill -KILL "$p" 2>/dev/null; done
    for i in $(seq 1 80); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.05
    done
    return 1
}
wait_file_pattern(){
    local f="$1" pat="$2" n="${3:-800}" i
    for i in $(seq 1 "$n"); do
        [ -s "$f" ] && grep -aq -- "$pat" "$f" && return 0
        sleep 0.01
    done
    return 1
}
proc_identity(){
    local tag="$1" pid="$2" st exe sha
    st="$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null || true)"
    exe="$(readlink -f "/proc/$pid/exe" 2>/dev/null || true)"
    sha="$(sha256sum "/proc/$pid/exe" 2>/dev/null | awk '{print $1}')"
    echo "PROC tag=$tag pid=$pid start=$st exe=$exe exe_sha=$sha"
}
start_ocs(){
    local tag="$1" bin="$2"; shift 2
    local log="$WORK/ocsd-$tag.out" i
    ( cd / && exec setsid env -u OCS_TEST_FAULT_POINT \
          -u OCS_TEST_FAULT_ACTION -u OCS_TEST_FAULT_SKIP \
          -u OCS_TEST_FAULT_MARKER -u OCS_TEST_FAULT_RELEASE \
          -u OCS_TEST_FAULT_TIMEOUT -u OCS_TEST_FAULT_REPEAT \
          "$@" "$bin" -c "$YAML" </dev/null >> "$log" 2>&1 ) &
    OCS_PID=$!
    for i in $(seq 1 400); do
        if curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 &&
           curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1; then
            proc_identity "$tag" "$OCS_PID"
            return 0
        fi
        kill -0 "$OCS_PID" 2>/dev/null || return 1
        sleep 0.01
    done
    return 1
}

body(){ # out seq used requested
    python3 - "$1" "$IMSI" "$NF" "$2" "$3" "$4" "$TS" "$CHG" "$PDU" <<'PY'
import json,sys
out,imsi,nf,seq,used,req,ts,chg,pdu=sys.argv[1:10]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)},
      "usedUnitContainer":[{"totalVolume":int(used),"localSequenceNumber":1}]}
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}
post(){ # path body
    HTTP_CODE=$(curl -sS --http2-prior-knowledge -m 15 -o "$WORK/http.out" \
        -D "$WORK/http.hdr" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST --data-binary @"$2" \
        "$BASE$1" 2>/dev/null || true)
    if [ -z "$HTTP_CODE" ]; then HTTP_CODE=000; fi
}
cause(){ python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d.get("cause",""))' "$WORK/http.out" 2>/dev/null || true; }
loc_ref(){ awk 'tolower($1)=="location:" {print $2}' "$WORK/http.hdr" | tr -d '\r' | awk -F/ '{print $NF}'; }

seed_ocs(){
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'long_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'long_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('$TOTAL'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('$TOTAL'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'long_plan',
        quota_per_grant:NumberLong('$PLAN'), validity_time:NumberInt(300),
        rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
            unit:'octets',
            quota_per_grant:NumberLong('$PLAN'), validity_time:NumberInt(300),
            charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

snap(){ # tag
    mongosh "$URI" --quiet --eval '
    var imsi="'"$IMSI"'";
    var b=db.ocs_balances.findOne({imsi:imsi})||{};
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
           fence_count:keys(b.gy_fence).length,
           receipt_count:keys(b.gy_receipts).length,
           settle_tokens:(b.settle_tokens||[]).slice().sort()},
      sessions:ss.map(function(x){return {session_id:x.session_id,state:x.state,
          admission_count:Number(x.admission_count||0),
          admission_keys:keys(x.admissions),
          admissions:x.admissions||{},
          renew_discovery:(function(){var p=x.renew_discovery;if(!p)return null;var legacy={};var first=null;var anyEx=!!p.exhausted;if(p.legacy){Object.keys(p.legacy).sort().forEach(function(k){var e=p.legacy[k]||{};var pe={after_number:Number(e.after_number||0),scanned_total:Number(e.scanned_total||0),returned_total:Number(e.returned_total||0),exhausted:!!e.exhausted,rechecks:Number(e.rechecks||0),pending_request_id:e.pending_request_id||""};legacy[k]=pe;if(!first)first=pe;if(pe.exhausted)anyEx=true;});}return {v:Number(p.v||0),rev:Number(p.rev||0),legacy:legacy,after_number:first?first.after_number:Number(p.after_number||0),scanned_total:first?first.scanned_total:Number(p.scanned_total||0),exhausted:first?first.exhausted:anyEx};})()};}),
      reservations:rs.map(function(x){return {id:String(x._id),
          state:x.state,grant:x.grant_cc_request_type,
          num:Number(x.grant_cc_request_number),
          reserved:num(x.reserved_octets),granted:num(x.granted_octets),
          carried:num(x.carried_octets),settle_state:x.settle_state||"",
          settle_protocol:Number(x.settle_protocol||0),
          service_key:x.service_key||""};}),
      outcomes:os.map(function(x){return {id:x._id,type:Number(x.cc_request_type),
          num:Number(x.cc_request_number),state:Number(x.state),
          cca:Number(x.cca_result),fp:x.fingerprint||"",
          groups:(x.groups||[]).map(function(g){return {
             service_key:g.service_key||"",mutation_id:g.mutation_id||"",
             usage_fingerprint:g.usage_fingerprint||"",
             result_code:Number(g.result_code||0),
             service_state:Number(g.service_state||0),
             used:num(g.used_octets),granted:num(g.granted_octets)};})};}),
      usage_count:us.length,usage_sum:String(sum),
      outcomes_count:os.length,
      archive:ars.map(function(x){return {id:String(x._id),
          operation_id:x.operation_id||"",used:num(x.used_octets),
          debit:num(x.debit_octets),fence:num(x.fence)};})
    }));
    ' > "$WORK/snap-$1.json" 2>/dev/null
}
sval(){ python3 - "$WORK/snap-$1.json" "$2" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); cur=d
for tok in sys.argv[2].split('.'):
    if not tok: continue
    if '[' in tok:
        k,i=tok[:-1].split('['); cur=cur[k][int(i)]
    elif tok=='length' and isinstance(cur,list): cur=len(cur)
    elif tok in ('has_request_id','request_id'):
        ad=(cur.get('admissions') or {}) if isinstance(cur,dict) else {}
        vals=list(ad.values())
        if tok=='has_request_id':
            cur='true' if vals and vals[0].get('request_id') else 'false'
        else:
            cur=(vals[0].get('request_id','') if vals else '')
    elif tok: cur=cur[tok]
if isinstance(cur,bool): print('true' if cur else 'false')
elif cur is None: print('null')
elif isinstance(cur,(dict,list)): print(json.dumps(cur,sort_keys=True,separators=(',',':')))
else: print(cur)
PY
}
admit_id(){ python3 - "$1" "$2" "$3" "$4" <<'PY'
import hashlib,sys
s,h,o,f=sys.argv[1:5]
print(hashlib.sha256(("gy.renew-admit|%s|%s|%s|%s"%(s,h,o,f)).encode()).hexdigest()[:24])
PY
}
request_id(){ python3 - "$1" "$2" "$3" <<'PY'
import hashlib,sys
imsi,sid,num=sys.argv[1:4]
print(hashlib.sha256(("gy.request|%s|%s|2|%s"%(imsi,sid,num)).encode()).hexdigest())
PY
}
countlog(){ local n; n=$(grep -ac -- "$1" "$2" 2>/dev/null) || true; echo "${n:-0}"; }
profile_reset(){
    m "db.setProfilingLevel(0); try{db.system.profile.drop()}catch(e){}; db.setProfilingLevel(2);" >/dev/null 2>&1
}
profile_count(){
    mongosh "$URI" --quiet --eval "$1" 2>/dev/null | tr -d '\r' | tail -1
}
profile_report(){ # tag mode
    local tag="$1" mode="$2" point any scan docs keys plan op rows pages bq bwin
    point=$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter._id":{$exists:true}, "command.filter.session_id":{$exists:true}}).count())')
    any=$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_gy_request_outcomes", op:"query"}).count())')
    scan=$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}).count())')
    docs=$(profile_count 'var t=0; db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}).forEach(function(p){t+=(p.docsExamined||0);}); print(t);')
    keys=$(profile_count 'var t=0; db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}).forEach(function(p){t+=(p.keysExamined||0);}); print(t);')
    op=$(profile_count 'var p=db.system.profile.findOne({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter._id":{$exists:true}, "command.filter.session_id":{$exists:true}}); print(p&&p.planSummary||"NONE");')
    plan=$(profile_count 'var p=db.system.profile.findOne({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE", "command.filter._id":{$exists:false}}); print(p&&p.planSummary||"NONE");')
    rows=$(grep -ao 'legacy-discovery session=[^ ]* after=[0-9]* scanned=[0-9]* rows=[0-9]*' "$WORK/ocsd-$tag.out" 2>/dev/null | sed -n 's/.* rows=\([0-9][0-9]*\).*/\1/p' | awk '{s+=$1} END{print s+0}')
    echo "PROFILE case=$CASE mode=$mode out_id=$point out_any=$any res_pages=$scan res_docs=$docs res_keys=$keys out_plan=$op res_plan=$plan logged_rows=$rows"
    case "$mode" in
    baseline)
        bq=$(profile_count 'var p=db.system.profile.findOne({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter.session_id":{$exists:true}, "command.filter._id":{$exists:false}}); print(p?[p.planSummary,p.nreturned,p.docsExamined,p.keysExamined].join("|"):"NONE");')
        bwin=$(mongosh "$URI" --quiet --eval 'var a=db.ocs_gy_request_outcomes.find({session_id:"'"$SID"'",imsi:"'"$IMSI"'",apn:"internet",cc_request_type:2,state:1,cca_result:2001},{cc_request_number:1}).limit(64).toArray(); print(a.map(function(x){return Number(x.cc_request_number)}).sort(function(a,b){return a-b}).join(","));' 2>/dev/null | tr -d '\r' | tail -1)
        echo "PROFILE case=$CASE mode=baseline out_any=$any out_id=$point base_query=$bq window=$bwin"
        eq "$point" "0" "$CASE baseline has no exact _id owner query"
        eq "$scan" "0" "$CASE baseline has no candidate legacy scan"
        case "$bq" in COLLSCAN*|IXSCAN*) pass "$CASE profile: baseline 64-window query observed $bq";; *) fail "$CASE profile: baseline query missing ($bq)";; esac
        ;;
    locator)
        eq "$point" "1" "$CASE profile: one exact outcome _id lookup"
        eq "$scan" "0" "$CASE profile: no legacy reservation scan"
        case "$op" in *IXSCAN*_id*) pass "$CASE profile: outcome lookup indexed _id";; *) fail "$CASE profile: outcome plan $op";; esac
        ;;
    legacy|legacy-budget)
        pages=$(( (rows + 63) / 64 ))
        eq "$point" "$rows" "$CASE profile: outcome point reads equal bounded rows scanned"
        eq "$scan" "$pages" "$CASE profile: reservation pages equal bounded ceil(rows/64)"
        case "$rows" in 0|"") fail "$CASE profile: no legacy rows logged";; *) pass "$CASE profile: bounded legacy rows=$rows";; esac
        if [ "$rows" -le 128 ] || { [ "$mode" = "legacy-budget" ] && [ "$rows" -le 190 ]; }; then
            pass "$CASE profile: rows within declared budget ($rows)"
        else
            fail "$CASE profile: rows $rows exceed declared budget"
        fi
        if [ "$docs" -le $((rows + 2)) ] && [ "$keys" -le $((rows + 2)) ]; then
            pass "$CASE profile: no full scan docs=$docs keys=$keys <= rows=$rows"
        else
            fail "$CASE profile: over-scan docs=$docs keys=$keys rows=$rows"
        fi
        case "$plan" in *IXSCAN*) pass "$CASE profile: reservation scan indexed IXSCAN";; *) fail "$CASE profile: reservation plan $plan";; esac
        case "$op" in *IXSCAN*_id*) pass "$CASE profile: outcome point read indexed _id";; *) fail "$CASE profile: outcome plan $op";; esac
        ;;
    esac
}

case_params(){
    N=0; K=0; EXPECT="204"; RESTORE_BIN="$CAND_BIN"; RESTORE_TAG="candidate"
    MODE=normal; POSITION=latest
    case "$CASE" in
        candidate-short1)         N=1; K=1; POSITION=latest ;;
        candidate-short64)        N=64; K=64; POSITION=latest ;;
        candidate-long65-latest)  N=65; K=65; POSITION=latest ;;
        candidate-long65-oldest)  N=65; K=1; POSITION=oldest ;;
        candidate-long65-mid)     N=65; K=33; POSITION=mid ;;
        candidate-long128-latest) N=128; K=128; POSITION=latest ;;
        candidate-long128-oldest) N=128; K=1; POSITION=oldest ;;
        candidate-long128-mid)    N=128; K=100; POSITION=mid ;;
        candidate-budget190)      N=190; K=190; POSITION=latest ;;
        candidate-badproof65)     N=65; K=65; POSITION=latest; MODE=badproof ;;
        candidate-writefail65)    N=65; K=65; POSITION=latest; MODE=writefail ;;
        candidate-concurrent65)   N=65; K=65; POSITION=latest; MODE=concurrent ;;
        candidate-indexmissing65) N=65; K=65; POSITION=latest ;;
        candidate-noresidual65)   N=65; K=0; POSITION=normal; MODE=noresidual ;;
        legacy-long65-latest)     N=65; K=65; POSITION=latest; MODE=legacy ;;
        legacy-long65-oldest)     N=65; K=1; POSITION=oldest; MODE=legacy ;;
        legacy-long65-mid)        N=65; K=33; POSITION=mid; MODE=legacy ;;
        legacy-long128-latest)    N=128; K=128; POSITION=latest; MODE=legacy ;;
        legacy-long128-oldest)    N=128; K=1; POSITION=oldest; MODE=legacy ;;
        legacy-long128-mid)       N=128; K=100; POSITION=mid; MODE=legacy ;;
        legacy-budget190)         N=190; K=190; POSITION=latest; MODE=legacy-budget ;;
        legacy-indexmissing65)    N=65; K=65; POSITION=latest; MODE=legacy-index ;;
        legacy-badproof65)        N=65; K=65; POSITION=latest; MODE=legacy-badproof ;;
        baseline-short64)         N=64; K=64; POSITION=latest; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="204" ;;
        baseline-long65-latest)   N=65; K=65; POSITION=latest; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        baseline-long128-latest)  N=128; K=128; POSITION=latest; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        baseline-long65-oldest)   N=65; K=1; POSITION=oldest; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        baseline-long65-mid)      N=65; K=33; POSITION=mid; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        baseline-long128-oldest)  N=128; K=1; POSITION=oldest; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        baseline-long128-mid)     N=128; K=100; POSITION=mid; RESTORE_BIN="$BASE_BIN"; RESTORE_TAG="baseline"; EXPECT="503"; MODE=basefallback ;;
        *) fail "unknown case $CASE"; exit 2 ;;
    esac
}


raw_progress(){
    mongosh "$URI" --quiet --eval 'var s=db.ocs_sessions.findOne({imsi:"'"$IMSI"'"});
      function conv(x){if(x&&typeof x==="object"){if("high" in x&&"low" in x)return Number(x.low)+Number(x.high)*4294967296;var o={};Object.keys(x).forEach(function(k){o[k]=conv(x[k]);});return o;}return x;}
      print(JSON.stringify(conv(s&&s.renew_discovery||null)));' 2>/dev/null | tr -d '\r' | tail -1
}
pval(){ # snap-tag token field
    python3 - "$WORK/snap-$1.json" "$2" "$3" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); tok=sys.argv[2]; field=sys.argv[3]
rd=(d.get('sessions') or [{}])[0].get('renew_discovery') or {}
ent=(rd.get('legacy') or {}).get(tok) or {}
v=ent.get(field)
if isinstance(v,bool): print('true' if v else 'false')
elif v is None: print('null')
else: print(v)
PY
}
snap_token_field(){ # snap-tag token field
    python3 - "$WORK/snap-$1.json" "$2" "$3" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); tok=sys.argv[2]; field=sys.argv[3]
ad=(d.get('sessions') or [{}])[0].get('admissions') or {}
v=(ad.get(tok) or {}).get(field,'')
print(v or '')
PY
}

post_update(){ # seq used expect
    body "$WORK/u-$1.json" "$1" "$2" "$PLAN"
    post "$API/$REF" "$WORK/u-$1.json"
    if [ "$HTTP_CODE" != "$3" ]; then fail "$CASE Update $1 HTTP $HTTP_CODE expected $3"; return 1; fi
    return 0
}
wait_marker_exit(){ # marker label
    local marker="$1" label="$2" i
    wait_file_pattern "$marker" "point=after-archive" 1200 || fail "$label after-archive marker missing"
    for i in $(seq 1 500); do [ -z "$(daemon_pids)" ] && return 0; sleep 0.01; done
    fail "$label faulted daemon still running"; return 1
}

make_dual_legacy(){
    seed_ocs
    body "$WORK/c.json" 0 0 "$PLAN"
    post "$API" "$WORK/c.json"
    eq "$HTTP_CODE" "201" "$CASE Create HTTP 201"
    [ "$HTTP_CODE" = "201" ] || return 1
    REF=$(loc_ref)
    snap after-create
    SID="$(sval after-create sessions[0].session_id)"
    [ -n "$SID" ] || { fail "$CASE missing session id"; return 1; }
    stop_daemon || { fail "$CASE stop ctl"; return 1; }
    rm -f "$WORK/m1.marker"
    start_ocs crash1 "$LEGACY_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$WORK/m1.marker" \
        OCS_TEST_FAULT_SKIP=0 || { fail "$CASE crash1 start"; return 1; }
    body "$WORK/u-1.json" 1 "$U_PER" "$PLAN"
    post "$API/$REF" "$WORK/u-1.json"
    wait_marker_exit "$WORK/m1.marker" "$CASE Update1" || return 1
    start_ocs old1 "$OLD_BIN" || { fail "$CASE old1 start"; return 1; }
    post "$API/$REF" "$WORK/u-1.json"
    eq "$HTTP_CODE" "200" "$CASE old replay Update1 HTTP 200"
    snap after-A
    TOKEN_A="$(sval after-A sessions[0].admission_keys[0])"
    eq "$(sval after-A sessions[0].admission_count)" "1" "$CASE A residual count 1"
    [ -n "$TOKEN_A" ] || { fail "$CASE missing token A"; return 1; }
    eq "$(snap_token_field after-A "$TOKEN_A" request_id)" "" "$CASE A is opaque legacy token"
    for j in $(seq 2 189); do
        post_update "$j" "$U_PER" 200 || return 1
    done
    snap between
    eq "$(sval between sessions[0].admission_count)" "1" "$CASE A survives updates 2..189"
    eq "$(sval between sessions[0].admission_keys[0])" "$TOKEN_A" "$CASE A identity survives updates"
    stop_daemon || { fail "$CASE stop old1"; return 1; }
    rm -f "$WORK/m2.marker"
    start_ocs crash2 "$LEGACY_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$WORK/m2.marker" \
        OCS_TEST_FAULT_SKIP=0 || { fail "$CASE crash2 start"; return 1; }
    body "$WORK/u-190.json" 190 "$U_PER" "$PLAN"
    post "$API/$REF" "$WORK/u-190.json"
    wait_marker_exit "$WORK/m2.marker" "$CASE Update190" || return 1
    start_ocs old2 "$OLD_BIN" || { fail "$CASE old2 start"; return 1; }
    post "$API/$REF" "$WORK/u-190.json"
    eq "$HTTP_CODE" "200" "$CASE old replay Update190 HTTP 200"
    snap after-B
    eq "$(sval after-B sessions[0].admission_count)" "2" "$CASE two residual legacy tokens"
    TOKEN_B="$(python3 - "$WORK/snap-after-B.json" "$TOKEN_A" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); ks=d['sessions'][0]['admission_keys']; a=sys.argv[2]
print([k for k in ks if k!=a][0])
PY
)"
    eq "$(snap_token_field after-B "$TOKEN_B" request_id)" "" "$CASE B is opaque legacy token"
    snap ab-ready
    eq "$(sval ab-ready outcomes_count)" "191" "$CASE Create+190 Updates complete outcomes"
    eq "$(sval ab-ready usage_count)" "190" "$CASE 190 Update Usage rows"
    eq "$(sval ab-ready bal.used)" "19000" "$CASE history used 19000"
    eq "$(sval ab-ready bal.reserved)" "$PLAN" "$CASE history reserved 1000"
    eq "$(sval ab-ready bal.available)" "$((TOTAL - 19000 - PLAN))" "$CASE history available"
    stop_daemon || { fail "$CASE stop old2"; return 1; }
    body "$WORK/rel.json" 191 "$TAIL" 0
    echo "LEGACY_TOKENS A=$TOKEN_A B=$TOKEN_B"
    return 0
}

make_single_legacy(){ # N K
    local N="$1" K="$2" j
    seed_ocs
    body "$WORK/c.json" 0 0 "$PLAN"
    post "$API" "$WORK/c.json"
    eq "$HTTP_CODE" "201" "$CASE Create HTTP 201"
    [ "$HTTP_CODE" = "201" ] || return 1
    REF=$(loc_ref)
    snap after-create
    SID="$(sval after-create sessions[0].session_id)"
    for j in $(seq 1 $((K - 1))); do post_update "$j" "$U_PER" 200 || return 1; done
    stop_daemon || { fail "$CASE stop ctl"; return 1; }
    rm -f "$WORK/ms.marker"
    start_ocs crash "$LEGACY_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$WORK/ms.marker" \
        OCS_TEST_FAULT_SKIP=0 || { fail "$CASE crash start"; return 1; }
    body "$WORK/u-$K.json" "$K" "$U_PER" "$PLAN"
    post "$API/$REF" "$WORK/u-$K.json"
    wait_marker_exit "$WORK/ms.marker" "$CASE target Update $K" || return 1
    start_ocs old "$OLD_BIN" || { fail "$CASE old start"; return 1; }
    post "$API/$REF" "$WORK/u-$K.json"
    eq "$HTTP_CODE" "200" "$CASE old replay Update $K HTTP 200"
    for j in $(seq $((K + 1)) "$N"); do post_update "$j" "$U_PER" 200 || return 1; done
    snap legacy-ready
    TOKEN_A="$(sval legacy-ready sessions[0].admission_keys[0])"
    eq "$(sval legacy-ready sessions[0].admission_count)" "1" "$CASE one residual legacy token"
    eq "$(snap_token_field legacy-ready "$TOKEN_A" request_id)" "" "$CASE residual is opaque"
    eq "$(sval legacy-ready outcomes_count)" "$((N + 1))" "$CASE N+1 outcome rows"
    eq "$(sval legacy-ready usage_count)" "$N" "$CASE N usage rows"
    eq "$(sval legacy-ready bal.used)" "$((N * U_PER))" "$CASE history used"
    eq "$(sval legacy-ready bal.reserved)" "$PLAN" "$CASE history reserved"
    eq "$(sval legacy-ready bal.available)" "$((TOTAL - N * U_PER - PLAN))" "$CASE history available"
    stop_daemon || { fail "$CASE stop old"; return 1; }
    body "$WORK/rel.json" "$((N + 1))" "$TAIL" 0
    echo "LEGACY_TOKEN=$TOKEN_A N=$N K=$K"
    return 0
}

assert_pending_ledger(){
    local tag="$1" N="$2" label="$3"
    eq "$(sval "$tag" bal.used)" "$((N * U_PER))" "$label ledger used unchanged"
    eq "$(sval "$tag" bal.reserved)" "$PLAN" "$label ledger reserved unchanged"
    eq "$(sval "$tag" bal.available)" "$((TOTAL - N * U_PER - PLAN))" "$label ledger available unchanged"
    eq "$(sval "$tag" usage_count)" "$N" "$label no Release Usage"
    eq "$(sval "$tag" outcomes_count)" "$((N + 1))" "$label no Release outcome"
    eq "$(sval "$tag" sessions[0].state)" "active" "$label session active"
}

assert_final(){
    local tag="$1" N="$2" exp=$(( $2 * U_PER + TAIL ))
    eq "$(sval "$tag" bal.used)" "$exp" "$CASE final used $exp"
    eq "$(sval "$tag" bal.reserved)" "0" "$CASE final reserved 0"
    eq "$(sval "$tag" bal.available)" "$((TOTAL - exp))" "$CASE final available"
    eq "$(sval "$tag" usage_count)" "$((N + 1))" "$CASE final Usage rows"
    eq "$(sval "$tag" usage_sum)" "$exp" "$CASE final Usage sum"
    eq "$(sval "$tag" outcomes_count)" "$((N + 2))" "$CASE final outcomes Create+N+R"
    eq "$(sval "$tag" sessions[0].state)" "closed" "$CASE final session closed"
    eq "$(sval "$tag" sessions[0].admission_count)" "0" "$CASE final admission_count0"
    eq "$(sval "$tag" sessions[0].admission_keys)" "[]" "$CASE final no admission keys"
    eq "$(sval "$tag" sessions[0].renew_discovery)" "null" "$CASE final progress cleaned"
    eq "$(sval "$tag" bal.fence_count)" "0" "$CASE final no hot fences"
    eq "$(sval "$tag" bal.receipt_count)" "0" "$CASE final no hot receipts"
}

final_assertions(){ # tag expected_used
    local tag="$1"
    local exp_used="$2"
    local exp_avail=$((TOTAL - exp_used))
    eq "$(sval "$tag" bal.used)" "$exp_used" "$CASE final used $exp_used"
    eq "$(sval "$tag" bal.reserved)" "0" "$CASE final reserved 0"
    eq "$(sval "$tag" bal.available)" "$exp_avail" "$CASE final available $exp_avail"
    eq "$(sval "$tag" usage_count)" "$((N + 1))" "$CASE final Usage rows N+1"
    eq "$(sval "$tag" usage_sum)" "$exp_used" "$CASE final Usage sum $exp_used"
    eq "$(sval "$tag" sessions[0].state)" "closed" "$CASE session closed"
    eq "$(sval "$tag" sessions[0].admission_count)" "0" "$CASE admission count 0"
    eq "$(sval "$tag" sessions[0].admission_keys)" "[]" "$CASE no admission key"
    eq "$(sval "$tag" sessions[0].renew_discovery)" "null" "$CASE discovery cursor cleaned"
    eq "$(sval "$tag" bal.fence_count)" "0" "$CASE hot fences retired"
    eq "$(sval "$tag" bal.receipt_count)" "0" "$CASE hot receipts retired"
    eq "$(sval "$tag" outcomes_count)" "$((N + 2))" "$CASE outcomes Create+N+R"
    eq "$(sval "$tag" reservations.length)" "$((N + 1))" "$CASE reservations N+1"
}


[ -x "$CAND_BIN" ] || { echo "ABORT: candidate missing: $CAND_BIN" >&2; exit 2; }
[ -x "$OLD_BIN" ] || { echo "ABORT: old missing: $OLD_BIN" >&2; exit 2; }
echo "== legacy-cursor-reentry case=$CASE =="
echo "candidate_sha256=$(sha256sum "$CAND_BIN" | awk '{print $1}')"
echo "old_sha256=$(sha256sum "$OLD_BIN" | awk '{print $1}')"
[ -x "$LEGACY_BIN" ] && echo "legacy_producer_sha256=$(sha256sum "$LEGACY_BIN" | awk '{print $1}')"
if [ -x "$C91_BIN" ]; then echo "c91_baseline_sha256=$(sha256sum "$C91_BIN" | awk '{print $1}')"; fi

if [ "$CASE" = "baseline-c91-ab-releasefail" ]; then
    [ -x "$C91_BIN" ] || { fail "$CASE missing c91c953 binary"; exit 1; }
    make_dual_legacy || exit 1
    start_ocs base1 "$C91_BIN" OCS_TEST_FAULT_POINT=completed-renew-before-admission-release \
        OCS_TEST_FAULT_ACTION=fail OCS_TEST_FAULT_REPEAT=1 \
        OCS_TEST_FAULT_MARKER="$WORK/basefault.marker" || { fail "$CASE baseline1 start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE baseline first R 503"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE baseline first R exact cause"
    snap base-r1
    assert_pending_ledger base-r1 190 "$CASE baseline R1"
    eq "$(sval base-r1 sessions[0].admission_count)" "2" "$CASE baseline R1 keeps A+B"
    RAW1="$(raw_progress)"
    echo "BASELINE_R1_PROGRESS=$RAW1"
    python3 - "$RAW1" <<'PY' && pass "$CASE baseline R1 durable old cursor after128 total128" || fail "$CASE baseline R1 old cursor mismatch ($RAW1)"
import json,sys
p=json.loads(sys.argv[1]) or {}
sys.exit(0 if 'v' not in p and int(p.get('after_number',-1))==128 and int(p.get('scanned_total',-1))==128 and p.get('exhausted') is False else 1)
PY
    haslog 'fault before admission release' "$WORK/ocsd-base1.out" "$CASE baseline fault hit logged"
    haslog 'legacy-discovery session=.* after=128 scanned=128' "$WORK/ocsd-base1.out" "$CASE baseline scanned first 128 rows"
    stop_daemon || { fail "$CASE stop baseline1"; exit 1; }
    start_ocs base2 "$C91_BIN" || { fail "$CASE baseline2 start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE baseline fault-cleared R 503"
    snap base-r2
    assert_pending_ledger base-r2 190 "$CASE baseline R2"
    eq "$(sval base-r2 sessions[0].admission_count)" "1" "$CASE baseline R2 retires only B leaving A"
    eq "$(sval base-r2 sessions[0].admission_keys[0])" "$TOKEN_A" "$CASE baseline R2 leaves exact A skipped"
    RAW2="$(raw_progress)"
    echo "BASELINE_R2_PROGRESS=$RAW2"
    python3 - "$RAW2" <<'PY' && pass "$CASE baseline R2 cursor past A after190 total190 exhausted" || fail "$CASE baseline R2 cursor mismatch ($RAW2)"
import json,sys
p=json.loads(sys.argv[1]) or {}
sys.exit(0 if 'v' not in p and int(p.get('after_number',-1))==190 and int(p.get('scanned_total',-1))==190 and p.get('exhausted') is True else 1)
PY
    haslog 'legacy-discovery session=.* after=190 scanned=190' "$WORK/ocsd-base2.out" "$CASE baseline cold restart scanned from >128"
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE baseline exhausted repeat R 503"
    snap base-r3
    assert_pending_ledger base-r3 190 "$CASE baseline R3"
    eq "$(sval base-r3 sessions[0].admission_count)" "1" "$CASE baseline R3 still keeps A"
    eq "$(sval base-r3 sessions[0].admission_keys[0])" "$TOKEN_A" "$CASE baseline R3 exact A still skipped"
    haslog 'legacy-discovery-pending reason=exhausted-no-owner' "$WORK/ocsd-base2.out" "$CASE baseline exhausted no-owner logged"
    stop_daemon || { fail "$CASE stop baseline2"; exit 1; }
    start_ocs cand "$CAND_BIN" || { fail "$CASE candidate recovery start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE candidate after baseline/v1 HTTP 204"
    snap final
    assert_final final 190
    haslog 'completed renew recovery: proof-verified' "$WORK/ocsd-cand.out" "$CASE candidate proof-verified A"
    haslog 'completed renew recovery: retired' "$WORK/ocsd-cand.out" "$CASE candidate retired A"
elif [ "$CASE" = "candidate-ab-releasefail" ] || [ "$CASE" = "candidate-ab-prooffail" ]; then
    make_dual_legacy || exit 1
    FAULT=completed-renew-before-admission-release
    [ "$CASE" = "candidate-ab-prooffail" ] && FAULT=completed-renew-before-proof
    start_ocs cand1 "$CAND_BIN" OCS_TEST_FAULT_POINT="$FAULT" \
        OCS_TEST_FAULT_ACTION=fail OCS_TEST_FAULT_REPEAT=1 \
        OCS_TEST_FAULT_MARKER="$WORK/cfault.marker" || { fail "$CASE cand1 start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE candidate first R fault 503"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE candidate first R exact cause"
    snap candidate-r1
    assert_pending_ledger candidate-r1 190 "$CASE candidate R1"
    eq "$(sval candidate-r1 sessions[0].admission_count)" "2" "$CASE candidate R1 keeps A+B"
    eq "$(sval candidate-r1 sessions[0].renew_discovery.v)" "2" "$CASE candidate R1 durable v2 progress"
    eq "$(pval candidate-r1 "$TOKEN_A" pending_request_id)" "$(request_id "$IMSI" "$SID" 1)" "$CASE candidate R1 A pending exact owner hint"
    eq "$(pval candidate-r1 "$TOKEN_A" scanned_total)" "64" "$CASE candidate R1 A scanned 64"
    eq "$(pval candidate-r1 "$TOKEN_B" scanned_total)" "64" "$CASE candidate R1 B independent scan 64"
    haslog "$([ "$CASE" = "candidate-ab-releasefail" ] && echo 'fault before admission release' || echo 'fault before proof')" \
        "$WORK/ocsd-cand1.out" "$CASE isolated fault hit logged"
    haslog 'legacy-discovery-pending reason=budget-exhausted' "$WORK/ocsd-cand1.out" "$CASE R1 budget pending logged"
    stop_daemon || { fail "$CASE stop cand1"; exit 1; }
    start_ocs cand2 "$CAND_BIN" || { fail "$CASE cand2 start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE cold-reentry Release HTTP 204"
    snap final
    assert_final final 190
    eq "$(countlog 'completed renew recovery: proof-verified' "$WORK/ocsd-cand2.out")" "2" "$CASE cold reentry proves A and B"
    eq "$(countlog 'completed renew recovery: retired' "$WORK/ocsd-cand2.out")" "2" "$CASE cold reentry retires A and B"
    eq "$(countlog '\[Nchf Update\]' "$WORK/ocsd-cand2.out")" "0" "$CASE cold reentry sent no Update replay"
    grep -aq 'pending-hint=1' "$WORK/ocsd-cand2.out" && pass "$CASE cold reentry consumed durable pending hint" ||
        fail "$CASE pending hint not observed"
elif [ "$CASE" = "late-evidence-exhausted" ]; then
    make_single_legacy 65 1 || exit 1
    OID1="$(request_id "$IMSI" "$SID" 1)"
    m "db.ocs_gy_request_outcomes.updateOne({_id:'$OID1'},{\$set:{state:NumberInt(0)}});" >/dev/null
    eq "$(m "print(db.ocs_gy_request_outcomes.findOne({_id:'$OID1'}).state)")" "0" "$CASE controlled early outcome temporarily not COMPLETE"
    start_ocs cand "$CAND_BIN" || { fail "$CASE cand start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE late evidence missing first R 503"
    snap first
    assert_pending_ledger first 65 "$CASE late evidence missing"
    eq "$(sval first sessions[0].admission_count)" "1" "$CASE missing evidence keeps token"
    eq "$(pval first "$TOKEN_A" after_number)" "65" "$CASE first pass cursor after65"
    eq "$(pval first "$TOKEN_A" scanned_total)" "128" "$CASE first pass budget reserved128"
    eq "$(pval first "$TOKEN_A" exhausted)" "true" "$CASE first pass exhausted"
    haslog 'legacy-discovery-pending reason=exhausted-no-owner' "$WORK/ocsd-cand.out" "$CASE exhausted no-owner pending log"
    m "db.ocs_gy_request_outcomes.updateOne({_id:'$OID1'},{\$set:{state:NumberInt(1)}});" >/dev/null
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE late COMPLETE reentry HTTP 204"
    snap final
    assert_final final 65
    haslog 'legacy-token-progress session=.* rechecks=1' "$WORK/ocsd-cand.out" "$CASE controlled recheck consumed once"
elif [ "$CASE" = "scope-token-change" ]; then
    make_single_legacy 65 1 || exit 1
    start_ocs cand "$CAND_BIN" OCS_TEST_FAULT_POINT=completed-renew-before-proof \
        OCS_TEST_FAULT_ACTION=fail OCS_TEST_FAULT_REPEAT=1 \
        OCS_TEST_FAULT_MARKER="$WORK/sfault.marker" || { fail "$CASE cand start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE pre-change fault R 503"
    snap before-change
    eq "$(pval before-change "$TOKEN_A" pending_request_id)" "$(request_id "$IMSI" "$SID" 1)" "$CASE A hint durable before token-set change"
    TOKEN_C=bbbbbbbbbbbbbbbbbbbbbbbb
    m "db.ocs_sessions.updateOne({session_id:'$SID'},{\$set:{'admissions.$TOKEN_C':{at:NumberLong(1766476800),instance:'synthetic-inflight'}},\$inc:{admission_count:NumberInt(1)}});" >/dev/null
    eq "$(m "print(db.ocs_sessions.findOne({session_id:'$SID'}).admission_count)")" "2" "$CASE controlled new in-flight token added"
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE new in-flight token blocks R 503"
    snap after-change
    assert_pending_ledger after-change 65 "$CASE token-set change"
    eq "$(sval after-change sessions[0].admission_count)" "1" "$CASE A retired while in-flight C remains"
    eq "$(sval after-change sessions[0].admission_keys[0])" "$TOKEN_C" "$CASE only exact C remains"
    eq "$(pval after-change "$TOKEN_C" scanned_total)" "128" "$CASE C independently consumed own budget"
    eq "$(pval after-change "$TOKEN_A" scanned_total)" "64" "$CASE old A budget not reset by C"
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE next retry still safely blocked"
    snap after-next
    eq "$(sval after-next sessions[0].admission_count)" "1" "$CASE unknown C is never forcibly cleared"
    eq "$(sval after-next sessions[0].admission_keys[0])" "$TOKEN_C" "$CASE C exact identity remains"
    eq "$(pval after-next "$TOKEN_C" rechecks)" "1" "$CASE C bounded recheck once"
    eq "$(pval after-next "$TOKEN_C" scanned_total)" "256" "$CASE C cumulative budget not reset"
    python3 - "$WORK/snap-after-next.json" "$TOKEN_A" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); rd=d['sessions'][0]['renew_discovery'] or {}
sys.exit(0 if sys.argv[2] not in (rd.get('legacy') or {}) else 1)
PY
    [ $? = 0 ] && pass "$CASE departed token A not carried in later progress" || fail "$CASE stale token A lingered"
elif [ "$CASE" = "progress-write-before-query-fail" ]; then
    make_single_legacy 65 1 || exit 1
    start_ocs cand "$CAND_BIN" || { fail "$CASE cand start"; exit 1; }
    m "db.runCommand({collMod:'ocs_sessions', validator:{\$expr:{\$eq:['\$state','__reject_session_update__']}}, validationLevel:'strict', validationAction:'error'});" >/dev/null
    profile_reset
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE progress write failure before query HTTP 503"
    snap blocked
    assert_pending_ledger blocked 65 "$CASE progress write failure"
    eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE progress write failure keeps token"
    eq "$(raw_progress)" "null" "$CASE failed pre-query progress not durable"
    eq "$(profile_count 'print(db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE"}).count())')" "0" "$CASE no reservation scan issued before progress durable"
    haslog 'discovery-pending reason=progress-write-uncertain' "$WORK/ocsd-cand.out" "$CASE progress-write-uncertain logged"
    m "db.runCommand({collMod:'ocs_sessions', validator:{}, validationLevel:'off', validationAction:'error'});" >/dev/null
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE repaired progress write Release 204"
    snap final
    assert_final final 65
elif [ "$CASE" = "progress-write-after-query-fail" ]; then
    make_single_legacy 65 65 || exit 1
    start_ocs cand "$CAND_BIN" || { fail "$CASE cand start"; exit 1; }
    m "db.runCommand({collMod:'ocs_sessions', validator:{renew_discovery:{\$exists:true}, \$expr:{\$lte:['\$renew_discovery.rev',1]}}, validationLevel:'strict', validationAction:'error'});" >/dev/null
    profile_reset
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE post-query progress write failure HTTP 503"
    snap blocked
    assert_pending_ledger blocked 65 "$CASE post-query progress write failure"
    eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE post-query failure keeps token"
    RAW="$(raw_progress)"
    echo "POST_QUERY_FAIL_PROGRESS=$RAW"
    python3 - "$RAW" <<'PY' && pass "$CASE pre-query budget reserved rev1 scanned64 after0" || fail "$CASE post-query durable progress mismatch ($RAW)"
import json,sys
p=json.loads(sys.argv[1]) or {}; l=p.get('legacy') or {}; e=l.get(list(l.keys())[0]) if l else {}
sys.exit(0 if p.get('v')==2 and p.get('rev')==1 and int(e.get('scanned_total',-1))==64 and int(e.get('after_number',-1))==0 and e.get('exhausted') is False else 1)
PY
    eq "$(profile_count 'var t=0; db.system.profile.find({ns:db.getName()+".ocs_reservations", "command.filter.grant_cc_request_type":"UPDATE"}).forEach(function(p){t+=(p.nreturned||0);}); print(t);')" "64" "$CASE one issued page returned 64 rows"
    haslog 'discovery-pending reason=progress-write-uncertain' "$WORK/ocsd-cand.out" "$CASE post-query uncertain logged"
    m "db.runCommand({collMod:'ocs_sessions', validator:{}, validationLevel:'off', validationAction:'error'});" >/dev/null
    stop_daemon || { fail "$CASE stop cand"; exit 1; }
    start_ocs cand2 "$CAND_BIN" || { fail "$CASE cand2 start"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE cold restart after uncertain progress HTTP 204"
    snap final
    assert_final final 65
    haslog 'legacy-token-progress session=.* scanned=192' "$WORK/ocsd-cand2.out" "$CASE reserved budget never refunded on restart"
else
    fail "$CASE unknown case"; exit 2
fi

echo ""
echo "legacy-cursor-reentry: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ]
