#!/bin/bash
# test-ro-archive-boundary.sh — archive written before hot markers are removed.
#
# The isolated daemon crashes after the Ro operation archive is durable but
# before the balance-document markers are unset. A fresh daemon must retry the
# retirement, keep exactly one archive document and leave no hot marker.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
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
IMSI="${OCS_TEST_RO_ARCHIVE_IMSI:-999000000005810}"
SID="ro-archive;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=ro-archive::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ "${OCS_TEST_FAULT_POINT:-}" != "after-ro-archive" ] ||
   [ "${OCS_TEST_FAULT_ACTION:-}" != "crash" ] ||
   [ "${OCS_TEST_FAULT_SKIP:-}" != "1" ]; then
    echo "ABORT: this suite needs after-ro-archive crash with skip=1" >&2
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
        [ "$PEER_RC" != "0" ] && pass "$name: request died with the daemon" \
            || fail "$name: request unexpectedly completed"
    elif [ "$PEER_RC" = "0" ]; then
        pass "$name: peer completed"
    else
        fail "$name: peer exit $PEER_RC"
    fi
}
balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Number(b.voice_used)+' '+Number(b.voice_reserved)+' '+
             Number(b.voice_available));"
}
marker_count() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Object.keys(b).filter(function(k){
           return k.indexOf('ro_voice_') === 0; }).length);"
}
archive_count() {
    m "print(db.ocs_ro_voice_operation_archive.countDocuments({imsi:'$IMSI'}))"
}
usage_count() { m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))"; }

echo ""
echo "== Ro archive boundary =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_ro_voice_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'ro_archive_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'ro_archive_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(0), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(0),
        voice_total:NumberLong(3600), voice_used:NumberLong(0),
        voice_reserved:NumberLong(0), voice_available:NumberLong(3600),
        sms_total:NumberLong(0), sms_used:NumberLong(0),
        sms_available:NumberLong(0), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'ro_archive_plan',
        quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
        rules:[{rule_id:'ra1', apn:'ims', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'seconds',
            quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
            charging_type:'voice_time'}]});
" >/dev/null 2>&1

peer_run crash --requested 60 --update-used 10 --terminate-used 5
for _ in $(seq 1 100); do [ -s "$MARKER" ] && break; sleep 0.1; done
grep -q 'point=after-ro-archive' "$MARKER" 2>/dev/null \
    && pass "failpoint reached after archive write" \
    || fail "failpoint marker missing"

stop_daemon && pass "crashed daemon is gone" || fail "daemon still runs"
eq "$(balance_line)" "15 0 3585" "financial effects are durable"
eq "$(usage_count)" "2" "UPDATE and TERMINATION Usage rows exist"
eq "$(archive_count)" "2" "both completed operations are archived"
eq "$(marker_count)" "4" "the interrupted TERMINATION markers remain"

start_daemon && pass "fresh daemon started" || fail "restarted daemon not ready"
peer_run recover --skip-initial --terminate-used 5 --start-number 2
eq "$PEER_RC" "0" "retransmission completed"
eq "$(balance_line)" "15 0 3585" "retry did not debit again"
eq "$(usage_count)" "2" "retry added no Usage row"
eq "$(archive_count)" "2" "retry did not duplicate the archive"
eq "$(marker_count)" "0" "retry removed the remaining hot markers"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state)")" \
    "closed" "session closed"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "no active voice reservation"

peer_run replay --skip-initial --terminate-used 5 --start-number 2
eq "$(archive_count)" "2" "replay left the archive unchanged"
eq "$(marker_count)" "0" "replay left the balance clean"
eq "$(balance_line)" "15 0 3585" "replay changed no balance"

stop_daemon && pass "no daemon outlived the scenario" || fail "daemon still runs"

echo ""
echo "Ro archive boundary: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
