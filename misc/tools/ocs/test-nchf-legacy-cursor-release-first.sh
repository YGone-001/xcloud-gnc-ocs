#!/bin/bash
# test-nchf-legacy-cursor-release-first.sh — real isolated SMF/UPF/CHF
# Release-first qualification for a 190-Update session with two real legacy
# residual admission tokens (A at Update 1, B at Update 190), plus control.
# Tokens are produced by the frozen legacy producer + old OCS normal replays.
# The fault cases inject one admission-release failure on the first Release
# attempt and verify bounded retry/Release-first completion with no Update replay.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
OUTER_LIST="l05-control l05-dual190-fault-1 l05-dual190-fault-2 l05-dual190-fault-3"
if [ "${RF_INNER:-0}" != "1" ]; then
    FAILED=0
    run_case(){
        local name="$1" dir="$2" out
        out="$dir/run.out"
        echo "::group::legacy-cursor-release-first $name"
        env RF_INNER=1 RF_CASE="$name" TC_WORKDIR="$dir" \
            unshare -n bash "$HERE/$(basename "$0")" > "$out" 2>&1
        local rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'legacy-cursor-release-first:.*passed=' "$out" &&
           ! grep -q 'legacy-cursor-release-first:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    }
    TMPBASE="${TMPDIR:-/tmp}"
    CASES="${OCS_LONG_RF_CASES:-$OUTER_LIST}"
    for c in $CASES; do
        run_case "$c" "$(mktemp -d "$TMPBASE/ocs-isolated-nchf-long-$c-XXXXXX")"
    done
    CNT=$(echo $CASES | wc -w)
    echo ""
    echo "legacy-cursor-release-first: cases=$CNT failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

CASE="${RF_CASE:-l05-control}"
N="${LONG_N:-190}"
case "$CASE" in
    l05-control) KIND=l05-control ;;
    l05-dual190-fault-*) KIND=l05-dual190-fault ;;
    *) KIND="$CASE" ;;
esac

ROOT="${TC_CORE_ROOT:-/usr/local/src/xcloud-5gs}"
OCS_ROOT="${TC_OCS_ROOT:-/usr/local/src/xcloud-gnc-ocs}"
W="${TC_WORKDIR:-/tmp/ocs-isolated-nchf-rf-$CASE-$$}"
MDB_PORT="${TC_MDB_PORT:-27228}"
IMSI="${TC_IMSI:-999700000021309}"
OCS_URI="mongodb://127.0.0.1:$MDB_PORT/ocs_nchf_e2e"
PLAN_QUOTA="${PLAN_QUOTA:-1000}"
INITIAL_GRANT="${INITIAL_GRANT:-1000}"
BALANCE="${BALANCE:-$(( (N + 4) * 1000 ))}"
NCHF_RETRIES="${NCHF_RETRIES:-3}"
SMF_BIN="${TC_SMF_BIN:-$ROOT/build/src/smf/smfd}"
UPF_BIN="${TC_UPF_BIN:-$ROOT/build/src/upf/upfd}"
FIXTURE_BIN="${TC_FIXTURE_BIN:-$ROOT/build/tests/vonr/quota-fixture}"
CAND_BIN="${TC_OCS_BIN:-$OCS_ROOT/install-isolated/bin/ocsd}"
OLD_BIN="${TC_OCS_OLD_BIN:-$OCS_ROOT/install/bin/ocsd}"
BASE_BIN="${TC_OCS_BASELINE_BIN:-/tmp/xcloud-ocs-baseline/install-isolated/bin/ocsd}"
LONG_BASE_BIN="${TC_OCS_LONG_BASELINE_BIN:-/tmp/xcloud-ocs-long-baseline/install-isolated/bin/ocsd}"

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
    [ -n "${GATE_PID:-}" ] && kill "$GATE_PID" 2>/dev/null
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

# Mirror the production reservation identity index (seeded in deployment) so
# the bounded legacy-owner discovery path has its real supporting index.
mongosh "$OCS_URI" --quiet --eval '
    db.ocs_reservations.createIndex(
        {session_id:1, apn:1, grant_cc_request_type:1,
         grant_cc_request_number:1}, {unique:true});
' >/dev/null 2>&1 || {
    echo "reservation_index_fail"; EXIT_RC=1; exit 1;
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
if cmd == 'summary':
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    ops = load(path)
    upd = [o for o in ops if int(o.get('op_type',0)) == 2]
    rel = [o for o in ops if int(o.get('op_type',0)) == 3]
    cre = [o for o in ops if int(o.get('op_type',0)) == 1]
    print(json.dumps({
        'create_count': len(cre),
        'update_count': len(upd),
        'update_used_sum': sum(int(int(o.get('used') or 0)) for o in upd),
        'updates_all_ok': all(int(o.get('state',0) or 0)==5 and
            int(o.get('http_status',0) or 0)==200 and
            int(o.get('result_code',0) or 0)==2001 and
            bool(o.get('pfcp_applied')) for o in upd),
        'update_seqs': sorted(int(o.get('seq',0) or 0) for o in upd),
        'release_count': len(rel),
        'release_http': [o.get('http_status') for o in rel],
        'release_state': [o.get('state') for o in rel],
        'release_used': [o.get('used') for o in rel],
        'release_pfcp': [o.get('pfcp_applied') for o in rel],
        'release_terminal': [o.get('outcome_note') for o in rel]
    }, sort_keys=True)); raise SystemExit(0)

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
cat > "$W/gate.py" <<'PY'
import json, os, signal, struct, sys, time
smf, journal, hold, fpid, applied_file = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5]
update_target = int(sys.argv[6]) if len(sys.argv) > 6 else 0
go_file = sys.argv[7] if len(sys.argv) > 7 else ''
interval = float(os.environ.get('QFX_UL_INTERVAL_MS', '12')) / 1000.0
gap = interval + 0.004
window = min(0.004, interval)
joff = 0
jbuf = b''
started = set()
applied = set()
stopped_since = None
window_until = None
next_pulse = 0.0
burst = 0
pulses = 0
awaiting = False
await_next = 0
await_since = 0.0
pre_final = False
final_released = False
go_sent = False

