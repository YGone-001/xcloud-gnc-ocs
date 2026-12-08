#!/bin/bash
# test-session-lifecycle-cleanup.sh - daemon-level abnormal cleanup.
#
# Runs the real isolated OCS daemon with automatic lifecycle execution enabled
# for one allowlisted IMSI, seeds stale sessions with active reservations, and
# verifies that the scan settles every reservation before closing the session.
# Also covers repeated cleanup and a daemon restart during pending cleanup.
#
# Invoke with lifecycle enabled:
#   OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=<imsi> \
#     run-recon-isolated.sh test-session-lifecycle-cleanup.sh
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
YAML="$WORK/ocs.yaml"
OCSD="$ROOT/install-isolated/bin/ocsd"
IMSI="${OCS_TEST_LIFECYCLE_IMSI:-}"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=lifecycle-cleanup::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ -z "$IMSI" ]; then
    echo "ABORT: OCS_TEST_LIFECYCLE_IMSI is required" >&2
    exit 2
fi
if ! grep -q 'dry_run: false' "$YAML" 2>/dev/null; then
    echo "ABORT: daemon was not started with lifecycle execution enabled" >&2
    exit 2
fi

balance_of() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+
             b.data_available.toString());"
}
seed() { # session reserved_started_iso count per
    m "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({imsi:'$IMSI'});
        db.ocs_reservations.deleteMany({imsi:'$IMSI'});
        db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
        db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
            status:'active', plan_id:'lifecycle_plan'});
        db.ocs_balances.insertOne({imsi:'$IMSI',
            data_total:NumberLong(100000), data_used:NumberLong(0),
            data_reserved:NumberLong($2),
            data_available:NumberLong(100000-$2), version:NumberInt(1)});
        db.ocs_sessions.insertOne({session_id:'$1', imsi:'$IMSI',
            apn:'internet', state:'active', interface_type:'gy',
            cc_request_number:NumberInt(0),
            granted_total:NumberLong($2), used_total:NumberLong(0),
            started_at:'$3', last_update_at:'$3'});
        for (var i = 0; i < $4; i++) {
            db.ocs_reservations.insertOne({session_id:'$1', imsi:'$IMSI',
                apn:'internet', charging_type:'data_volume',
                service_key:'apn:696e7465726e6574|rg:100' + (1+i) + '|si:1',
                grant_cc_request_type:'INITIAL',
                grant_cc_request_number:NumberInt(i),
                reserved_octets:NumberLong($5), used_octets:NumberLong(0),
                released_octets:NumberLong(0), overuse_octets:NumberLong(0),
                granted_octets:NumberLong($5), result_code:NumberInt(2001),
                validity_time:NumberInt(300), final_unit:false,
                final_unit_action:NumberInt(0),
                rating_group:NumberLong(1001+i),
                service_identifier:NumberLong(1),
                rating_group_present:true, service_identifier_present:true,
                tariff_rule_id:'lc-rule', state:'active', created_at:'$3',
                updated_at:'$3'});
        }
    " >/dev/null 2>&1
}
closed_count() {
    m "print(db.ocs_sessions.countDocuments({imsi:'$IMSI',state:'closed'}));"
}
active_resv() {
    m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'active'}));"
}
settled_resv() {
    m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'settled'}));"
}
# Total and per-state counts from one aggregation: each document is counted
# exactly once with the state it had when read, so "active + settled" cannot
# count the same row twice while the scanner moves it between states.
fixture_counts() { # prints "<total> <active> <settled>"
    m "
       var r = db.ocs_reservations.aggregate([
           { \$match: { imsi: '$IMSI' } },
           { \$group: { _id: '\$state', n: { \$sum: 1 } } }
       ]).toArray();
       var t = 0, a = 0, s = 0;
       r.forEach(function (x) {
           t += x.n;
           if (x._id === 'active') { a = x.n; }
           if (x._id === 'settled') { s = x.n; }
       });
       print(t + ' ' + a + ' ' + s);
    "
}
archive_count() {
    m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'}));"
}
wait_clean() { # timeout_seconds expected_closed expected_settled
    local i
    for i in $(seq 1 "$1"); do
        if [ "$(closed_count)" = "$2" ] && [ "$(settled_resv)" = "$3" ]; then
            return 0
        fi
        sleep 1
    done
    return 1
}

OLD="$(date -u -d '3 hours ago' +%FT%TZ)"

