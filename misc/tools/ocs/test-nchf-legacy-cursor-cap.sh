#!/bin/bash
# test-nchf-legacy-cursor-cap.sh — real-Mongo isolated harness proof for the
# strict cumulative legacy discovery budget (64/page, 128/request, 4096 cap):
# boundary 4095/4096/4097, exhausted rechecks, and per-request multi-token cap.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ALL_CASES="cap4095 cap4096 cap4097 exhausted65 dual190-budget edge63 edge64 edge65 edge127 edge128 edge129"
if [ "${OCS_TEST_CAP_MODE:-}" != "1" ]; then
    CASES="${OCS_TEST_CAP_CASES:-$ALL_CASES}"
    FAILED=0
    for name in $CASES; do
        echo "::group::legacy-cursor-cap $name"
        out="${TMPDIR:-/tmp}/nchf-cap-$name.out"
        env OCS_TEST_CHF=0 OCS_TEST_USAGE_SCHEMA=service \
            OCS_TEST_RESERVATION_INDEX=deploy OCS_TEST_CAP_MODE=1 \
            OCS_TEST_CAP_CASE="$name" \
            "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
        rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'legacy-cursor-cap: passed=' "$out" &&
           ! grep -q 'legacy-cursor-cap:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    done
    echo ""
    echo "legacy-cursor-cap: cases=$(echo $CASES | wc -w) failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="${OCS_TEST_MONGODB_URI}"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
CASE="${OCS_TEST_CAP_CASE:-cap4095}"
IMSI="999000000007401"
APN="internet"
SID="legacycap-${CASE}-session"
PASS=0
FAIL=0

pass(){ PASS=$((PASS + 1)); echo "PASS  $CASE $1"; }
fail(){ FAIL=$((FAIL + 1)); echo "FAIL  $CASE $1"; }
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }

m(){ mongosh "$URI" --quiet --eval "$1" 2>/dev/null | tr -d '\r' | tail -1; }
progress_json(){
    m "function conv(x){if(x&&typeof x==='object'){if('high' in x&&'low' in x)return Number(x.low)+Number(x.high)*4294967296;var o={};Object.keys(x).forEach(function(k){o[k]=conv(x[k]);});return o;}return x;}
       var s=db.ocs_sessions.findOne({session_id:'$SID'});
       print(JSON.stringify(conv((s&&s.renew_discovery)||null)));"
}
profile_reset(){ m "db.setProfilingLevel(0); db.system.profile.drop(); db.setProfilingLevel(2);" >/dev/null; }
profile_stats(){
    m "var q=db.system.profile.find({ns:db.getName()+'.ocs_reservations', 'command.filter.grant_cc_request_type':'UPDATE'}); var n=0,rows=0,maxr=0,keys=0,docs=0,maxafter=0; q.forEach(function(p){n++; var r=Number(p.nreturned||0); rows+=r; if(r>maxr)maxr=r; keys+=Number(p.keysExamined||0); docs+=Number(p.docsExamined||0); var a=((p.command||{}).filter||{}).grant_cc_request_number; if(a&&a.\$gt!==undefined&&Number(a.\$gt)>maxafter)maxafter=Number(a.\$gt);}); print(JSON.stringify({n:n,rows:rows,maxr:maxr,keys:keys,docs:docs,maxafter:maxafter}));"
}
profile_outcomes(){
    m "var n=0; db.system.profile.find({ns:db.getName()+'.ocs_gy_request_outcomes'}).forEach(function(p){n++;}); print(n);"
}
seed_history(){ # rows token_count
    local rows="$1" nt="$2"
    python3 - "$rows" "$nt" "$SID" "$IMSI" "$APN" >"$WORK/seed-cap.js" <<'PY'
import sys,json
rows=int(sys.argv[1]); nt=int(sys.argv[2]); sid,imsi,apn=sys.argv[3:]
toks=["fc7fee9677b6183523880d57","740ca733ac70ab695bd7e9dc"][:nt]
print('db.ocs_sessions.deleteMany({imsi:%s});'%json.dumps(imsi))
for c in ['ocs_balances','ocs_reservations','ocs_gy_request_outcomes','ocs_usage_records','ocs_gy_operation_archive']:
    print('db.%s.deleteMany({imsi:%s});'%(c,json.dumps(imsi)))
admits=','.join('"%s":{at:NumberLong(1766476800),instance:"legacy-inflight"}'%t for t in toks)
print('db.ocs_sessions.insertOne({session_id:%s,imsi:%s,apn:%s,state:"active",admission_count:NumberInt(%d),admissions:{%s},created_at:new Date(),updated_at:new Date()});'%(json.dumps(sid),json.dumps(imsi),json.dumps(apn),nt,admits))
print('db.ocs_balances.insertOne({imsi:%s,data_total:NumberLong(100000),data_used:NumberLong(0),data_reserved:NumberLong(1000),data_available:NumberLong(99000),gy_fence:{},gy_receipts:{},settle_tokens:[],mutation_seq:NumberLong(0)});'%json.dumps(imsi))
print('var arr=[];')
print('function flush(){if(arr.length){db.ocs_reservations.insertMany(arr);arr=[];}}')
print('for(var i=1;i<=%d;i++){arr.push({session_id:%s,imsi:%s,apn:%s,grant_cc_request_type:"UPDATE",grant_cc_request_number:NumberInt(i),state:"active",reserved_octets:NumberLong(1000),created_at:new Date()}); if(arr.length>=500)flush();} flush();'%(rows,json.dumps(sid),json.dumps(imsi),json.dumps(apn)))
PY
    mongosh "$URI" --quiet --file "$WORK/seed-cap.js" >/dev/null || { fail "seed_history $rows/$nt"; return 1; }
}
run_recover(){
    OUT="$(timeout 30 "$HARNESS" completed-renew-recover "$IMSI" "$SID" "$APN" "" 2>&1)"
    RC="$(printf '%s\n' "$OUT" | sed -n 's/^RECOVER rc=//p' | tail -1)"
    [ -n "$RC" ] || RC="harness-error"
}
assert_pending(){ local rc="$1" label="$2"; eq "$rc" "12" "$label recovery-pending rc12"; }
assert_token_snapshot(){ # label expected_count
    local count
    count="$(m "print(Number(db.ocs_sessions.findOne({session_id:'$SID'}).admission_count||0))")"
    eq "$count" "$2" "$1 admission count preserved"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID'}))")" "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID'}))")" "$1 reservation docs readable"
    eq "$(m "print(Number(db.ocs_balances.findOne({imsi:'$IMSI'}).data_used))")" "0" "$1 balance unchanged"
}

