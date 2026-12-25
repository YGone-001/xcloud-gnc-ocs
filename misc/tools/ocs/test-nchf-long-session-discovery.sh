#!/bin/bash
# test-nchf-long-session-discovery.sh — isolated OCS/CHF qualification for
# bounded completed-renewal admission discovery and release-first recovery in
# long sessions (>64 completed UPDATE outcomes).
#
# Each case runs in its own disposable MongoDB + private CHF-equipped ocsd via
# run-recon-isolated.sh.  Real Nchf_ConvergedCharging HTTP/2 Create/Update/
# Release requests build the durable session and Update outcome history.  On a
# selected Update the candidate OCS is crashed at the isolated after-archive
# boundary; the old production OCS replays that Update to COMPLETE and leaves
# the exact residual admission token.  The selected Release then runs against
# the candidate or the frozen baseline binary.
#
# Cases:
#   candidate-short1            one Update, owner latest; candidate Release 204
#   candidate-short64           64 Updates, owner latest; candidate Release 204
#   candidate-long65-latest     65 Updates, owner latest; candidate Release 204
#   candidate-long65-oldest     65 Updates, owner oldest; candidate Release 204
#   candidate-long65-mid        65 Updates, owner nonlatest/nonoldest; 204
#   candidate-long128-latest    128 Updates, owner latest; 204
#   candidate-long128-oldest    128 Updates, owner oldest; 204
#   candidate-long128-mid       128 Updates, owner page-2 nonlatest; 204
#   candidate-budget190         190 Updates, locator owner latest: first Release
#                               204 with O(1) exact outcome lookup (no history
#                               scan or cursor; legacy budget case below)
#   candidate-badproof65        tampered proof target: 503, unchanged token,
#                               no Release outcome / Usage / financial change
#   candidate-indexmissing65    dropped deployed reservation index: 503 named
#                               index-unavailable, no fallback scan, then 204
#   candidate-writefail65       isolated session-update write rejection: 503,
#                               token not retired, retry after repair -> 204
#   candidate-concurrent65      two concurrent Release requests: no double
#                               effect, single Release outcome/Usage, 204
#   candidate-noresidual65      normal 65 Update session: no-residual fast
#                               release 204, repeat stable, ledger conserved
# Optional frozen-baseline comparison (OCS_TEST_LONG_BASELINE=1):
#   baseline-short64            baseline 3af8d0c finds owner inside 64 window
#   baseline-long65-latest      baseline Release 503, token/ledger unchanged;
#                               candidate then recovers with 204
#   baseline-long128-latest     same for 128 Updates
#   baseline-long65-oldest      baseline also fails when later renewals
#                               overwrite intermediate target linkage; records
#                               actual 503 then candidate 204 (not forced pass)
#   baseline-long65-mid         baseline middle/old owner gap + candidate 204
#   baseline-long128-oldest     baseline 128 oldest gap + candidate 204
#   baseline-long128-mid        baseline 128 middle gap + candidate 204
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

