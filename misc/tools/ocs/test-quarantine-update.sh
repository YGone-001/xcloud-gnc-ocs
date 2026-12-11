#!/bin/bash
# test-quarantine-update.sh — Gy UPDATE quarantine recovery.
#
# A multi-service CCR-U settles the reported usage, then the Usage schema is
# made incompatible before the new grant / Usage evidence is written. The
# already committed settlement must remain durable and quarantined, and a
# retransmission after the schema is restored must complete the missing Usage
# rows without debiting again or granting unintended new quota.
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
IMSI="${OCS_TEST_QUARANTINE_UPDATE_IMSI:-999000000005410}"
SID="quarantine-update;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=quarantine-update::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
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
peer_u_field() {
    printf '%s\n' "$PEER_OUT" | awk -v f="$1" '
        $1=="RESULT" && $2=="U" {
            for (i=1;i<=NF;i++) if ($i ~ ("^" f "=")) {
                sub(f "=", "", $i); print $i
            }
        }'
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
    pass "$name: peer answered (rc=$PEER_RC)"
    local got
    got="$(printf '%s\n' "$PEER_OUT" | awk '$1=="RESULT" && $2=="U" {for(i=1;i<=NF;i++) if ($i ~ /^result=/) {sub("result=","",$i); print $i}}')"
    eq "$got" "$expect" "$name: CCA-U result"
}

echo ""
echo "== quarantine UPDATE: settled usage with unrepresentable evidence =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'qu_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'qu_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('0'), data_available:NumberLong('10000'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'qu_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[
         {rule_id:'qu1', apn:'internet', rating_group:NumberInt(1001),
          service_identifier:NumberInt(1), unit:'octets',
          quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
          charging_type:'data_volume'},
         {rule_id:'qu2', apn:'internet', rating_group:NumberInt(1002),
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
    > "$WORK/quarantine-update-baseline.log" 2>&1
eq "$?" "0" "baseline: two-service INITIAL completed"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_reserved+' '+b.data_available);")" \
    "2000 8000" "baseline: two reservations hold 2000 octets"

# UPDATE with reported usage for both services. Hold after the first
# settlement so the schema can be made incompatible at the exact window.
timeout 90 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --skip-initial --skip-terminate --update-used 0 \
    --mscc-u 1001:1:1000:200 --mscc-u 1002:1:1000:300 \
    --start-number 1 --expect-update 5012 > "$WORK/quarantine-update-peer.log" 2>&1 &
PEER_PID=$!

for _ in $(seq 1 600); do
    grep -q 'point=after-service-settle' "$MARKER" 2>/dev/null && break
    sleep 0.1
done
grep -q 'point=after-service-settle' "$MARKER" 2>/dev/null \
    && pass "update reached the first settlement window" \
    || fail "update never reached the settlement window"

eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used.toString());")" \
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
eq "$PEER_RC" "0" "quarantined UPDATE was answered"
eq "$(awk '$1=="RESULT" && $2=="U" {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}' "$WORK/quarantine-update-peer.log")" \
    "0" "quarantined UPDATE advertises no usable grant"
eq "$(awk '$1=="RESULT" && $2=="U" {for(i=1;i<=NF;i++) if ($i ~ /^gsu=/) {sub("gsu=","",$i); print $i}}' "$WORK/quarantine-update-peer.log")" \
    "0" "quarantined UPDATE emits no GSU"

eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved);")" \
    "500 2000" "both settlements and the new grants are durable"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "1" "only one Usage row could be represented"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:2}); print(o.state+' '+o.cca_result);")" \
    "3 5012" "outcome is quarantined, not falsely successful"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "both reservations remain settled"

stop_daemon && pass "daemon stopped before quarantine recovery" \
    || fail "daemon did not stop"
start_daemon && pass "daemon restarted on the same database" \
    || fail "daemon did not restart"

peer_run legacy-retry 5012 --skip-initial --skip-terminate --update-used 0 \
    --mscc-u 1001:1:1000:200 --mscc-u 1002:1:1000:300 --start-number 1
eq "$(peer_u_field gsu)" "0" "legacy retry emits no GSU"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used.toString());")" \
    "500" "retry under legacy did not debit again"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "1" "retry under legacy still has one Usage row"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:2}); print(o.state);")" \
    "3" "outcome remains quarantined under legacy"

# Close the session with a session-level TERMINATION while the schema is still
# legacy, then retry the original UPDATE. Settlement recovery must not grant
# quota to a session that is already closed.
timeout 90 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --skip-initial --no-mscc-t --terminate-used 0 --start-number 2 \
    > "$WORK/quarantine-update-close.log" 2>&1
eq "$?" "0" "session-level TERMINATION closed the session"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state);")" \
    "closed" "session is closed before UPDATE recovery"

peer_run closed-retry 5012 --skip-initial --skip-terminate --update-used 0 \
    --mscc-u 1001:1:1000:200 --mscc-u 1002:1:1000:300 --start-number 1
eq "$(peer_u_field gsu)" "0" "closed-session retry emits no GSU"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved);")" \
    "500 0" "closed-session retry debited and reserved nothing"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "closed-session retry granted no reservation"

# Restore the verified service-aware schema.
m "
    db.ocs_usage_records.dropIndex('legacy_usage_request_unique');
    db.ocs_usage_records.createIndex(
        {session_id:1, cc_request_type:1, cc_request_number:1, service_key:1},
        {unique:true, name:'service_usage_unique'});
" >/dev/null 2>&1

peer_run restored 2001 --skip-initial --skip-terminate --update-used 0 \
    --mscc-u 1001:1:1000:200 --mscc-u 1002:1:1000:300 --start-number 1
eq "$(peer_u_field granted)" "0" "restored closed-session UPDATE advertises no grant"
eq "$(peer_u_field gsu)" "0" "restored closed-session UPDATE emits no GSU"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved);")" \
    "500 0" "recovery completed the evidence without a second debit or grant"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "3" "two UPDATE rows plus the TERMINATION row exist"
eq "$(m "var o=db.ocs_gy_request_outcomes.findOne({session_id:'$SID',cc_request_type:2}); print(o.state+' '+o.cca_result);")" \
    "1 2001" "outcome completed after evidence recovery"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "recovery granted no new reservation"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state);")" \
    "closed" "recovery did not reopen the closed session"

peer_run replay 2001 --skip-initial --skip-terminate --update-used 0 \
    --mscc-u 1001:1:1000:200 --mscc-u 1002:1:1000:300 --start-number 1
eq "$(peer_u_field granted)" "0" "replay after recovery advertises no grant"
eq "$(peer_u_field gsu)" "0" "replay after recovery emits no GSU"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "3" "replay added no Usage row"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved);")" \
    "500 0" "replay changed no balance or reservation"

stop_daemon && pass "no daemon outlived the scenario" \
    || fail "daemon still runs"

echo ""
echo "quarantine UPDATE: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
