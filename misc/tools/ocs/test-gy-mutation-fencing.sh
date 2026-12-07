#!/bin/bash
# test-gy-mutation-fencing.sh — correctness regression for the durable Gy
# mutation contract (fence + applied receipt).
#
# Every scenario drives real processes through the production settlement and
# release paths, using harness-controlled pause points. The suite asserts exact
# financial state, not merely arithmetic conservation.
#
# Run through run-recon-isolated.sh (verified disposable MongoDB).
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
URI="$OCS_TEST_MONGODB_URI"
WORK="$OCS_TEST_WORKDIR/fencing"
mkdir -p "$WORK"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1"; }

[ -x "$HARNESS" ] || { echo "ABORT: harness missing" >&2; exit 2; }

wait_hook() { # log point
    local i
    for i in $(seq 1 200); do
        grep -q "^HOOK $2$" "$1" 2>/dev/null && return 0
        sleep 0.05
    done
    return 1
}

seed() { # imsi session total reserved used avail [fences] [receipts]
    set +u
    local fences="$7" receipts="$8"
    set -u
    m "
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_reservations.deleteMany({imsi:'$1'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong('$3'), data_used:NumberLong('$5'),
            data_reserved:NumberLong('$4'),
            data_available:NumberLong('$6'),
            settle_tokens:[], gy_fence:{$fences}, gy_receipts:{$receipts}});
        db.ocs_reservations.insertOne({session_id:'$2', imsi:'$1',
            apn:'internet', state:'active',
            charging_type:'data_volume', reserved_octets:NumberLong('$4'),
            used_octets:NumberLong('$5'), released_octets:NumberLong(0),
            created_at:new Date().toISOString()});
    " >/dev/null 2>&1
}

bal() { # imsi -> used reserved available total
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b.data_used.toString() + ' ' + b.data_reserved.toString() + ' ' +
              b.data_available.toString() + ' ' + b.data_total.toString());
    " | tr -d '\r'
}

state_of() {
    m "var r=db.ocs_reservations.findOne({session_id:'$1'});
       print(r ? r.state : 'missing');" | tr -d '\r'
}

counter() { # imsi field
    m "var b=db.ocs_balances.findOne({imsi:'$1'});
       print(Object.keys(b['$2']||{}).length);" | tr -d '\r'
}

assert_eq() { # desc expected actual
    [ "$2" = "$3" ] && pass "$1" || fail "$1 (expected $2, got $3)"
}

assert_bal() { # desc imsi expected "u r a t"
    local got
    got="$(bal "$2")"
    assert_eq "$1" "$3" "$got"
}

settle() { # log imsi session used [p1] [p2]
    local log="$WORK/$1.log" imsi="$2" sid="$3" used="$4"
    shift 4
    "$HARNESS" gy-settle "$imsi" "$sid" "$used" "$@" > "$log" 2>&1
}

release() { # log imsi session [p1] [p2]
    local log="$WORK/$1.log" imsi="$2" sid="$3"
    shift 3
    "$HARNESS" gy-release "$imsi" "$sid" "$@" > "$log" 2>&1
}

echo ""
echo "== S1: confirmed three-worker resurrection =="
IMSI1=999000000000965
SID1="resurrect-gy;1"
seed "$IMSI1" "$SID1" 10000 1000 0 9000

# C reads the reservation while it is still unclaimed, then pauses before
# installing its claim. A and B complete the settlement meanwhile.
rm -f "$WORK/s1c.fifo"
mkfifo "$WORK/s1c.fifo"
"$HARNESS" gy-settle "$IMSI1" "$SID1" 100 before-settle-claim \
    < "$WORK/s1c.fifo" > "$WORK/s1c.log" 2>&1 &
C1=$!
exec 8>"$WORK/s1c.fifo"
wait_hook "$WORK/s1c.log" before-settle-claim \
    && pass "S1: stale worker C paused before its claim" \
    || fail "S1: C never reached before-settle-claim"

if settle s1a "$IMSI1" "$SID1" 100; then
    pass "S1: worker A completed the settlement"
else
    fail "S1: worker A failed"
fi
if settle s1b "$IMSI1" "$SID1" 100; then
    pass "S1: worker B observed the completed settlement"
else
    fail "S1: worker B failed"
fi

if kill -0 "$C1" 2>/dev/null; then printf 'x' >&8; fi
exec 8>&-
wait "$C1" 2>/dev/null

