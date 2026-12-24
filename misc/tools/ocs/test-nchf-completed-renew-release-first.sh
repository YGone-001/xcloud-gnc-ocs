#!/bin/bash
# test-nchf-completed-renew-release-first.sh — real isolated SMF/UPF/CHF
# Release-first qualification for a residual completed-renewal admission token.
#
# Cases:
#   a03-control       candidate Core SMF/UPF + fixed OCS, no fault: real 924
#                     Update, real 56 tail, normal Release 204, final 980/0/99020.
#   a03-release-first candidate crash after-archive -> old OCS completes the
#                     real SMF Update retry -> candidate restored -> real SMF
#                     sends only Release (no Update replay); first Release 204
#                     with real tail 56 and final 980/0/99020.
#   a02-baseline      same residual chain restored on baseline 4d0d140 OCS; the
#                     real SMF Release gets HTTP 503 SESSION_HAS_OUTSTANDING_GRANT
#                     and funds/token remain blocked (no false 204).
set -u

if [ "${RF_INNER:-0}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    FAILED=0
    run_case(){
        local name="$1" dir="$2" out
        out="${TMPDIR:-/tmp}/nchf-rf-$name.out"
        echo "::group::release-first $name"
        env RF_INNER=1 RF_CASE="$name" TC_WORKDIR="$dir" \
            unshare -n bash "$HERE/$(basename "$0")" > "$out" 2>&1
        local rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'release-first:.*passed=' "$out" &&
           ! grep -q 'release-first:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    }
    TMPBASE="${TMPDIR:-/tmp}"
    run_case a03-control "$(mktemp -d "$TMPBASE/ocs-isolated-nchf-rf-control-XXXXXX")"
    for i in 1 2 3; do
        run_case "a03-release-first-$i" "$(mktemp -d "$TMPBASE/ocs-isolated-nchf-rf-$i-XXXXXX")"
    done
    run_case a02-baseline "$(mktemp -d "$TMPBASE/ocs-isolated-nchf-rf-a02-XXXXXX")"
    echo ""
    echo "release-first: cases=5 failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

CASE="${RF_CASE:-a03-release-first}"
if [ "$CASE" = "a03-release-first-1" ] || [ "$CASE" = "a03-release-first-2" ] ||
   [ "$CASE" = "a03-release-first-3" ]; then
    KIND=a03-release-first
else
    KIND="$CASE"
fi

ROOT="${TC_CORE_ROOT:-/usr/local/src/xcloud-5gs}"
OCS_ROOT="${TC_OCS_ROOT:-/usr/local/src/xcloud-gnc-ocs}"
W="${TC_WORKDIR:-/tmp/ocs-isolated-nchf-rf-$CASE-$$}"
MDB_PORT="${TC_MDB_PORT:-27218}"
IMSI=999700000021309
OCS_URI="mongodb://127.0.0.1:$MDB_PORT/ocs_nchf_e2e"
PLAN_QUOTA="${PLAN_QUOTA:-1000}"
INITIAL_GRANT="${INITIAL_GRANT:-1000}"
BALANCE="${BALANCE:-100000}"
NCHF_RETRIES="${NCHF_RETRIES:-2}"
SMF_BIN="${TC_SMF_BIN:-$ROOT/build/src/smf/smfd}"
UPF_BIN="${TC_UPF_BIN:-$ROOT/build/src/upf/upfd}"
FIXTURE_BIN="${TC_FIXTURE_BIN:-$ROOT/build/tests/vonr/quota-fixture}"
CAND_BIN="${TC_OCS_BIN:-$OCS_ROOT/install-isolated/bin/ocsd}"
OLD_BIN="${TC_OCS_OLD_BIN:-$OCS_ROOT/install/bin/ocsd}"
BASE_BIN="${TC_OCS_BASELINE_BIN:-/tmp/xcloud-ocs-baseline/install-isolated/bin/ocsd}"

PASS=0
FAIL=0
EXIT_RC=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=release-first::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
haslog(){ if grep -aq -- "$1" "$2" 2>/dev/null; then pass "$3"; else fail "$3"; fi; }
countlog(){ local n; n=$(grep -ac -- "$1" "$2" 2>/dev/null) || true; echo "${n:-0}"; }

mkdir -p "$W/journal" "$W/mongo"

cleanup(){
    local p
    for p in $(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null); do
        kill -TERM "$p" 2>/dev/null
    done
    for p in $(pgrep -f -- " -c $W/vonr.yaml" 2>/dev/null); do
        kill -TERM "$p" 2>/dev/null
    done
    sleep 0.3
    for p in $(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null); do
        kill -KILL "$p" 2>/dev/null
    done
    for p in $(pgrep -f -- " -c $W/vonr.yaml" 2>/dev/null); do
        kill -KILL "$p" 2>/dev/null
    done
    mongod --dbpath "$W/mongo" --shutdown >/dev/null 2>&1 || true
}
trap cleanup EXIT

ip link set lo up
ip -6 addr add 2001:db8::4/128 dev lo 2>/dev/null || true
ip -6 addr add 2001:db8::7/128 dev lo 2>/dev/null || true
ip tuntap add name ogstun mode tun 2>/dev/null || true
ip addr add 10.45.0.1/16 dev ogstun 2>/dev/null || true
ip addr add 2001:db8:cafe::1/48 dev ogstun 2>/dev/null || true
ip link set ogstun up
iptables -A INPUT -i ogstun -p udp --dport 9999 -j DROP 2>/dev/null || true

mongod --dbpath "$W/mongo" --bind_ip 127.0.0.1 --port "$MDB_PORT" \
    --nounixsocket --logpath "$W/mongo.log" --fork >/dev/null 2>&1 || {
    echo "mongo_fail"; EXIT_RC=1; exit 1;
}

python3 - "$W" "$PLAN_QUOTA" "$INITIAL_GRANT" "$MDB_PORT" "$NCHF_RETRIES" <<'PY'
import sys
w, plan, initg, port, retries = sys.argv[1:6]
src='/usr/local/src/xcloud-5gs/build/configs/vonr.yaml'
s=open(src).read()
out=[]
for ln in s.splitlines():
    out.append(ln)
    if ln == 'smf:':
        out += ['  charging:', '    path: gy',
                '    journal_dir: %s/journal' % w,
                '    dnn_paths:', '      - internet',
                '    nchf:',
                '      scp_uri: http://127.0.0.200:7777',
                '      timeout_ms: 3000',
                '      retries: %s' % retries,
                '      initial_grant_bytes: %s' % initg,
                '      rating_group: 1001']
    if ln == 'nrf:':
        out += ['  serving:', '    - plmn_id:', '        mcc: 999',
                '        mnc: 70']
txt='\n'.join(out)+'\n'
txt=txt.replace('mongodb://localhost/xcloud','mongodb://127.0.0.1:%s/xcloud' % port)
txt=txt.replace('mongodb://127.0.0.1:27017/xcloud','mongodb://127.0.0.1:%s/xcloud' % port)
open(w + '/vonr.yaml','w').write(txt)
PY

openssl req -x509 -newkey rsa:2048 -nodes -keyout "$W/ocs.key" -out "$W/ocs.crt" \
    -days 1 -subj "/CN=ocs-e2e.localdomain" >/dev/null 2>&1
cp "$W/ocs.crt" "$W/ca.crt"
cat > "$W/ocs.conf" <<EOF
Identity = "ocs-e2e.localdomain";
Realm = "localdomain";
Port = 5001;
SecPort = 0;
No_SCTP;
NoRelay;
ListenOn = "127.0.0.1";
TLS_Cred = "$W/ocs.crt", "$W/ocs.key";
TLS_CA = "$W/ca.crt";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_rfc5777.fdx";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_mip6i.fdx";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_nasreq.fdx";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_nas_mipv6.fdx";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_dcca.fdx";
LoadExtension = "$OCS_ROOT/install-isolated/lib/x86_64-linux-gnu/freeDiameter/dict_dcca_3gpp.fdx";
EOF
cat > "$W/ocs.yaml" <<EOF
db_uri: mongodb://127.0.0.1:$MDB_PORT/ocs_nchf_e2e
logger:
  file:
    path: $W/ocs.log
  level: info
global:
  max:
    ue: 64
ocs:
  freeDiameter: $W/ocs.conf
  chf:
    enabled: true
    max_request_bytes: 65536
    max_services: 8
    consumer_allowlist: []
    sbi:
      server:
        - address: 127.0.0.1
          port: 7777
          scheme: http
    nrf:
      enabled: true
      mode: scp
      uri: http://127.0.0.10:7777
      scp:
        uri: http://127.0.0.200:7777
      heartbeat: 2
      retry_interval: 1
      api_version: v1
      fqdn: localhost
      plmn_mcc: "999"
      plmn_mnc: "70"
  metrics:
    server:
      - address: 127.0.0.1
        port: 9091
EOF

cat > "$W/journal_helper.py" <<'PY'
import hashlib, json, struct, sys, os

def load(path):
    if not os.path.exists(path):
        return []
    d = open(path, 'rb').read()
    off = 0
    latest = {}
    while off + 32 <= len(d):
        if d[off:off+4] != b'SMFJ':
            break
        ln = struct.unpack('>I', d[off+8:off+12])[0]
        if off + 32 + ln > len(d):
            break
        try:
            o = json.loads(d[off+32:off+32+ln])
        except Exception:
            break
        off += 32 + ln
        if isinstance(o, dict) and o.get('op_id'):
            latest[o['op_id']] = o
    return sorted(latest.values(), key=lambda x: (x.get('created_at', 0), x.get('op_id', '')))

def fmt(v):
    if isinstance(v, bool): return 'true' if v else 'false'
    if v is None: return ''
    if isinstance(v, (dict, list)): return json.dumps(v, sort_keys=True)
    return str(v)

path = sys.argv[1]; cmd = sys.argv[2]
if cmd == 'ops':
    out=[]
    for o in load(path):
        r={k:o.get(k) for k in o if k!='request_body'}
        b=o.get('request_body','')
        r['body_sha256']=hashlib.sha256(b.encode()).hexdigest() if b else ''
        r['body_len']=len(b)
        out.append(r)
    print(json.dumps(out, sort_keys=True)); raise SystemExit(0)
if cmd == 'field':
    typ=int(sys.argv[3]); seq=sys.argv[4]; key=sys.argv[5]
    arr=[o for o in load(path) if int(o.get('op_type',0))==typ and
         (seq=='*' or int(o.get('seq',-1))==int(seq))]
    if not arr: print('MISSING'); raise SystemExit(0)
    o=arr[-1]
    if key=='body_sha256':
        b=o.get('request_body','')
        print(hashlib.sha256(b.encode()).hexdigest() if b else '')
    elif key=='body_len': print(len(o.get('request_body','')))
    else: print(fmt(o.get(key)))
    raise SystemExit(0)
if cmd == 'count':
    typ=int(sys.argv[3])
    print(len([o for o in load(path) if int(o.get('op_type',0))==typ]))
    raise SystemExit(0)
if cmd == 'states':
    for o in load(path):
        if int(o.get('op_type',0)) in (1,2,3,4,5):
            print('JOP type=%s seq=%s state=%s http=%s rc=%s used=%s ul=%s dl=%s granted=%s note=%s rec_stage=%s rec_class=%s pfcp=%s' % (
                o.get('op_type'),o.get('seq'),o.get('state'),o.get('http_status'),
                o.get('result_code'),o.get('used'),o.get('ul_octets'),o.get('dl_octets'),
                o.get('granted'),o.get('outcome_note'),o.get('recovery_stage'),
                o.get('recovery_class'),o.get('pfcp_applied')))
    raise SystemExit(0)
PY
jget(){ python3 "$W/journal_helper.py" "$W/journal/charging.journal" field "$1" "$2" "$3"; }

export LD_LIBRARY_PATH=$(python3 -c "import json;d=json.load(open('$ROOT/build/meson-info/intro-tests.json'));print(d[4]['env']['LD_LIBRARY_PATH'])")
export NCHF_EXTERNAL_NFS=1
export QFX_UL_COUNT=35 QFX_UL_SIZE=28 QFX_UL_INTERVAL_MS=30 QFX_DRAIN_MS=100

NF_PIDS=""
wait_log_increase(){
    local f="$1" pat="$2" base="$3" max="${4:-200}" i
    for i in $(seq 1 "$max"); do
        [ "$(countlog "$pat" "$f")" -gt "$base" ] && return 0
        sleep 0.05
    done
    return 1
}
start_nf(){
    local name="$1"
    setsid "$ROOT/build/src/$name/${name}d" -c "$W/vonr.yaml" -e info \
        </dev/null >>"$W/$name.log" 2>&1 &
    NF_PIDS="$NF_PIDS $!"
}
proc_identity(){ # tag pid
    local tag="$1" pid="$2" st exe sha
    st="$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null || true)"
    exe="$(readlink -f "/proc/$pid/exe" 2>/dev/null || true)"
    sha="$(sha256sum "/proc/$pid/exe" 2>/dev/null | awk '{print $1}')"
    echo "PROC tag=$tag pid=$pid start=$st exe=$exe exe_sha=$sha"
}
start_upf(){
    local pre
    pre=$(countlog 'PFCP local recovery timestamp' "$W/upf.log")
    setsid "$UPF_BIN" -c "$W/vonr.yaml" -e info </dev/null >>"$W/upf.log" 2>&1 &
    UPF_PID=$!
    wait_log_increase "$W/upf.log" 'PFCP local recovery timestamp' "$pre" 100 || return 1
    UPF_START="$(awk '{print $22}' "/proc/$UPF_PID/stat" 2>/dev/null || true)"
    UPF_REC="$(grep -aoE 'PFCP local recovery timestamp \[[0-9]+\]' "$W/upf.log" | tail -1)"
    proc_identity upf "$UPF_PID"
    echo "UPF_RECOVERY $UPF_REC"
    return 0
}
start_smf(){
    local pre
    pre=$(countlog 'PFCP associated' "$W/smf.log")
    setsid "$SMF_BIN" -c "$W/vonr.yaml" -e info </dev/null >>"$W/smf.log" 2>&1 &
    SMF_PID=$!
    wait_log_increase "$W/smf.log" 'PFCP associated' "$pre" 200 || return 1
    SMF_START="$(awk '{print $22}' "/proc/$SMF_PID/stat" 2>/dev/null || true)"
    proc_identity smf "$SMF_PID"
    return 0
}
seed_ocs_db(){
    mongosh "$OCS_URI" --quiet --eval "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_charging_operations.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'rf_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000', status:'active', plan_id:'rf_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI', data_total:NumberLong('$BALANCE'), data_used:NumberLong('0'), data_reserved:NumberLong('0'), data_available:NumberLong('$BALANCE'), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'rf_plan', quota_per_grant:NumberLong('$PLAN_QUOTA'), validity_time:NumberInt(300), rules:[{rule_id:'r1', apn:'internet', rating_group:NumberInt(1001), unit:'octets', quota_per_grant:NumberLong('$PLAN_QUOTA'), validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}
boot_stack(){
    start_nf nrf; sleep 0.5
    start_nf scp; sleep 0.5
    start_upf || { fail "UPF start"; return 1; }
    start_smf || { fail "SMF start"; return 1; }
    start_nf amf; start_nf ausf; start_nf udm; start_nf pcf
    start_nf nssf; start_nf bsf; start_nf udr
    sleep 2
    seed_ocs_db
    return 0
}

OCS_PID=""
wait_ocs_ready(){
    local i
    for i in $(seq 1 300); do
        if curl -sf -m 1 http://127.0.0.1:9091/chf-info >/dev/null 2>&1; then
            return 0
        fi
        kill -0 "$OCS_PID" 2>/dev/null || return 1
        sleep 0.01
    done
    return 1
}
start_ocs(){ # tag bin [env...]
    local tag="$1" bin="$2"; shift 2
    local log="$W/ocsd-$tag.out"
    ( cd "$(dirname "$bin")" && exec setsid env -u OCS_TEST_FAULT_POINT \
          -u OCS_TEST_FAULT_ACTION -u OCS_TEST_FAULT_SKIP \
          -u OCS_TEST_FAULT_MARKER -u OCS_TEST_FAULT_RELEASE \
          -u OCS_TEST_FAULT_TIMEOUT -u OCS_TEST_FAULT_REPEAT \
          "$@" "$bin" -c "$W/ocs.yaml" </dev/null >>"$log" 2>&1 ) &
    OCS_PID=$!
    wait_ocs_ready || return 1
    proc_identity "$tag" "$OCS_PID"
    return 0
}
stop_ocs(){
    local p i
    for p in $(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null); do
        kill -TERM "$p" 2>/dev/null
    done
    for i in $(seq 1 100); do
        [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] && return 0
        sleep 0.01
    done
    for p in $(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null); do
        kill -KILL "$p" 2>/dev/null
    done
    for i in $(seq 1 100); do
        [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] && return 0
        sleep 0.01
    done
    return 1
}
wait_file(){ local f="$1" pat="${2:-}" n="${3:-800}" i; for i in $(seq 1 "$n"); do [ -s "$f" ] && { [ -z "$pat" ] || grep -aq -- "$pat" "$f"; } && return 0; sleep 0.01; done; return 1; }
wait_jget(){ local typ="$1" seq="$2" field="$3" exp="$4" max="${5:-1000}" i; for i in $(seq 1 "$max"); do [ "$(jget "$typ" "$seq" "$field")" = "$exp" ] && return 0; sleep 0.01; done; return 1; }

start_fixture(){
    export QFX_POST_READY_FILE="$W/post.ready"
    export QFX_POST_RELEASE_FILE="$W/post.release"
    export QFX_POST_WAIT_MS=60000
    : > "$W/fixture.log"
    timeout 70 "$FIXTURE_BIN" -c "$W/vonr.yaml" > "$W/fixture.log" 2>&1 &
    FIXTURE_PID=$!
}

snap(){
    local tag="$1"
    mongosh "$OCS_URI" --quiet --eval '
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
          admission_keys:keys(x.admissions)};}),
      reservations:rs.map(function(x){return {id:String(x._id),
          session_id:x.session_id,state:x.state,
          grant:x.grant_cc_request_type,num:Number(x.grant_cc_request_number),
          reserved:num(x.reserved_octets),granted:num(x.granted_octets),
          carried:num(x.carried_octets),used:num(x.used_octets),
          released:num(x.released_octets),settle_state:x.settle_state||"",
          settle_protocol:Number(x.settle_protocol||0),
          settle_op:x.settle_operation_id||"",
          settle_fp:x.settle_usage_fingerprint||"",
          renew_op:x.renew_operation_id||"",
          renew_fp:x.renew_usage_fingerprint||"",
          renew_target:x.renew_target_reservation_id||"",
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
      usage:us.map(function(x){return {type:x.cc_request_type,
          num:Number(x.cc_request_number),total:num(x.total_octets),
          granted:num(x.granted_octets),result_code:Number(x.result_code||0)};}),
      archive:ars.map(function(x){return {id:String(x._id),
          session_id:x.session_id||"",service_key:x.service_key||"",
          kind:x.kind||"",terminal_state:x.terminal_state||"",
          used:num(x.used_octets),debit:num(x.debit_octets),
          released:num(x.released_octets),fence:num(x.fence)};})
    }));
    ' > "$W/snap-$tag.json" 2>/dev/null
}
sval(){ python3 - "$W/snap-$1.json" "$2" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); cur=d
for tok in sys.argv[2].split('.'):
    if '[' in tok:
        k,i=tok[:-1].split('['); cur=cur[k][int(i)]
    elif tok=='length' and isinstance(cur,list): cur=len(cur)
    elif isinstance(cur,list): cur=[x[tok] for x in cur]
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
token_of(){ # snap tag
    local sid svc op fp
    sid="$(sval "$1" sessions[0].session_id)"
    svc="$(python3 - "$W/snap-$1.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['service_key'])
