#!/bin/bash
# test-chf-scp.sh — CHF SBI routing through a real isolated Open5GS SCP.
#
# Topology: isolated CHF -> isolated scpd -> isolated nrfd.
# Covers NF management through SCP, recovery, config validation, and an
# incoming Nchf Create/Update/Release through the same SCP.
set -uo pipefail

if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_NRF=1 OCS_TEST_SCP=1 OCS_TEST_CHF_MODE=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="$OCS_TEST_MONGODB_URI"
CHF="http://127.0.0.1:$OCS_TEST_CHF_PORT"
SCP="$OCS_TEST_SCP_URI"
NRF="$OCS_TEST_NRF_URI"
SCP_CFG="$OCS_TEST_SCP_CONFIG"
SCP_BIN="$OCS_TEST_SCP_BIN"
NRF_CFG="$OCS_TEST_NRF_CONFIG"
NRF_BIN="$OCS_TEST_NRF_BIN"
OCS="$OCS_TEST_OCS_HTTP"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
API="/nchf-convergedcharging/v3/chargingdata"
DISC="/nnrf-disc/v1/nf-instances?target-nf-type=CHF&requester-nf-type=SMF&service-names=nchf-convergedcharging"
IMSI="999000000005900"
NF_NAME="11111111-2222-4333-8444-555555555555"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=chf-scp::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

TMP="$(mktemp -d "${TMPDIR:-/tmp}/chf-scp-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

