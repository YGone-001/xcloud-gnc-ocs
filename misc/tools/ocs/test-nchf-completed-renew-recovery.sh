#!/bin/bash
# test-nchf-completed-renew-recovery.sh — isolated OCS/CHF qualification for
# recovering a residual renewal admission token whose exact owning Update is
# already a durable successful COMPLETE outcome.
#
# Cases (each runs its own private netns-like isolated database/process):
#   a01-baseline     candidate crash after-archive -> old replays U (200,
#                    COMPLETE, token unchanged) -> R 503 -> baseline 4d0d140
#                    replays U (200) and still R 503 -> candidate Release-first
#                    retires the exact token and completes real tail 60.
#   a03-replay       same residual chain, candidate exact completed U replay
#                    retires the own token only; funds/outcome/Usage unchanged;
#                    normal Release 204 with tail 60.
#   a03-control      no-fault Create/Update/Release control; repeat U/R stable.
#   a04-before       isolated failure before admission release: R 503, token
#                    remains, no financial/Usage change; retry R 204 once.
#   a04-after        isolated failure after admission release: R 503 uncertain,
#                    token gone, no close/Usage; retry R 204 once.
#   a04-crash        crash after token retirement before close claim: restart
#                    candidate, retry R 204 once, no duplicate settlement.
set -uo pipefail

if [ "${OCS_TEST_CR_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    CASES="${OCS_TEST_CR_CASES:-a01-baseline a03-replay a03-control a04-before a04-after a04-crash a06-other-token}"
    FAILED=0
    for name in $CASES; do
        echo "::group::completed-renew-recovery $name"
        out="${TMPDIR:-/tmp}/nchf-completed-renew-$name.out"
        fault_env="OCS_TEST_FAULT_POINT=after-archive OCS_TEST_FAULT_ACTION=crash"
        if [ "$name" = "a03-control" ]; then
            fault_env=""
        fi
        env OCS_TEST_CHF=1 OCS_TEST_USAGE_SCHEMA=service \
            OCS_TEST_RESERVATION_INDEX=deploy OCS_TEST_CR_MODE=1 OCS_TEST_CR_CASE="$name" $fault_env \
            "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'completed-renew-recovery: passed=' "$out" &&
           ! grep -q 'completed-renew-recovery:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "completed-renew-recovery: cases=$(echo $CASES | wc -w) failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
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
BASE_BIN="${OCS_BASELINE_BIN:-/tmp/xcloud-ocs-baseline/install-isolated/bin/ocsd}"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
CASE="${OCS_TEST_CR_CASE:-a03-control}"
IMSI="999000000007100"
NF="11111111-2222-4333-8444-555555555555"
TS="2026-12-24T00:00:00Z"
CHG=910001
PDU=71

PASS=0
FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=completed-renew-recovery::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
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
    for i in $(seq 1 60); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.05
    done
    for p in $(daemon_pids); do kill -KILL "$p" 2>/dev/null; done
    for i in $(seq 1 60); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.05
    done
    return 1
}
wait_file_pattern(){
    local f="$1" pat="$2" n="${3:-600}" i
    for i in $(seq 1 "$n"); do
        [ -s "$f" ] && grep -aq -- "$pat" "$f" && return 0
        sleep 0.01
    done
    return 1
}
proc_identity(){ # tag pid
    local tag="$1" pid="$2" st exe sha
    st="$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null || true)"
    exe="$(readlink -f "/proc/$pid/exe" 2>/dev/null || true)"
    sha="$(sha256sum "/proc/$pid/exe" 2>/dev/null | awk '{print $1}')"
    echo "PROC tag=$tag pid=$pid start=$st exe=$exe exe_sha=$sha"
}
start_ocs(){ # tag bin [env assignments...]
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
    db.ocs_tariff_plans.deleteMany({plan_id:'cr_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'cr_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('100000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('100000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'cr_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
            unit:'octets',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            charging_type:'data_volume'}]});
    " >/dev/null 2>&1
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
    var als=db.ocs_gy_allocations.find({imsi:imsi}).toArray();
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
          admissions:x.admissions||{}};}),
      reservations:rs.map(function(x){return {id:String(x._id),
          session_id:x.session_id,state:x.state,
          grant:x.grant_cc_request_type,num:Number(x.grant_cc_request_number),
          reserved:num(x.reserved_octets),granted:num(x.granted_octets),
          carried:num(x.carried_octets),used:num(x.used_octets),
          released:num(x.released_octets),settle_state:x.settle_state||"",
          settle_protocol:Number(x.settle_protocol||0),
          settle_op:x.settle_operation_id||"",
          settle_fp:x.settle_usage_fingerprint||"",
          settle_used:num(x.settle_used),settle_debit:num(x.settle_debit),
          renew_op:x.renew_operation_id||"",
          renew_fp:x.renew_usage_fingerprint||"",
          renew_target:x.renew_target_reservation_id||"",
          renew_reserved:num(x.renew_target_reserved_octets),
          renew_source:x.renew_source_reservation_id||"",
          renew_source_used:num(x.renew_source_used_octets),
          renew_source_reserved:num(x.renew_source_reserved_octets),
          service_key:x.service_key||""};}),
      outcomes:os.map(function(x){return {id:x._id,type:Number(x.cc_request_type),
          num:Number(x.cc_request_number),state:Number(x.state),
          cca:Number(x.cca_result),fp:x.fingerprint||"",
          groups:(x.groups||[]).map(function(g){return {
             service_key:g.service_key||"",mutation_id:g.mutation_id||"",
             usage_id:g.usage_id||"",usage_fingerprint:g.usage_fingerprint||"",
             result_code:Number(g.result_code||0),
             service_state:Number(g.service_state||0),
             used:num(g.used_octets),granted:num(g.granted_octets),
             requested:num(g.requested_octets),
             used_present:!!g.used_present,
             requested_present:!!g.requested_present};})};}),
      usage_count:us.length,usage_sum:String(sum),
      usage:us.map(function(x){return {session_id:x.session_id,
          type:x.cc_request_type,num:Number(x.cc_request_number),
          total:num(x.total_octets),granted:num(x.granted_octets),
          result_code:Number(x.result_code||0),service_key:x.service_key||""};}),
      archive:ars.map(function(x){return {id:String(x._id),
          session_id:x.session_id||"",service_key:x.service_key||"",
          kind:x.kind||"",terminal_state:x.terminal_state||"",
          used:num(x.used_octets),debit:num(x.debit_octets),
          released:num(x.released_octets),fence:num(x.fence),
          operation_id:x.operation_id||""};}),
      allocations:als.map(function(x){return {id:String(x._id),state:x.state};})
    }));
    ' > "$WORK/snap-$1.json" 2>/dev/null
}
sval(){ python3 - "$WORK/snap-$1.json" "$2" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); cur=d
for tok in sys.argv[2].split('.'):
    if '[' in tok:
        k,i=tok[:-1].split('['); cur=cur[k][int(i)]
    elif tok == 'length' and isinstance(cur,list):
        cur=len(cur)
    elif tok: cur=cur[tok]