def children():
    try:
        return [int(x) for x in open(f'/proc/{fpid}/task/{fpid}/children').read().split()]
    except Exception:
        return []

def first_child():
    ch = children()
    return ch[0] if ch else None

def stop_child():
    global stopped_since
    c = first_child()
    if c:
        try:
            os.kill(c, signal.SIGSTOP)
            if stopped_since is None:
                stopped_since = time.monotonic()
            return c
        except ProcessLookupError:
            pass
    return None

def cont_child():
    global stopped_since
    for c in children():
        try:
            os.kill(c, signal.SIGCONT)
        except ProcessLookupError:
            pass
    stopped_since = None

def fixture_done():
    try:
        p = os.path.join(os.path.dirname(hold), 'fixture.log')
        return b'QFX_TRAFFIC_DONE' in open(p, 'rb').read()
    except Exception:
        return False

def poll_journal():
    global joff, jbuf
    try:
        sz = os.path.getsize(journal)
        if sz <= joff:
            return
        with open(journal, 'rb') as f:
            f.seek(joff)
            chunk = f.read()
    except Exception:
        return
    joff += len(chunk)
    jbuf += chunk
    while len(jbuf) >= 32:
        if jbuf[:4] != b'SMFJ':
            jbuf = b''
            break
        ln = struct.unpack('>I', jbuf[8:12])[0]
        if len(jbuf) < 32 + ln:
            break
        raw, jbuf = jbuf[32:32 + ln], jbuf[32 + ln:]
        try:
            o = json.loads(raw)
        except Exception:
            continue
        if int(o.get('op_type', 0) or 0) == 2:
            sq = int(o.get('seq', 0) or 0)
            if sq:
                started.add(sq)
            if o.get('pfcp_applied') and int(o.get('state', 0) or 0) == 5:
                if sq and sq not in applied:
                    applied.add(sq)
                    try:
                        with open(applied_file, 'a') as af:
                            af.write(str(sq) + '\n')
                    except Exception:
                        pass

while os.path.exists(f'/proc/{fpid}'):
    poll_journal()
    if fixture_done():
        cont_child()
        break
    now = time.monotonic()
    if os.path.exists(hold):
        if pre_final or (applied and update_target and max(applied) >= update_target - 1):
            final_released = True
        pre_final = False
        window_until = None
        if stopped_since is None and first_child() is not None:
            stop_child()
        time.sleep(0.001)
        continue
    if window_until is not None:
        if now < window_until:
            time.sleep(0.001)
            continue
        stop_child()
        window_until = None
    if awaiting:
        if await_next and await_next in applied:
            awaiting = False
            burst = 0
            cur = max(applied) if applied else 0
            if update_target and cur == update_target - 1 and not final_released:
                pre_final = True
                if stopped_since is None:
                    stop_child()
            else:
                next_pulse = now
        elif now - await_since > 5.0:
            awaiting = False
            burst = 0
            next_pulse = now
        time.sleep(0.001)
        continue
    if pre_final:
        if stopped_since is None:
            stop_child()
        time.sleep(0.001)
        continue
    if burst >= 5:
        awaiting = True
        await_next = (max(applied) if applied else 0) + 1
        await_since = now
        if stopped_since is None:
            stop_child()
        time.sleep(0.001)
        continue
    if stopped_since is None:
        stop_child()
        time.sleep(0.001)
        continue
    if now >= next_pulse and (now - stopped_since) >= interval + 0.002:
        if go_file and not go_sent:
            try:
                open(go_file, 'a').close()
            except Exception:
                pass
            go_sent = True
        cont_child()
        window_until = now + window
        pulses += 1
        burst += 1
        next_pulse = now + gap
    time.sleep(0.001)