chf_info() { curl -sS -m 3 "$OCS/chf-info"; }
jinfo() { python3 -c "
import json,sys
d=json.load(sys.stdin)['chf_info']
for p in sys.argv[1].split('.'):
    d=d.get(p) if isinstance(d,dict) else None
    if d is None: print('MISSING'); sys.exit(0)
print(d)
" "$1"; }

scp_disc() {
    curl -sS --http2-prior-knowledge -m 4 \
        -H 'User-Agent: SMF' \
        -H '3gpp-Sbi-Discovery-target-nf-type: NRF' \
        -H '3gpp-Sbi-Discovery-service-names: nnrf-disc' \
        "$SCP$DISC"
}
dcount() { scp_disc | python3 -c "
import json,sys
try: print(len(json.load(sys.stdin).get('nfInstances',[])))
except Exception: print(-1)"; }
dfield() { scp_disc | python3 -c "
import json,sys
d=json.load(sys.stdin); a=d.get('nfInstances') or []
if not a: print('NONE'); sys.exit(0)
cur=a[0]
for p in sys.argv[1].split('.'):
    if isinstance(cur,list): cur=cur[int(p)]
    else: cur=cur.get(p) if isinstance(cur,dict) else None
print(cur)
" "$1"; }

wait_state() {
    local want="$1" timeout="${2:-15}" i
    for i in $(seq 1 "$timeout"); do
        [ "$(chf_info | jinfo nrfRegistrationState)" = "$want" ] && return 0
        sleep 1
    done
    return 1
}

wait_dcount() { # expected timeout
    local want="$1" timeout="${2:-15}" i
    for i in $(seq 1 "$timeout"); do
        [ "$(dcount)" = "$want" ] && return 0
        sleep 1
    done
    return 1
}

daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
scp_pids() { pgrep -f -- "-c $SCP_CFG" 2>/dev/null; }
nrf_pids() { pgrep -f -- "-c $NRF_CFG" 2>/dev/null; }

stop_pids() { # pids...
    local p
    for p in "$@"; do kill -TERM "$p" 2>/dev/null; done
    for _ in $(seq 1 60); do
        local alive=0
        for p in "$@"; do [ -d "/proc/$p" ] && alive=1; done
        [ "$alive" = "0" ] && return 0
        sleep 0.1
    done
    for p in "$@"; do kill -9 "$p" 2>/dev/null; done
    return 0
}

stop_daemon() { stop_pids $(daemon_pids); }
stop_scp() { stop_pids $(scp_pids); }
stop_nrf() { stop_pids $(nrf_pids); }

start_daemon() {
    cd "$ROOT/install-isolated/bin" || return 1
    setsid "$OCSD" -c "$YAML" </dev/null >> "$WORK/ocs-restart.out" 2>&1 &
    disown 2>/dev/null || true
    cd "$ROOT" || true
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS/chf-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}

start_scp() {
    setsid "$SCP_BIN" -c "$SCP_CFG" </dev/null >> "$WORK/scpd-restart.out" 2>&1 &
    disown 2>/dev/null || true
    local i
    for i in $(seq 1 80); do
        curl -s -m 1 --http2-prior-knowledge "$SCP/" -o /dev/null 2>/dev/null && return 0
        sleep 0.25
    done
    return 1
}

start_nrf() {
    setsid "$NRF_BIN" -c "$NRF_CFG" </dev/null >> "$WORK/nrfd-restart.out" 2>&1 &
    disown 2>/dev/null || true
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 --http2-prior-knowledge \
            "$NRF/nnrf-disc/v1/nf-instances?target-nf-type=CHF&requester-nf-type=SMF" \
            >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}

seed() {
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'scp_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'scp_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'scp_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'s1', apn:'internet', rating_group:NumberInt(1001),
          unit:'octets', quota_per_grant:NumberLong('1000'),
          validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

balance() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+
             b.data_available.toString());"
}

create_body() {
    cat > "$TMP/body.json" <<JSON
{"invocationTimeStamp":"2026-12-14T17:00:00Z",
 "invocationSequenceNumber":0,
 "subscriberIdentifier":"imsi-$IMSI",
 "nfConsumerIdentification":{"nFName":"$NF_NAME","nodeFunctionality":"SMF"},
 "multipleUnitUsage":[{"ratingGroup":1001,
   "requestedUnit":{"totalVolume":1000}}],
 "pDUSessionChargingInformation":{"chargingId":900001,
   "pduSessionInformation":{"pduSessionID":12,"dnnId":"internet"}}}
JSON
}
update_body() {
    cat > "$TMP/body.json" <<JSON
{"invocationTimeStamp":"2026-12-14T17:00:00Z",
 "invocationSequenceNumber":1,
 "subscriberIdentifier":"imsi-$IMSI",
 "nfConsumerIdentification":{"nFName":"$NF_NAME","nodeFunctionality":"SMF"},
 "multipleUnitUsage":[{"ratingGroup":1001,
   "requestedUnit":{"totalVolume":1000},
   "usedUnitContainer":[{"totalVolume":400,"localSequenceNumber":1}]}],
 "pDUSessionChargingInformation":{"chargingId":900001,
   "pduSessionInformation":{"pduSessionID":12,"dnnId":"internet"}}}
JSON
}
release_body() {
    cat > "$TMP/body.json" <<JSON
{"invocationTimeStamp":"2026-12-14T17:00:00Z",
 "invocationSequenceNumber":2,
 "subscriberIdentifier":"imsi-$IMSI",
 "nfConsumerIdentification":{"nFName":"$NF_NAME","nodeFunctionality":"SMF"},
 "multipleUnitUsage":[{"ratingGroup":1001,
   "requestedUnit":{"totalVolume":0}}],
 "pDUSessionChargingInformation":{"chargingId":900001,
   "pduSessionInformation":{"pduSessionID":12,"dnnId":"internet"}}}
JSON
}

post_scp_discover() { # path file
    CODE="$(curl -sS --http2-prior-knowledge -m 10 -o "$TMP/out.json" \
        -D "$TMP/headers.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -H 'User-Agent: SMF' \
        -H '3gpp-Sbi-Discovery-target-nf-type: CHF' \
        -H '3gpp-Sbi-Discovery-service-names: nchf-convergedcharging' \
        -X POST --data-binary @"$2" "$SCP$1")"
    PRODUCER="$(awk 'tolower($1)=="3gpp-sbi-producer-id:" {print $2}' "$TMP/headers.txt" | tr -d '\r')"
    LOCATION="$(awk 'tolower($1)=="location:" {print $2}' "$TMP/headers.txt" | tr -d '\r')"
}
post_scp_bound() { # path file apiroot
    CODE="$(curl -sS --http2-prior-knowledge -m 10 -o "$TMP/out.json" \
        -w '%{http_code}' -H 'Content-Type: application/json' \
        -H 'User-Agent: SMF' \
        -H "3gpp-Sbi-Target-apiRoot: $3" \
        -H "3gpp-Sbi-Producer-Id: $CHF_ID" \
        -X POST --data-binary @"$2" "$SCP$1")"
}
jget() { python3 -c "
import json,sys
try: d=json.load(open('$TMP/out.json'))
except Exception: print('PARSE_ERROR'); sys.exit(0)
cur=d
for p in sys.argv[1].split('.'):
    if isinstance(cur,list): cur=cur[int(p)]
    else: cur=cur.get(p) if isinstance(cur,dict) else None
    if cur is None: print('MISSING'); sys.exit(0)
print(cur)
" "$1"; }

seed
create_body

# ── registration through SCP ────────────────────────────────────────
wait_state REGISTERED 20 && pass "NFRegister through SCP reaches REGISTERED" \
    || fail "NFRegister through SCP failed (state=$(chf_info | jinfo nrfRegistrationState))"
CHF_ID="$(chf_info | jinfo nfInstanceID)"
eq "$(chf_info | jinfo nrfRoutingMode)" "scp" "Routed via SCP mode"
eq "$(chf_info | jinfo nrfUsesScp)" "True" "chf-info reports SCP transport"
eq "$(chf_info | jinfo nrfScpEndpoint)" "$SCP" "chf-info reports SCP endpoint"
eq "$(chf_info | jinfo nrfTransportPeer)" "$SCP" "chf-info reports SCP transport peer"
eq "$(dcount)" "1" "NRF discovery through SCP returns one CHF"
eq "$(dfield nfInstanceId)" "$CHF_ID" "discovered CHF id"
eq "$(dfield nfServices.0.serviceName)" "nchf-convergedcharging" "discovered service"
eq "$(dfield nfServices.0.versions.0.apiVersionInUri)" "v3" "discovered API version"
eq "$(dfield heartBeatTimer)" "2" "heartbeat timer in profile"

# actual intermediate hop: ocsd -> scp, scpd -> nrf, no ocsd -> nrf
OCS_PID="$(pgrep -f -- "-c $YAML" | head -1)"
SCP_PID_NOW="$(scp_pids | head -1)"
NRF_PID_NOW="$(nrf_pids | head -1)"
ss -tnp 2>/dev/null | grep "127.0.0.1:$OCS_TEST_SCP_PORT " | grep -q "ocsd" \
    && pass "CHF holds an HTTP/2 transport connection to SCP" \
    || fail "CHF has no connection to SCP"
ss -tnp 2>/dev/null | grep "127.0.0.1:$OCS_TEST_NRF_PORT " | grep -q "scpd" \
    && pass "SCP holds an HTTP/2 transport connection to NRF" \
    || fail "SCP has no connection to NRF"
if ss -tnp 2>/dev/null | grep "127.0.0.1:$OCS_TEST_NRF_PORT " | grep -q "ocsd"; then
    fail "CHF has a direct connection to NRF in SCP mode"
else
    pass "CHF has no direct connection to NRF in SCP mode"
fi
if [ -f "$WORK/scp.log" ]; then
    cp "$WORK/scp.log" "$TMP/scp-evidence.log" 2>/dev/null || true
fi

# ── heartbeat ───────────────────────────────────────────────────────
HB1="$(chf_info | jinfo nrfHeartbeatCount)"
sleep 6
HB2="$(chf_info | jinfo nrfHeartbeatCount)"
[ "$HB2" -gt "$HB1" ] && pass "Heartbeat through SCP increases ($HB1 -> $HB2)" \
    || fail "heartbeat count did not increase ($HB1 -> $HB2)"

# ── CHF restart keeps identity ──────────────────────────────────────
stop_daemon
eq "$(dcount)" "0" "graceful stop deregisters through SCP"
start_daemon || fail "CHF restart failed"
wait_state REGISTERED 20 && pass "CHF re-registers through SCP" || fail "CHF did not re-register"
eq "$(chf_info | jinfo nfInstanceID)" "$CHF_ID" "NF identity stable across restart"
eq "$(dcount)" "1" "no duplicate NF profile"

# ── SCP restart ─────────────────────────────────────────────────────
stop_scp
start_scp || fail "SCP did not restart"
wait_dcount 1 20 && pass "CHF recovers registration after SCP restart" \
    || fail "CHF did not recover after SCP restart"
eq "$(dcount)" "1" "SCP restart yields one registration"

# ── NRF restart behind SCP ──────────────────────────────────────────
REG0="$(chf_info | jinfo nrfRegisterCount)"
stop_nrf
start_nrf || fail "NRF did not restart"
for _ in $(seq 1 25); do
    [ "$(chf_info | jinfo nrfRegisterCount)" -gt "$REG0" ] && \
        [ "$(chf_info | jinfo nrfRegistrationState)" = "REGISTERED" ] && break
    sleep 1
done
eq "$(chf_info | jinfo nrfRegistrationState)" "REGISTERED" \
   "CHF recovers registration after NRF restart behind SCP"
wait_dcount 1 15 && pass "NRF discovery through SCP sees the re-registered CHF" \
    || fail "NRF discovery through SCP did not recover"
eq "$(dcount)" "1" "NRF restart yields one registration behind SCP"

# ── SCP unavailable: expiry, no direct fallback, recovery ───────────
stop_scp
sleep 8
S="$(chf_info | jinfo nrfRegistrationState)"
[ "$S" != "REGISTERED" ] && pass "Registration expires when SCP is gone ($S)" \
    || fail "state still REGISTERED without SCP"
OCS_PID="$(pgrep -f -- "-c $YAML" | head -1)"
if ss -tnp 2>/dev/null | grep "127.0.0.1:$OCS_TEST_NRF_PORT " | grep -q "ocsd"; then
    fail "CHF bypassed SCP and connected to NRF directly"
else
    pass "No silent direct-NRF fallback while SCP is down"
fi
start_scp || fail "SCP did not return"
wait_dcount 1 25 && pass "CHF recovers when SCP returns" || fail "CHF did not recover"
eq "$(dcount)" "1" "recovery yields one registration"

# ── charging through SCP while NRF is down (bound routing) ──────────
stop_nrf
CODE="$(curl -sS --http2-prior-knowledge -m 10 -o "$TMP/out.json" -D "$TMP/headers.txt" \
    -w '%{http_code}' -H 'Content-Type: application/json' -H 'User-Agent: SMF' \
    -H "3gpp-Sbi-Target-apiRoot: $CHF" -H '3gpp-Sbi-Producer-Id: '$CHF_ID'' \
    -X POST --data-binary @"$TMP/body.json" "$SCP$API")"
eq "$CODE" "201" "Create routed through SCP while NRF is down (bound apiRoot)"
LOCATION="$(awk 'tolower($1)=="location:" {print $2}' "$TMP/headers.txt" | tr -d '\r')"
REF="${LOCATION##*/}"
eq "${#REF}" "32" "Create returns a 32-hex ChargingDataRef via SCP"
eq "$(balance)" "0 1000 9000" "Create through SCP reserves quota once"
start_nrf || fail "NRF did not return"
wait_dcount 1 25 && pass "CHF re-registers after NRF returns" || fail "CHF did not recover"
eq "$(dcount)" "1" "recovered NRF registration"

# ── Nchf Update/Release through SCP (producer-bound) ────────────────
# Replay of Create through SCP with discovery still yields the same resource.
create_body
post_scp_discover "$API" "$TMP/body.json"
eq "$CODE" "201" "Create retransmission through SCP replays"
eq "${LOCATION##*/}" "$REF" "retransmission keeps the ChargingDataRef"
eq "$PRODUCER" "$CHF_ID" "SCP adds the CHF Producer-Id on the discovery response"
eq "$(balance)" "0 1000 9000" "retransmission does not reserve twice"

update_body
post_scp_bound "$API/$REF" "$TMP/body.json" "$CHF"
eq "$CODE" "200" "Update through SCP accepted"
eq "$(jget multipleUnitInformation.0.resultCode)" "2001" "Update unit result 2001"
eq "$(balance)" "400 1000 8600" "Update through SCP settles 400 and reserves 1000"

release_body
post_scp_bound "$API/$REF/release" "$TMP/body.json" "$CHF"
eq "$CODE" "204" "Release through SCP accepted"
eq "$(balance)" "400 0 9600" "Release through SCP releases the reservation"
eq "$(m "print(db.ocs_sessions.findOne({session_id:'chf-$REF'}).state)")" "closed" \
   "Charging session closed via SCP release"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'chf-$REF',state:'active'}))")" \
   "0" "no active reservation after SCP release"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
         print(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)==Number(b.data_total));")" \
   "true" "balance invariant holds for SCP-routed charging"

# ── configuration validation ────────────────────────────────────────
sed '/scp:/,/uri:/d' "$YAML" > "$TMP/bad1.yaml"
OUT="$(timeout 10 "$OCSD" -c "$TMP/bad1.yaml" 2>&1)"; RC=$?
[ "$RC" != "0" ] && pass "mode=scp without scp.uri is rejected" \
    || fail "mode=scp without scp.uri was accepted"
printf '%s' "$OUT" | grep -q "requires nrf.scp.uri" && pass "missing scp.uri diagnostic" \
    || fail "missing scp.uri diagnostic absent"

python3 - "$YAML" "$TMP/bad2.yaml" <<'PY'
import sys
s=open(sys.argv[1]).read()
s=s.replace("mode: scp", "mode: direct")
open(sys.argv[2],"w").write(s)
PY
OUT="$(timeout 10 "$OCSD" -c "$TMP/bad2.yaml" 2>&1)"; RC=$?
[ "$RC" != "0" ] && pass "mode=direct with nrf.scp.uri is rejected" \
    || fail "contradictory direct+scp config was accepted"
printf '%s' "$OUT" | grep -q "conflicts with nrf.scp.uri" && pass "contradictory config diagnostic" \
    || fail "contradictory config diagnostic absent"

# ── final graceful deregistration through SCP ───────────────────────
stop_daemon
eq "$(dcount)" "0" "final shutdown deregisters through SCP"

echo
echo "chf-scp: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0