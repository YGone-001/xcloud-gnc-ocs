#!/bin/bash
# test-renewal-ownership.sh — protocol-5 renewal vs cleanup ownership.
#
# A renewal installs a durable session admission token before any source/target
# mutation.  While held at after-renew-admit:
#   * cleanup cannot claim the session (admission_count blocks the CAS)
#   * the source reservation is not yet settled and no target reservation exists
# After release the atomic protocol-5 renewal commits (carry + target), the
# admission is released, and normal cleanup settles the target once.
# A cleanup-first claim (held before-session-close) makes a later CCR-U fail
# admission, create no active reservation and return 5012 (no grant).
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ "${OCS_TEST_RENEW_OWN_MODE:-}" != "1" ]; then
    INNER="$0"
    FAILED=0
    run_case() {
        local name="$1"; shift
        echo "::group::renewal-ownership $name"
        local out="/tmp/renewal-own-$name.out"
        env "$@" OCS_TEST_RENEW_OWN_MODE=1 OCS_TEST_RENEW_OWN_CASE="$name" \
            "$HERE/run-recon-isolated.sh" "$INNER" > "$out" 2>&1
        local rc=$?
        cat "$out"
        echo "::endgroup::"
        if [ "$rc" = "0" ] && grep -q 'renewal-ownership: passed=' "$out" &&
           ! grep -q 'renewal-ownership:.*failed=[1-9]' "$out"; then
            echo "PASS  case $name"
        else
            echo "FAIL  case $name (rc=$rc)"
            FAILED=$((FAILED + 1))
        fi
    }
    run_case gy-cleanup-hold \
        OCS_TEST_DIAMETER_PEER=1 OCS_TEST_LIFECYCLE=1 \
        OCS_TEST_LIFECYCLE_IMSI=999000000006610 \
        OCS_TEST_LIFECYCLE_INTERVAL=1 OCS_TEST_LIFECYCLE_INACTIVITY=600 \
        OCS_TEST_FAULT_POINT=after-renew-admit OCS_TEST_FAULT_ACTION=hold
    run_case nchf-cleanup-hold \
        OCS_TEST_CHF=1 OCS_TEST_LIFECYCLE=1 \
        OCS_TEST_LIFECYCLE_IMSI=999000000006620 \
        OCS_TEST_LIFECYCLE_INTERVAL=1 OCS_TEST_LIFECYCLE_INACTIVITY=600 \
        OCS_TEST_FAULT_POINT=after-renew-admit OCS_TEST_FAULT_ACTION=hold
    run_case cleanup-wins-gy \
        OCS_TEST_DIAMETER_PEER=1 OCS_TEST_LIFECYCLE=1 \
        OCS_TEST_LIFECYCLE_IMSI=999000000006630 \
        OCS_TEST_LIFECYCLE_INTERVAL=1 OCS_TEST_LIFECYCLE_INACTIVITY=600 \
        OCS_TEST_FAULT_POINT=before-session-close OCS_TEST_FAULT_ACTION=hold
    echo ""
    echo "renewal-ownership: cases=3 failed=$FAILED"
    [ "$FAILED" = "0" ] || exit 1
    exit 0
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
URI="$OCS_TEST_MONGODB_URI"
BASE="${OCS_TEST_CHF_URL:-}"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
MARKER="${OCS_TEST_FAULT_MARKER:-}"
RELEASE="${OCS_TEST_FAULT_RELEASE:-}"
CASE="${OCS_TEST_RENEW_OWN_CASE:-}"