assert_bal "S1: exactly one settlement (100/0/9900)" "$IMSI1" "100 0 9900 10000"
assert_eq "S1: reservation settled" settled "$(state_of "$SID1")"
assert_eq "S1: no executable claim left" 0 "$(counter "$IMSI1" settle_tokens)"
assert_eq "S1: applied receipt retired" 0 "$(counter "$IMSI1" gy_receipts)"
# CP3B: a terminal operation leaves the hot state; its identity survives in the
# operation archive and admission answers it as already applied.
assert_eq "S1: fence retired from the hot state" 0 "$(counter "$IMSI1" gy_fence)"
assert_eq "S1: operation archived" 1 \
    "$(m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI1'}))" | tr -d '\r')"
grep -q "settle rc=0" "$WORK/s1c.log" \
    && fail "S1: stale C must not report a successful settlement" \
    || pass "S1: stale C could not settle"

echo ""
echo "== S2: release resurrection =="
IMSI2=999000000000966
SID2="release-fence;1"
seed "$IMSI2" "$SID2" 10000 1000 0 9000

rm -f "$WORK/s2c.fifo"
mkfifo "$WORK/s2c.fifo"
"$HARNESS" gy-release "$IMSI2" "$SID2" before-release-claim \
    < "$WORK/s2c.fifo" > "$WORK/s2c.log" 2>&1 &
C2=$!
exec 8>"$WORK/s2c.fifo"
wait_hook "$WORK/s2c.log" before-release-claim \
    && pass "S2: stale worker C paused before its claim" \
    || fail "S2: C never reached before-release-claim"

release s2a "$IMSI2" "$SID2" \
    && pass "S2: worker A completed the release" \
    || fail "S2: worker A failed"

if kill -0 "$C2" 2>/dev/null; then printf 'x' >&8; fi
exec 8>&-
wait "$C2" 2>/dev/null

assert_bal "S2: quota returned exactly once (0/0/10000)" "$IMSI2" "0 0 10000 10000"
assert_eq "S2: reservation released" released "$(state_of "$SID2")"
assert_eq "S2: no claim left" 0 "$(counter "$IMSI2" settle_tokens)"
assert_eq "S2: receipt retired" 0 "$(counter "$IMSI2" gy_receipts)"
assert_bal "S2: stale C did not return the quota twice" "$IMSI2" "0 0 10000 10000"

echo ""
echo "== S3: crash after the atomic mutation =="
IMSI3=999000000000967
SID3="crash-after;1"
seed "$IMSI3" "$SID3" 10000 1000 0 9000
rm -f "$WORK/s3.fifo"
mkfifo "$WORK/s3.fifo"
"$HARNESS" gy-settle "$IMSI3" "$SID3" 100 after-settle-delta \
    < "$WORK/s3.fifo" > "$WORK/s3.log" 2>&1 &
W3=$!
exec 7>"$WORK/s3.fifo"
wait_hook "$WORK/s3.log" after-settle-delta \
    && pass "S3: mutation applied before the crash" \
    || fail "S3: never reached after-settle-delta"
kill -9 "$W3" 2>/dev/null
exec 7>&-
wait "$W3" 2>/dev/null
assert_bal "S3: durable delta survived the crash" "$IMSI3" "100 0 9900 10000"
assert_eq "S3: receipt present after the crash" 1 "$(counter "$IMSI3" gy_receipts)"
assert_eq "S3: reservation still active" active "$(state_of "$SID3")"
settle s3retry "$IMSI3" "$SID3" 100 \
    && pass "S3: retry finalised the reservation" \
    || fail "S3: retry failed"
assert_bal "S3: retry did not apply a second delta" "$IMSI3" "100 0 9900 10000"
assert_eq "S3: reservation settled" settled "$(state_of "$SID3")"
assert_eq "S3: receipt retired by the retry" 0 "$(counter "$IMSI3" gy_receipts)"

echo ""
echo "== S4: crash before the atomic mutation =="
IMSI4=999000000000968
SID4="crash-before;1"
seed "$IMSI4" "$SID4" 10000 1000 0 9000
rm -f "$WORK/s4.fifo"
mkfifo "$WORK/s4.fifo"
"$HARNESS" gy-settle "$IMSI4" "$SID4" 100 before-settle-delta \
    < "$WORK/s4.fifo" > "$WORK/s4.log" 2>&1 &
