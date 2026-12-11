#!/bin/bash
# test-sms-daemon-crash.sh — Ro SMS EVENT durable boundaries.
#
# A real encoded CCR-E is sent to the isolated daemon, the daemon is stopped at
# one selected durable boundary, and a fresh daemon on the same disposable
# database must finish the event with exactly one financial effect.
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
POINT="${OCS_TEST_FAULT_POINT:-}"
CASE="${OCS_TEST_SMS_CASE:-$POINT}"
IMSI="${OCS_TEST_SMS_IMSI:-999000000005700}"
SID="sms-crash-${CASE};1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=sms-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ -z "$POINT" ]; then
    echo "ABORT: OCS_TEST_FAULT_POINT is required" >&2
    exit 2
fi
if [ "$CASE" = "recover-interrupt" ]; then
    POINT=after-sms-usage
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
wait_http() {
    local i
    for i in $(seq 1 80); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}
start_daemon() {
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env -u OCS_TEST_FAULT_POINT -u OCS_TEST_FAULT_ACTION \
             -u OCS_TEST_FAULT_SKIP -u OCS_TEST_FAULT_MARKER \
             -u OCS_TEST_FAULT_RELEASE "$OCSD" -c "$YAML" \
             >> "$WORK/ocs-restart.out" 2>&1 ) &
    wait_http
}
start_daemon_fault() {
    local point="$1"
    ( cd "$ROOT/install-isolated/bin" \
        && setsid env OCS_TEST_FAULT_POINT="$point" \
             OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_MARKER="$MARKER" \
             "$OCSD" -c "$YAML" >> "$WORK/ocs-restart.out" 2>&1 ) &
    wait_http
}
peer_run() {
    local name="$1"
    shift
    PEER_OUT="$(timeout 60 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" \
        --service-context 32260@3gpp.org --event "$@" 2>&1)"
    PEER_RC=$?
    if [ "$name" = "crash" ]; then
        [ "$PEER_RC" != "0" ] && pass "$name: request died with the daemon" \
            || fail "$name: request unexpectedly completed"
    elif [ "$name" = "expect-fail" ]; then
        [ "$PEER_RC" != "0" ] && pass "$name: request was refused" \
            || fail "$name: request was unexpectedly accepted"
    elif [ "$PEER_RC" = "0" ]; then
        pass "$name: peer completed"
    else
        fail "$name: peer exit $PEER_RC"
    fi
}
balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Number(b.sms_used)+' '+Number(b.sms_available));"
}
usage_count() { m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))"; }
op_line() {
    m "var o=db.ocs_charging_operations.findOne({imsi:'$IMSI'});
       print(o ? o.state+' '+o.attempts : 'none');"
}
marker_count() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); var n=0;
       if (b.sms_claims && Object.keys(b.sms_claims).length) n++;
       if (b.sms_receipts && Object.keys(b.sms_receipts).length) n++;
       if ((b.sms_pending_debits||[]).length) n++;
       if ((b.sms_applied_debits||[]).length) n++;
       print(n);"
}

seed() {
    m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_charging_operations.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'sms_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'sms_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(0), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(0),
        voice_total:NumberLong(0), voice_used:NumberLong(0),
        voice_reserved:NumberLong(0), voice_available:NumberLong(0),
        sms_total:NumberLong(10), sms_used:NumberLong(0),
        sms_available:NumberLong(10), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'sms_crash_plan',
        quota_per_grant:NumberLong(1), validity_time:NumberInt(300),
        rules:[{rule_id:'sms1', apn:'ims', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'events',
            quota_per_grant:NumberLong(1), validity_time:NumberInt(300),
            charging_type:'sms_event'}]});
    " >/dev/null 2>&1
}

echo ""
echo "== SMS crash: case=$CASE point=$POINT =="
seed
peer_run crash
for _ in $(seq 1 100); do [ -s "$MARKER" ] && break; sleep 0.1; done
grep -q "point=$POINT" "$MARKER" 2>/dev/null \
    && pass "$POINT: failpoint reached" \
    || fail "$POINT: failpoint marker missing"

stop_daemon && pass "$POINT: crashed daemon is gone" \
    || fail "$POINT: daemon still runs"

case "$CASE" in
    before-claim)
        eq "$(balance_line)" "0 10" "$POINT: no balance mutation"
        eq "$(op_line)" "DEBITING 1" "$POINT: claim fence taken"
        eq "$(usage_count)" "0" "$POINT: no Usage row"
        eq "$(marker_count)" "0" "$POINT: no balance token"
        ;;
    after-claim)
        eq "$(balance_line)" "0 10" "$POINT: no balance mutation"
        eq "$(op_line)" "DEBITING 1" "$POINT: claim fence taken"
        eq "$(usage_count)" "0" "$POINT: no Usage row"
        eq "$(marker_count)" "1" "$POINT: durable claim exists"
        ;;
    after-sms-debit)
        eq "$(balance_line)" "1 9" "$POINT: debit is durable"
        eq "$(op_line)" "DEBITED 1" "$POINT: operation records the debit"
        eq "$(usage_count)" "0" "$POINT: Usage still missing"
        eq "$(marker_count)" "2" "$POINT: debit receipt and applied token exist"
        ;;
    after-sms-usage)
        eq "$(balance_line)" "1 9" "$POINT: debit is durable"
        eq "$(op_line)" "COMPLETING 1" "$POINT: usage fence taken"
        eq "$(usage_count)" "1" "$POINT: Usage row is durable"
        eq "$(marker_count)" "2" "$POINT: receipt not yet retired"
        ;;
    after-sms-complete-state)
        eq "$(balance_line)" "1 9" "$POINT: debit is durable"
        eq "$(op_line)" "COMPLETE 1" "$POINT: operation is complete"
        eq "$(usage_count)" "1" "$POINT: Usage row is durable"
        eq "$(marker_count)" "2" "$POINT: cleanup was interrupted"
        ;;
    after-sms-complete)
        eq "$(balance_line)" "1 9" "$POINT: debit is durable"
        eq "$(op_line)" "COMPLETE 1" "$POINT: operation is complete"
        eq "$(usage_count)" "1" "$POINT: Usage row is durable"
        eq "$(marker_count)" "0" "$POINT: no hot token remains"
        ;;
    recover-interrupt)
        eq "$(balance_line)" "1 9" "$CASE: debit is durable"
        eq "$(op_line)" "COMPLETING 1" "$CASE: usage fence taken"
        eq "$(usage_count)" "1" "$CASE: Usage row is durable"
        ;;
    *)
        echo "ABORT: unknown point $POINT" >&2
        exit 2
        ;;
esac

start_daemon && pass "$POINT: fresh daemon started" \
    || fail "$POINT: restarted daemon not ready"

if [ "$CASE" = "before-claim" ] || [ "$CASE" = "after-claim" ]; then
    # The previous owner's debit lease must expire before a new owner can take
    # it over. Wait past OCS_SMS_DEBIT_LEASE_SEC, then verify the takeover is
    # recorded as a new generation with exactly one financial effect.
    sleep 11
fi

if [ "$CASE" = "recover-interrupt" ]; then
    stop_daemon && pass "$CASE: first recovery daemon stopped" \
        || fail "$POINT: first recovery daemon did not stop"
    start_daemon_fault after-sms-complete-state \
        && pass "$CASE: second interruption daemon started" \
        || fail "$CASE: second interruption daemon not ready"
    peer_run crash
    for _ in $(seq 1 100); do grep -q 'point=after-sms-complete-state' "$MARKER" 2>/dev/null && break; sleep 0.1; done
    grep -q 'point=after-sms-complete-state' "$MARKER" 2>/dev/null \
        && pass "$CASE: recovery reached the completion boundary" \
        || fail "$CASE: recovery did not reach the completion boundary"
    eq "$(op_line)" "COMPLETE 1" "$CASE: completion is durable"
    eq "$(usage_count)" "1" "$CASE: Usage row survived the second crash"
    eq "$(marker_count)" "2" "$CASE: cleanup remains interrupted"
    stop_daemon && pass "$CASE: second interruption daemon stopped" \
        || fail "$CASE: second interruption daemon did not stop"
    start_daemon && pass "$CASE: clean recovery daemon started" \
        || fail "$CASE: clean recovery daemon not ready"
fi

peer_run recover
eq "$(balance_line)" "1 9" "$POINT: exactly one debit"
if [ "$CASE" = "before-claim" ] || [ "$CASE" = "after-claim" ]; then
    eq "$(op_line)" "COMPLETE 2" "$CASE: lease takeover advanced one generation"
else
    eq "$(op_line)" "COMPLETE 1" "$CASE: operation completed without a new generation"
fi
eq "$(usage_count)" "1" "$POINT: exactly one Usage row"
eq "$(marker_count)" "0" "$POINT: hot tokens retired"

peer_run replay --duplicate-event
eq "$(balance_line)" "1 9" "$POINT: replay changed no balance"
eq "$(usage_count)" "1" "$POINT: replay added no Usage row"
eq "$(marker_count)" "0" "$POINT: replay leaked no token"

peer_run second-event --start-number 1
eq "$(balance_line)" "2 8" "$POINT: a second event is independently billable"
eq "$(usage_count)" "2" "$POINT: two distinct events keep two Usage rows"

# Same event identity with a different rating group must be refused.
peer_run expect-fail conflict --start-number 1 --rating-group 1002
eq "$(balance_line)" "2 8" "$POINT: conflict changed no balance"
eq "$(usage_count)" "2" "$POINT: conflict wrote no Usage row"

stop_daemon && pass "$POINT: no daemon outlived the scenario" \
    || fail "$POINT: daemon still runs"

echo ""
echo "SMS crash $POINT: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