PY
)"
    op="$(python3 - "$W/snap-$1.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['settle_op'])
PY
)"
    fp="$(python3 - "$W/snap-$1.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); src=[r for r in d['reservations'] if r['settle_state']=='settled'][0]
print(src['settle_fp'])
PY
)"
    admit_id "$sid" "$svc" "$op" "$fp"
}

echo "== release-first case=$CASE kind=$KIND =="
echo "config_ocs_sha256=$(sha256sum "$W/ocs.yaml" | awk '{print $1}')"
echo "config_vonr_sha256=$(sha256sum "$W/vonr.yaml" | awk '{print $1}')"
echo "smfd_sha256=$(sha256sum "$SMF_BIN" | awk '{print $1}')"
echo "upfd_sha256=$(sha256sum "$UPF_BIN" | awk '{print $1}')"
echo "candidate_ocs_sha256=$(sha256sum "$CAND_BIN" | awk '{print $1}')"
echo "old_ocs_sha256=$(sha256sum "$OLD_BIN" | awk '{print $1}')"
[ -x "$BASE_BIN" ] && echo "baseline_ocs_sha256=$(sha256sum "$BASE_BIN" | awk '{print $1}')"

boot_stack || { EXIT_RC=1; exit 1; }

if [ "$KIND" = "a03-control" ]; then
    start_ocs candidate "$CAND_BIN" || { fail "control candidate start"; EXIT_RC=1; exit 1; }
    start_fixture
    wait_jget 2 1 state 5 1200 || fail "control Update did not complete"
    wait_jget 2 1 pfcp_applied true 300 || fail "control Update not PFCP applied"
    wait_file "$W/post.ready" "" 800 || fail "control post.ready missing"
    snap control-pre
    eq "$(sval control-pre bal.used)" "924" "control pre-Release used 924"
    eq "$(sval control-pre bal.reserved)" "1000" "control pre-Release reserved 1000"
    eq "$(sval control-pre bal.available)" "98076" "control pre-Release available 98076"
    eq "$(sval control-pre sessions[0].admission_count)" "0" "control no residual admission"
    eq "$(sval control-pre usage_count)" "1" "control one Update Usage"
    touch "$W/post.release"
    wait "$FIXTURE_PID"; FRC=$?
    eq "$FRC" "0" "control fixture exit 0"
    wait_jget 3 2 state 5 1200 || fail "control Release did not complete"
    eq "$(jget 3 2 http_status)" "204" "control Release HTTP 204"
    eq "$(jget 3 2 used)" "56" "control real tail 56"
    snap control-final
    eq "$(sval control-final bal.used)" "980" "control final used 980"
    eq "$(sval control-final bal.reserved)" "0" "control final reserved 0"
    eq "$(sval control-final bal.available)" "99020" "control final available 99020"
    eq "$(sval control-final usage_count)" "2" "control two Usage rows"
    eq "$(sval control-final usage_sum)" "980" "control Usage sum 980"
    eq "$(sval control-final sessions[0].state)" "closed" "control session closed"
    eq "$(sval control-final sessions[0].admission_count)" "0" "control final zero admission"
    eq "$(sval control-final reservations.state)" '["settled","settled"]' \
        "control both reservations settled"
    eq "$(countlog 'Nchf Update' "$W/smf.log")" "1" "control SMF applied one Update"
    eq "$(countlog 'Release terminal committed' "$W/smf.log")" "1" "control SMF committed one Release"
    grep -aq 'unresolved' "$W/smf.log" && fail "control SMF unresolved accounting" ||
        pass "control no unresolved SMF accounting"
    echo ""
    echo "release-first: case=$CASE passed=$PASS failed=$FAIL"
    [ "$FAIL" = "0" ]
    exit $?