W4=$!
exec 7>"$WORK/s4.fifo"
wait_hook "$WORK/s4.log" before-settle-delta \
    && pass "S4: paused before the mutation" \
    || fail "S4: never reached before-settle-delta"
kill -9 "$W4" 2>/dev/null
exec 7>&-
wait "$W4" 2>/dev/null
assert_bal "S4: balance untouched by the crashed attempt" "$IMSI4" "0 1000 9000 10000"
settle s4retry "$IMSI4" "$SID4" 100 \
    && pass "S4: retry settled" || fail "S4: retry failed"
assert_bal "S4: exactly one delta after recovery" "$IMSI4" "100 0 9900 10000"

echo ""
echo "== S5: crash during terminal finalisation =="
IMSI5=999000000000969
SID5="crash-final;1"
seed "$IMSI5" "$SID5" 10000 1000 0 9000
rm -f "$WORK/s5.fifo"
mkfifo "$WORK/s5.fifo"
"$HARNESS" gy-settle "$IMSI5" "$SID5" 100 before-settle-finalise \
    < "$WORK/s5.fifo" > "$WORK/s5.log" 2>&1 &
W5=$!
exec 7>"$WORK/s5.fifo"
wait_hook "$WORK/s5.log" before-settle-finalise \
    && pass "S5: delta durable, finalisation interrupted" \
    || fail "S5: never reached before-settle-finalise"
kill -9 "$W5" 2>/dev/null
exec 7>&-
wait "$W5" 2>/dev/null
assert_bal "S5: one delta before the crash" "$IMSI5" "100 0 9900 10000"
settle s5retry "$IMSI5" "$SID5" 100 \
    && pass "S5: recovery finalised" || fail "S5: recovery failed"
assert_bal "S5: no second delta" "$IMSI5" "100 0 9900 10000"
assert_eq "S5: reservation settled" settled "$(state_of "$SID5")"

echo ""
echo "== S6/S7/S8: settlement versus settlement, release, release =="
IMSI6=999000000000970
SID6="race-ss;1"
seed "$IMSI6" "$SID6" 10000 1000 0 9000
rm -f "$WORK/s6.fifo"
mkfifo "$WORK/s6.fifo"
"$HARNESS" gy-settle "$IMSI6" "$SID6" 100 before-settle-delta \
    < "$WORK/s6.fifo" > "$WORK/s6a.log" 2>&1 &
W6=$!
exec 7>"$WORK/s6.fifo"
wait_hook "$WORK/s6a.log" before-settle-delta >/dev/null 2>&1
settle s6b "$IMSI6" "$SID6" 100 >/dev/null 2>&1
if kill -0 "$W6" 2>/dev/null; then printf 'x' >&7 2>/dev/null; fi
exec 7>&-
wait "$W6" 2>/dev/null
assert_bal "S6: one settlement under a settlement race" "$IMSI6" "100 0 9900 10000"

IMSI7=999000000000971
SID7="race-rr;1"
seed "$IMSI7" "$SID7" 10000 1000 0 9000
rm -f "$WORK/s7.fifo"
mkfifo "$WORK/s7.fifo"
"$HARNESS" gy-release "$IMSI7" "$SID7" before-release-delta \
    < "$WORK/s7.fifo" > "$WORK/s7a.log" 2>&1 &
W7=$!
exec 7>"$WORK/s7.fifo"
wait_hook "$WORK/s7a.log" before-release-delta >/dev/null 2>&1
release s7b "$IMSI7" "$SID7" >/dev/null 2>&1
if kill -0 "$W7" 2>/dev/null; then printf 'x' >&7 2>/dev/null; fi
exec 7>&-
wait "$W7" 2>/dev/null
assert_bal "S7: one release under a release race" "$IMSI7" "0 0 10000 10000"

IMSI8=999000000000972
SID8="race-sr;1"
seed "$IMSI8" "$SID8" 10000 1000 0 9000
rm -f "$WORK/s8.fifo"
mkfifo "$WORK/s8.fifo"
"$HARNESS" gy-settle "$IMSI8" "$SID8" 100 before-settle-delta \
    < "$WORK/s8.fifo" > "$WORK/s8a.log" 2>&1 &