PASS=0; FAIL=0
pass(){ echo "PASS  $1"; PASS=$((PASS + 1)); }
fail(){
    echo "FAIL  $1"; FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=renewal-ownership::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq(){ if [ "$1" = "$2" ]; then pass "$3"; else fail "$3 (expected $2, got $1)"; fi; }
m(){ mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }
snap(){
    m "var b=db.ocs_balances.findOne({imsi:'$1'}); var r=db.ocs_reservations.find({imsi:'$1',state:'active'}).toArray(); print(b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+r.length+'/'+(Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available)===Number(b.data_total)));"
}
scan_count(){ curl -s "$OCS_TEST_OCS_HTTP/metrics" | awk '/^ocs_gy_lifecycle_scan_total /{print $2}' | tail -1; }
events_wait(){ # file pattern timeout_tenths
    local f="$1" p="$2" n="$3" i
    for i in $(seq 1 "$n"); do
        grep -q "$p" "$f" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

if [ -z "$MARKER" ] || [ "$OCS_TEST_FAULT_ACTION" != "hold" ]; then
    echo "ABORT: this suite needs hold failpoint marker/release" >&2; exit 2
fi

seed(){ # imsi plan quota total
    local imsi="$1" plan="$2" quota="$3" total="$4"
    m "
    db.ocs_subscribers.deleteMany({imsi:'$imsi'});
    db.ocs_balances.deleteMany({imsi:'$imsi'});
    db.ocs_sessions.deleteMany({imsi:'$imsi'});
    db.ocs_reservations.deleteMany({imsi:'$imsi'});
    db.ocs_usage_records.deleteMany({imsi:'$imsi'});
    db.ocs_gy_allocations.deleteMany({imsi:'$imsi'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$imsi'});
    db.ocs_tariff_plans.deleteMany({plan_id:'$plan'});
    db.ocs_subscribers.insertOne({imsi:'$imsi', msisdn:'999000000000',
        status:'active', plan_id:'$plan'});
    db.ocs_balances.insertOne({imsi:'$imsi',
        data_total:NumberLong('$total'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('$total'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'$plan',
        quota_per_grant:NumberLong('$quota'), validity_time:NumberInt(300),
        rules:[
          {rule_id:'r1', apn:'internet', rating_group:NumberInt(1001),
           unit:'octets', quota_per_grant:NumberLong('$quota'),
           validity_time:NumberInt(300), charging_type:'data_volume'},
          {rule_id:'r2', apn:'internet', rating_group:NumberInt(1001),
           service_identifier:NumberInt(1), unit:'octets',
           quota_per_grant:NumberLong('$quota'), validity_time:NumberInt(300),
           charging_type:'data_volume'}]});
    " >/dev/null 2>&1
}

case_gy_cleanup_hold(){
    local IMSI=999000000006610 PLAN=renew_own_gy SID='renew-own-gy;1'
    local OLD NOW LOG="$WORK/renew-own-gy-peer.log" PEER_PID
    OLD="$(date -u -d '3 hours ago' +%FT%TZ)"; NOW="$(date -u +%FT%TZ)"
    seed "$IMSI" "$PLAN" 1000 10000
    m "
    db.ocs_balances.updateOne({imsi:'$IMSI'},{\$set:{data_reserved:NumberLong('800'),data_available:NumberLong('9200')}});
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'internet',
        state:'active', interface_type:'gy', cc_request_number:NumberInt(0),
        granted_total:NumberLong('800'), used_total:NumberLong('0'),
        started_at:'$NOW', last_update_at:'$NOW'});
    db.ocs_reservations.insertOne({session_id:'$SID', imsi:'$IMSI',
        apn:'internet', charging_type:'data_volume',
        service_key:'apn:696e7465726e6574|rg:1001|si:1',
        grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong('800'), used_octets:NumberLong('0'),
        released_octets:NumberLong('0'), overuse_octets:NumberLong('0'),
        granted_octets:NumberLong('800'), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false,
        final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), rating_group_present:true,
        service_identifier_present:true, tariff_rule_id:'r2',
        state:'active', created_at:'$NOW', updated_at:'$NOW'});
    " >/dev/null 2>&1

    timeout 40 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" \
        --skip-initial --update-used 200 --skip-terminate --start-number 1 \
        --expect-update 2001 > "$LOG" 2>&1 &
    PEER_PID=$!

    if events_wait "$MARKER" 'point=after-renew-admit' 600; then
        pass "renewal reached durable admission barrier"
    else
        fail "renewal never reached after-renew-admit"
    fi
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state+' '+s.admission_count)")" \
        "active 1" "session active with renewal admission"
    eq "$(snap "$IMSI")" "0/800/9200/1/true" \
        "atomic path has not settled source or created target before release"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID'}))")" \
        "1" "no target reservation exists at admission barrier"

    SCAN_BEFORE="$(scan_count)"
    m "db.ocs_sessions.updateOne({session_id:'$SID'},{\$set:{last_update_at:'$OLD'}})" >/dev/null
    for _ in $(seq 1 60); do
        [ "$(scan_count)" != "$SCAN_BEFORE" ] && break
        sleep 0.25
    done
    sleep 1
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state+' '+s.admission_count)")" \
        "active 1" "cleanup cannot claim while renewal admission is held"
    eq "$(snap "$IMSI")" "0/800/9200/1/true" "cleanup left source and balance untouched"
    if [ "$(scan_count)" != "$SCAN_BEFORE" ]; then
        pass "lifecycle scan ran during renewal hold"
    else
        fail "no lifecycle scan during renewal hold ($SCAN_BEFORE -> $(scan_count))"
    fi

    : > "$RELEASE"
    wait "$PEER_PID"; local PRC=$?
    eq "$PRC" "0" "renewal Update completed after release"
    if grep -q '^RESULT U result=2001 ' "$LOG"; then
        pass "renewal Update answered 2001"
    else
        fail "renewal response unexpected: $(grep '^RESULT' "$LOG" | tr '\n' ' ')"
    fi
    local GRANTED
    GRANTED="$(awk '$1=="RESULT" && $2=="U" {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}' "$LOG")"
    if [ "$GRANTED" = "1000" ]; then
        pass "renewal response carries full policy grant 1000"
    elif [ "$GRANTED" = "0" ]; then
        # Post-commit cleanup may close the session before the CCA is built;
        # the response must withhold the stale grant, while the committed
        # renewal target must still exist with the full granted amount.
        pass "renewal response withheld grant after post-commit cleanup"
    else
        fail "renewal response granted unexpected value '$GRANTED'"
    fi
    eq "$(m "var r=db.ocs_reservations.findOne({session_id:'$SID',grant_cc_request_type:'UPDATE'}); print(r?String(r.granted_octets):'missing')")" \
        "1000" "committed renewal target carries full granted 1000"
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.admission_count||0)")" \
        "0" "renewal admission released after commit"

    for _ in $(seq 1 100); do
        [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
        sleep 0.2
    done
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
        "closed" "session closed after renewal admission release"
    eq "$(snap "$IMSI")" "200/0/9800/0/true" "final renewal carry settled exactly once"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
        "2" "source and renewed target both settled"
}

nchf_body(){ # out seq used requested
    python3 - "$1" "$IMSI" "$NF" "$TS" "$CHG" "$PDU" "$2" "$3" "$4" <<'PY'
import json,sys
out,imsi,nf,ts,chg,pdu,seq,used,req=sys.argv[1:10]
unit={"ratingGroup":1001,"requestedUnit":{"totalVolume":int(req)}}
if int(used)>0:
    unit["usedUnitContainer"]=[{"totalVolume":int(used)}]
doc={"invocationTimeStamp":ts,"invocationSequenceNumber":int(seq),
     "subscriberIdentifier":"imsi-"+imsi,
     "nfConsumerIdentification":{"nFName":nf,"nodeFunctionality":"SMF"},
     "multipleUnitUsage":[unit],
     "pDUSessionChargingInformation":{"chargingId":int(chg),
        "pduSessionInformation":{"pduSessionID":int(pdu),"dnnId":"internet"}}}
json.dump(doc,open(out,"w"))
PY
}

case_nchf_cleanup_hold(){
    local IMSI=999000000006620 PLAN=renew_own_nchf NF=11111111-2222-4333-8444-555555555555
    local TS=2026-12-18T03:00:00Z CHG=950 PDU=30 TMP
    local REF SID OLD NOW
    [ -n "$BASE" ] || { fail "CHF URL missing"; return; }
    TMP="$(mktemp -d "${TMPDIR:-/tmp}/renew-own-nchf-XXXXXX")"
    trap 'rm -rf "$TMP"' RETURN 2>/dev/null || true
    OLD="$(date -u -d '3 hours ago' +%FT%TZ)"; NOW="$(date -u +%FT%TZ)"
    seed "$IMSI" "$PLAN" 1000 10000
    nchf_body "$TMP/create.json" 0 0 1000
    CODE="$(curl -sS --http2-prior-knowledge -m 8 -o "$TMP/c.out" -D "$TMP/c.h" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST --data-binary @"$TMP/create.json" \
        "$BASE/nchf-convergedcharging/v3/chargingdata")"
    eq "$CODE" "201" "Nchf Create established renewal source"
    REF="$(awk 'tolower($1)=="location:" {print $2}' "$TMP/c.h" | tr -d '\r' | awk -F/ '{print $NF}')"
    SID="chf-$REF"
    eq "$(snap "$IMSI")" "0/1000/9000/1/true" "Nchf source reserved 1000"

    nchf_body "$TMP/update.json" 1 200 0
    ( curl -sS --http2-prior-knowledge -m 15 -o "$TMP/u.out" -D "$TMP/u.h" -w '%{http_code}' \
        -H 'Content-Type: application/json' -X POST --data-binary @"$TMP/update.json" \
        "$BASE/nchf-convergedcharging/v3/chargingdata/$REF" > "$TMP/u.code" ) &
    UPID=$!

    if events_wait "$MARKER" 'point=after-renew-admit' 600; then
        pass "Nchf Update reached durable admission barrier"
    else
        fail "Nchf Update never reached after-renew-admit"
    fi
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state+' '+s.admission_count)")" \
        "active 1" "Nchf session active with renewal admission"
    eq "$(snap "$IMSI")" "0/1000/9000/1/true" \
        "Nchf atomic path not settled/created before release"

    # Nchf HTTP handlers serialize on the OCS event loop; the barrier itself
    # proves the durable admission exists before any source/target mutation.
    # Cleanup is driven after release by the normal lifecycle scan.
    : > "$RELEASE"
    wait "$UPID" 2>/dev/null
    UCODE="$(cat "$TMP/u.code" 2>/dev/null)"
    eq "$UCODE" "200" "Nchf renewal Update completed after release"
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.admission_count||0)")" \
        "0" "Nchf renewal admission released after commit"
    m "db.ocs_sessions.updateOne({session_id:'$SID'},{\$set:{last_update_at:'$OLD'}})" >/dev/null

    for _ in $(seq 1 100); do
        [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
        sleep 0.2
    done
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
        "closed" "Nchf session closed after renewal admission release"
    eq "$(snap "$IMSI")" "200/0/9800/0/true" "Nchf renewal carry settled exactly once"
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
        "2" "Nchf source and target both settled"
}