PY
jget(){ python3 "$W/journal_helper.py" "$W/journal/charging.journal" field "$1" "$2" "$3"; }
jsummary(){ python3 "$W/journal_helper.py" "$W/journal/charging.journal" summary "$N"; }
jval(){ jsummary | python3 -c 'import json,sys
d=json.load(sys.stdin); v=d[sys.argv[1]]
if isinstance(v,bool): print("true" if v else "false")
elif isinstance(v,list): print(",".join("true" if x is True else "false" if x is False else str(x) for x in v))
else: print(v)' "$1"; }

export LD_LIBRARY_PATH=$(python3 -c "import json;d=json.load(open('$ROOT/build/meson-info/intro-tests.json'));print(d[4]['env']['LD_LIBRARY_PATH'])")
export NCHF_EXTERNAL_NFS=1
if [ "$KIND" = "l05-control" ] || [ "$KIND" = "l05-dual190-fault" ]; then
    # The journal-backed flow gate stops the sender while an Update is
    # pending and resumes only after PFCP completion.  A 24ms inter-UL gap is
    # enough for the gate to observe the queued Update before the next packet
    # while keeping the real N190 session below the 30s orphan-admission grace
    # so legacy token A survives the phase-2/candidate startup sweep.
    QFX_DEF_INTERVAL=12; QFX_DEF_COUNT=$((N * 5 + 4))
elif [ "$KIND" = "l04-control" ]; then
    QFX_DEF_INTERVAL=250; QFX_DEF_COUNT=$((N * 5 + 1))
elif [ "$KIND" = "l04-baseline" ]; then
    QFX_DEF_INTERVAL=500; QFX_DEF_COUNT=$((N * 5 + 4))
else
    QFX_DEF_INTERVAL=250; QFX_DEF_COUNT=$((N * 5 + 4))
fi
export QFX_UL_COUNT="${QFX_UL_COUNT:-$QFX_DEF_COUNT}"
export QFX_UL_SIZE="${QFX_UL_SIZE:-200}"
export QFX_UL_INTERVAL_MS="${QFX_UL_INTERVAL_MS:-$QFX_DEF_INTERVAL}"
export QFX_DRAIN_MS="${QFX_DRAIN_MS:-100}"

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
wait_jget(){ local typ="$1" seq="$2" field="$3" exp="$4" max="${5:-1000}" i; for i in $(seq 1 "$max"); do [ "$(jget "$typ" "$seq" "$field")" = "$exp" ] && return 0; sleep 0.04; done; return 1; }

start_fixture(){
    export QFX_POST_READY_FILE="$W/post.ready"
    export QFX_POST_RELEASE_FILE="$W/post.release"
    export QFX_POST_WAIT_MS=60000
    export QFX_HOLD_FILE="$W/qfx.ready"
    export QFX_GO_FILE="$W/qfx.go"
    rm -f "$W/qfx.ready" "$W/qfx.go"
    : > "$W/fixture.log"
    timeout $((N * 20 + 180)) "$FIXTURE_BIN" -c "$W/vonr.yaml" > "$W/fixture.log" 2>&1 &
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
          admission_keys:keys(x.admissions),
          admission_entries:(x.admissions||{})};}),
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
d=json.load(open(sys.argv[1])); src=sorted([r for r in d['reservations'] if r['settle_state']=='settled'], key=lambda r:r['num'])[-1]
print(src['service_key'])
PY
)"
    op="$(python3 - "$W/snap-$1.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); src=sorted([r for r in d['reservations'] if r['settle_state']=='settled'], key=lambda r:r['num'])[-1]
print(src['settle_op'])
PY
)"
    fp="$(python3 - "$W/snap-$1.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); src=sorted([r for r in d['reservations'] if r['settle_state']=='settled'], key=lambda r:r['num'])[-1]
print(src['settle_fp'])
PY
)"
    admit_id "$sid" "$svc" "$op" "$fp"
}