if isinstance(cur,bool): print('true' if cur else 'false')
elif cur is None: print('null')
elif isinstance(cur,(dict,list)): print(json.dumps(cur,sort_keys=True,separators=(',',':')))
else: print(cur)
PY
}
assert_json_eq(){ # tag1 tag2 label
    if cmp -s "$WORK/snap-$1.json" "$WORK/snap-$2.json"; then
        pass "$3"
    else
        fail "$3 (snapshots differ)"
        diff <(python3 -m json.tool "$WORK/snap-$1.json") \
             <(python3 -m json.tool "$WORK/snap-$2.json") | head -60 || true
    fi
}
admit_id(){ python3 - "$1" "$2" "$3" "$4" <<'PY'
import hashlib,sys
s,h,o,f=sys.argv[1:5]
print(hashlib.sha256(("gy.renew-admit|%s|%s|%s|%s"%(s,h,o,f)).encode()).hexdigest()[:24])
PY
}

# ---- common setup ----
if [ "$CASE" = "a01-baseline" ]; then
    [ -x "$BASE_BIN" ] || { echo "ABORT: baseline binary missing: $BASE_BIN" >&2; exit 2; }
fi
[ -x "$CAND_BIN" ] || { echo "ABORT: candidate binary missing: $CAND_BIN" >&2; exit 2; }
[ -x "$OLD_BIN" ] || { echo "ABORT: old binary missing: $OLD_BIN" >&2; exit 2; }
echo "== completed-renew-recovery case=$CASE =="
echo "candidate_ocs_sha256=$(sha256sum "$CAND_BIN" | awk '{print $1}')"
echo "old_ocs_sha256=$(sha256sum "$OLD_BIN" | awk '{print $1}')"
[ -x "$BASE_BIN" ] && echo "baseline_ocs_sha256=$(sha256sum "$BASE_BIN" | awk '{print $1}')"
seed_ocs
body "$WORK/c.json" 0 0 1000
body "$WORK/u1.json" 1 400 1000
body "$WORK/r2.json" 2 60 0
body "$WORK/u3.json" 3 0 1000
body "$WORK/r4.json" 4 60 0