case_cleanup_wins_gy(){
    local IMSI=999000000006630 PLAN=renew_own_cleanup SID='renew-own-cleanup;1'
    local OLD NOW LOG="$WORK/renew-own-cleanup-peer.log"
    OLD="$(date -u -d '3 hours ago' +%FT%TZ)"; NOW="$(date -u +%FT%TZ)"
    seed "$IMSI" "$PLAN" 1000 10000
    m "
    db.ocs_balances.updateOne({imsi:'$IMSI'},{\$set:{data_reserved:NumberLong('800'),data_available:NumberLong('9200')}});
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'internet',
        state:'active', interface_type:'gy', cc_request_number:NumberInt(0),
        granted_total:NumberLong('800'), used_total:NumberLong('0'),
        started_at:'$OLD', last_update_at:'$OLD'});
    db.ocs_reservations.insertOne({session_id:'$SID', imsi:'$IMSI',
        apn:'internet', charging_type:'data_volume',
        service_key:'apn:696e7465726e6574|rg:1001|si:1',
        grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong('800'), used_octets:NumberLong('0'),
        released_octets:NumberLong('0'), overuse_octets:NumberLong('0'),
        granted_octets:NumberLong('800'), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false,
        final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), rating_group_present:true,
        service_identifier_present:true, tariff_rule_id:'r2',
        state:'active', created_at:'$OLD', updated_at:'$OLD'});
    " >/dev/null 2>&1

    if events_wait "$MARKER" 'point=before-session-close' 600; then
        pass "cleanup claimed stale session and reached close window"
    else
        fail "cleanup never reached before-session-close"
    fi
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
        "closing" "cleanup owns the session"
    eq "$(snap "$IMSI")" "0/0/10000/0/true" "cleanup settled source before close window"

    timeout 30 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" \
        --skip-initial --update-used 200 --skip-terminate --start-number 1 \
        --expect-update 5012 > "$LOG" 2>&1
    PRC=$?
    eq "$PRC" "0" "late renewal while cleanup owns session was answered"
    if grep -q '^RESULT U result=5012 .*granted=0' "$LOG"; then
        pass "cleanup-first renewal refused with no grant"
    else
        fail "late renewal response unexpected: $(grep '^RESULT' "$LOG" | tr '\n' ' ')"
    fi
    eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID'}))")" \
        "1" "cleanup-first refused renewal created no target reservation"
    eq "$(snap "$IMSI")" "0/0/10000/0/true" "refused renewal changed no balance"

    : > "$RELEASE"
    for _ in $(seq 1 100); do
        [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
        sleep 0.2
    done
    eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
        "closed" "cleanup closed session after release"
}

case "$CASE" in
    gy-cleanup-hold) case_gy_cleanup_hold ;;
    nchf-cleanup-hold) case_nchf_cleanup_hold ;;
    cleanup-wins-gy) case_cleanup_wins_gy ;;
    *) echo "ABORT: unknown case '$CASE'" >&2; exit 2 ;;
esac

echo ""
echo "renewal-ownership: passed=$PASS failed=$FAIL case=$CASE"
[ "$FAIL" = "0" ] || exit 1
exit 0