W8=$!
exec 7>"$WORK/s8.fifo"
wait_hook "$WORK/s8a.log" before-settle-delta >/dev/null 2>&1
release s8b "$IMSI8" "$SID8" >/dev/null 2>&1
REL_RC="$(grep -o 'release rc=[0-9-]*' "$WORK/s8b.log" | head -1 | cut -d= -f2)"
if kill -0 "$W8" 2>/dev/null; then printf 'x' >&7 2>/dev/null; fi
exec 7>&-
wait "$W8" 2>/dev/null
assert_bal "S8: settlement wins, release cannot consume the entitlement" \
    "$IMSI8" "100 0 9900 10000"
assert_eq "S8: reservation settled once" settled "$(state_of "$SID8")"
[ "$REL_RC" != "0" ] && pass "S8: release reported failure during settlement" \
                     || fail "S8: release reported success while settlement owned it ($REL_RC)"

echo ""
echo "== S9: concurrent distinct reservations =="
IMSI9=999000000000973
seed "$IMSI9" "multi-a;1" 1000 400 0 200
m "db.ocs_reservations.insertOne({session_id:'multi-b;1', imsi:'$IMSI9',
    apn:'internet', state:'active', charging_type:'data_volume',
    reserved_octets:NumberLong(400), used_octets:NumberLong(0),
    released_octets:NumberLong(0), created_at:new Date().toISOString()});
   db.ocs_balances.updateOne({imsi:'$IMSI9'},
    {\$set:{data_reserved:NumberLong(800)}});" >/dev/null 2>&1
"$HARNESS" gy-settle "$IMSI9" "multi-a;1" 400 > "$WORK/s9a.log" 2>&1 &
WA=$!
"$HARNESS" gy-settle "$IMSI9" "multi-b;1" 400 > "$WORK/s9b.log" 2>&1 &
WB=$!
wait "$WA"; RCA=$?
wait "$WB"; RCB=$?
assert_eq "S9: both distinct settlements succeeded" "0 0" "$RCA $RCB"
assert_bal "S9: both reservations accounted independently" "$IMSI9" "800 0 200 1000"
assert_eq "S9: first reservation settled" settled "$(state_of 'multi-a;1')"
assert_eq "S9: second reservation settled" settled "$(state_of 'multi-b;1')"

echo ""
echo "== S10: overuse beyond available balance =="
IMSI10=999000000000974
SID10="overuse;1"
seed "$IMSI10" "$SID10" 1000 1000 0 0
settle s10 "$IMSI10" "$SID10" 1500
grep -q "settle rc=0" "$WORK/s10.log" \
    && pass "S10: settlement completed with the reserved amount" \
    || fail "S10: settlement failed unexpectedly"
# Overuse beyond the available balance is clamped: the reserved entitlement is
# charged, the unbacked excess is not, and no counter goes negative.
assert_bal "S10: clamp keeps every counter non-negative" "$IMSI10" "1000 0 0 1000"
assert_eq "S10: reservation settled at the reserved amount" settled \
    "$(state_of "$SID10")"

echo ""
echo "== S11: fence ledger capacity =="
IMSI11=999000000000975
SID11="capacity;1"
m "
    db.ocs_balances.deleteMany({imsi:'$IMSI11'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI11'});
    var f = {};
    for (var i = 0; i < 65536; i++)
        f[('000000000000000000000000' + i.toString(16)).slice(-24)] = NumberLong(i + 1);
    db.ocs_balances.insertOne({imsi:'$IMSI11', data_total:NumberLong(10000),
        data_used:NumberLong(0), data_reserved:NumberLong(1000),
        data_available:NumberLong(9000), settle_tokens:[],
        gy_fence:f, gy_receipts:{}});
    db.ocs_reservations.insertOne({session_id:'$SID11', imsi:'$IMSI11',
        apn:'internet', state:'active', charging_type:'data_volume',
        reserved_octets:NumberLong(1000), used_octets:NumberLong(0),
        released_octets:NumberLong(0), created_at:new Date().toISOString()});
" >/dev/null 2>&1
settle s11 "$IMSI11" "$SID11" 100
grep -q "settle rc=0" "$WORK/s11.log" \
    && fail "S11: claim must fail closed when the fence ledger is full" \
    || pass "S11: full ledger refuses new authorization"
assert_bal "S11: capacity refusal leaves the balance untouched" \
    "$IMSI11" "0 1000 9000 10000"

echo ""
echo "gy mutation fencing: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