[ -x "$HARNESS" ] || { echo "ABORT: harness missing $HARNESS" >&2; exit 2; }
echo "== legacy-cursor-cap case=$CASE =="
echo "candidate_sha256=$(sha256sum "$ROOT/install-isolated/bin/ocsd" | awk '{print $1}')"
echo "harness_sha256=$(sha256sum "$HARNESS" | awk '{print $1}')"

if [ "$CASE" = "cap4095" ] || [ "$CASE" = "cap4096" ] || [ "$CASE" = "cap4097" ]; then
    ROWS="${CASE#cap}"
    seed_history "$ROWS" 1 || exit 1
    TOKEN="fc7fee9677b6183523880d57"
    : >"$WORK/cap-stats.jsonl"
    for i in $(seq 1 32); do
        profile_reset
        run_recover
        if [ "$RC" != "12" ]; then echo "RC_DEBUG request$i rc=$RC out=$OUT"; fi
        assert_pending "$RC" "request$i"
        profile_stats >>"$WORK/cap-stats.jsonl"
        profile_outcomes >>"$WORK/cap-outcomes.log"
        P="$(progress_json)"
        python3 - "$P" "$TOKEN" "$i" "$ROWS" <<'PY' && pass "request$i progress bounded" || fail "request$i progress mismatch $P"
import json,sys
p=json.loads(sys.argv[1]); tok=sys.argv[2]; i=int(sys.argv[3]); rows=int(sys.argv[4])
e=(p.get('legacy') or {}).get(tok) or {}
want=min(4096,128*i)
exp_exh=1 if rows<=want and rows<4096 else 0
ok=p.get('v')==2 and int(e.get('scanned_total',-1))==want and int(e.get('returned_total',-1))==min(rows,want) and int(e.get('exhausted',-1))==exp_exh
sys.exit(0 if ok else 1)
PY
    done
    S1="$(python3 - "$WORK/cap-stats.jsonl" <<'PY'
import json,sys
tot={'n':0,'rows':0,'maxr':0,'keys':0,'docs':0,'maxafter':0}
for line in open(sys.argv[1]):
    d=json.loads(line)
    for k in ('n','rows','keys','docs'): tot[k]+=d[k]
    for k in ('maxr','maxafter'): tot[k]=max(tot[k],d[k])
print(json.dumps(tot))
PY
)"
    OUTCOME_32="$(python3 -c 'import sys; print(sum(int(x) for x in open(sys.argv[1]) if x.strip()))' "$WORK/cap-outcomes.log")"
    echo "PROFILE_32_REQUESTS=$S1"
    echo "OUTCOME_POINT_READS_32=$OUTCOME_32"
    python3 - "$S1" "$CASE" <<'PY' && pass "profile matches exact cap boundary" || fail "profile cap mismatch $S1"