prepare_residual(){ # leaves old-completed residual state and stops old daemon
    local marker="$WORK/fault.marker" i
    post "$API" "$WORK/c.json"
    eq "$HTTP_CODE" "201" "$CASE Create HTTP 201"
    REF=$(loc_ref)
    [ "${#REF}" = "32" ] && pass "$CASE durable ChargingDataRef" || fail "$CASE ChargingDataRef length"
    post "$API/$REF" "$WORK/u1.json"
    wait_file_pattern "$marker" "point=after-archive" 1500 ||
        fail "$CASE after-archive marker not reached"
    echo "FAULT_MARKER $(cat "$marker" 2>/dev/null | tr '\n' ' ')"
    for i in $(seq 1 400); do [ -z "$(daemon_pids)" ] && break; sleep 0.01; done
    [ -z "$(daemon_pids)" ] && pass "$CASE faulted candidate exited at after-archive" ||
        fail "$CASE faulted candidate still running"
    snap crash
    OLD=$([ -n "$(daemon_pids)" ] && echo running || echo gone)
    eq "$(sval crash bal.used)" "400" "$CASE crash ledger used 400"
    eq "$(sval crash bal.reserved)" "1000" "$CASE crash ledger reserved 1000"
    eq "$(sval crash bal.available)" "98600" "$CASE crash ledger available 98600"
    eq "$(sval crash sessions[0].admission_count)" "1" "$CASE crash exact admission token present"
    SID="$(sval crash sessions[0].session_id)"
    CRASH_OUT_ID="$(sval crash outcomes[1].id)"
    C_SVC="$(python3 - "$WORK/snap-crash.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['service_key'])
PY
)"
    C_OP="$(python3 - "$WORK/snap-crash.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['settle_op'])
PY
)"
    C_FP="$(python3 - "$WORK/snap-crash.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['settle_fp'])
PY
)"
    TOKEN="$(admit_id "$SID" "$C_SVC" "$C_OP" "$C_FP")"
    eq "$(sval crash sessions[0].admission_keys[0])" "$TOKEN" \
        "$CASE crash token equals canonical owning admission"
    start_ocs old "$OLD_BIN" || { fail "$CASE old OCS start failed"; exit 1; }
    OLD_PID=$OCS_PID
    post "$API/$REF" "$WORK/u1.json"
    eq "$HTTP_CODE" "200" "$CASE old replay Update HTTP 200"
    snap old-complete
    eq "$(sval old-complete outcomes[1].state)" "1" "$CASE old Update outcome COMPLETE"
    eq "$(sval old-complete outcomes[1].cca)" "2001" "$CASE old Update outcome 2001"
    eq "$(sval old-complete outcomes[1].id)" "$CRASH_OUT_ID" \
        "$CASE old outcome id unchanged from crash identity"
    eq "$(sval old-complete usage_count)" "1" "$CASE old one durable Usage row"
    eq "$(sval old-complete usage_sum)" "400" "$CASE old Usage sum 400"
    eq "$(sval old-complete sessions[0].admission_count)" "1" "$CASE old leaves exact admission token"
    eq "$(sval old-complete sessions[0].admission_keys[0])" "$TOKEN" \
        "$CASE old token identity unchanged"
    eq "$(sval old-complete bal.used)" "400" "$CASE old ledger unchanged used"
    eq "$(sval old-complete bal.reserved)" "1000" "$CASE old ledger unchanged reserved"
    eq "$(sval old-complete bal.available)" "98600" "$CASE old ledger unchanged available"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "503" "$CASE old Release HTTP 503"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE old Release exact cause"
    snap old-blocked
    eq "$(sval old-blocked sessions[0].admission_count)" "1" "$CASE old blocked keeps token"
    eq "$(sval old-blocked sessions[0].admission_keys[0])" "$TOKEN" "$CASE old blocked token same"
    eq "$(sval old-blocked usage_count)" "1" "$CASE old blocked no Release Usage"
    eq "$(sval old-blocked outcomes.length)" "2" "$CASE old blocked no Release outcome"
    eq "$(sval old-blocked bal.used)" "400" "$CASE old blocked ledger unchanged"
    stop_daemon || fail "$CASE old stop failed"
}

