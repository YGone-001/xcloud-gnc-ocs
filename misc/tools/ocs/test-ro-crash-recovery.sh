#!/bin/bash
# test-ro-crash-recovery.sh — Ro voice debit/swap crash, Usage completion.
#
# The isolated daemon dies after a committed voice balance mutation but before
# the Usage row. A fresh daemon must skip the applied mutation, finish the
# reservation state and persist the Usage exactly once.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"
POINT="${OCS_TEST_FAULT_POINT:-}"
SHAPE="${OCS_TEST_RO_SHAPE:-update}"
IMSI="${OCS_TEST_RO_IMSI:-999000000005600}"
SID="ro-crash-${SHAPE}-${POINT};1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=ro-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ -z "$POINT" ]; then
    echo "ABORT: OCS_TEST_FAULT_POINT is required" >&2
    exit 2
fi

daemon_pids() { pgrep -f -- "-c $YAML" 2>/dev/null; }
stop_daemon() {
    local p
    for p in $(daemon_pids); do kill -9 "$p" 2>/dev/null; done
    for _ in $(seq 1 60); do
        [ -z "$(daemon_pids)" ] && return 0
        sleep 0.1
    done
    return 1
}
start_daemon() {
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE "$OCSD" -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}
peer_run() {
    local name="$1"
    shift
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" \
        --service-context 32260@3gpp.org --unit time "$@" 2>&1)"
    PEER_RC=$?
    if [ "$name" = "crash" ]; then
        pass "$name: peer terminated with the daemon (rc=$PEER_RC)"
    elif [ "$PEER_RC" = "0" ]; then
        pass "$name: peer completed"
    else
        fail "$name: peer exit $PEER_RC"
    fi
}
balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.voice_used.toString()+' '+b.voice_reserved.toString()+' '+b.voice_available.toString());"
}
marker_count() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Object.keys(b).filter(function(k){
           return k.indexOf('ro_voice_') === 0; }).length);"
}
archive_count() {
    m "print(db.ocs_ro_voice_operation_archive.countDocuments({imsi:'$IMSI'}))"
}

echo ""
echo "== Ro crash: shape=$SHAPE point=$POINT =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_ro_voice_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'ro_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'ro_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(0), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(0),
        voice_total:NumberLong(3600), voice_used:NumberLong(0),
        voice_reserved:NumberLong(0), voice_available:NumberLong(3600),
        sms_total:NumberLong(100), sms_used:NumberLong(0),
        sms_available:NumberLong(100), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'ro_crash_plan',
        quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
        rules:[{rule_id:'rv1', apn:'ims', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'seconds',
            quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
            charging_type:'voice_time'}]});
" >/dev/null 2>&1

peer_run baseline --requested 60 --skip-terminate
eq "$(balance_line)" "0 60 3540" "baseline: initial 60-second reservation"

case "$SHAPE" in
    update)
        peer_run crash --skip-initial --update-used 30 --skip-terminate --start-number 1 ;;
    term)
        peer_run crash --skip-initial --terminate-used 10 --start-number 1 ;;
    *)
        echo "ABORT: unknown shape $SHAPE" >&2; exit 2 ;;
esac
[ "$PEER_RC" != "0" ] && pass "$POINT: request died with the daemon" \
    || fail "$POINT: request unexpectedly completed"

for _ in $(seq 1 100); do [ -s "$MARKER" ] && break; sleep 0.1; done
grep -q "point=$POINT" "$MARKER" 2>/dev/null \
    && pass "$POINT: failpoint reached" \
    || fail "$POINT: failpoint marker missing"

stop_daemon && pass "$POINT: crashed daemon is gone" \
    || fail "$POINT: daemon still runs"
echo "  interrupted balance=$(balance_line) usage=$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")"
if [ "$POINT" = "after-voice-debit" ]; then
    EXP_MARKERS=3
else
    EXP_MARKERS=4
fi
eq "$(marker_count)" "$EXP_MARKERS" "$POINT: unresolved operation markers are preserved"

start_daemon && pass "$POINT: fresh daemon started" \
    || fail "$POINT: restarted daemon not ready"

if [ "$SHAPE" = "update" ]; then
    peer_run recover --skip-initial --update-used 30 --terminate-used 10 --start-number 1
else
    peer_run recover --skip-initial --terminate-used 10 --start-number 1
fi
eq "$PEER_RC" "0" "$POINT: retransmission completed"
if [ "$SHAPE" = "update" ]; then
    EXP_BAL="40 0 3560"; EXP_USAGE=2
else
    EXP_BAL="10 0 3590"; EXP_USAGE=1
fi
eq "$(balance_line)" "$EXP_BAL" "$POINT: exactly one debit and no stranded reservation"

eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "$EXP_USAGE" \
    "$POINT: Usage rows written once"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI',charged:true}))")" "$EXP_USAGE" \
    "$POINT: committed Usage rows are charged"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state)")" "closed" \
    "$POINT: session closed"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" "0" \
    "$POINT: no active voice reservation"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.voice_used)+Number(b.voice_reserved)+Number(b.voice_available))===Number(b.voice_total));")" \
    "true" "$POINT: voice invariant holds"
eq "$(marker_count)" "0" "$POINT: recovered operation retired its markers"
if [ "$SHAPE" = "update" ]; then
    EXP_ARCHIVE=2
else
    EXP_ARCHIVE=1
fi
eq "$(archive_count)" "$EXP_ARCHIVE" "$POINT: completed operations are archived"

if [ "$SHAPE" = "update" ]; then
    peer_run replay --skip-initial --update-used 30 --terminate-used 10 --start-number 1
else
    peer_run replay --skip-initial --terminate-used 10 --start-number 1
fi
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "$EXP_USAGE" \
    "$POINT: replay added no Usage row"
eq "$(balance_line)" "$EXP_BAL" "$POINT: replay changed no balance"

stop_daemon && pass "$POINT: no daemon outlived the scenario" \
    || fail "$POINT: daemon still runs"

echo ""
echo "Ro crash $POINT ($SHAPE): passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