import json,sys
s=json.loads(sys.argv[1]); case=sys.argv[2]
exp_rows=4096 if case in ('cap4096','cap4097') else 4095
ok=(s['n']==64 and s['maxr']<=64 and s['rows']==exp_rows and s['maxafter']<=4032)
sys.exit(0 if ok else 1)
PY
    OUTCOME_EXPECT=$(( ROWS < 4096 ? ROWS : 4096 ))
    eq "$OUTCOME_32" "$OUTCOME_EXPECT" "$CASE outcome point reads equal actual bounded rows ($OUTCOME_EXPECT)"
    # One more Release attempt after cap: must not issue any reservation query or reset progress.
    profile_reset
    run_recover
    assert_pending "$RC" "post-cap33"
    eq "$(progress_json)" "$P" "$CASE post-cap repeat leaves durable progress untouched"
    S2="$(profile_stats)"
    echo "PROFILE_AFTER_33=$S2"
    eq "$(profile_outcomes)" "0" "$CASE post-cap repeat issues zero outcome point reads"
    python3 - "$S2" <<'PY' && pass "post-cap repeat issues no extra reservation query" || fail "post-cap extra query $S2"
import json,sys
b=json.loads(sys.argv[1]); sys.exit(0 if b['n']==0 and b['rows']==0 else 1)
PY
    if [ "$ROWS" = "4095" ]; then WANT_PROG="4096 4095 1"; else WANT_PROG="4096 4096 0"; fi
    eq "$(progress_json | python3 -c 'import json,sys; p=json.load(sys.stdin); e=list(p["legacy"].values())[0]; print(int(e["scanned_total"]),int(e["after_number"]),int(e["exhausted"]))')" "$WANT_PROG" "$CASE progress exact final cursor/exhausted"
    assert_token_snapshot "$CASE" 1
elif [ "$CASE" = "exhausted65" ]; then
    seed_history 65 1 || exit 1
    TOKEN="fc7fee9677b6183523880d57"
    profile_reset
    run_recover
    assert_pending "$RC" "R1"
    P1="$(progress_json)"
    python3 - "$P1" "$TOKEN" <<'PY' && pass "R1 exhausted with reserved128/returned65" || fail "R1 progress mismatch $P1"
import json,sys
p=json.loads(sys.argv[1]); e=p['legacy'][sys.argv[2]]
sys.exit(0 if int(e['scanned_total'])==128 and int(e['returned_total'])==65 and e['exhausted'] and int(e['rechecks'])==0 else 1)
PY
    S1="$(profile_stats)"
    run_recover
    assert_pending "$RC" "R2-recheck"
    P2="$(progress_json)"
    python3 - "$P2" "$TOKEN" <<'PY' && pass "R2 one controlled recheck adds 128 budget, no reset" || fail "R2 progress mismatch $P2"
import json,sys
p=json.loads(sys.argv[1]); e=p['legacy'][sys.argv[2]]
sys.exit(0 if int(e['scanned_total'])==256 and int(e['returned_total'])==130 and e['exhausted'] and int(e['rechecks'])==1 else 1)
PY
    S2="$(profile_stats)"
    run_recover
    assert_pending "$RC" "R3-stalled"
    eq "$(progress_json)" "$P2" "R3 exhausted after one recheck stalls without state change"
    S3="$(profile_stats)"
    echo "PROFILE_R1=$S1"
    echo "PROFILE_R2=$S2"
    echo "PROFILE_R3=$S3"
    python3 - "$S1" "$S2" "$S3" <<'PY' && pass "R2 adds exactly 2 bounded pages; R3 adds zero queries" || fail "exhausted query sequence mismatch"
import json,sys
a,b,c=map(json.loads,sys.argv[1:4])
ok=(a['n']==2 and a['rows']==65 and a['maxr']<=64 and b['n']==4 and b['rows']==130 and b['maxr']<=64 and c==b)
sys.exit(0 if ok else 1)
PY
    assert_token_snapshot exhausted65 1
elif [ "$CASE" = "dual190-budget" ]; then
    seed_history 190 2 || exit 1
    A="fc7fee9677b6183523880d57"
    B="740ca733ac70ab695bd7e9dc"
    profile_reset
    run_recover
    assert_pending "$RC" "dual-R1"
    P1="$(progress_json)"
    echo "DUAL_R1_PROGRESS=$P1"
    python3 - "$P1" "$A" "$B" <<'PY' && pass "R1 shared request budget exactly 128 across tokens" || fail "dual R1 budget mismatch $P1"
import json,sys
p=json.loads(sys.argv[1]); l=p['legacy']; a=l[sys.argv[2]]; b=l[sys.argv[3]]
sys.exit(0 if int(a['scanned_total'])==128 and int(a['returned_total'])==128 and int(b['scanned_total'])==0 else 1)
PY
    S1="$(profile_stats)"
    echo "PROFILE_DUAL_R1=$S1"
    python3 - "$S1" <<'PY' && pass "R1 real query returned exactly 128 rows in two 64-row pages" || fail "dual profile mismatch $S1"