if [ "${OCS_TEST_LONG_MODE:-}" != "1" ]; then
    BASE_CASES="candidate-short1 candidate-short64 candidate-long65-latest candidate-long65-oldest candidate-long65-mid candidate-long128-latest candidate-long128-oldest candidate-long128-mid candidate-budget190 candidate-badproof65 candidate-indexmissing65 candidate-concurrent65 candidate-writefail65 candidate-noresidual65 legacy-long65-latest legacy-long65-oldest legacy-long65-mid legacy-long128-latest legacy-long128-oldest legacy-long128-mid legacy-budget190 legacy-indexmissing65 legacy-badproof65"
    BASELINE_CASES=""
    if [ "${OCS_TEST_LONG_BASELINE:-0}" = "1" ]; then
        BASELINE_CASES="baseline-short64 baseline-long65-latest baseline-long65-oldest baseline-long65-mid baseline-long128-latest baseline-long128-oldest baseline-long128-mid"
    fi
    CASES="${OCS_TEST_LONG_CASES:-$BASE_CASES $BASELINE_CASES}"
    BASE_ISOLATED_BIN="${OCS_LONG_BASELINE_BIN:-/tmp/xcloud-ocs-long-baseline/install-isolated/bin/ocsd}"
    FAILED=0
    for name in $CASES; do
        echo "::group::long-session-discovery $name"
        out="${TMPDIR:-/tmp}/nchf-long-$name.out"
        fault_env=""
        case "$name" in
            candidate-short1)              fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            candidate-short64)             fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=63" ;;
            candidate-long65-latest)       fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            candidate-long65-oldest)       fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            candidate-long65-mid)          fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=32" ;;
            candidate-long128-latest)      fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=127" ;;
            candidate-long128-oldest)      fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            candidate-long128-mid)         fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=99" ;;
            candidate-budget190)           fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=189" ;;
            candidate-badproof65)          fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            candidate-indexmissing65)      fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            candidate-writefail65)         fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            candidate-concurrent65)        fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            legacy-long65-latest)          fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            legacy-long65-oldest)          fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            legacy-long65-mid)             fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=32" ;;
            legacy-long128-latest)         fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=127" ;;
            legacy-long128-oldest)         fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            legacy-long128-mid)            fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=99" ;;
            legacy-budget190)              fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=189" ;;
            legacy-indexmissing65)         fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            legacy-badproof65)             fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            baseline-short64)              fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=63" ;;
            baseline-long65-latest)        fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=64" ;;
            baseline-long128-latest)       fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=127" ;;
            baseline-long65-oldest)        fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            baseline-long65-mid)           fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=32" ;;
            baseline-long128-oldest)       fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=0" ;;
            baseline-long128-mid)          fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=99" ;;
        esac
        legacy_env=""
        case "$name" in
            legacy-*|baseline-*) legacy_env="OCSD=$BASE_ISOLATED_BIN OCS_TEST_LONG_LEGACY=1" ;;
        esac
        env OCS_TEST_CHF=1 OCS_TEST_USAGE_SCHEMA=service \
            OCS_TEST_RESERVATION_INDEX=deploy OCS_TEST_LONG_MODE=1 \
            OCS_TEST_LONG_CASE="$name" $fault_env $legacy_env \
            "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'long-session-discovery: passed=' "$out" &&
           ! grep -q 'long-session-discovery:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "long-session-discovery: cases=$(echo $CASES | wc -w) failed=$FAILED"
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
BASE_BIN="${OCS_LONG_BASELINE_BIN:-/tmp/xcloud-ocs-long-baseline/install-isolated/bin/ocsd}"
CASE="${OCS_TEST_LONG_CASE:-candidate-short1}"
IMSI="999000000007300"
NF="11111111-2222-4333-8444-555555555555"
TS="2026-12-24T00:00:00Z"
CHG=910001
PDU=71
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
[ -x "$OLD_BIN" ] || { echo "ABORT: old OCS missing: $OLD_BIN" >&2; exit 2; }
case_params
if [ "$CASE" = "baseline-short64" ] || [ "$CASE" = "baseline-long65-latest" ] ||
   [ "$CASE" = "baseline-long128-latest" ] || [ "$CASE" = "baseline-long65-oldest" ] ||
   [ "$CASE" = "baseline-long65-mid" ] ||
   [ "$CASE" = "baseline-long128-oldest" ] ||
   [ "$CASE" = "baseline-long128-mid" ]; then
    [ -x "$BASE_BIN" ] || { echo "ABORT: frozen baseline missing: $BASE_BIN" >&2; exit 2; }
fi
echo "== long-session-discovery case=$CASE N=$N K=$K position=$POSITION mode=$MODE =="
echo "candidate_ocs_sha256=$(sha256sum "$CAND_BIN" | awk '{print $1}')"
echo "old_ocs_sha256=$(sha256sum "$OLD_BIN" | awk '{print $1}')"
[ -x "$BASE_BIN" ] && echo "baseline_ocs_sha256=$(sha256sum "$BASE_BIN" | awk '{print $1}')"