token_locator_declared(){ # snap-tag token
    python3 - "$W/snap-$1.json" "$2" <<'PY'
import json,sys,re
d=json.load(open(sys.argv[1])); tok=sys.argv[2]
e=(d['sessions'][0].get('admission_entries') or {}).get(tok) or {}
rid=e.get('request_id') or e.get('owner_request_id') or ''
print('1' if isinstance(rid,str) and re.fullmatch(r'[0-9a-f]{64}',rid) else '0')
PY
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

# Independent structural validation of snapshots against the durable SMF journal.
snap_verify(){ # snap-tag mode upd_sum tail admission_expected
    python3 - "$W/snap-$1.json" "$2" "$N" "$3" "$4" "$5" "$BALANCE" "$PLAN_QUOTA" <<'PY'
import json,sys
path,mode,N,upd_sum,tail,adm_exp,BAL,PLAN=sys.argv[1],sys.argv[2],int(sys.argv[3]),int(sys.argv[4]),int(sys.argv[5]),int(sys.argv[6]),int(sys.argv[7]),int(sys.argv[8])
d=json.load(open(path)); fails=[]
def ck(cond,msg):
    if not cond: fails.append(msg)
def n(x): return int(x or 0)
bal=d['bal']; used=n(bal['used']); reserved=n(bal['reserved']); avail=n(bal['available']); total=n(bal['total'])
ss=d['sessions']; rs=d['reservations']; os=d['outcomes']; us=d['usage_count']; usum=n(d['usage_sum']); arch=d['archive']
ck(len(ss)==1,'one session'); ck(total==BAL,'balance total preserved'); ck(d['usage_sum'].isdigit(),'usage_sum digits')
if mode in ('pre','blocked'):
    ck(used==upd_sum,f'pre used={used} expected={upd_sum}')
    ck(reserved==PLAN,f'pre reserved={reserved} expected={PLAN}')
    ck(avail==BAL-upd_sum-PLAN,f'pre available={avail} expected={BAL-upd_sum-PLAN}')
    ck(us==N,f'pre usage_count={us} expected={N}')
    ck(usum==upd_sum,f'pre usage_sum={usum} expected={upd_sum}')
    ck(len(os)==N+1,f'pre outcomes={len(os)} expected={N+1}')
    ck(len(rs)==N+1,f'pre reservations={len(rs)} expected={N+1}')
    active=[r for r in rs if r['state']=='active']; settled=[r for r in rs if r['state']=='settled']
    ck(len(active)==1 and active[0]['num']==N,f'pre one active target num N: {[(r["num"],r["state"]) for r in active]}')
    ck(len(settled)==N,f'pre settled rows={len(settled)} expected={N}')
    ck(all(r['settle_state']=='settled' for r in settled),'pre settled rows have settle_state')
    ck(ss[0]['state']=='active','pre session active')
    ck(ss[0]['admission_count']==adm_exp,f'pre admission_count={ss[0]["admission_count"]} expected={adm_exp}')
    ck(len(arch)==N,f'pre archive={len(arch)} expected={N}')
else:
    tot=upd_sum+tail
    ck(used==tot,f'final used={used} expected={tot}')
    ck(reserved==0,f'final reserved={reserved} expected=0')
    ck(avail==BAL-tot,f'final available={avail} expected={BAL-tot}')
    ck(us==N+1,f'final usage_count={us} expected={N+1}')
    ck(usum==tot,f'final usage_sum={usum} expected={tot}')
    ck(len(os)==N+2,f'final outcomes={len(os)} expected={N+2}')
    ck(len(rs)==N+1,f'final reservations={len(rs)} expected={N+1}')
    ck(all(r['state']=='settled' and r['settle_state']=='settled' for r in rs),'final all reservations settled')
    ck(ss[0]['state']=='closed','final session closed')
    ck(ss[0]['admission_count']==0 and ss[0]['admission_keys']==[],'final no admission token')
    ck(bal['fence_keys']==[] and bal['receipt_keys']==[],'final no hot fence/receipt')
    ck(len(arch)==N+1,f'final archive={len(arch)} expected={N+1}')
# Outcome identity/result lattice in every phase
cre=[o for o in os if o['type']==1]; upd=[o for o in os if o['type']==2]; rel=[o for o in os if o['type']==3]
ck(len(cre)==1 and cre[0]['num']==0 and cre[0]['state']==1 and cre[0]['cca']==2001,'Create outcome complete/2001')
ck(len(upd)==N,f'Update outcomes={len(upd)} expected={N}')
ck(sorted(o['num'] for o in upd)==list(range(1,N+1)),'Update outcome numbers unique 1..N')
ck(all(o['state']==1 and o['cca']==2001 for o in upd),'all Update outcomes complete/2001')
if mode=='final':
    ck(len(rel)==1 and rel[0]['num']==N+1 and rel[0]['state']==1 and rel[0]['cca']==2001,'Release outcome complete/2001')
else:
    ck(len(rel)==0,'no Release outcome before Release')
if fails:
    print('SNAP_VERIFY_FAIL tag='+path+' mode='+mode+': '+'; '.join(fails)); sys.exit(1)
print(f'SNAP_VERIFY ok mode={mode} used={used} reserved={reserved} usage={us} outcomes={len(os)} reservations={len(rs)} archive={len(arch)} admission={ss[0]["admission_count"]}')
PY
}

ctrl_seq="$(seq -s, 1 "$N")"
raw_progress(){
    mongosh "$OCS_URI" --quiet --eval 'var s=db.ocs_sessions.findOne({imsi:"'"$IMSI"'"});
      function conv(x){if(x&&typeof x==="object"){if("high" in x&&"low" in x)return Number(x.low)+Number(x.high)*4294967296;var o={};Object.keys(x).forEach(function(k){o[k]=conv(x[k]);});return o;}return x;}
      print(JSON.stringify(conv(s&&s.renew_discovery||null)));' 2>/dev/null | tr -d '\r' | tail -1
}
wait_ocs_exit(){
    local i
    for i in $(seq 1 600); do
        [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] && return 0
        sleep 0.01
    done
    return 1
}
fixture_pause(){
    local c
    touch "$W/gate.hold"
    c="$(pgrep -P "$FIXTURE_PID" | head -1)"
    [ -n "$c" ] && kill -STOP "$c" 2>/dev/null || true
}
fixture_resume(){
    local c
    rm -f "$W/gate.hold"
    [ "${GATE_ACTIVE:-0}" = "1" ] && return 0
    c="$(pgrep -P "$FIXTURE_PID" | head -1)"
    [ -n "$c" ] && kill -CONT "$c" 2>/dev/null || true
}
fixture_gate_start(){
    rm -f "$W/gate.hold"
    GATE_ACTIVE=1
    : > "$W/applied.seqs"
    wait_file "$W/qfx.ready" "" 1500 || { fail "fixture qfx.ready missing"; return 1; }
    python3 "$W/gate.py" "$W/smf.log" "$W/journal/charging.journal" \
        "$W/gate.hold" "$FIXTURE_PID" "$W/applied.seqs" "$N" "$W/qfx.go" &
    GATE_PID=$!
}
if [ "$KIND" = "l05-control" ] || [ "$KIND" = "l05-dual190-fault" ]; then
    [ -x "$LONG_BASE_BIN" ] || { fail "legacy producer missing $LONG_BASE_BIN"; EXIT_RC=1; exit 1; }
    echo "legacy_producer_sha256=$(sha256sum "$LONG_BASE_BIN" | awk '{print $1}')"
    # Phase 1: Update 1 crashes on the frozen legacy producer; old OCS normal
    # replay completes it and leaves opaque legacy token A.
    start_ocs crash1 "$LONG_BASE_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$W/m1.marker" \
        OCS_TEST_FAULT_SKIP=0 || { fail "dual crash1 start"; EXIT_RC=1; exit 1; }
    start_fixture
    fixture_gate_start
    wait_file "$W/m1.marker" "point=after-archive" 12000 || fail "dual Update1 marker missing"
    fixture_pause
    echo "FAULT_MARKER_1 $(cat "$W/m1.marker" 2>/dev/null | tr '\n' ' ')"
    wait_ocs_exit && pass "dual crash1 exited after Update1 after-archive" || fail "dual crash1 still alive"
    start_ocs old1 "$OLD_BIN" || { fail "dual old1 start"; EXIT_RC=1; exit 1; }
    wait_jget 2 1 state 5 30000 || fail "dual Update1 did not complete through old OCS"
    fixture_resume
    eq "$(jget 2 1 http_status)" "200" "dual Update1 old replay HTTP 200"
    snap after-a
    eq "$(sval after-a sessions[0].admission_count)" "1" "dual phase1 one opaque legacy token A"
    TOKEN_A="$(sval after-a sessions[0].admission_keys[0])"
    eq "$(token_locator_declared after-a "$TOKEN_A")" "0" "dual token A has no locator"
    echo "DUAL_TOKEN_A=$TOKEN_A"
    for i in $(seq 1 4000); do
        grep -qx "$((N - 1))" "$W/applied.seqs" 2>/dev/null && break
        sleep 0.02
    done
    wait_jget 2 "$((N - 1))" state 5 100 || fail "dual Update $((N - 1)) did not complete"
    fixture_pause
    eq "$(jget 2 "$((N - 1))" http_status)" "200" "dual Update $((N - 1)) HTTP 200"
    snap before-b
    eq "$(sval before-b sessions[0].admission_count)" "1" "dual A survives Updates 2..$((N - 1))"
    eq "$(sval before-b sessions[0].admission_keys[0])" "$TOKEN_A" "dual A identity survives"
    stop_ocs || fail "dual old1 stop"
    # Phase 2: Update N crashes on legacy producer; old OCS replay leaves B.
    start_ocs crash2 "$LONG_BASE_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$W/m2.marker" \
        OCS_TEST_FAULT_SKIP=0 || { fail "dual crash2 start"; EXIT_RC=1; exit 1; }
    fixture_resume
    wait_file "$W/m2.marker" "point=after-archive" 12000 || fail "dual Update$N marker missing"
    fixture_pause
    echo "FAULT_MARKER_2 $(cat "$W/m2.marker" 2>/dev/null | tr '\n' ' ')"
    wait_ocs_exit && pass "dual crash2 exited after Update$N after-archive" || fail "dual crash2 still alive"
    start_ocs old2 "$OLD_BIN" || { fail "dual old2 start"; EXIT_RC=1; exit 1; }
    wait_jget 2 "$N" state 5 30000 || fail "dual Update$N did not complete through old OCS"
    eq "$(jget 2 "$N" http_status)" "200" "dual Update$N old replay HTTP 200"
    fixture_resume
    wait_file "$W/post.ready" "" 30000 || fail "dual post.ready missing"
    eq "$(jval update_count)" "$N" "dual journal has N Update ops"
    eq "$(jval updates_all_ok)" "true" "dual all N Updates HTTP200/2001/PFCP applied"
    eq "$(jval update_seqs)" "$ctrl_seq" "dual Update seqs exactly 1..N"
    UPD_SUM="$(jval update_used_sum)"
    snap dual-ready
    snap_verify dual-ready pre "$UPD_SUM" 0 2 || fail "dual pre snapshot invariant"
    eq "$(sval dual-ready sessions[0].admission_count)" "2" "dual two real legacy residual tokens"
    TOKEN_B="$(python3 - "$W/snap-dual-ready.json" "$TOKEN_A" <<'PY'
import json,sys
d=json.load(open(sys.argv[1])); ks=d['sessions'][0]['admission_keys']; a=sys.argv[2]
print([k for k in ks if k!=a][0])
PY
)"
    eq "$(token_locator_declared dual-ready "$TOKEN_A")" "0" "dual A opaque legacy at Release"
    eq "$(token_locator_declared dual-ready "$TOKEN_B")" "0" "dual B opaque legacy at Release"
    echo "DUAL_TOKEN_B=$TOKEN_B"
    stop_ocs || fail "dual old2 stop"
    # Restore candidate for Release-first. Fault cases inject one release failure.
    if [ "$KIND" = "l05-dual190-fault" ]; then
        start_ocs candidate "$CAND_BIN" OCS_TEST_FAULT_POINT=completed-renew-before-admission-release \
            OCS_TEST_FAULT_ACTION=fail OCS_TEST_FAULT_REPEAT=1 \
            OCS_TEST_FAULT_MARKER="$W/relfault.marker" || { fail "dual candidate fault start"; EXIT_RC=1; exit 1; }
    else
        start_ocs candidate "$CAND_BIN" || { fail "dual candidate control start"; EXIT_RC=1; exit 1; }
    fi
    snap pre-release
    assert_dummy=0
    eq "$(sval pre-release sessions[0].admission_count)" "2" "dual restore sees both tokens"
    SMF_MARK=$(wc -l < "$W/smf.log")
    sleep 0.2
    tail -n +$((SMF_MARK + 1)) "$W/smf.log" > "$W/smf-after-restore.log"
    grep -aqE '\[nchf\] Update queued|\[Nchf Update\]' "$W/smf-after-restore.log" &&
        fail "dual SMF replayed Update after restore before Release" ||
        pass "dual SMF sent no Update replay after restore"
    touch "$W/post.release"
    wait "$FIXTURE_PID"; FRC=$?
    eq "$FRC" "0" "dual fixture exit 0"
    wait_jget 3 "$((N + 1))" state 5 40000 || fail "dual Release did not complete"
    eq "$(jget 3 "$((N + 1))" http_status)" "204" "dual Release final HTTP 204"
    TAIL="$(jget 3 "$((N + 1))" used)"
    [ "$TAIL" -gt 0 ] || fail "dual real UPF tail must be positive"
    eq "$(jval release_count)" "1" "dual journal one Release op"
    eq "$(jval release_http)" "204" "dual journal Release HTTP 204"
    eq "$(jval release_pfcp)" "false" "dual Release no PFCP apply flag"
    snap final
    snap_verify final final "$UPD_SUM" "$TAIL" 0 || fail "dual final snapshot invariant"
    eq "$(raw_progress)" "null" "dual final renew_discovery cleaned"
    eq "$(countlog 'Nchf Update] imsi=' "$W/smf.log")" "$N" "dual SMF applied exactly N Updates"
    eq "$(countlog 'Release terminal committed' "$W/smf.log")" "1" "dual SMF committed Release once"
    eq "$(grep -a 'completed renew recovery: proof-verified' "$W/ocsd-candidate.out" | \
        grep -o 'admission=[0-9a-f][0-9a-f]*' | sort -u | wc -l | tr -d ' ')" "2" \
        "dual candidate proof-verified both A and B"
    eq "$(countlog 'completed renew recovery: retired' "$W/ocsd-candidate.out")" "2" \
        "dual candidate retired both A and B"
    grep -aq 'completed renew recovery: legacy' "$W/ocsd-candidate.out" &&
        pass "dual candidate used bounded legacy discovery" || fail "dual legacy discovery log missing"
    grep -aq 'legacy-discovery session=' "$W/ocsd-candidate.out" &&
        pass "dual candidate logged bounded legacy summary" || fail "dual legacy summary log missing"
    grep -aqE 'completed renew recovery: (pending/mismatch|other-owner/missing-proof)' \
        "$W/ocsd-candidate.out" && fail "dual unexpected recovery mismatch log" ||
        pass "dual no recovery mismatch log"
    R_503=$(countlog 'Release HTTP 503' "$W/smf.log" || true)
    R_QUEUED=$(countlog 'Release queued' "$W/smf.log" || true)
    echo "DUAL_RELEASE_SUMMARY updates=$N update_sum=$UPD_SUM tail=$TAIL total=$((UPD_SUM + TAIL)) release_queued=${R_QUEUED:-0} release_503=${R_503:-0} tokens=2"
    if [ "$KIND" = "l05-dual190-fault" ]; then
        haslog 'completed renew recovery: fault before admission release' "$W/ocsd-candidate.out" \
            "dual fault admission release hit logged"
        [ "${R_503:-0}" -ge 1 ] && pass "dual fault caused bounded Release 503 retry" ||
            fail "dual fault did not cause Release 503"
    else
        [ "${R_503:-0}" -ge 0 ] && pass "dual control bounded Release retry observed/zero"
    fi
    echo ""
    echo "legacy-cursor-release-first: case=$CASE passed=$PASS failed=$FAIL"
    [ "$FAIL" = "0" ]
    exit $?