if [ "$CASE" = "a01-baseline" ]; then
    prepare_residual
    start_ocs baseline "$BASE_BIN" || { fail "a01 baseline start failed"; exit 1; }
    post "$API/$REF" "$WORK/u1.json"
    eq "$HTTP_CODE" "200" "a01 baseline stored Update replay HTTP 200"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "503" "a01 baseline Release still blocked HTTP 503"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "a01 baseline exact blocked cause"
    snap baseline-blocked
    assert_json_eq old-blocked baseline-blocked "a01 baseline leaves residual state unchanged"
    stop_daemon || fail "a01 baseline stop failed"
    start_ocs restored "$CAND_BIN" || { fail "a01 candidate start failed"; exit 1; }
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "a01 candidate Release-first HTTP 204"
    snap final
    eq "$(sval final bal.used)" "460" "a01 final used 460"
    eq "$(sval final bal.reserved)" "0" "a01 final reserved 0"
    eq "$(sval final bal.available)" "99540" "a01 final available 99540"
    eq "$(sval final usage_count)" "2" "a01 final two Usage rows"
    eq "$(sval final usage_sum)" "460" "a01 final Usage sum 460"
    eq "$(sval final sessions[0].state)" "closed" "a01 session closed"
    eq "$(sval final sessions[0].admission_count)" "0" "a01 admission released"
    eq "$(sval final sessions[0].admission_keys)" "[]" "a01 no admission key remains"
    eq "$(sval final bal.fence_keys)" "[]" "a01 no hot fence remains"
    eq "$(sval final bal.receipt_keys)" "[]" "a01 no hot receipt remains"
    eq "$(sval final outcomes[1].state)" "1" "a01 original Update outcome remains COMPLETE"
    eq "$(sval final outcomes[1].cca)" "2001" "a01 original Update outcome remains 2001"
    eq "$(sval final outcomes[1].id)" "$CRASH_OUT_ID" \
        "a01 original Update outcome id unchanged"
    eq "$(sval final outcomes[2].type)" "3" "a01 third outcome is Release type 3"
    eq "$(sval final outcomes[2].state)" "1" "a01 Release outcome COMPLETE"
    eq "$(sval final outcomes[2].cca)" "2001" "a01 Release outcome 2001"
    eq "$(sval final outcomes.length)" "3" "a01 exactly three outcomes I/U/R"
    grep -aq 'completed renew recovery: proof-verified' "$WORK/ocsd-restored.out" &&
        pass "a01 candidate logged proof-verified" || fail "a01 proof-verified log missing"
    grep -aq 'completed renew recovery: retired' "$WORK/ocsd-restored.out" &&
        pass "a01 candidate logged exact retirement" || fail "a01 retirement log missing"
    grep -aq 'completed renew recovery: proof-verified' "$WORK/ocsd-baseline.out" &&
        fail "a01 baseline unexpectedly ran new recovery" || pass "a01 baseline did not have new recovery"
