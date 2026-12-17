#!/bin/bash
# test-nchf-final-usage-crash.sh — crash before/after every financial write
# in the Nchf termination-hold Update and final Release settlement.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"

if [ -z "${OCS_CRASH_INNER:-}" ]; then
    # Outer coordinator: one disposable isolated environment per boundary.
    SPECS=(
      "update:after-outcome-begin:1"
      "update:after-settle-claim:0"
      "update:before-settle-delta:0"
      "update:after-settle-delta:0"
      "update:before-settle-finalise:0"
      "update:after-service-settle:0"
      "update:before-outcome-finish:1"
      "update:after-outcome-finish:1"
      "release:after-outcome-begin:2"
      "release:after-settle-claim:1"
      "release:before-settle-delta:1"
      "release:after-settle-delta:1"
      "release:before-settle-finalise:1"
      "release:after-service-settle:1"
      "release:before-outcome-finish:2"
      "release:after-outcome-finish:2"
    )
    if [ -n "${OCS_CRASH_POINTS:-}" ]; then
        IFS=',' read -r -a SPECS <<< "$OCS_CRASH_POINTS"
    fi
    FAILED=0
    TOTAL=0
    for spec in "${SPECS[@]}"; do
        case=${spec%%:*}
        rest=${spec#*:}
        point=${rest%%:*}
        skip=${rest##*:}
        echo "=== chf final-usage crash case=$case point=$point skip=$skip"
        OCS_TEST_CHF=1 OCS_TEST_CHF_MODE=1 OCS_TEST_USAGE_SCHEMA=service \
        OCS_CRASH_INNER=1 OCS_CRASH_CASE="$case" \
        OCS_TEST_FAULT_POINT="$point" OCS_TEST_FAULT_ACTION=crash \
        OCS_TEST_FAULT_SKIP="$skip" \
            "$HERE/run-recon-isolated.sh" "$0" "$case" "$point" \
            > "/tmp/chf-final-crash-$case-$point.log" 2>&1
        rc=$?
        TOTAL=$((TOTAL + 1))
        if [ "$rc" = "0" ]; then
            echo "PASS  $case $point"
        else
            echo "FAIL  $case $point (rc=$rc)"
            tail -30 "/tmp/chf-final-crash-$case-$point.log"
            FAILED=$((FAILED + 1))
        fi
    done
    echo "chf final-usage crash: $((TOTAL - FAILED))/$TOTAL passed"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

CASE="${OCS_CRASH_CASE:?}"
POINT="${2:-}"
URI="$OCS_TEST_MONGODB_URI"
BASE="$OCS_TEST_CHF_URL"
API=/nchf-convergedcharging/v3/chargingdata
OCSD="$ROOT/install-isolated/bin/ocsd"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"
NF=11111111-2222-4333-8444-555555555555
IMSI=999000000006100
TMP="$(mktemp -d "${TMPDIR:-/tmp}/nchf-crash-XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){ echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1"; }

seed(){
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'nchf_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000000000',status:'active',plan_id:'nchf_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong('10000'),data_used:NumberLong('0'),data_reserved:NumberLong('0'),data_available:NumberLong('10000'),version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'nchf_crash_plan',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),rules:[
      {rule_id:'r1',apn:'internet',rating_group:NumberInt(1001),unit:'octets',quota_per_grant:NumberLong('1800'),validity_time:NumberInt(300),charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}
zero_plan(){
    m "db.ocs_tariff_plans.updateOne({plan_id:'nchf_crash_plan'},{\$set:{quota_per_grant:NumberLong('0'),'rules.0.quota_per_grant':NumberLong('0')}})" >/dev/null
}
body(){
    local out="$1" seq="$2" total="$3" req="$4" ul="${5:-}" dl="${6:-}"
    python3 - "$out" "$IMSI" "$NF" "$seq" "$total" "$req" "$ul" "$dl" <<'PY'
import json,sys
out,imsi,nf,seq,total,req,ul,dl=sys.argv[1:9]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if ul or dl:
    unit["usedUnitContainer"]=[{"uplinkVolume":int(ul or 0),"downlinkVolume":int(dl or 0)}]
elif total not in ("-",""):
    unit["usedUnitContainer"]=[{"totalVolume":int(total)}]
doc={"invocationTimeStamp":"2026-12-17T06:00:00Z","invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":711,
        "pduSessionInformation":{"pduSessionID":11,"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}
post(){
    curl -sS --http2-prior-knowledge -m 6 -o "$TMP/out.json" \
        -D "$TMP/h.txt" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST \
        --data-binary @"$2" "$BASE$1" 2>/dev/null || true
}
loc_ref(){
    awk 'tolower($1)=="location:" {print $2}' "$TMP/h.txt" | tr -d '\r' | awk -F/ '{print $NF}'
}
snap(){
    m "
    const b=db.ocs_balances.findOne({imsi:'$IMSI'});
    const r=db.ocs_reservations.find({imsi:'$IMSI',state:'active'}).toArray();
    print(b.data_used+' '+b.data_reserved+' '+b.data_available+' '+r.length+' '+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));
    "
}
daemon_pids(){ pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon(){
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 50); do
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
            curl -sf -m 1 "$OCS_TEST_OCS_HTTP/chf-info" >/dev/null 2>&1 && \
            return 0
        sleep 0.25
    done
    return 1
}

seed
body "$TMP/create.json" 0 - 1800
eq "$(post "$API" "$TMP/create.json")" "201" "create accepted"
REF="$(loc_ref)"
eq "${#REF}" "32" "create reference obtained"
zero_plan
body "$TMP/update.json" 1 1575 0
if [ "$CASE" = "update" ]; then
    CODE="$(post "$API/$REF" "$TMP/update.json")"
    eq "$CODE" "000" "update died at $POINT"
else
    eq "$(post "$API/$REF" "$TMP/update.json")" "200" "baseline update accepted"
    body "$TMP/release.json" 2 - 0 80 104
    CODE="$(post "$API/$REF/release" "$TMP/release.json")"
    eq "$CODE" "000" "release died at $POINT"
fi
for _ in $(seq 1 100); do
    [ -s "$MARKER" ] && break
    [ -z "$(daemon_pids)" ] && break
    sleep 0.05
done
if grep -q "point=$POINT" "$MARKER" 2>/dev/null; then
    pass "failpoint $POINT reached"
else
    fail "failpoint marker missing ($(cat "$MARKER" 2>/dev/null | tr '\n' ' '))"
fi
stop_daemon && pass "crashed daemon gone" || fail "crashed daemon still running"
INV="$(snap | awk '{print $5}')"
eq "$INV" "true" "intermediate balance invariant true"
AVAIL="$(m "print(db.ocs_balances.findOne({imsi:'$IMSI'}).data_available)")"
if [ "$AVAIL" -lt 0 ] 2>/dev/null; then fail "intermediate availability negative"; else pass "intermediate availability non-negative"; fi

start_daemon && pass "fresh daemon started for recovery" || fail "restarted daemon not ready"

if [ "$CASE" = "update" ]; then
    eq "$(post "$API/$REF" "$TMP/update.json")" "200" "replayed update after crash"
    eq "$(snap "$IMSI")" "1575 225 8200 1 true" "update crash recovery holds 225 once"
    eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',grant_cc_request_type:'HOLD',state:'active',reserved_octets:225}))")" \
       "1" "single HOLD reservation after update crash"
    eq "$(m "print(db.ocs_gy_request_outcomes.find({imsi:'$IMSI',cc_request_type:2}).toArray().map(x=>x.state).join(','))")" \
       "1" "update outcome committed once"
    eq "$(post "$API/$REF" "$TMP/update.json")" "200" "second update replay idempotent"
    eq "$(snap "$IMSI")" "1575 225 8200 1 true" "second update replay no extra hold"
    body "$TMP/release.json" 2 - 0 80 104
    eq "$(post "$API/$REF/release" "$TMP/release.json")" "204" "release after recovered update"
else
    eq "$(post "$API/$REF/release" "$TMP/release.json")" "204" "replayed release after crash"
    eq "$(snap "$IMSI")" "1759 0 8241 0 true" "release crash recovery debits 1759 once"
    eq "$(m "print(db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).settle_debit+' '+db.ocs_reservations.findOne({imsi:'$IMSI',grant_cc_request_type:'HOLD'}).released_octets)")" \
       "184 41" "release HOLD receipt exact once"
    eq "$(m "print(db.ocs_gy_request_outcomes.find({imsi:'$IMSI',cc_request_type:3}).toArray().map(x=>x.state).join(','))")" \
       "1" "release outcome committed once"
    eq "$(post "$API/$REF/release" "$TMP/release.json")" "204" "second release replay idempotent"
fi
eq "$(snap "$IMSI")" "1759 0 8241 0 true" "final balance exact after recovery"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "2" \
   "update and release usage evidence persisted once each"

echo "chf-final-usage-crash inner case=$CASE point=$POINT: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0