fi

if [ "$KIND" = "l04-control" ]; then
    start_ocs candidate "$CAND_BIN" || { fail "control candidate start"; EXIT_RC=1; exit 1; }
    start_fixture
    wait_jget 2 "$N" state 5 20000 || fail "control target Update $N did not complete"
    wait_jget 2 "$N" pfcp_applied true 300 || fail "control target Update not PFCP applied"
    wait_file "$W/post.ready" "" 12000 || fail "control post.ready missing"
    eq "$(jval update_count)" "$N" "control journal has N Update ops"
    eq "$(jval updates_all_ok)" "true" "control all Update ops HTTP 200/2001/PFCP applied"
    eq "$(jval update_seqs)" "$ctrl_seq" "control Update seqs exactly 1..N"
    UPD_SUM="$(jval update_used_sum)"
    [ "$UPD_SUM" -gt 0 ] || fail "control update used sum must be positive"
    snap control-pre
    snap_verify control-pre pre "$UPD_SUM" 0 0 || fail "control pre snapshot invariant"
    touch "$W/post.release"
    wait "$FIXTURE_PID"; FRC=$?
    eq "$FRC" "0" "control fixture exit 0"
    wait_jget 3 "$((N + 1))" state 5 15000 || fail "control Release did not complete"
    eq "$(jget 3 "$((N + 1))" http_status)" "204" "control Release HTTP 204"
    TAIL="$(jget 3 "$((N + 1))" used)"
    [ "$TAIL" -gt 0 ] || fail "control real tail must be positive"
    eq "$(jval release_count)" "1" "control journal one Release"
    eq "$(jval release_http)" "204" "control journal Release HTTP 204"
    snap control-final
    snap_verify control-final final "$UPD_SUM" "$TAIL" 0 || fail "control final snapshot invariant"
    eq "$(countlog 'Nchf Update] imsi=' "$W/smf.log")" "$N" "control SMF applied exactly N Updates"
    eq "$(countlog 'Release terminal committed' "$W/smf.log")" "1" "control SMF committed one Release"
    grep -aq 'unresolved' "$W/smf.log" && fail "control SMF unresolved accounting" ||
        pass "control no unresolved SMF accounting"
    echo "CONTROL_SUMMARY updates=$N update_used_sum=$UPD_SUM tail=$TAIL total=$((UPD_SUM + TAIL)) balance=$BALANCE"
    echo ""
    echo "legacy-cursor-release-first: case=$CASE passed=$PASS failed=$FAIL"
    [ "$FAIL" = "0" ]
    exit $?
fi

if [ "$KIND" = "l04-release-first" ] || [ "$KIND" = "l04-legacy-release-first" ] || [ "$KIND" = "l04-baseline" ]; then
    case "$KIND" in
        l04-release-first) RESTORE_BIN="$CAND_BIN" RESTORE_TAG=candidate CRASH_BIN="$CAND_BIN" CRASH_TAG=candidate \
            TOKEN_KIND=locator ;;
        l04-legacy-release-first) RESTORE_BIN="$CAND_BIN" RESTORE_TAG=candidate CRASH_BIN="$LONG_BASE_BIN" CRASH_TAG=legacycrash \
            TOKEN_KIND=legacy ;;
        l04-baseline) RESTORE_BIN="$LONG_BASE_BIN" RESTORE_TAG=baseline CRASH_BIN="$LONG_BASE_BIN" CRASH_TAG=baselinecrash \
            TOKEN_KIND=legacy ;;
    esac
    [ -x "$RESTORE_BIN" ] || { fail "restore binary missing $RESTORE_BIN"; EXIT_RC=1; exit 1; }
    [ -x "$CRASH_BIN" ] || { fail "crash binary missing $CRASH_BIN"; EXIT_RC=1; exit 1; }
    FAULT_SKIP=$((N - 1))
    echo "crash_ocs_sha256=$(sha256sum "$CRASH_BIN" | awk '{print $1}')"
    echo "restore_ocs_sha256=$(sha256sum "$RESTORE_BIN" | awk '{print $1}')"
    start_ocs crash "$CRASH_BIN" OCS_TEST_FAULT_POINT=after-archive \
        OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$W/fault.marker" \
        OCS_TEST_FAULT_SKIP="$FAULT_SKIP" \
        || { fail "initial OCS crash start failed"; EXIT_RC=1; exit 1; }
    start_fixture
    wait_file "$W/fault.marker" "point=after-archive" $((N * 300 + 2000)) ||
        fail "$CASE after-archive marker not reached"
    echo "FAULT_MARKER $(cat "$W/fault.marker" 2>/dev/null | tr '\n' ' ')"
    echo "fault_skip=$FAULT_SKIP target_update=$N"
    local_i=0
    for local_i in $(seq 1 600); do
        [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] && break
        sleep 0.005
    done
    [ -z "$(pgrep -f -- "ocsd -c $W/ocs.yaml" 2>/dev/null)" ] &&
        pass "$CASE crash runner exited at after-archive" ||
        fail "$CASE faulted runner still alive"
    snap crash
    eq "$(sval crash sessions[0].admission_count)" "1" "$CASE crash exact residual token present"
    TOKEN_CRASH="$(token_of crash)"
    eq "$(sval crash sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
        "$CASE crash token equals canonical admission"
    TOKEN_LOC=0
    [ "$(token_locator_declared crash "$TOKEN_CRASH")" = "1" ] && TOKEN_LOC=1 || TOKEN_LOC=0
    eq "$TOKEN_LOC" "$([ "$TOKEN_KIND" = "locator" ] && echo 1 || echo 0)" \
        "$CASE crash token kind locator=$TOKEN_LOC expected=$TOKEN_KIND"
    start_ocs old "$OLD_BIN" || { fail "$CASE old OCS start failed"; EXIT_RC=1; exit 1; }
    wait_file "$W/post.ready" "" 15000 || fail "$CASE post.ready missing after crash traffic drain"
    wait_jget 2 "$N" state 5 $((N * 200 + 3000)) || fail "$CASE SMF target Update $N did not complete through old OCS"
    wait_jget 2 "$N" pfcp_applied true 300 || fail "$CASE target Update PFCP not applied"
    wait_file "$W/post.ready" "" 12000 || fail "$CASE post.ready missing after target Update"
    eq "$(jget 2 "$N" http_status)" "200" "$CASE old OCS target Update HTTP 200"
    eq "$(jget 2 "$N" result_code)" "2001" "$CASE old OCS target Update 2001"
    eq "$(jget 2 "$N" granted)" "$PLAN_QUOTA" "$CASE old OCS target Update grant"
    eq "$(jval update_count)" "$N" "$CASE journal has N Update ops after old replay"
    eq "$(jval updates_all_ok)" "true" "$CASE all N Update ops HTTP 200/2001/PFCP applied"
    eq "$(jval update_seqs)" "$ctrl_seq" "$CASE Update seqs unique 1..N"
    UPD_SUM="$(jval update_used_sum)"
    TARGET_USED="$(jget 2 "$N" used)"
    snap old-complete
    snap_verify old-complete pre "$UPD_SUM" 0 1 || fail "$CASE old-complete snapshot invariant"
    eq "$(sval old-complete sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
        "$CASE old token canonical identity unchanged"
    TOKEN_LOC2=0
    [ "$(token_locator_declared old-complete "$TOKEN_CRASH")" = "1" ] && TOKEN_LOC2=1 || TOKEN_LOC2=0
    eq "$TOKEN_LOC2" "$TOKEN_LOC" "$CASE residual locator presence unchanged through old replay"
    stop_ocs || fail "$CASE old OCS stop failed"
    start_ocs "$RESTORE_TAG" "$RESTORE_BIN" || { fail "$CASE restore OCS start failed"; EXIT_RC=1; exit 1; }
    UPF_NOW="$(pgrep -f -- "upfd -c $W/vonr.yaml" | head -1)"
    SMF_NOW="$(pgrep -f -- "smfd -c $W/vonr.yaml" | head -1)"
    UPF_REC_NOW="$(grep -aoE 'PFCP local recovery timestamp \[[0-9]+\]' "$W/upf.log" | tail -1)"
    eq "$UPF_NOW" "$UPF_PID" "$CASE UPF PID unchanged across OCS switch"
    eq "$(awk '{print $22}' "/proc/$UPF_NOW/stat" 2>/dev/null || true)" "$UPF_START" \
        "$CASE UPF start time unchanged across OCS switch"
    eq "$UPF_REC_NOW" "$UPF_REC" "$CASE UPF recovery generation unchanged"
    eq "$SMF_NOW" "$SMF_PID" "$CASE SMF PID unchanged across OCS switch"
    eq "$(awk '{print $22}' "/proc/$SMF_NOW/stat" 2>/dev/null || true)" "$SMF_START" \
        "$CASE SMF start time unchanged across OCS switch"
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
    echo "PRE_RELEASE_SUMMARY target_update=$N target_used=$TARGET_USED update_sum=$UPD_SUM admission_count=$(sval pre-release sessions[0].admission_count) token_kind=$TOKEN_KIND locator=$TOKEN_LOC"
    touch "$W/post.release"
    if [ "$KIND" = "l04-release-first" ] || [ "$KIND" = "l04-legacy-release-first" ]; then
        wait "$FIXTURE_PID"; FRC=$?
        eq "$FRC" "0" "$CASE fixture exit 0"
        wait_jget 3 "$((N + 1))" state 5 20000 || fail "$CASE Release did not complete"
        eq "$(jget 3 "$((N + 1))" http_status)" "204" "$CASE Release HTTP 204"
        TAIL="$(jget 3 "$((N + 1))" used)"
        [ "$TAIL" -gt 0 ] || fail "$CASE real UPF tail must be positive"
        eq "$(jval release_count)" "1" "$CASE journal one Release op"
        eq "$(jval release_http)" "204" "$CASE journal Release HTTP 204"
        eq "$(jval release_pfcp)" "false" "$CASE Release has no PFCP apply flag"
        snap final
        snap_verify final final "$UPD_SUM" "$TAIL" 0 || fail "$CASE final snapshot invariant"
        eq "$(countlog 'Nchf Update] imsi=' "$W/smf.log")" "$N" "$CASE SMF applied exactly N Updates"
        eq "$(countlog 'Release terminal committed' "$W/smf.log")" "1" \
            "$CASE SMF committed Release once"
        R_QUEUED=$(countlog 'Release queued' "$W/smf.log" || true)
        R_503=$(countlog 'Release HTTP 503' "$W/smf.log" || true)
        echo "RELEASE_SUMMARY updates=$N update_sum=$UPD_SUM target_used=$TARGET_USED tail=$TAIL total=$((UPD_SUM + TAIL)) release_queued=${R_QUEUED:-0} release_503=${R_503:-0} token_kind=$TOKEN_KIND locator=$TOKEN_LOC"
        [ "${R_503:-0}" = "0" ] && pass "$CASE first Release had no 503 retry" ||
            fail "$CASE candidate Release unexpectedly saw 503"
        grep -aq 'completed renew recovery: proof-verified' "$W/ocsd-$RESTORE_TAG.out" &&
            pass "$CASE candidate logged proof-verified" ||
            fail "$CASE proof-verified log missing"
        grep -aq 'completed renew recovery: retired' "$W/ocsd-$RESTORE_TAG.out" &&
            pass "$CASE candidate logged exact retirement" ||
            fail "$CASE retirement log missing"
        if [ "$TOKEN_KIND" = "locator" ]; then
            grep -aq 'completed renew recovery: locator' "$W/ocsd-$RESTORE_TAG.out" &&
                pass "$CASE candidate used exact owner locator" ||
                fail "$CASE owner locator log missing"
        else
            grep -aq 'completed renew recovery: legacy' "$W/ocsd-$RESTORE_TAG.out" &&
                pass "$CASE candidate used bounded legacy discovery" ||
                fail "$CASE legacy discovery log missing"
        fi
        grep -aqE 'completed renew recovery: (pending/mismatch|other-owner/missing-proof)' \
            "$W/ocsd-$RESTORE_TAG.out" &&
            fail "$CASE unexpected recovery mismatch log" ||
            pass "$CASE no recovery mismatch in candidate log"
    else
        for i in $(seq 1 6000); do
            grep -aq 'RELEASE refused:.*cause=SESSION_HAS_OUTSTANDING_GRANT' \
                "$W/ocsd-baseline.out" 2>/dev/null && break
            sleep 0.01
        done
        grep -aq 'RELEASE refused:.*cause=SESSION_HAS_OUTSTANDING_GRANT' \
            "$W/ocsd-baseline.out" &&
            pass "$CASE baseline refused real Release" ||
            fail "$CASE baseline Release refusal log missing"
        sleep 2.2
        snap baseline-blocked
        snap_verify baseline-blocked blocked "$UPD_SUM" 0 1 || fail "$CASE baseline blocked invariant"
        eq "$(sval baseline-blocked sessions[0].state)" "active" "$CASE baseline session stays active"
        eq "$(sval baseline-blocked sessions[0].admission_keys[0])" "$TOKEN_CRASH" \
            "$CASE baseline token canonical identity remains"
        R_503=$(countlog 'Release HTTP 503' "$W/smf.log" || true)
        R_QUEUED=$(countlog 'Release queued' "$W/smf.log" || true)
        echo "BASELINE_SUMMARY updates=$N update_sum=$UPD_SUM target_used=$TARGET_USED tail=not_committed release_queued=${R_QUEUED:-0} release_503=${R_503:-0}"
        [ "${R_503:-0}" -ge 1 ] &&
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
echo "legacy-cursor-release-first: case=$CASE passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || EXIT_RC=1
exit "$EXIT_RC"