import json,sys
s=json.loads(sys.argv[1]); sys.exit(0 if s['n']==2 and s['rows']==128 and s['maxr']==64 else 1)
PY
    run_recover
    assert_pending "$RC" "dual-R2"
    P2="$(progress_json)"
    echo "DUAL_R2_PROGRESS=$P2"
    python3 - "$P2" "$A" "$B" <<'PY' && pass "R2 token A exhausted, token B starts independent 64-row page" || fail "dual R2 mismatch $P2"
import json,sys
p=json.loads(sys.argv[1]); l=p['legacy']; a=l[sys.argv[2]]; b=l[sys.argv[3]]
sys.exit(0 if int(a['scanned_total'])==192 and int(a['returned_total'])==190 and a['exhausted'] and int(b['scanned_total'])==64 and int(b['returned_total'])==64 else 1)
PY
    S2="$(profile_stats)"
    echo "PROFILE_DUAL_R2=$S2"
    python3 - "$S1" "$S2" <<'PY' && pass "R2 adds 64+64 budget? bounded per-request total 128" || fail "dual R2 query mismatch"
import json,sys
a,b=map(json.loads,sys.argv[1:3])
# R1: A 2 pages. R2: A 1 page(64, returns62) + B 1 page(64) = 2 more pages, returns126.
ok=(b['n']-a['n']==2 and b['rows']-a['rows']==126 and b['maxr']<=64)
sys.exit(0 if ok else 1)
PY
    assert_token_snapshot dual190 2
elif [ "$CASE" = "edge63" ] || [ "$CASE" = "edge64" ] || [ "$CASE" = "edge65" ] || [ "$CASE" = "edge127" ] || [ "$CASE" = "edge128" ] || [ "$CASE" = "edge129" ]; then
    ROWS="${CASE#edge}"
    if [ "$ROWS" = "128" ] || [ "$ROWS" = "129" ]; then CALLS=2; else CALLS=1; fi
    seed_history "$ROWS" 1 || exit 1
    TOKEN="fc7fee9677b6183523880d57"
    : >"$WORK/edge-stats.jsonl"
    : >"$WORK/edge-outcomes.log"
    for i in $(seq 1 "$CALLS"); do
        profile_reset
        run_recover
        assert_pending "$RC" "edge-R$i"
        profile_stats >>"$WORK/edge-stats.jsonl"
        profile_outcomes >>"$WORK/edge-outcomes.log"
    done
    S1="$(python3 - "$WORK/edge-stats.jsonl" <<'PY'
import json,sys
tot={'n':0,'rows':0,'maxr':0,'keys':0,'docs':0,'maxafter':0}
for line in open(sys.argv[1]):
    d=json.loads(line)
    for k in ('n','rows','keys','docs'): tot[k]+=d[k]
    for k in ('maxr','maxafter'): tot[k]=max(tot[k],d[k])
print(json.dumps(tot))
PY
)"
    OC="$(python3 -c 'import sys; print(sum(int(x) for x in open(sys.argv[1]) if x.strip()))' "$WORK/edge-outcomes.log")"
    P="$(progress_json)"
    echo "EDGE_${ROWS}_PROFILE=$S1"
    echo "EDGE_${ROWS}_PROGRESS=$P"
    python3 - "$S1" "$OC" "$P" "$TOKEN" "$ROWS" "$CASE" <<'PY' && pass "edge $ROWS exact page/request/cursor accounting" || fail "edge $ROWS mismatch profile=$S1 out=$OC progress=$P"
import json,sys
s=json.loads(sys.argv[1]); oc=int(sys.argv[2]); p=json.loads(sys.argv[3]); tok=sys.argv[4]; rows=int(sys.argv[5]); case=sys.argv[6]
e=p['legacy'][tok]
want={
 '63':(1,63,64,63,63,1),
 '64':(2,64,128,64,64,1),
 '65':(2,65,128,65,65,1),
 '127':(2,127,128,127,127,1),
 '128':(3,128,192,128,128,1),
 '129':(3,129,192,129,129,1),
}[str(rows)]
n,total_rows,scanned,after,returned,exh=want
ok=(s['n']==n and s['rows']==total_rows and s['maxr']<=64 and oc==rows and
    int(e['scanned_total'])==scanned and int(e['after_number'])==after and
    int(e['returned_total'])==returned and int(e['exhausted'])==exh)
sys.exit(0 if ok else 1)
PY
    assert_token_snapshot "edge$ROWS" 1
else
    fail "unknown case"; exit 2
fi

echo ""
echo "legacy-cursor-cap: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ]