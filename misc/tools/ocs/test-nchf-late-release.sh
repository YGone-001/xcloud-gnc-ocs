#!/bin/bash
# test-nchf-late-release.sh — durable late Release contract after HOLD cleanup.
#
# Proves that a previously unseen Update/Release on a closed or missing Nchf
# resource is never treated as a successful settlement:
#   * genuine committed Release replay stays idempotent (204, one debit)
#   * late nonzero usage persists an unresolved outcome (410
#     FINAL_USAGE_UNRESOLVED_AFTER_RELEASE) without touching balance or a Gy
#     reservation sharing the account
#   * late zero usage records resource closure only
#   * missing session preserves the reported usage as unresolved
#   * replay/conflict/restart preserve the durable result
set -uo pipefail
if [ "${OCS_TEST_CHF_MODE:-}" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 \
        OCS_TEST_DIAMETER_PEER=1 \
        OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000006500 \
        OCS_TEST_LIFECYCLE_INTERVAL=1 OCS_TEST_LIFECYCLE_INACTIVITY=600 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
IMSI=999000000006500
NF=11111111-2222-4333-8444-555555555555
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="$OCS_TEST_WORKDIR"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
PEER="$ROOT/build-isolated/src/ocs/ocs-diameter-peer"
[ -x "$PEER" ] || PEER="$ROOT/build/src/ocs/ocs-diameter-peer"
[ -x "$PEER" ] || { echo "ABORT: ocs-diameter-peer missing" >&2; exit 2; }
TMP="$(mktemp -d "${TMPDIR:-/tmp}/nchf-late-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=late-release::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }
eqv(){ local got want msg="$3"; if [ "$1" = "$2" ]; then pass "$msg"; else fail "$msg (expected $2, got $1)"; fi; }

daemon_pids(){ pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon(){
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 50); do [ -z "$(daemon_pids)" ] && return 0; sleep 0.1; done
    return 1
}
start_daemon(){
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE ./ocsd -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && \
            curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 && \
            return 0
        sleep 0.25
    done
    return 1
}

TS="2026-12-18T00:00:00Z"
CHG=800
PDU=20
next_ids(){ TS="2026-12-18T01:${1}0:00Z"; CHG=$((800 + $1)); PDU=$((20 + $1)); }

seed(){
    local total="$1" quota="$2"
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_charging_operations.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'late_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000000000',status:'active',plan_id:'late_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong('$total'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('$total'),voice_total:NumberLong('3600'),voice_used:NumberLong('0'),voice_reserved:NumberLong('0'),voice_available:NumberLong('3600'),sms_total:NumberLong('100'),sms_used:NumberLong('0'),sms_available:NumberLong('100'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'late_plan',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'},
      {rule_id:'r2',apn:'internet',rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:'octets',quota_per_grant:NumberLong('$quota'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}
set_quota(){
    local q="$1"
    m "db.ocs_tariff_plans.updateOne({plan_id:'late_plan'},{\$set:{quota_per_grant:NumberLong('$q'),'rules.0.quota_per_grant':NumberLong('$q'),'rules.1.quota_per_grant':NumberLong('$q')}})" >/dev/null
}
body(){ # out seq total|request req [ul dl]
    python3 - "$1" "$IMSI" "$NF" "$TS" "$CHG" "$PDU" "$2" "$3" "$4" "${5:-}" "${6:-}" <<'PY'
import json,sys
out,imsi,nf,ts,chg,pdu,seq,total,req,ul,dl=sys.argv[1:12]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if ul or dl:
    unit["usedUnitContainer"]=[{"uplinkVolume":int(ul or 0),"downlinkVolume":int(dl or 0)}]
elif total not in ("-",""):
    unit["usedUnitContainer"]=[{"totalVolume":int(total)}]
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}
post(){ # path body -> echoes HTTP code; body in TMP/out.json
    curl -sS --http2-prior-knowledge -m 8 -o "$TMP/out.json" -D "$TMP/h.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST --data-binary @"$2" "$BASE$1"
}
loc_ref(){ awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'; }
body_json(){ python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d.get(sys.argv[2],""))' "$TMP/out.json" "$1"; }
cause(){ body_json cause; }
snap(){ m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); var r=db.ocs_reservations.find({imsi:'$IMSI',state:'active'}).toArray(); print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+r.length+'/'+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));"; }
resv_count(){ m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'active'}));"; }
outcome_group(){ # type num field
    m "var o=db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:NumberInt($1),cc_request_number:NumberInt($2)}); print(o?String(o.groups[0].$3):'missing');";
}
outcome_field(){ # type num field
    m "var o=db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:NumberInt($1),cc_request_number:NumberInt($2)}); print(o?String(o.$3):'missing');";
}
gy_peer(){ # sid args...
    local sid="$1"; shift
    timeout 60 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" "$@" 2>&1
}

trigger_cleanup(){ # assumes session exists; stop, backdate, start and wait closed
    stop_daemon || { fail "cleanup: daemon stop failed"; return 1; }
    OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
    m "db.ocs_sessions.updateMany({imsi:'$IMSI'},{\$set:{started_at:'$OLD',last_update_at:'$OLD'}})" >/dev/null
    start_daemon || { fail "cleanup: restart failed"; return 1; }
    local closed=0 st
    for _ in $(seq 1 60); do
        st="$(m "print(db.ocs_sessions.findOne({imsi:'$IMSI'}).state)")"
        [ "$st" = "closed" ] && { closed=1; break; }
        sleep 0.5
    done
    [ "$closed" = "1" ] || { fail "cleanup: stale session not closed (state=$st)"; return 1; }
    return 0
}

create_update_hold(){ # seq ids already set; creates hold 225 from 1800/1575
    body "$TMP/create.json" 0 - 1800
    local code; code="$(post "$API" "$TMP/create.json")"
    eq "$code" "201" "create accepted"
    REF="$(loc_ref 1)"
    eq "${#REF}" "32" "create reference length 32"
    # fix message text
    set_quota 0
    body "$TMP/update.json" 1 1575 0
    code="$(post "$API/$REF" "$TMP/update.json")"
    eq "$code" "200" "zero+FUI update creates HOLD 225"
    eq "$(snap)" "1575/225/8200/1/true" "HOLD 225 reserved before final usage"
}

# ---------------------------------------------------------------------------
# Case A: genuine committed Release replay and conflict
# ---------------------------------------------------------------------------
echo "== A: committed Release replay baseline =="
next_ids 1
seed 10000 1800
create_update_hold
body "$TMP/release.json" 2 184 0 80 104
CODE="$(post "$API/$REF/release" "$TMP/release.json")"
eq "$CODE" "204" "A committed Release 80UL+104DL accepted"
eq "$(snap)" "1759/0/8241/0/true" "A debit 1759 returned 41 zero outstanding"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).used_octets+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).released_octets)")" \
   "184 41" "A HOLD receipt exact 184/41"
CODE="$(post "$API/$REF/release" "$TMP/release.json")"
eq "$CODE" "204" "A committed Release replay idempotent"
eq "$(snap)" "1759/0/8241/0/true" "A replay no second debit"
body "$TMP/release-bad.json" 2 185 0
CODE="$(post "$API/$REF/release" "$TMP/release-bad.json")"
eq "$CODE" "400" "A changed payload same identity rejected"
eq "$(cause)" "REQUEST_IDENTITY_CONFLICT" "A conflict cause explicit"
eq "$(snap)" "1759/0/8241/0/true" "A conflict leaves balance unchanged"
# Backdated restart with lifecycle scan after committed Release stays inert.
stop_daemon || fail "A restart stop failed"
OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
m "db.ocs_sessions.updateMany({imsi:'$IMSI'},{\$set:{started_at:'$OLD',last_update_at:'$OLD'}})" >/dev/null
start_daemon || fail "A restart failed"
sleep 2
eq "$(snap)" "1759/0/8241/0/true" "A committed release unchanged by lifecycle restart"

# ---------------------------------------------------------------------------
# Case B: late nonzero Release after HOLD cleanup + Gy sharing the account
# ---------------------------------------------------------------------------
echo "== B: late nonzero Release after cleanup with Gy reservation =="
next_ids 2
seed 10000 1800
create_update_hold
trigger_cleanup || true
eq "$(snap)" "1575/0/8425/0/true" "B cleanup returned unspent HOLD 225"
eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).state+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).hold_state+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).final_usage_missing)")" \
   "settled released_without_final_usage true" "B HOLD records missing-final-usage evidence"
