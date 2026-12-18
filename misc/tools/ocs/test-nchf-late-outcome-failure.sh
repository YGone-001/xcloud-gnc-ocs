#!/bin/bash
# test-nchf-late-outcome-failure.sh — late usage outcome must be durable first.
#
# For closed/missing resources a late nonzero invocation may return a durable
# unresolved disposition only after begin+groups+finish persisted state=1.
# Fault injection at begin/group/finish (bounded fail and daemon crash) proves:
#   * failure/crash never returns 410/404 as if a durable receipt existed
#   * partial state=0 outcome is resumed by the same identity/fingerprint
#   * a conflicting payload never overwrites; replay has no new effect
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ "${OCS_TEST_LATE_FAIL_MODE:-}" != "1" ]; then
    FAILED=0
    run_case(){
        local name="$1" point="$2" action="$3"
        echo "::group::late-outcome-failure $name"
        local out="/tmp/late-out-fail-$name.out"
        env OCS_TEST_CHF=1 OCS_TEST_LIFECYCLE=1 \
            OCS_TEST_LIFECYCLE_IMSI=999000000006640 \
            OCS_TEST_LIFECYCLE_INTERVAL=1 OCS_TEST_LIFECYCLE_INACTIVITY=600 \
            OCS_TEST_FAULT_POINT="$point" OCS_TEST_FAULT_ACTION="$action" \
            OCS_TEST_LATE_FAIL_MODE=1 OCS_TEST_LATE_FAIL_CASE="$name" \
            "$HERE/run-recon-isolated.sh" "$0" > "$out" 2>&1
        local rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'late-outcome-failure: passed=' "$out" &&
           ! grep -q 'late-outcome-failure:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    }
    run_case begin-fail  late-outcome-begin  fail
    run_case group-fail  late-outcome-group  fail
    run_case finish-fail late-outcome-finish fail
    run_case begin-crash late-outcome-begin  crash
    run_case group-crash late-outcome-group  crash
    run_case finish-crash late-outcome-finish crash
    echo ""
    echo "late-outcome-failure: cases=6 failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
IMSI=999000000006640
NF=11111111-2222-4333-8444-555555555555
ROOT="$(cd "$HERE/../../.." && pwd)"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/late-fail-XXXXXX")"
CASE="${OCS_TEST_LATE_FAIL_CASE:-}"
ACTION="${OCS_TEST_FAULT_ACTION:-}"
MARKER="${OCS_TEST_FAULT_MARKER:-}"

PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=late-outcome-failure::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

daemon_pids(){ pgrep -f -- "-c $YAML" 2>/dev/null; }
wait_daemon_gone(){
    local i
    for i in $(seq 1 80); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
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
            curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}

SEED_TS=2026-12-18T05:00:00Z; SEED_CHG=960; SEED_PDU=40
body(){
    python3 - "$1" "$IMSI" "$NF" "$SEED_TS" "$SEED_CHG" "$SEED_PDU" "$2" "$3" "$4" <<'PY'
import json,sys
out,imsi,nf,ts,chg,pdu,seq,total,req=sys.argv[1:10]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if total not in ("-",""):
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
post(){
    curl -sS --http2-prior-knowledge -m 8 -o "$TMP/out.json" -D "$TMP/h.txt" \
        -w '%{http_code}' -H 'Content-Type: application/json' -X POST \
        --data-binary @"$2" "$BASE$1" 2>/dev/null || true
}
loc_ref(){ awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'; }
cause(){ python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d.get("cause",""))' "$TMP/out.json" 2>/dev/null; }
snap(){ m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); var r=db.ocs_reservations.find({imsi:'$IMSI',state:'active'}).toArray(); print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+r.length+'/'+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));"; }
outcome_state(){ m "var o=db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:NumberInt(3),cc_request_number:NumberInt(2)}); print(o?String(o.state):'missing');"; }
outcome_field(){ m "var o=db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:NumberInt(3),cc_request_number:NumberInt(2)}); print(o?String(o.$1):'missing');"; }
outcome_group(){ m "var o=db.ocs_gy_request_outcomes.findOne({imsi:'$IMSI',cc_request_type:NumberInt(3),cc_request_number:NumberInt(2)}); print(o?String(o.groups[0].$1):'missing');"; }

seed(){
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'late_fail_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000000000',status:'active',plan_id:'late_fail_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong('10000'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10000'),voice_total:NumberLong('3600'),voice_used:NumberLong('0'),voice_reserved:NumberLong('0'),voice_available:NumberLong('3600'),sms_total:NumberLong('100'),sms_used:NumberLong('0'),sms_available:NumberLong('100'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'late_fail_plan',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}
set_quota(){ m "db.ocs_tariff_plans.updateOne({plan_id:'late_fail_plan'},{\$set:{quota_per_grant:NumberLong('$1'),'rules.0.quota_per_grant':NumberLong('$1')}})" >/dev/null; }
wait_closed(){
    local i
    for i in $(seq 1 60); do
        [ "$(m "var s=db.ocs_sessions.findOne({imsi:'$IMSI'}); print(s?s.state:'missing')")" = "closed" ] && return 0
        sleep 0.25
    done
    return 1
}

echo "== $CASE (point=$OCS_TEST_FAULT_POINT action=$ACTION) =="
seed
body "$TMP/create.json" 0 - 1800
eq "$(post "$API" "$TMP/create.json")" "201" "create accepted"
REF="$(loc_ref)"
eq "${#REF}" "32" "create ref length"
set_quota 0
body "$TMP/update.json" 1 1575 0
eq "$(post "$API/$REF" "$TMP/update.json")" "200" "zero+FUI update created HOLD 225"
eq "$(snap)" "1575/225/8200/1/true" "HOLD 225 reserved"
OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
m "db.ocs_sessions.updateOne({imsi:'$IMSI'},{\$set:{started_at:'$OLD',last_update_at:'$OLD'}})" >/dev/null
if wait_closed; then pass "cleanup closed resource"; else fail "cleanup did not close resource"; fi
eq "$(snap)" "1575/0/8425/0/true" "cleanup returned unspent HOLD"

body "$TMP/late.json" 2 184 0
if [ "$ACTION" = "fail" ]; then
    CODE="$(post "$API/$REF/release" "$TMP/late.json")"
    eq "$CODE" "503" "persistence failure is not a durable receipt"
    eq "$(cause)" "LATE_USAGE_OUTCOME_PERSIST_FAILED" "failure cause explicit"
    eq "$(outcome_state)" "$([ "$CASE" = "begin-fail" ] && echo missing || echo 0)" \
        "no completed outcome after persistence failure"
    eq "$(snap)" "1575/0/8425/0/true" "failure does not debit or release"
else
    CODE="$(post "$API/$REF/release" "$TMP/late.json")"
    eq "$CODE" "000" "crashing daemon dropped request instead of reporting receipt"
    for _ in $(seq 1 50); do [ -z "$(daemon_pids)" ] && break; sleep 0.1; done
    eq "$([ -z "$(daemon_pids)" ] && echo down || echo alive)" "down" "daemon exited at $OCS_TEST_FAULT_POINT"
    start_daemon || fail "daemon restart failed"
    if [ "$CASE" = "begin-crash" ]; then
        eq "$(outcome_state)" "missing" "crash before begin left no outcome"
    else
        eq "$(outcome_state)" "0" "crash mid-persist left partial state 0"
    fi
fi

# Same request identity/fingerprint resumes/completes exactly once.
CODE="$(post "$API/$REF/release" "$TMP/late.json")"
eq "$CODE" "410" "retry after failure/crash returns durable unresolved receipt"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "late unresolved disposition preserved"
eq "$(outcome_state)" "1" "outcome completed state 1"
eq "$(outcome_field cca_result)" "5012" "outcome result 5012"
eq "$(outcome_group used_octets)" "184" "outcome preserves used 184"
eq "$(outcome_group outcome_note)" "final_usage_unresolved_after_release" "outcome note preserved"
eq "$(snap)" "1575/0/8425/0/true" "balance remains unchanged after late outcome"

CODE="$(post "$API/$REF/release" "$TMP/late.json")"
eq "$CODE" "410" "exact replay returns same 410"
eq "$(cause)" "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE" "replay cause same"
eq "$(snap)" "1575/0/8425/0/true" "replay has no new financial effect"

body "$TMP/conflict.json" 2 185 0
CODE="$(post "$API/$REF/release" "$TMP/conflict.json")"
eq "$CODE" "400" "changed payload conflicts"
eq "$(cause)" "REQUEST_IDENTITY_CONFLICT" "conflict cause explicit"
eq "$(outcome_group used_octets)" "184" "conflict does not overwrite original outcome"
eq "$(snap)" "1575/0/8425/0/true" "conflict leaves balance unchanged"

echo ""
echo "late-outcome-failure: passed=$PASS failed=$FAIL case=$CASE"
[ "$FAIL" = "0" ] || exit 1
exit 0
