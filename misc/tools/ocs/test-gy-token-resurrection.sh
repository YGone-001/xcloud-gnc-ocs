#!/bin/bash
# test-gy-token-resurrection.sh — evidence for the residual Gy deterministic
# token resurrection window.
#
# NOT wired into CI. This script PASSES when the known defect is reproduced and
# FAILS if the expected evidence changes, so the documented status cannot rot
# silently. The interleaving does not require a crash: a worker that loses the
# plan race after pushing the deterministic token leaves it recreated.
set -uo pipefail

# This script asserts the CONFIRMED DEFECT. It passes only against the
# pre-fence implementation (build from 6fd56cc or earlier) and must never be
# used as a safety regression. The correctness regression for the corrected
# implementation is test-gy-mutation-fencing.sh.
if [ "$(printenv OCS_BASELINE_REPRODUCTION || true)" != "1" ]; then
    echo "SKIP: baseline reproduction only; set OCS_BASELINE_REPRODUCTION=1" >&2
    echo "      and run against a pre-fence build (<= 6fd56cc)." >&2
    exit 2
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
URI="$OCS_TEST_MONGODB_URI"
WORK="$OCS_TEST_WORKDIR/resurrect"
mkdir -p "$WORK"
PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1"; }
wait_hook() { local f=$1 p=$2; for _ in $(seq 1 100); do grep -q "^HOOK $p$" "$f" 2>/dev/null && return 0; sleep 0.1; done; return 1; }

m "
    db.ocs_balances.deleteMany({imsi:'999000000000965'});
    db.ocs_reservations.deleteMany({session_id:'resurrect-gy;1'});
    db.ocs_balances.insertOne({imsi:'999000000000965',
        data_total:NumberLong(10000), data_used:NumberLong(0),
        data_reserved:NumberLong(1000), data_available:NumberLong(9000),
        settle_tokens:[]});
    db.ocs_reservations.insertOne({session_id:'resurrect-gy;1',
        imsi:'999000000000965', apn:'internet', state:'active',
        charging_type:'data_volume', reserved_octets:NumberLong(1000),
        used_octets:NumberLong(0), released_octets:NumberLong(0)});
" >/dev/null 2>&1

mkfifo "$WORK/delta.fifo" "$WORK/installer.fifo"
"$HARNESS" gy-resurrect-installer < "$WORK/installer.fifo" > "$WORK/installer.log" 2>&1 &
W2=$!
exec 8>"$WORK/installer.fifo"
wait_hook "$WORK/installer.log" before-settle-claim \
    && pass "stale installer paused before its balance claim" \
    || fail "installer never reached before-settle-claim"

"$HARNESS" gy-resurrect-delta < "$WORK/delta.fifo" > "$WORK/delta.log" 2>&1 &
W1=$!
exec 7>"$WORK/delta.fifo"
wait_hook "$WORK/delta.log" before-settle-delta \
    && pass "first worker paused after the ownership checks" \
    || fail "first worker never reached before-settle-delta"

"$HARNESS" gy-resurrect-competitor > "$WORK/competitor.log" 2>&1
grep -q "settle rc=0" "$WORK/competitor.log" \
    && pass "competing worker completed the settlement" \
    || fail "competing worker did not settle"

TOKEN_COUNT="$(m "print((db.ocs_balances.findOne({imsi:'999000000000965'}).settle_tokens||[]).length)" | tr -d '\r')"
[ "$TOKEN_COUNT" = "0" ] && pass "the competitor consumed the token" \
                         || fail "token still present after settlement ($TOKEN_COUNT)"

# Release the stale installer: it pushes the deterministic token again and
# loses the plan race. The token is left behind without any further write.
printf 'x' >&8
exec 8>&-
wait "$W2" 2>/dev/null
RECREATED="$(m "print((db.ocs_balances.findOne({imsi:'999000000000965'}).settle_tokens||[]).length)" | tr -d '\r')"
[ "$RECREATED" = "1" ] && pass "a consumed token was recreated by the loser" \
                       || fail "token was not recreated ($RECREATED)"

# Resume the first worker: with the token recreated, its delta can match again.
printf 'x' >&7
exec 7>&-
wait "$W1" 2>/dev/null
grep "settle rc=" "$WORK/delta.log" | tail -1

read -r USED RES AVAIL TOTAL < <(m "
    var b = db.ocs_balances.findOne({imsi:'999000000000965'});
    print(b.data_used.toString(), b.data_reserved.toString(),
          b.data_available.toString(), b.data_total.toString());
" | tr -d '\r')
STATE="$(m "print(db.ocs_reservations.findOne({session_id:'resurrect-gy;1'}).state)" | tr -d '\r')"

echo "final: used=$USED reserved=$RES available=$AVAIL total=$TOTAL state=$STATE"
if [ "$USED" = "200" ]; then
    pass "RESURRECTION REPRODUCED: the stale worker applied a second delta (used=200)"
else
    fail "expected a double settlement for this evidence script, got used=$USED"
fi

echo ""
echo "gy token resurrection: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
