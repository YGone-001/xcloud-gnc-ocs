#!/bin/bash
# test-session-admission-race.sh — durable admission vs. cleanup claim.
#
# The isolated daemon holds a CCR-U at "after-session-admit": the allocation has
# registered its durable admission token on the live session, but no reservation
# exists yet. The session is then backdated so the lifecycle scan wants to close
# it. Cleanup must not claim a session with an outstanding admission. After the
# hold is released the grant completes, the token is removed, and only then may
# cleanup close the session and settle the new reservation.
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
SID="admission-race;1"
LEDGER="$WORK/admission-peer.log"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=admission-race::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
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
if [ "${OCS_TEST_FAULT_POINT:-}" != "after-session-admit" ]; then
    echo "ABORT: this suite needs OCS_TEST_FAULT_POINT=after-session-admit" >&2
    exit 2
fi

OLD="$(date -u -d '3 hours ago' +%FT%TZ)"
NOW="$(date -u +%FT%TZ)"

echo ""
echo "== admission race: cleanup versus an admitted grant =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'admission_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'admission_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong('10000'), data_used:NumberLong('200'),
        data_reserved:NumberLong('0'), data_available:NumberLong('9800'),
        version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'admission_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'ar1', apn:'internet', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'octets',
            quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
            charging_type:'data_volume'}]});
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'internet',
        state:'active', interface_type:'gy', cc_request_number:NumberInt(0),
        granted_total:NumberLong('800'), used_total:NumberLong('0'),
        started_at:'$NOW', last_update_at:'$NOW'});
    /* The old grant is already settled; this CCR-U therefore takes the legacy
     * UPDATE allocation path (reserve_quota_service admission), which is what
     * this legacy admission-race suite guards.  The settled row preserves the
     * original deterministic accounting shape (800 reserved, 200 used). */
    db.ocs_reservations.insertOne({session_id:'$SID', imsi:'$IMSI',
        apn:'internet', charging_type:'data_volume',
        service_key:'apn:696e7465726e6574|rg:1001|si:1',
        grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong('800'), used_octets:NumberLong('200'),
        released_octets:NumberLong('600'), overuse_octets:NumberLong('0'),
        granted_octets:NumberLong('800'), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false,
        final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1), rating_group_present:true,
        service_identifier_present:true, tariff_rule_id:'ar-rule',
        state:'settled', created_at:'$NOW', updated_at:'$NOW'});
" >/dev/null 2>&1

# The CCR-U settles the existing reservation and then stops just after its
# durable admission is installed.
timeout 90 "$PEER" \
    --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session "$SID" \
    --skip-initial --update-used 200 --skip-terminate --start-number 1 \
    > "$LEDGER" 2>&1 &
PEER_PID=$!

for _ in $(seq 1 600); do
    grep -q 'point=after-session-admit' "$MARKER" 2>/dev/null && break
    sleep 0.1
done
if grep -q 'point=after-session-admit' "$MARKER" 2>/dev/null; then
    pass "the grant reached the admission window"
else
    fail "the grant never reached the admission window"
fi

eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state+' '+s.admission_count)")" \
    "active 1" "the session is active with one admitted allocation"
eq "$(m "print(db.ocs_sessions.countDocuments({session_id:'$SID',admissions:{\$exists:true}}))")" \
    "1" "the admission token is durable"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved+' '+b.data_available)")" \
    "200 0 9800" "settlement of the old grant is durable before the new grant"

scan_count() {
    curl -s "$OCS_TEST_OCS_HTTP/metrics" |
        awk '/^ocs_gy_lifecycle_scan_total /{print $2}' | tail -1
}
SCAN_BEFORE="$(scan_count)"

# Make the session stale while the grant is admitted but not yet allocated.
m "db.ocs_sessions.updateOne({session_id:'$SID'},{\$set:{last_update_at:'$OLD'}})" >/dev/null

# Two lifecycle intervals are enough to prove the claim attempt is refused;
# the peer's own request timeout is shorter than a long hold.
for _ in $(seq 1 12); do
    sleep 0.5
    [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state)")" = "active" ] || break
done
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.state)")" \
    "active" "cleanup did not claim a session with an outstanding admission"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.admission_count)")" \
    "1" "the admission is still recorded while cleanup is blocked"
SCAN_AFTER="$(scan_count)"
if [ -n "$SCAN_BEFORE" ] && [ -n "$SCAN_AFTER" ] &&
   [ "$SCAN_AFTER" -gt "$SCAN_BEFORE" ]; then
    pass "at least one lifecycle scan ran while the admission was held"
else
    fail "no lifecycle scan ran during the hold ($SCAN_BEFORE -> $SCAN_AFTER)"
fi
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'active'}))")" \
    "0" "no reservation was allocated while the worker is held"

: > "$RELEASE"
wait "$PEER_PID"
PEER_RC=$?
PEER_OUT="$(cat "$LEDGER")"
eq "$PEER_RC" "0" "the admitted CCR-U completed after the release"
if printf '%s\n' "$PEER_OUT" | grep -q '^RESULT U result=2001 '; then
    pass "the admitted CCR-U was authorised"
else
    fail "the admitted CCR-U did not answer 2001: $(printf '%s\n' "$PEER_OUT" | grep '^RESULT' | tr '\n' ' ')"
fi
GRANTED="$(printf '%s\n' "$PEER_OUT" | awk '$1=="RESULT" && $2=="U" {for(i=1;i<=NF;i++) if ($i ~ /^granted=/) {sub("granted=","",$i); print $i}}')"
eq "$GRANTED" "1000" "the grant is the full policy quota"

for _ in $(seq 1 100); do
    [ "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" = "closed" ] && break
    sleep 0.2
done

eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s?s.state:'missing')")" \
    "closed" "the session closed after the admission was released"
eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print(s.admission_count||0)")" \
    "0" "no admission survived the completed grant"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID'}))")" \
    "2" "one reservation per grant"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'$SID',state:'settled'}))")" \
    "2" "cleanup settled the new reservation too"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); print(b.data_used+' '+b.data_reserved+' '+b.data_available)")" \
    "200 0 9800" "only the reported 200 octets were charged and all quota released"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available))===Number(b.data_total));")" \
    "true" "balance invariant holds"
eq "$(m "print(db.ocs_gy_request_outcomes.countDocuments({session_id:'$SID',state:1}))")" \
    "1" "the CCR-U outcome completed (lifecycle cleanup is not a CCR)"

echo ""
echo "admission race: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
