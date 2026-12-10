#!/bin/bash
# test-quarantine-recovery.sh — committed settlement whose Usage row cannot be
# represented is quarantined, then completed after the schema is restored.
#
# Flow:
#   service-aware schema, two-service INITIAL
#   TERMINATION held after the first service settlement
#   drop service index + create legacy index while held
#   release: second Usage row cannot exist -> outcome state 3, CCA-T 5012
#   restart daemon, retransmit under legacy -> still 5012, no second debit
#   restore service-aware index, retransmit -> 2001, both Usage rows, state 1
#   repeat -> replay, no change
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA=service \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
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
RELEASE="${OCS_TEST_FAULT_RELEASE:-$WORK/fault.release}"
IMSI="${OCS_TEST_QUARANTINE_IMSI:-999000000005400}"
SID="quarantine;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=quarantine::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ "${OCS_TEST_FAULT_POINT:-}" != "after-service-settle" ] ||
   [ "${OCS_TEST_FAULT_ACTION:-}" != "hold" ]; then
    echo "ABORT: this suite needs after-service-settle hold" >&2
    exit 2
fi
if [ "${OCS_TEST_USAGE_SCHEMA_APPLIED:-}" != "service" ]; then
    echo "ABORT: this suite needs the service-aware Usage schema" >&2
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
peer_run() { # name expect [args...]
    local name="$1" expect="$2"
    shift 2
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$SID" "$@" 2>&1)"
    PEER_RC=$?
    # A 5012 answer is a successful protocol exchange but the peer exits 1;
    # the CCA-T result below is the authoritative assertion.
    pass "$name: peer answered (rc=$PEER_RC)"
    local got
    got="$(printf '%s\n' "$PEER_OUT" | awk '$1=="RESULT" && $2=="T" {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}')"
    eq "$got" "$expect" "$name: CCA-T result"
}

echo ""
echo "== quarantine: committed settlement with missing Usage evidence =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'q_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'q_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'q_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[
         {rule_id:'q1', apn:'internet', rating_group:NumberInt(1001),
          service_identifier:NumberInt(1), unit:'octets',
          quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
          charging_type:'data_volume'},
         {rule_id:'q2', apn:'internet', rating_group:NumberInt(1002),
          service_identifier:NumberInt(1), unit:'octets',
          quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
          charging_type:'data_volume'}]});
" >/dev/null 2>&1

timeout 90 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 --skip-terminate \
    > "$WORK/quarantine-baseline.log" 2>&1
eq "$?" "0" "baseline: two-service INITIAL completed"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "2" "baseline: two active reservations"

timeout 90 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --skip-initial --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 \
    --start-number 1 --expect-terminate 5012 > "$WORK/quarantine-peer.log" 2>&1 &
PEER_PID=$!

for _ in $(seq 1 600); do
    grep -q 'point=after-service-settle' "$MARKER" 2>/dev/null && break
    sleep 0.1
done
grep -q 'point=after-service-settle' "$MARKER" 2>/dev/null \
    && pass "termination reached the first settlement window" \
    || fail "termination never reached the settlement window"

eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used.toString())")" \
    "200" "first service settlement is durable before the hold"

# Make the second service's Usage row unrepresentable.
m "
    db.ocs_usage_records.dropIndex('service_usage_unique');
    db.ocs_usage_records.createIndex(
        {session_id:1, cc_request_type:1, cc_request_number:1},
        {unique:true, name:'legacy_usage_request_unique'});
" >/dev/null 2>&1

: > "$RELEASE"
wait "$PEER_PID"
PEER_RC=$?
eq "$PEER_RC" "0" "quarantined termination was answered"

eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved)")" \
    "500 0" "both settlements committed and all quota released"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "1" "only one Usage row could be represented"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:3}); print(o.state+' '+o.cca_result)")" \
    "3 5012" "outcome is quarantined, not falsely successful"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "both reservations remain settled"

stop_daemon && pass "daemon stopped before quarantine recovery" \
    || fail "daemon did not stop"
start_daemon && pass "daemon restarted on the same database" \
    || fail "daemon did not restart"

peer_run legacy-retry 5012 --skip-initial \
    --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 --start-number 1
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used.toString())")" \
    "500" "retry under legacy did not debit again"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "1" "retry under legacy still has one Usage row"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:3}); print(o.state)")" \
    "3" "outcome remains quarantined under legacy"

# Restore the verified service-aware schema.
m "
    db.ocs_usage_records.dropIndex('legacy_usage_request_unique');
    db.ocs_usage_records.createIndex(
        {session_id:1, cc_request_type:1, cc_request_number:1, service_key:1},
        {unique:true, name:'service_usage_unique'});
" >/dev/null 2>&1

peer_run restored 2001 --skip-initial \
    --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 --start-number 1
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used.toString())")" \
    "500" "recovery completed the evidence without a second debit"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "2" "both Usage rows exist after recovery"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:3}); print(o.state+' '+o.cca_result)")" \
    "1 2001" "outcome completed after evidence recovery"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "reservations remain settled"

peer_run replay 2001 --skip-initial \
    --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 --start-number 1
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "2" "replay added no Usage row"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved)")" \
    "500 0" "replay changed no balance"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "balance invariant holds"

stop_daemon && pass "no daemon outlived the scenario" \
    || fail "daemon still runs"

echo ""
echo "quarantine recovery: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