fi

if [ "$KIND" = "a03-release-first" ] || [ "$KIND" = "a02-baseline" ]; then
    [ "$KIND" = "a03-release-first" ] && RESTORE_BIN="$CAND_BIN" RESTORE_TAG=candidate ||
        RESTORE_BIN="$BASE_BIN" RESTORE_TAG=baseline
    [ -x "$RESTORE_BIN" ] || { fail "restore binary missing $RESTORE_BIN"; EXIT_RC=1; exit 1; }
    start_ocs crash "$CAND_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$W/fault.marker" \
        || { fail "initial OCS crash start failed"; EXIT_RC=1; exit 1; }
    start_fixture
    wait_file "$W/fault.marker" "point=after-archive" 1500 ||
        fail "$CASE after-archive marker not reached"
    echo "FAULT_MARKER $(cat "$W/fault.marker" 2>/dev/null | tr '\n' ' ')"
    local_i=0
    for local_i in $(seq 1 400); do
        [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] && break
        sleep 0.005
    done
    [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] &&
        pass "$CASE candidate exited at after-archive" ||
        fail "$CASE faulted candidate still alive"
    snap crash
    eq "$(sval crash bal.used)" "924" "$CASE crash used 924"
    eq "$(sval crash bal.reserved)" "1000" "$CASE crash reserved 1000"
    eq "$(sval crash bal.available)" "98076" "$CASE crash available 98076"
    eq "$(sval crash sessions[0].admission_count)" "1" "$CASE crash exact token present"
    TOKEN_CRASH="$(token_of crash)"
    eq "$(sval crash sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
        "$CASE crash token equals canonical admission"
    start_ocs old "$OLD_BIN" || { fail "$CASE old OCS start failed"; EXIT_RC=1; exit 1; }
    wait_jget 2 1 state 5 1500 || fail "$CASE SMF Update did not complete through old OCS"
    wait_jget 2 1 pfcp_applied true 300 || fail "$CASE Update PFCP not applied"
    wait_file "$W/post.ready" "" 800 || fail "$CASE post.ready missing after Update"
    eq "$(jget 2 1 http_status)" "200" "$CASE old OCS Update HTTP 200"
    eq "$(jget 2 1 result_code)" "2001" "$CASE old OCS Update 2001"
    eq "$(jget 2 1 granted)" "1000" "$CASE old OCS Update grant 1000"
    eq "$(jget 2 1 used)" "924" "$CASE old OCS Update used 924"
    snap old-complete
    eq "$(sval old-complete sessions[0].admission_count)" "1" "$CASE old keeps exact residual token"
    eq "$(sval old-complete sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
        "$CASE old token canonical identity unchanged"
    eq "$(sval old-complete outcomes.length)" "2" "$CASE old has only Create+Update outcomes"
    eq "$(sval old-complete outcomes[1].state)" "1" "$CASE old Update outcome complete"
    eq "$(sval old-complete outcomes[1].cca)" "2001" "$CASE old Update outcome 2001"
    eq "$(sval old-complete usage_count)" "1" "$CASE old one Usage row"
    eq "$(sval old-complete usage_sum)" "924" "$CASE old Usage sum 924"
    eq "$(sval old-complete bal.used)" "924" "$CASE old ledger used 924"
    eq "$(sval old-complete bal.reserved)" "1000" "$CASE old ledger reserved 1000"
    eq "$(sval old-complete bal.available)" "98076" "$CASE old ledger available 98076"
    stop_ocs || fail "$CASE old OCS stop failed"
    start_ocs "$RESTORE_TAG" "$RESTORE_BIN" || { fail "$CASE restore OCS start failed"; EXIT_RC=1; exit 1; }
    UPF_NOW="$(pgrep -f -- "upfd -c $W/vonr.yaml" | head -1)"
    SMF_NOW="$(pgrep -f -- "smfd -c $W/vonr.yaml" | head -1)"
    UPF_REC_NOW="$(grep -aoE 'PFCP local recovery timestamp \[[0-9]+\]' "$W/upf.log" | tail -1)"
    eq "$UPF_NOW" "$UPF_PID" "$CASE UPF PID unchanged across OCS switch"
    eq "$(awk '{print $22}' "/proc/$UPF_NOW/stat" 2>/dev/null || true)" "$UPF_START"         "$CASE UPF start time unchanged across OCS switch"
    eq "$UPF_REC_NOW" "$UPF_REC" "$CASE UPF recovery generation unchanged"
    eq "$SMF_NOW" "$SMF_PID" "$CASE SMF PID unchanged across OCS switch"
    eq "$(awk '{print $22}' "/proc/$SMF_NOW/stat" 2>/dev/null || true)" "$SMF_START"         "$CASE SMF start time unchanged across OCS switch"
    snap pre-release
    eq "$(sval pre-release sessions[0].admission_count)" "1" "$CASE restore sees residual token"
    eq "$(sval pre-release sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
        "$CASE restore token canonical identity unchanged"
    SMF_MARK=$(wc -l < "$W/smf.log")
    sleep 0.3
    tail -n +$((SMF_MARK + 1)) "$W/smf.log" > "$W/smf-after-restore.log"
    grep -aqE '\[nchf\] Update queued|\[Nchf Update\]' "$W/smf-after-restore.log" &&
        fail "$CASE SMF replayed Update after restore before Release" ||
        pass "$CASE SMF sent no Update replay after restore"
    touch "$W/post.release"
    if [ "$KIND" = "a03-release-first" ]; then
        wait "$FIXTURE_PID"; FRC=$?
        eq "$FRC" "0" "$CASE fixture exit 0"
        wait_jget 3 2 state 5 1500 || fail "$CASE Release did not complete"
        eq "$(jget 3 2 http_status)" "204" "$CASE Release HTTP 204"
        eq "$(jget 3 2 used)" "56" "$CASE real UPF tail 56"
        snap final
        eq "$(sval final bal.used)" "980" "$CASE final used 980"
        eq "$(sval final bal.reserved)" "0" "$CASE final reserved 0"
        eq "$(sval final bal.available)" "99020" "$CASE final available 99020"
        eq "$(sval final usage_count)" "2" "$CASE two Usage rows"
        eq "$(sval final usage_sum)" "980" "$CASE Usage sum 980"
        eq "$(sval final sessions[0].state)" "closed" "$CASE final session closed"
        eq "$(sval final sessions[0].admission_count)" "0" "$CASE final zero admission"
        eq "$(sval final sessions[0].admission_keys)" "[]" "$CASE final no admission key"
        eq "$(sval final bal.fence_keys)" "[]" "$CASE final no hot fence"
        eq "$(sval final bal.receipt_keys)" "[]" "$CASE final no hot receipt"
        eq "$(sval final reservations.state)" '["settled","settled"]' \
            "$CASE both reservations settled"
        eq "$(sval final reservations.length)" "2" "$CASE two reservation rows"
        eq "$(sval final outcomes.length)" "3" "$CASE Create/Update/Release outcomes"
        eq "$(sval final outcomes[1].state)" "1" "$CASE original Update remains COMPLETE"
        eq "$(sval final outcomes[1].cca)" "2001" "$CASE original Update remains 2001"
        eq "$(sval final outcomes[2].state)" "1" "$CASE Release outcome COMPLETE"
        eq "$(sval final outcomes[2].cca)" "2001" "$CASE Release outcome 2001"
        eq "$(countlog 'Nchf Update' "$W/smf.log")" "1" "$CASE SMF applied Update once"
        eq "$(countlog 'Release terminal committed' "$W/smf.log")" "1" \
            "$CASE SMF committed Release once"
        grep -aq 'completed renew recovery: proof-verified' "$W/ocsd-$RESTORE_TAG.out" &&
            pass "$CASE candidate logged proof-verified" ||
            fail "$CASE proof-verified log missing"
        grep -aq 'completed renew recovery: retired' "$W/ocsd-$RESTORE_TAG.out" &&
            pass "$CASE candidate logged exact retirement" ||
            fail "$CASE retirement log missing"
        grep -aqE 'completed renew recovery: (pending/mismatch|other-owner/missing-proof)' \
            "$W/ocsd-$RESTORE_TAG.out" &&
            fail "$CASE unexpected recovery mismatch log" ||
            pass "$CASE no recovery mismatch in candidate log"
    else
        # Baseline must refuse the real first Release with 503 and change nothing.
        for i in $(seq 1 600); do
            grep -aq 'RELEASE refused:.*cause=SESSION_HAS_OUTSTANDING_GRANT' \
                "$W/ocsd-baseline.out" 2>/dev/null && break
            sleep 0.01
        done
        grep -aq 'RELEASE refused:.*cause=SESSION_HAS_OUTSTANDING_GRANT' \
            "$W/ocsd-baseline.out" &&
            pass "$CASE baseline refused real Release with exact cause" ||
            fail "$CASE baseline Release refusal log missing"
        sleep 2.2
        snap baseline-blocked
        eq "$(sval baseline-blocked bal.used)" "924" "$CASE baseline blocked used 924"
        eq "$(sval baseline-blocked bal.reserved)" "1000" "$CASE baseline blocked reserved 1000"
        eq "$(sval baseline-blocked bal.available)" "98076" "$CASE baseline blocked available 98076"
        eq "$(sval baseline-blocked usage_count)" "1" "$CASE baseline blocked no Release Usage"
        eq "$(sval baseline-blocked outcomes.length)" "2" "$CASE baseline blocked no Release outcome"
        eq "$(sval baseline-blocked sessions[0].state)" "active" "$CASE baseline session stays active"
        eq "$(sval baseline-blocked sessions[0].admission_count)" "1" "$CASE baseline token remains"
        eq "$(sval baseline-blocked sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
            "$CASE baseline token canonical identity remains"
        [ "$(countlog 'Release HTTP 503' "$W/smf.log")" -ge 1 ] &&
            pass "$CASE SMF observed HTTP 503 for Release" ||
            fail "$CASE SMF log missing Release HTTP 503"
        [ "$(countlog 'Release terminal committed' "$W/smf.log")" = "0" ] &&
            pass "$CASE SMF did not commit Release on baseline 503" ||
            fail "$CASE SMF falsely committed Release"
        kill "$FIXTURE_PID" 2>/dev/null || true
        sleep 0.2
        kill -9 "$FIXTURE_PID" 2>/dev/null || true
    fi
else
    fail "unknown case $CASE"
    EXIT_RC=1
fi

echo ""
echo "release-first: case=$CASE passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || EXIT_RC=1
exit "$EXIT_RC"