elif [ "$CASE" = "a03-replay" ]; then
    prepare_residual
    start_ocs replay "$CAND_BIN" || { fail "a03 replay candidate start failed"; exit 1; }
    post "$API/$REF" "$WORK/u1.json"
    eq "$HTTP_CODE" "200" "a03-replay exact completed Update replay HTTP 200"
    snap after-replay
    eq "$(sval after-replay bal.used)" "400" "a03-replay replay leaves used 400"
    eq "$(sval after-replay bal.reserved)" "1000" "a03-replay replay leaves reserved 1000"
    eq "$(sval after-replay bal.available)" "98600" "a03-replay replay leaves available 98600"
    eq "$(sval after-replay usage_count)" "1" "a03-replay replay adds no Usage"
    eq "$(sval after-replay outcomes[1].id)" "$CRASH_OUT_ID" \
        "a03-replay Update outcome id unchanged"
    eq "$(sval after-replay outcomes[1].cca)" "2001" "a03-replay Update outcome remains 2001"
    eq "$(sval after-replay sessions[0].admission_count)" "0" "a03-replay own token retired"
    eq "$(sval after-replay sessions[0].admission_keys)" "[]" "a03-replay no token remains"
    grep -aq 'completed renew recovery: proof-verified' "$WORK/ocsd-replay.out" &&
        pass "a03-replay logged proof-verified" || fail "a03-replay proof log missing"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "a03-replay Release HTTP 204"
    snap final
    eq "$(sval final bal.used)" "460" "a03-replay final used 460"
    eq "$(sval final bal.reserved)" "0" "a03-replay final reserved 0"
    eq "$(sval final bal.available)" "99540" "a03-replay final available 99540"
    eq "$(sval final usage_count)" "2" "a03-replay two Usage rows"
    eq "$(sval final usage_sum)" "460" "a03-replay Usage sum 460"
    eq "$(sval final sessions[0].state)" "closed" "a03-replay session closed"
    eq "$(sval final sessions[0].admission_count)" "0" "a03-replay closed with zero admission"
elif [ "$CASE" = "a06-other-token" ]; then
    prepare_residual
    start_ocs live "$CAND_BIN" || { fail "a06 candidate start failed"; exit 1; }
    [ -x "$HARNESS" ] || { fail "a06 harness missing"; }
    TOKLINE="$("$HARNESS" renew-token "$IMSI" "$SID" internet 1001 0 2 3 0 1 1000 2>&1 | grep '^TOKEN ' | tail -1)"
    B_SVC="$(printf '%s\n' "$TOKLINE" | awk '{for(i=1;i<=NF;i++) if($i ~ /^service_key=/){sub(/^service_key=/,"",$i); print $i}}')"
    B_OP="$(printf '%s\n' "$TOKLINE" | awk '{for(i=1;i<=NF;i++) if($i ~ /^mutation=/){sub(/^mutation=/,"",$i); print $i}}')"
    B_FP="$(printf '%s\n' "$TOKLINE" | awk '{for(i=1;i<=NF;i++) if($i ~ /^fp=/){sub(/^fp=/,"",$i); print $i}}')"
    B_ADMIT="$(admit_id "$SID" "$B_SVC" "$B_OP" "$B_FP")"
    echo "a06 token input: $TOKLINE"
    echo "a06 session=$SID B_ADMIT=$B_ADMIT"
    ADMITOUT="$("$HARNESS" session-admit "$SID" "$B_ADMIT" 2>&1 | grep '^ADMIT ' | tail -1)"
    printf '%s