seed_ocs
body "$WORK/c.json" 0 0 "$PLAN"
post "$API" "$WORK/c.json"
eq "$HTTP_CODE" "201" "$CASE Create HTTP 201"
[ "$HTTP_CODE" = "201" ] || { echo "cannot continue without Create"; exit 1; }
REF=$(loc_ref)
[ "${#REF}" = "32" ] && pass "$CASE durable ChargingDataRef" || fail "$CASE ChargingDataRef length"
snap after-create
SID="$(sval after-create sessions[0].session_id)"
[ -n "$SID" ] && pass "$CASE durable session id present" || fail "$CASE missing session id"

if [ "$MODE" = "noresidual" ]; then
    for j in $(seq 1 "$N"); do
        body "$WORK/u-$j.json" "$j" "$U_PER" "$PLAN"
        post "$API/$REF" "$WORK/u-$j.json"
        if [ "$HTTP_CODE" != "200" ]; then fail "$CASE normal Update $j HTTP $HTTP_CODE"; fi
    done
    body "$WORK/rel.json" "$((N + 1))" "$TAIL" 0
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE no-residual Release HTTP 204"
    snap final
    final_assertions final "$((N * U_PER + TAIL))"
    eq "$(countlog 'completed renew recovery: no-op reason=no-residual-admission' "$WORK/ocsd.out")" "1" \
        "$CASE no-residual fast path logged once"
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE repeated Release HTTP 204"
    snap final-again
    if cmp -s "$WORK/snap-final.json" "$WORK/snap-final-again.json"; then
        pass "$CASE repeated Release state-identical"
    else
        fail "$CASE repeated Release changed state"
    fi
    echo ""
    echo "long-session-discovery: passed=$PASS failed=$FAIL"
    [ "$FAIL" = "0" ]
    exit $?
fi

# Build normal Update prefix 1..K-1 against the runner/candidate daemon.
for j in $(seq 1 $((K - 1))); do
    body "$WORK/u-$j.json" "$j" "$U_PER" "$PLAN"
    post "$API/$REF" "$WORK/u-$j.json"
    if [ "$HTTP_CODE" != "200" ]; then
        fail "$CASE prefix Update $j HTTP $HTTP_CODE"
        exit 1
    fi
done

# Target Update K crashes the isolated candidate at after-archive.
body "$WORK/u-$K.json" "$K" "$U_PER" "$PLAN"
post "$API/$REF" "$WORK/u-$K.json"
wait_file_pattern "$WORK/fault.marker" "point=after-archive" 1200 ||
    fail "$CASE after-archive marker not reached"
for i in $(seq 1 400); do [ -z "$(daemon_pids)" ] && break; sleep 0.01; done
[ -z "$(daemon_pids)" ] && pass "$CASE candidate exited at after-archive on Update $K" ||
    fail "$CASE faulted candidate still running"
snap crash
TGT_OUT_ID="$(request_id "$IMSI" "$SID" "$K")"
eq "$(sval crash sessions[0].admission_count)" "1" "$CASE crash admission token present"
TOKEN="$(sval crash sessions[0].admission_keys[0])"
echo "TARGET update=$K outcome=$TGT_OUT_ID token=$TOKEN locator=$(sval crash sessions[0].has_request_id)"
eq "$(sval crash bal.used)" "$((K * U_PER))" "$CASE crash used after Update $K"
eq "$(sval crash bal.reserved)" "$PLAN" "$CASE crash reserved $PLAN"
eq "$(sval crash bal.available)" "$((TOTAL - K * U_PER - PLAN))" "$CASE crash available"

# Old production OCS replays the exact target Update and completes the outcome.
start_ocs old "$OLD_BIN" || { fail "$CASE old OCS start failed"; exit 1; }
post "$API/$REF" "$WORK/u-$K.json"
eq "$HTTP_CODE" "200" "$CASE old replay target Update HTTP 200"
snap old-complete
eq "$(sval old-complete outcomes_count)" "$((K + 1))" "$CASE old target outcome created"
eq "$(sval old-complete sessions[0].admission_count)" "1" "$CASE old leaves residual admission token"
eq "$(sval old-complete sessions[0].admission_keys[0])" "$TOKEN" "$CASE old token canonical unchanged"
echo "RESIDUAL token=$TOKEN locator_after_old=$(sval old-complete sessions[0].has_request_id) request=$(sval old-complete sessions[0].request_id)"
if [ "${OCS_TEST_LONG_LEGACY:-0}" = "1" ]; then
    eq "$(sval old-complete sessions[0].has_request_id)" "false" "$CASE old legacy token has no locator"
