#!/bin/bash
# test-session-closure-race.sh — cleanup held between the recount and the close.
#
# The daemon holds at before-session-close, i.e. after every reservation of the
# stale session was settled and the active count was re-checked. A CCR-U for the
# same session is sent while it is held: it must not create a reservation that
# the close would strand.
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
MARKER="${OCS_TEST_FAULT_MARKER:-}"
RELEASE="${OCS_TEST_FAULT_RELEASE:-}"
IMSI="${OCS_TEST_LIFECYCLE_IMSI:-}"
SID="closure-race;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=closure-race::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ -z "$IMSI" ] || [ -z "$MARKER" ] || [ -z "$RELEASE" ]; then
    echo "ABORT: lifecycle IMSI, fault marker and release file are required" >&2
    exit 2
fi
if [ "${OCS_TEST_FAULT_ACTION:-}" != "hold" ]; then
    echo "ABORT: this suite needs OCS_TEST_FAULT_ACTION=hold" >&2
    exit 2
fi

OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
echo ""
echo "== closure race: CCR-U while cleanup is between recount and close =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'closure_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'closure_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('0'),
        data_reserved:NumberLong('800'), data_available:NumberLong('9200'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'closure_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'cr1', apn:'internet', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'octets',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            charging_type:'data_volume'}]});
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'internet',
        state:'active', interface_type:'gy', cc_request_number:NumberInt(0),
        granted_total:NumberLong('800'), used_total:NumberLong('0'),
        started_at:'$OLD', last_update_at:'$OLD'});
    for (var i = 0; i < 2; i++) {
        db.ocs_reservations.insertOne({session_id:'$SID', imsi:'$IMSI',
            apn:'internet', charging_type:'data_volume',
            service_key:'apn:696e7465726e6574|rg:100' + (1+i) + '|si:1',
            grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(i),
            reserved_octets:NumberLong('400'), used_octets:NumberLong('0'),
            released_octets:NumberLong('0'), overuse_octets:NumberLong('0'),
            granted_octets:NumberLong('400'), result_code:NumberInt(2001),
            validity_time:NumberInt(300), final_unit:false,
            final_unit_action:NumberInt(0), rating_group:NumberLong(1001+i),
            service_identifier:NumberLong(1), rating_group_present:true,
            service_identifier_present:true, tariff_rule_id:'cr-rule',
            state:'active', created_at:'$OLD', updated_at:'$OLD'});
    }
" >/dev/null 2>&1

for _ in $(seq 1 600); do
    grep -q 'point=before-session-close' "$MARKER" 2>/dev/null && break
    sleep 0.1
done
if grep -q 'point=before-session-close' "$MARKER" 2>/dev/null; then
    pass "cleanup reached the window between recount and close"
else
    fail "cleanup never reached the close window"
fi

ACTIVE_AT_HOLD="$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")"
STATE_AT_HOLD="$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")"
eq "$ACTIVE_AT_HOLD" "0" "every reservation was settled before the hold"
eq "$STATE_AT_HOLD" "closing" "the session is claimed while the cleanup is held"

# A CCR-U for the same session arrives while the close is pending.
timeout 60 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --skip-initial --update-used 200 --skip-terminate --start-number 1 \
    --expect-update 5012 > "$WORK/closure-peer.log" 2>&1
PEER_RC=$?
PEER_OUT="$(cat "$WORK/closure-peer.log")"
eq "$PEER_RC" "0" "the concurrent CCR-U was answered"
if printf '%s\n' "$PEER_OUT" | grep -q '^RESULT U result=5012 '; then
    pass "the concurrent CCR-U was refused instead of granted"
else
    fail "the concurrent CCR-U created a grant on a closing session: $(printf '%s\n' "$PEER_OUT" | grep '^RESULT' | tr '\n' ' ')"
fi

: > "$RELEASE"
for _ in $(seq 1 100); do
    [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
    sleep 0.2
done

eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
    "closed" "the session was closed after the hold released"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "no reservation was left active on the closed session"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_reserved.toString())")" \
    "0" "no quota was stranded on the balance"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "balance invariant holds"

echo ""
echo "closure race: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