' "$ADMITOUT" | grep -q '^ADMIT rc=0 ' &&
        pass "a06 legal in-flight admission installed via production API" ||
        fail "a06 admission install failed: $ADMITOUT"
    snap a06-two-tokens
    eq "$(sval a06-two-tokens sessions[0].admission_count)" "2" "a06 two admission tokens present"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "503" "a06 Release blocked by other in-flight admission"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "a06 Release blocked exact cause"
    snap a06-blocked
    eq "$(sval a06-blocked bal.used)" "400" "a06 blocked ledger used 400"
    eq "$(sval a06-blocked bal.reserved)" "1000" "a06 blocked ledger reserved 1000"
    eq "$(sval a06-blocked bal.available)" "98600" "a06 blocked ledger available 98600"
    eq "$(sval a06-blocked usage_count)" "1" "a06 blocked no Release Usage"
    eq "$(sval a06-blocked outcomes.length)" "2" "a06 blocked no Release outcome"
    eq "$(sval a06-blocked sessions[0].state)" "active" "a06 blocked session active"
    eq "$(sval a06-blocked sessions[0].admission_count)" "1" "a06 completed own token retired, other kept"
    eq "$(sval a06-blocked sessions[0].admission_keys[0])" "$B_ADMIT" "a06 other owner token preserved"
    post "$API/$REF" "$WORK/u3.json"
    eq "$HTTP_CODE" "200" "a06 natural next Update HTTP 200"
    snap a06-natural-update
    eq "$(sval a06-natural-update sessions[0].admission_count)" "0" "a06 next Update naturally retired its own token"
    eq "$(sval a06-natural-update sessions[0].state)" "active" "a06 still active after next Update"
    eq "$(sval a06-natural-update bal.used)" "400" "a06 next Update used stays 400"
    eq "$(sval a06-natural-update bal.reserved)" "1000" "a06 next Update target reserved 1000"
    eq "$(sval a06-natural-update bal.available)" "98600" "a06 next Update available 98600"
    eq "$(sval a06-natural-update usage_count)" "2" "a06 next Update added one Usage"
    post "$API/$REF/release" "$WORK/r4.json"
    eq "$HTTP_CODE" "204" "a06 final Release HTTP 204"
    snap a06-final
    eq "$(sval a06-final bal.used)" "460" "a06 final used 460"
    eq "$(sval a06-final bal.reserved)" "0" "a06 final reserved 0"
    eq "$(sval a06-final bal.available)" "99540" "a06 final available 99540"
    eq "$(sval a06-final usage_count)" "3" "a06 final three Usage rows"
    eq "$(sval a06-final usage_sum)" "460" "a06 final Usage sum 460"
    eq "$(sval a06-final sessions[0].state)" "closed" "a06 final closed"
    eq "$(sval a06-final sessions[0].admission_count)" "0" "a06 final zero admission"
    eq "$(sval a06-final outcomes[1].state)" "1" "a06 original Update outcome remains COMPLETE"
    eq "$(sval a06-final outcomes[1].cca)" "2001" "a06 original Update outcome remains 2001"
    grep -aq 'completed renew recovery: retired' "$WORK/ocsd-live.out" &&
        pass "a06 logged exact own-token retirement" || fail "a06 retirement log missing"
elif [ "$CASE" = "a03-control" ]; then
    post "$API" "$WORK/c.json"
    eq "$HTTP_CODE" "201" "a03-control Create 201"
    REF=$(loc_ref)
    post "$API/$REF" "$WORK/u1.json"
    eq "$HTTP_CODE" "200" "a03-control Update 200"
    snap mid
    eq "$(sval mid bal.used)" "400" "a03-control Update debits 400"
    eq "$(sval mid bal.reserved)" "1000" "a03-control Update reserves target 1000"
    eq "$(sval mid sessions[0].admission_count)" "0" "a03-control no residual admission"
    eq "$(sval mid usage_count)" "1" "a03-control one Usage"
    post "$API/$REF" "$WORK/u1.json"
    eq "$HTTP_CODE" "200" "a03-control Update replay 200"
    snap mid-replay
    assert_json_eq mid mid-replay "a03-control Update replay is state-identical"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "a03-control Release 204"
    snap final
    eq "$(sval final bal.used)" "460" "a03-control final used 460"
    eq "$(sval final bal.reserved)" "0" "a03-control final reserved 0"
    eq "$(sval final bal.available)" "99540" "a03-control final available 99540"
    eq "$(sval final usage_count)" "2" "a03-control two Usage"
    eq "$(sval final usage_sum)" "460" "a03-control Usage sum 460"
    eq "$(sval final sessions[0].state)" "closed" "a03-control session closed"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "a03-control repeated Release 204"
    snap final-again
    assert_json_eq final final-again "a03-control repeated Release is state-identical"
    grep -aq 'completed renew recovery: no-op reason=no-residual-admission' "$WORK/ocsd.out" &&
        pass "a03-control no-residual fast path logged" || fail "a03-control no-residual log missing"