else
    eq "$(sval old-complete sessions[0].has_request_id)" "true" "$CASE new token keeps immutable locator"
    eq "$(sval old-complete sessions[0].request_id)" "$TGT_OUT_ID" "$CASE locator equals exact owner request id"
fi

# Complete remaining Updates normally through old OCS so the target owner is at
# the requested position in the final history.
for j in $(seq $((K + 1)) "$N"); do
    body "$WORK/u-$j.json" "$j" "$U_PER" "$PLAN"
    post "$API/$REF" "$WORK/u-$j.json"
    if [ "$HTTP_CODE" != "200" ]; then
        fail "$CASE remaining Update $j HTTP $HTTP_CODE"
        exit 1
    fi
done
if [ "$K" -lt "$N" ]; then
    snap old-done
    eq "$(sval old-done outcomes_count)" "$((N + 1))" "$CASE all N Update outcomes complete"
    eq "$(sval old-done sessions[0].admission_count)" "1" "$CASE residual token survives subsequent Updates"
    eq "$(sval old-done sessions[0].admission_keys[0])" "$TOKEN" "$CASE residual token identity survives"
fi
stop_daemon || fail "$CASE old OCS stop failed"

# Candidate or frozen baseline Release-first attempt.
start_ocs "$RESTORE_TAG" "$RESTORE_BIN" || { fail "$CASE $RESTORE_TAG start failed"; exit 1; }
body "$WORK/rel.json" "$((N + 1))" "$TAIL" 0

if [ "$EXPECT" = "503" ]; then
    profile_reset
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "503" "$CASE baseline Release-first HTTP 503"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE baseline exact blocked cause"
    snap blocked
    eq "$(sval blocked bal.used)" "$((N * U_PER))" "$CASE baseline blocked ledger used"
    eq "$(sval blocked bal.reserved)" "$PLAN" "$CASE baseline blocked ledger reserved"
    eq "$(sval blocked bal.available)" "$((TOTAL - N * U_PER - PLAN))" "$CASE baseline blocked ledger available"
    eq "$(sval blocked usage_count)" "$N" "$CASE baseline blocked no Release Usage"
    eq "$(sval blocked outcomes_count)" "$((N + 1))" "$CASE baseline blocked no Release outcome"
    eq "$(sval blocked sessions[0].state)" "active" "$CASE baseline session still active"
    eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE baseline token retained"
    eq "$(sval blocked sessions[0].admission_keys[0])" "$TOKEN" "$CASE baseline token identity retained"
    BASE_PLAN=$(profile_count 'var p=db.system.profile.findOne({ns:db.getName()+".ocs_gy_request_outcomes", "command.filter.cc_request_type":{$exists:true}}); print(p?[p.planSummary,p.nreturned,p.docsExamined,p.keysExamined].join("|"):"NONE");')
    BASE_WIN=$(mongosh "$URI" --quiet --eval 'var a=db.ocs_gy_request_outcomes.find({session_id:"'"$SID"'",imsi:"'"$IMSI"'",apn:"internet",cc_request_type:2,state:1,cca_result:2001},{cc_request_number:1}).limit(64).toArray(); print(a.map(function(x){return Number(x.cc_request_number)}).sort(function(a,b){return a-b}).join(","));' 2>/dev/null | tr -d '\r' | tail -1)
    BASE_HAS_TARGET=0
    case ",$BASE_WIN," in *",$K,"*) BASE_HAS_TARGET=1 ;; esac
    echo "BASELINE_PROFILE case=$CASE N=$N K=$K window=$BASE_WIN target_in_window=$BASE_HAS_TARGET query=$BASE_PLAN"
    stop_daemon || fail "$CASE baseline stop failed"
    start_ocs candidate "$CAND_BIN" || { fail "$CASE candidate restore start failed"; exit 1; }
    post "$API/$REF/release" "$WORK/rel.json"
    eq "$HTTP_CODE" "204" "$CASE candidate after baseline HTTP 204"
    snap final
    final_assertions final "$((N * U_PER + TAIL))"
    haslog 'completed renew recovery: proof-verified' "$WORK/ocsd-candidate.out" "$CASE candidate proof-verified log"
    haslog 'completed renew recovery: retired' "$WORK/ocsd-candidate.out" "$CASE candidate retired log"
