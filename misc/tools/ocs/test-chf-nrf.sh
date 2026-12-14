#!/bin/bash
# test-chf-nrf.sh — CHF NRF lifecycle against a disposable synthetic nrfd.
#
# Covers: NFRegister, discovery, heartbeat, duplicate/idempotent registration,
# CHF restart, NRF restart and re-registration, charging while discovery is
# down, graceful deregistration, and rejection of an unsupported API version.
# The live NRF is never used.
set -uo pipefail

if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_NRF=1 OCS_TEST_CHF_MODE=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
OCS="$OCS_TEST_OCS_HTTP"
NRF="$OCS_TEST_NRF_URI"
NRF_CFG="$OCS_TEST_NRF_CONFIG"
NRF_BIN="$OCS_TEST_NRF_BIN"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
API="/nchf-convergedcharging/v3/chargingdata"
IMSI="999000000005800"
NF_NAME="11111111-2222-4333-8444-555555555555"
DISC="/nnrf-disc/v1/nf-instances?target-nf-type=CHF&requester-nf-type=SMF&service-names=nchf-convergedcharging"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=chf-nrf::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

TMP="$(mktemp -d "${TMPDIR:-/tmp}/chf-nrf-XXXXXX")"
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

discovery() { curl -sS --http2-prior-knowledge -m 3 "$NRF$DISC"; }
dcount() { discovery | python3 -c "
import json,sys
try: print(len(json.load(sys.stdin).get('nfInstances',[])))
except Exception: print(-1)"; }
dfield() { discovery | python3 -c "
import json,sys
d=json.load(sys.stdin)
a=d.get('nfInstances') or []
if not a: print('NONE'); sys.exit(0)
cur=a[0]
for p in sys.argv[1].split('.'):
    if isinstance(cur,list): cur=cur[int(p)]
    else: cur=cur.get(p) if isinstance(cur,dict) else None
print(cur)
" "$1"; }

wait_state() { # state timeout
    local want="$1" timeout="${2:-15}" i
    for i in $(seq 1 "$timeout"); do
        [ "$(chf_info | jinfo nrfRegistrationState)" = "$want" ] && return 0
        sleep 1
    done
    return 1
}

daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }

stop_daemon() {
    local p
    for p in $(daemon_pids); do kill -TERM "$p" 2>/dev/null; done
    for _ in $(seq 1 80); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    return 0
}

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

nrf_pids() { pgrep -f -- "-c $NRF_CFG" 2>/dev/null; }

start_nrf() {
    setsid "$NRF_BIN" -c "$NRF_CFG" </dev/null \
        >> "$WORK/nrfd-restart.out" 2>&1 &
    disown 2>/dev/null || true
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 --http2-prior-knowledge \
            "$NRF/nnrf-disc/v1/nf-instances?target-nf-type=CHF&requester-nf-type=SMF&service-names=nchf-convergedcharging" \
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
    db.ocs_tariff_plans.deleteMany({plan_id:'nrf_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'nrf_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'nrf_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'n1', apn:'internet', rating_group:NumberInt(1001),
          unit:'octets', quota_per_grant:NumberLong('1000'),
          validity_time:NumberInt(300), charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

create_body() {
    cat > "$TMP/body.json" <<JSON
{"invocationTimeStamp":"2026-12-14T15:00:00Z",
 "invocationSequenceNumber":0,
 "subscriberIdentifier":"imsi-$IMSI",
 "nfConsumerIdentification":{"nFName":"$NF_NAME","nodeFunctionality":"SMF"},
 "multipleUnitUsage":[{"ratingGroup":1001,
   "requestedUnit":{"totalVolume":1000}}],
 "pDUSessionChargingInformation":{"chargingId":900001,
   "pduSessionInformation":{"pduSessionID":11,"dnnId":"internet"}}}
JSON
}

seed
create_body

# ── registration ────────────────────────────────────────────────────
wait_state REGISTERED 15 && pass "NFRegister reaches REGISTERED" \
    || fail "NFRegister did not reach REGISTERED ($(chf_info | jinfo nrfRegistrationState))"

ID="$(chf_info | jinfo nfInstanceID)"
eq "$(dcount)" "1" "NRF discovery returns exactly one CHF"
eq "$(dfield nfInstanceId)" "$ID" "discovered instance id matches CHF"
eq "$(dfield nfType)" "CHF" "discovered NF type is CHF"
eq "$(dfield nfServices.0.serviceName)" "nchf-convergedcharging" \
   "discovered service is nchf-convergedcharging"
eq "$(dfield nfServices.0.versions.0.apiVersionInUri)" "v3" \
   "discovered API version is v3"
eq "$(dfield plmnList.0.mcc)" "460" "profile PLMN MCC"
eq "$(dfield heartBeatTimer)" "2" "NRF honours the requested heartbeat timer"

# ── heartbeat ───────────────────────────────────────────────────────
HB1="$(chf_info | jinfo nrfHeartbeatCount)"
sleep 6
HB2="$(chf_info | jinfo nrfHeartbeatCount)"
[ "$HB2" -gt "$HB1" ] && pass "NFUpdate heartbeat count increases ($HB1 -> $HB2)" \
    || fail "heartbeat count did not increase ($HB1 -> $HB2)"

# ── CHF restart: same identity, one instance ────────────────────────
stop_daemon
eq "$(dcount)" "0" "graceful CHF stop deregisters from the NRF"
start_daemon || fail "CHF did not restart"
wait_state REGISTERED 15 && pass "CHF re-registers after restart" \
    || fail "CHF did not re-register"
eq "$(chf_info | jinfo nfInstanceID)" "$ID" "NF instance id is stable across restart"
eq "$(dcount)" "1" "restart does not create a duplicate NF instance"

# ── NRF restart and 404 re-registration ─────────────────────────────
for p in $(nrf_pids); do kill -9 "$p" 2>/dev/null; done
for _ in $(seq 1 40); do [ -z "$(nrf_pids)" ] && break; sleep 0.1; done
start_nrf || fail "synthetic NRF did not restart"
# A fast NRF restart loses its in-memory instance; the next heartbeat gets 404
# and the CHF must re-register rather than staying silently unregistered.
for _ in $(seq 1 20); do
    [ "$(chf_info | jinfo nrfRegistrationState)" = "REGISTERED" ] && \
        [ "$(dcount)" = "1" ] && break
    sleep 1
done
eq "$(chf_info | jinfo nrfRegistrationState)" "REGISTERED" \
   "CHF reaches REGISTERED after NRF restart"
eq "$(dcount)" "1" "NRF restart yields one registration"
eq "$(dfield nfInstanceId)" "$ID" "re-registration keeps the same instance id"

# ── charging while discovery is down ────────────────────────────────
for p in $(nrf_pids); do kill -9 "$p" 2>/dev/null; done
for _ in $(seq 1 40); do [ -z "$(nrf_pids)" ] && break; sleep 0.1; done
sleep 8
S="$(chf_info | jinfo nrfRegistrationState)"
[ "$S" != "REGISTERED" ] && pass "registration expires when the NRF is gone ($S)" \
    || fail "state still REGISTERED without an NRF"
CODE="$(curl -sS --http2-prior-knowledge -m 5 -o "$TMP/create.json" -w '%{http_code}' \
    -H 'Content-Type: application/json' -X POST --data-binary @"$TMP/body.json" "$BASE$API")"
eq "$CODE" "201" "charging listener still works while discovery is down"

start_nrf || fail "synthetic NRF did not return"
wait_state REGISTERED 20 && pass "CHF re-registers when the NRF returns" \
    || fail "CHF did not recover registration"
eq "$(dcount)" "1" "recovery yields one registration"

# ── unsupported API version fails closed ────────────────────────────
sed 's/api_version: v1/api_version: v2/' "$YAML" > "$TMP/bad.yaml"
OUT="$(timeout 10 "$OCSD" -c "$TMP/bad.yaml" 2>&1)"
RC=$?
[ "$RC" != "0" ] && pass "unsupported NRF API version rejects startup" \
    || fail "unsupported API version was accepted"
printf '%s' "$OUT" | grep -q "unsupported nrf.api_version" \
    && pass "startup error names the unsupported API version" \
    || fail "missing API version diagnostic"

# ── final graceful deregistration ───────────────────────────────────
stop_daemon
eq "$(dcount)" "0" "final shutdown removes the CHF registration"

echo
echo "chf-nrf: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0