set_quota 5000
GY_SID="gy-late-b"
GY_OUT="$(gy_peer "$GY_SID" --requested 5000 --skip-terminate)"
eq "$?" "0" "B Gy session established while Nchf resource closed"
printf '%s\n' "$GY_OUT" | grep -q 'RESULT I .*granted=5000' && pass "B Gy grant 5000" || fail "B Gy grant 5000"
eq "$(snap)" "1575/5000/3425/1/true" "B Gy reservation shares the same account"
body "$TMP/late.json" 2 184 0
CODE="$(post "$API/$REF/release" "$TMP/late.json")"
eq "$CODE" "410" "B late nonzero Release refused with 410"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "B explicit unresolved cause"
eq "$(snap)" "1575/5000/3425/1/true" "B late tail does not debit Gy reservation"
eq "$(outcome_field 3 2 cca_result)" "5012" "B late outcome result 5012"
eq "$(outcome_group 3 2 used_octets)" "184" "B reported usage 184 preserved"
eq "$(outcome_group 3 2 outcome_note)" "final_usage_unresolved_after_release" "B unresolved note visible"
BODY_BEFORE="$(cat "$TMP/out.json")"
CODE="$(post "$API/$REF/release" "$TMP/late.json")"
eq "$CODE" "410" "B late Release replay stays 410"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "B replay cause same"
eq "$(cat "$TMP/out.json")" "$BODY_BEFORE" "B replay body idempotent"
eq "$(snap)" "1575/5000/3425/1/true" "B replay leaves balance unchanged"
body "$TMP/late-bad.json" 2 185 0
CODE="$(post "$API/$REF/release" "$TMP/late-bad.json")"
eq "$CODE" "400" "B changed payload under same identity conflicts"
eq "$(cause)" "REQUEST_IDENTITY_CONFLICT" "B late conflict cause"
eq "$(outcome_group 3 2 used_octets)" "184" "B conflict does not overwrite original tail"
stop_daemon && pass "B restart stop" || fail "B restart stop"
start_daemon && pass "B restart start" || fail "B restart start"
CODE="$(post "$API/$REF/release" "$TMP/late.json")"
eq "$CODE" "410" "B late replay after restart stays 410"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "B restart replay cause same"
eq "$(snap)" "1575/5000/3425/1/true" "B restart replay balance unchanged"
GY_T="$(gy_peer "$GY_SID" --skip-initial --start-number 1 --terminate-used 1000)"
eq "$?" "0" "B Gy terminate after late refusal"
eq "$(snap)" "2575/0/7425/0/true" "B Gy debit 1000/release 4000 leaves unresolved tail uncharged"
eq "$(outcome_group 3 2 outcome_note)" "final_usage_unresolved_after_release" "B unresolved exposure retained after Gy release"

# ---------------------------------------------------------------------------
# Case C: late zero report is resource closure, not settlement success
# ---------------------------------------------------------------------------
echo "== C: late zero report after cleanup =="
next_ids 3
seed 10000 1800
create_update_hold
trigger_cleanup || true
body "$TMP/zero.json" 2 - 0
CODE="$(post "$API/$REF/release" "$TMP/zero.json")"
eq "$CODE" "410" "C late zero Release refused as resource closure"
eq "$(cause)" "CHARGING_DATA_RESOURCE_RELEASED" "C closure cause explicit"
eq "$(snap)" "1575/0/8425/0/true" "C zero closure leaves balance unchanged"
eq "$(outcome_group 3 2 outcome_note)" "resource_released_zero_tail" "C zero closure outcome recorded"
eq "$(outcome_group 3 2 used_octets)" "0" "C zero closure records zero usage"
CODE="$(post "$API/$REF/release" "$TMP/zero.json")"
eq "$CODE" "410" "C zero replay stays 410"
eq "$(cause)" "CHARGING_DATA_RESOURCE_RELEASED" "C zero replay cause same"
body "$TMP/zero-bad.json" 2 5 0
CODE="$(post "$API/$REF/release" "$TMP/zero-bad.json")"
eq "$CODE" "400" "C conflicting payload under same zero identity rejected"
eq "$(outcome_group 3 2 used_octets)" "0" "C conflict preserves zero closure outcome"

# ---------------------------------------------------------------------------
# Case D: missing session preserves nonzero usage and zero closure
# ---------------------------------------------------------------------------
echo "== D: missing session late reports =="
next_ids 4
seed 10000 1800
create_update_hold
trigger_cleanup || true
m "db.ocs_sessions.deleteMany({imsi:'$IMSI'})" >/dev/null
body "$TMP/late50.json" 3 50 0
CODE="$(post "$API/$REF/release" "$TMP/late50.json")"
eq "$CODE" "410" "D missing session nonzero late Release refused"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "D missing session unresolved cause"
eq "$(snap)" "1575/0/8425/0/true" "D missing session tail never debits balance"
eq "$(outcome_group 3 3 used_octets)" "50" "D missing session preserves 50 octets"
eq "$(outcome_group 3 3 outcome_note)" "final_usage_unresolved_after_release" "D missing session unresolved note"
CODE="$(post "$API/$REF/release" "$TMP/late50.json")"
eq "$CODE" "410" "D missing session replay stays 410"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "D missing session replay cause"
body "$TMP/late0.json" 4 - 0
CODE="$(post "$API/$REF/release" "$TMP/late0.json")"
eq "$CODE" "404" "D missing session zero late Release returns 404"
eq "$(cause)" "CHARGING_DATA_REF_NOT_FOUND" "D missing zero cause"
eq "$(snap)" "1575/0/8425/0/true" "D missing zero leaves balance unchanged"
eq "$(outcome_group 3 4 outcome_note)" "resource_missing_zero_tail" "D missing zero closure recorded"

echo
echo "nchf-late-release: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