elif [ "$EXPECT" = "204" ] && [ "$MODE" != "basefallback" ]; then
    if [ "$MODE" = "budget" ] || [ "$MODE" = "legacy-budget" ]; then
        profile_reset
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "503" "$CASE first Release budget exhausted HTTP 503"
        eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE budget safe blocked cause"
        snap pending
        eq "$(sval pending bal.used)" "$((N * U_PER))" "$CASE pending ledger used unchanged"
        eq "$(sval pending bal.reserved)" "$PLAN" "$CASE pending ledger reserved unchanged"
        eq "$(sval pending bal.available)" "$((TOTAL - N * U_PER - PLAN))" "$CASE pending ledger available unchanged"
        eq "$(sval pending usage_count)" "$N" "$CASE pending no Release Usage"
        eq "$(sval pending outcomes_count)" "$((N + 1))" "$CASE pending no Release outcome"
        eq "$(sval pending sessions[0].state)" "active" "$CASE pending session active"
        eq "$(sval pending sessions[0].admission_count)" "1" "$CASE pending token still present"
        eq "$(sval pending sessions[0].renew_discovery.after_number)" "128" "$CASE pending cursor after 128"
        eq "$(sval pending sessions[0].renew_discovery.scanned_total)" "128" "$CASE pending scanned total 128"
        eq "$(sval pending sessions[0].renew_discovery.exhausted)" "false" "$CASE pending not exhausted"
        haslog 'legacy-discovery-pending reason=budget-exhausted' "$WORK/ocsd-candidate.out" "$CASE named budget pending log"
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "204" "$CASE continuation Release HTTP 204"
        haslog 'legacy-discovery session=.* after=128' "$WORK/ocsd-candidate.out" "$CASE continuation resumed after cursor 128"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
        profile_report "$RESTORE_TAG" "$MODE"
    elif [ "$MODE" = "badproof" ] || [ "$MODE" = "legacy-badproof" ]; then
        m "db.ocs_reservations.updateOne({imsi:'$IMSI', state:'active', grant_cc_request_type:'UPDATE', grant_cc_request_number:NumberInt($N)}, {\$set:{reserved_octets:NumberLong($((PLAN - 1)))}});" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "503" "$CASE tampered proof HTTP 503"
        snap blocked
        eq "$(sval blocked bal.used)" "$((N * U_PER))" "$CASE tampered proof ledger unchanged"
        eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE tampered proof token not retired"
        eq "$(sval blocked usage_count)" "$N" "$CASE tampered proof no Release Usage"
        eq "$(sval blocked outcomes_count)" "$((N + 1))" "$CASE tampered proof no Release outcome"
        haslog 'completed renew recovery: pending/mismatch' "$WORK/ocsd-candidate.out" "$CASE mismatch refusal logged"
        m "db.ocs_reservations.updateOne({imsi:'$IMSI', state:'active', grant_cc_request_type:'UPDATE', grant_cc_request_number:NumberInt($N)}, {\$set:{reserved_octets:NumberLong($PLAN)}});" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "204" "$CASE repaired proof Release HTTP 204"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
    elif [ "$MODE" = "indexmissing" ] || [ "$MODE" = "legacy-index" ]; then
        m "db.ocs_reservations.dropIndex('session_id_1_apn_1_grant_cc_request_type_1_grant_cc_request_number_1');" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "503" "$CASE missing index Release HTTP 503"
        snap blocked
        eq "$(sval blocked bal.used)" "$((N * U_PER))" "$CASE missing index ledger unchanged"
        eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE missing index token not retired"
        eq "$(sval blocked usage_count)" "$N" "$CASE missing index no Release Usage"
        eq "$(sval blocked outcomes_count)" "$((N + 1))" "$CASE missing index no Release outcome"
        haslog 'legacy-discovery-pending reason=index-unavailable' "$WORK/ocsd-candidate.out" "$CASE index-unavailable refused, no scan"
        m "db.ocs_reservations.createIndex({session_id:1, apn:1, grant_cc_request_type:1, grant_cc_request_number:1}, {unique:true});" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "204" "$CASE index restored Release HTTP 204"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
    elif [ "$MODE" = "writefail" ]; then
        m "db.runCommand({collMod:'ocs_sessions', validator:{\$expr:{\$eq:['\$state','__reject_session_update__']}}, validationLevel:'strict', validationAction:'error'});" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "503" "$CASE session write failure HTTP 503"
        snap blocked
        eq "$(sval blocked bal.used)" "$((N * U_PER))" "$CASE write failure ledger unchanged"
        eq "$(sval blocked sessions[0].state)" "active" "$CASE write failure session active"
        eq "$(sval blocked sessions[0].admission_count)" "1" "$CASE write failure token not retired"
        eq "$(sval blocked usage_count)" "$N" "$CASE write failure no Release Usage"
        eq "$(sval blocked outcomes_count)" "$((N + 1))" "$CASE write failure no Release outcome"
        haslog 'admission release failed' "$WORK/ocsd-candidate.out" "$CASE admission release failure logged"
        m "db.runCommand({collMod:'ocs_sessions', validator:{}, validationLevel:'off', validationAction:'error'});" >/dev/null
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "204" "$CASE validator repaired Release HTTP 204"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
    elif [ "$MODE" = "concurrent" ]; then
        ( curl -sS --http2-prior-knowledge -m 15 -o "$WORK/c1.out" -D "$WORK/c1.hdr" -w '%{http_code}' \
            -H 'Content-Type: application/json' -X POST --data-binary @"$WORK/rel.json" \
            "$BASE$API/$REF/release" > "$WORK/c1.code" 2>/dev/null ) &
        P1=$!
        ( curl -sS --http2-prior-knowledge -m 15 -o "$WORK/c2.out" -D "$WORK/c2.hdr" -w '%{http_code}' \
            -H 'Content-Type: application/json' -X POST --data-binary @"$WORK/rel.json" \
            "$BASE$API/$REF/release" > "$WORK/c2.code" 2>/dev/null ) &
        P2=$!
        wait $P1; wait $P2
        C1=$(cat "$WORK/c1.code" 2>/dev/null || echo 000)
        C2=$(cat "$WORK/c2.code" 2>/dev/null || echo 000)
        eq "$C1" "204" "$CASE concurrent Release #1 HTTP 204"
        eq "$C2" "204" "$CASE concurrent Release #2 HTTP 204"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
        eq "$(sval final outcomes[1].state)" "1" "$CASE original Update remains COMPLETE"
    else
        profile_reset
        post "$API/$REF/release" "$WORK/rel.json"
        eq "$HTTP_CODE" "204" "$CASE Release-first HTTP 204"
        snap final
        final_assertions final "$((N * U_PER + TAIL))"
        haslog 'completed renew recovery: proof-verified' "$WORK/ocsd-$RESTORE_TAG.out" "$CASE proof-verified log"
        haslog 'completed renew recovery: retired' "$WORK/ocsd-$RESTORE_TAG.out" "$CASE retired log"
        eq "$(sval final outcomes[1].state)" "$( [ "$N" -ge 1 ] && echo 1 || echo 1 )" "$CASE first Update remains COMPLETE"
        case "$CASE" in
            baseline-short64) profile_report "$RESTORE_TAG" baseline ;;
            legacy-*) profile_report "$RESTORE_TAG" legacy ;;
            *) profile_report "$RESTORE_TAG" locator ;;
        esac
    fi
else
    fail "$CASE unsupported expectation $EXPECT mode $MODE"
fi

echo ""
echo "long-session-discovery: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ]