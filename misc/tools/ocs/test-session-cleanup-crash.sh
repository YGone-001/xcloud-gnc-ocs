#!/bin/bash
# test-session-cleanup-crash.sh — cleanup dies between two service settlements.
#
# A stale session owns two active reservations. Lifecycle claims it, settles the
# first reservation and crashes at the second settlement boundary. The session
# is left "closing" with one active reservation. A fresh daemon must recover the
# closing session and release the remainder without synthesising usage.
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
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
MARKER="${OCS_TEST_FAULT_MARKER:-$WORK/fault.marker}"
IMSI="${OCS_TEST_LIFECYCLE_IMSI:-}"
SID="cleanup-crash;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=cleanup-crash::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ -z "$IMSI" ] || [ -z "$MARKER" ]; then
    echo "ABORT: lifecycle IMSI and fault marker are required" >&2
    exit 2
fi
if [ "${OCS_TEST_FAULT_ACTION:-}" != "crash" ] ||
   [ "${OCS_TEST_FAULT_POINT:-}" != "session-cleanup" ]; then
    echo "ABORT: this suite needs OCS_TEST_FAULT_POINT=session-cleanup action=crash" >&2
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

OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
echo ""
echo "== cleanup crash: partial settlement of a multi-reservation session =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'cleanup_crash_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'cleanup_crash_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('1500'), data_available:NumberLong('8500'),
        version:NumberInt(1)});
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'internet',
        state:'active', interface_type:'gy', cc_request_number:NumberInt(2),
        granted_total:NumberLong('1500'), used_total:NumberLong('0'),
        started_at:'$OLD', last_update_at:'$OLD'});
    for (var i = 0; i < 2; i++) {
        db.ocs_reservations.insertOne({session_id:'$SID', imsi:'$IMSI',
            apn:'internet', charging_type:'data_volume',
            service_key:'apn:696e7465726e6574|rg:100' + (1+i) + '|si:1',
            grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(i),
            reserved_octets:NumberLong(i === 0 ? '800' : '700'),
            used_octets:NumberLong('0'), released_octets:NumberLong('0'),
            overuse_octets:NumberLong('0'),
            granted_octets:NumberLong(i === 0 ? '800' : '700'),
            result_code:NumberInt(2001), validity_time:NumberInt(300),
            final_unit:false, final_unit_action:NumberInt(0),
            rating_group:NumberLong(1001+i), service_identifier:NumberLong(1),
            rating_group_present:true, service_identifier_present:true,
            tariff_rule_id:'cc-rule', state:'active',
            created_at:'$OLD', updated_at:'$OLD'});
    }
" >/dev/null 2>&1

for _ in $(seq 1 100); do
    [ -s "$MARKER" ] && break
    sleep 0.1
done
grep -q 'point=session-cleanup' "$MARKER" 2>/dev/null \
    && pass "cleanup reached the second settlement boundary" \
    || fail "cleanup never reached the injected boundary"

stop_daemon && pass "the crashed daemon is gone" \
    || fail "a daemon still runs after the injected crash"

eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
    "closing" "the session is durably claimed as closing"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "1" "the first reservation was settled before the crash"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "1" "the second reservation is still active"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_reserved.toString())")" \
    "700" "the unsettled quota is still reserved"

start_daemon && pass "a fresh daemon started on the same database" \
    || fail "restarted daemon did not become ready"

for _ in $(seq 1 100); do
    [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
    sleep 0.2
done

eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
    "closed" "recovery closed the claimed session"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "both reservations are settled"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "no reservation was left active"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved+' '+b.data_available)")" \
    "0 0 10000" "cleanup released all quota without inventing usage"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'$SID'}))")" \
    "0" "cleanup synthesised no Usage"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "balance invariant holds"

# A second restart must be idempotent: nothing changes.
stop_daemon
start_daemon && pass "a second restart became ready" \
    || fail "second restart did not become ready"
sleep 3
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "repeated recovery changed no reservation"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved+' '+b.data_available)")" \
    "0 0 10000" "repeated recovery changed no balance"
stop_daemon && pass "no daemon outlived the scenario" \
    || fail "daemon still runs"

echo ""
echo "cleanup crash: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