elif [ "$CASE" = "a04-before" ] || [ "$CASE" = "a04-after" ]; then
    prepare_residual
    if [ "$CASE" = "a04-before" ]; then
        POINT=completed-renew-before-admission-release
    else
        POINT=completed-renew-after-admission-release
    fi
    start_ocs fault "$CAND_BIN" OCS_TEST_FAULT_POINT="$POINT" \
        OCS_TEST_FAULT_ACTION=fail OCS_TEST_FAULT_REPEAT=1 \
        OCS_TEST_FAULT_MARKER="$WORK/replay.marker" || { fail "$CASE fault candidate start failed"; exit 1; }
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "503" "$CASE first Release 503 not false 204"
    eq "$(cause)" "SESSION_HAS_OUTSTANDING_GRANT" "$CASE first Release safe block cause"
    grep -aq "point=$POINT" "$WORK/replay.marker" &&
        pass "$CASE isolated fault point recorded" || fail "$CASE fault marker missing"
    snap mid
    eq "$(sval mid bal.used)" "400" "$CASE first Release leaves ledger used 400"
    eq "$(sval mid bal.reserved)" "1000" "$CASE first Release leaves ledger reserved 1000"
    eq "$(sval mid usage_count)" "1" "$CASE first Release adds no Usage"
    eq "$(sval mid outcomes.length)" "2" "$CASE first Release creates no Release outcome"
    eq "$(sval mid sessions[0].state)" "active" "$CASE session stays active after first R"
    if [ "$CASE" = "a04-before" ]; then
        eq "$(sval mid sessions[0].admission_count)" "1" "a04-before token remains before release"
        eq "$(sval mid sessions[0].admission_keys[0])" "$TOKEN" "a04-before exact token preserved"
    else
        eq "$(sval mid sessions[0].admission_count)" "0" "a04-after token durably retired"
        eq "$(sval mid sessions[0].admission_keys)" "[]" "a04-after no token remains"
    fi
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "$CASE retry Release 204"
    snap final
    eq "$(sval final bal.used)" "460" "$CASE final used 460"
    eq "$(sval final bal.reserved)" "0" "$CASE final reserved 0"
    eq "$(sval final bal.available)" "99540" "$CASE final available 99540"
    eq "$(sval final usage_count)" "2" "$CASE final two Usage rows"
    eq "$(sval final usage_sum)" "460" "$CASE final Usage sum 460"
    eq "$(sval final sessions[0].state)" "closed" "$CASE final closed"
    eq "$(sval final sessions[0].admission_count)" "0" "$CASE final zero admission"
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "$CASE repeated Release 204"
    snap final-again
    assert_json_eq final final-again "$CASE repeated Release state-identical"
elif [ "$CASE" = "a04-crash" ]; then
    prepare_residual
    start_ocs crash "$CAND_BIN" OCS_TEST_FAULT_POINT=completed-renew-before-close-claim \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$WORK/claim.marker" \
        || { fail "a04-crash fault candidate start failed"; exit 1; }
    post "$API/$REF/release" "$WORK/r2.json"
    wait_file_pattern "$WORK/claim.marker" "point=completed-renew-before-close-claim" 400 ||
        fail "a04-crash claim fault marker missing"
    local_i=0
    for i in $(seq 1 400); do [ -z "$(daemon_pids)" ] && break; sleep 0.01; done
    [ -z "$(daemon_pids)" ] && pass "a04-crash daemon exited before close claim" ||
        fail "a04-crash daemon still running"
    snap mid
    eq "$(sval mid bal.used)" "400" "a04-crash ledger used unchanged 400"
    eq "$(sval mid bal.reserved)" "1000" "a04-crash ledger reserved unchanged 1000"
    eq "$(sval mid usage_count)" "1" "a04-crash no Release Usage before close"
    eq "$(sval mid outcomes.length)" "2" "a04-crash no Release outcome before close"
    eq "$(sval mid sessions[0].state)" "active" "a04-crash session active before close"
    eq "$(sval mid sessions[0].admission_count)" "0" "a04-crash token durably retired"
    start_ocs restart "$CAND_BIN" || { fail "a04-crash candidate restart failed"; exit 1; }
    post "$API/$REF/release" "$WORK/r2.json"
    eq "$HTTP_CODE" "204" "a04-crash retry Release 204"
    snap final
    eq "$(sval final bal.used)" "460" "a04-crash final used 460"
    eq "$(sval final bal.reserved)" "0" "a04-crash final reserved 0"
    eq "$(sval final bal.available)" "99540" "a04-crash final available 99540"
    eq "$(sval final usage_count)" "2" "a04-crash two Usage rows"
    eq "$(sval final usage_sum)" "460" "a04-crash Usage sum 460"
    eq "$(sval final sessions[0].state)" "closed" "a04-crash final closed"
    eq "$(sval final sessions[0].admission_count)" "0" "a04-crash final zero admission"
else
    fail "unknown case $CASE"
fi

echo ""
echo "completed-renew-recovery: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ]