echo ""
echo "== D1: stale multi-service session is settled before close =="
seed "lifecycle-multi;1" 2100 "$OLD" 3 700
# The daemon scans every couple of seconds, so on a fast runner it can settle the
# freshly seeded reservations before this count returns. The precondition is that
# the fixture exists: exactly three reservations, each pending or already settled
# by the scanner. Counting the states in one aggregation keeps the assertion from
# racing the scanner or counting one document twice.
read -r D1_TOTAL D1_ACTIVE D1_SETTLED <<< "$(fixture_counts)"
eq "$D1_TOTAL" 3 "D1: three reservations seeded"
eq "$((D1_ACTIVE + D1_SETTLED))" "$D1_TOTAL" "D1: seeded reservations are pending or settled"
if wait_clean 45 1 3; then pass "D1: daemon settled and closed the session";
else fail "D1: cleanup did not converge (closed=$(closed_count) settled=$(settled_resv))"; fi
eq "$(balance_of)" "0 0 100000" "D1: reserved quota returned exactly once"
eq "$(archive_count)" 3 "D1: one archive record per reservation"
eq "$(m "print(db.ocs_reservations.countDocuments({imsi:'$IMSI',state:'settled'}))")" 3 \
    "D1: every reservation reached a terminal state"

echo ""
echo "== D2: repeated cleanup is a no-op =="
sleep 6
eq "$(balance_of)" "0 0 100000" "D2: balance unchanged by later scans"
eq "$(archive_count)" 3 "D2: no duplicate archive records"
eq "$(closed_count)" 1 "D2: session stays closed"

echo ""
echo "== D3: single-service stale session is cleaned as well =="
seed "lifecycle-single;1" 500 "$OLD" 1 500
if wait_clean 45 1 1; then pass "D3: single reservation session cleaned";
else fail "D3: single session cleanup did not converge"; fi
eq "$(balance_of)" "0 0 100000" "D3: single-service quota returned"

echo ""
echo "== D4: daemon restart resumes pending cleanup =="
# Kill every process bound to this run's configuration. setsid may leave a
# short-lived parent next to the real daemon, so selecting a single PID is not
# enough: the survivor would keep scanning and clean the seeded session before
# the assertion sees it.
PIDS="$(pgrep -f -- "-c $YAML" 2>/dev/null)"
if [ -z "$PIDS" ]; then fail "D4: isolated daemon not found"; else
    for p in $PIDS; do kill -9 "$p" 2>/dev/null; done
    for i in $(seq 1 50); do
        [ -z "$(pgrep -f -- "-c $YAML" 2>/dev/null)" ] && break
        sleep 0.1
    done
    STILL="$(pgrep -af -- "-c $YAML" 2>/dev/null | tr '\n' '|')"
    eq "$STILL" "" "D4: simulated crash stopped the daemon completely"
    # Seed only after the daemon is gone: a periodic scan must not be able to
    # consume the stale session between seeding and the simulated crash, which
    # made the pending-work assertion depend on scan timing.
    seed "lifecycle-restart;1" 800 "$OLD" 2 400
    eq "$(active_resv)" 2 "D4: crash left the reservations unresolved"
    ( cd "$ROOT/install-isolated/bin" \
        && setsid "$OCSD" -c "$YAML" >> "$WORK/ocs-restart.out" 2>&1 ) &
    # setsid may fork, so $! is not the daemon; the daemon is resolved and
    # reaped by its unique generated configuration path at the end of the test.
    for i in $(seq 1 40); do
        curl -sf -m 1 "$OCS_TEST_OCS_HTTP/ocs-info" >/dev/null 2>&1 && break
        sleep 0.5
    done
    if wait_clean 45 1 2; then pass "D4: restarted daemon completed cleanup";
    else fail "D4: cleanup did not resume after restart (closed=$(closed_count) settled=$(settled_resv) daemon=$(pgrep -f -- "-c $YAML" | tr '\n' ','))"; fi
    eq "$(balance_of)" "0 0 100000" "D4: restart returned the quota exactly once"
    eq "$(archive_count)" 2 "D4: restart archived both operations"
    for p in $(pgrep -f -- "-c $YAML" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
    for i in $(seq 1 50); do
        [ -z "$(pgrep -f -- "-c $YAML" 2>/dev/null)" ] && break
        sleep 0.1
    done
    LEFT="$(pgrep -af -- "-c $YAML" 2>/dev/null | tr '\n' '|')"
    eq "$LEFT" "" "D4: restarted daemon did not outlive the run"
fi

echo ""
echo "lifecycle cleanup: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
