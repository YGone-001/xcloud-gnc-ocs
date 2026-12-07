#!/bin/bash
# test-gy-fence-capacity.sh — cross-process atomic fence admission.
#
# Every admission is a real separate process (ocs-recon-harness fence-admit)
# against one disposable MongoDB. The suite proves the configured capacity is
# an upper bound, that the same identity occupies one slot, that recovery of an
# existing claim still works when admission is exhausted, and that a refused
# admission leaves the accounting documents untouched.
#
# Run through misc/tools/ocs/run-recon-isolated.sh.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
URI="$OCS_TEST_MONGODB_URI"
WORKF="${OCS_TEST_WORKDIR:-/tmp}/fence-cap"
mkdir -p "$WORKF"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness missing: $HARNESS (run ./compile-isolated.sh)" >&2
    exit 2
fi

seed() { # imsi
    m "
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_usage_records.deleteMany({imsi:'$1'});
        db.ocs_gy_request_outcomes.deleteMany({imsi:'$1'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong(100000), data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong(100000), version:NumberInt(1)});
    " >/dev/null 2>&1
}

seed_ledger() { # imsi entries
    m "
        var o = {};
        for (var i = 0; i < $2; i++)
            o['e' + String(i).padStart(23, '0')] = NumberLong(i + 1);
        db.ocs_balances.updateOne({imsi:'$1'},
            {\$set:{gy_fence:o, mutation_seq:NumberLong($2)}});
    " >/dev/null 2>&1
}

fence_count() {
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        var f = b && b.gy_fence ? b.gy_fence : {};
        print(Object.keys(f).length);
    "
}

balance_state() {
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b.data_used.toString() + ' ' + b.data_reserved.toString() +
              ' ' + b.data_available.toString());
    "
}

admit() { # imsi token -> prints rc, writes output file
    "$HARNESS" fence-admit "$1" "$2"
}

# Launch N concurrent admissions, each in its own process.
race() { # imsi prefix n
    local imsi="$1" prefix="$2" n="$3" i pids=()
    for i in $(seq 1 "$n"); do
        ( admit "$imsi" "$prefix$i" > "$WORKF/$prefix$i.out" 2>&1;
          echo $? > "$WORKF/$prefix$i.rc" ) &
        pids+=($!)
    done
    for i in "${pids[@]}"; do wait "$i"; done
}

race_same() { # imsi token n — all processes submit the same identity
    local imsi="$1" token="$2" n="$3" i pids=()
    for i in $(seq 1 "$n"); do
        ( admit "$imsi" "$token" > "$WORKF/same$i.out" 2>&1;
          echo $? > "$WORKF/same$i.rc" ) &
        pids+=($!)
    done
    for i in "${pids[@]}"; do wait "$i"; done
}

count_installed() {
    grep -l 'installed=1' "$WORKF"/"$1"*.out 2>/dev/null | wc -l | tr -d ' '
}
count_refused() {
    local i=0
    for f in "$WORKF"/"$1"*.rc; do
        [ "$(cat "$f")" = "3" ] && i=$((i + 1))
    done
    echo "$i"
}

echo ""
echo "== A1: one identity, many processes =="
IMSI=999000000003001
seed "$IMSI"
race_same "$IMSI" "same-token-000000000001" 4
assert_one() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
assert_one "$(count_installed same)" 1 "A1: exactly one process installed the claim"
assert_one "$(count_refused same)" 0 "A1: the other processes adopted it"
assert_one "$(fence_count "$IMSI")" 1 "A1: one identity occupies one slot"
fences="$(grep -h '^ADMIT rc=0' "$WORKF"/same*.out | sed 's/.*fence=\([0-9]*\).*/\1/' | sort -u)"
assert_one "$(echo "$fences" | wc -l | tr -d ' ')" 1 "A1: every process observed the same fence"
assert_one "$(echo "$fences" | head -1)" \
    "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'}); var f=b.gy_fence||{}; var k=Object.keys(f)[0]; print(String(f[k]));")" \
    "A1: the adopted fence is the installed one"

echo ""
echo "== A2: distinct identities below capacity =="
IMSI=999000000003002
seed "$IMSI"
race "$IMSI" "dist" 8
assert_one "$(count_installed dist)" 8 "A2: every distinct claim is admitted"
assert_one "$(count_refused dist)" 0 "A2: none refused below capacity"
assert_one "$(fence_count "$IMSI")" 8 "A2: eight slots consumed"
assert_one "$(balance_state "$IMSI")" "0 0 100000" "A2: admission touches no balance field"

echo ""
echo "== A3: final-slot contention at the exact capacity =="
IMSI=999000000003003
seed "$IMSI"
seed_ledger "$IMSI" 1022
assert_one "$(fence_count "$IMSI")" 1022 "A3: ledger pre-seeded below the limit"
race "$IMSI" "last" 4
assert_one "$(count_installed last)" 2 "A3: only the two remaining slots are granted"
assert_one "$(count_refused last)" 2 "A3: the extra processes are refused"
assert_one "$(fence_count "$IMSI")" 1024 "A3: the admission limit is never exceeded"
assert_one "$(m "print(db.ocs_balances.findOne({imsi:'$IMSI'}).gy_fence ? 1 : 0)")" 1 "A3: the ledger document is still readable"

echo ""
echo "== A4: exhaustion does not block recovery of an existing claim =="
EXISTING="$(grep -l 'installed=1' "$WORKF"/last*.out | head -1 | sed 's/.*last\([0-9]*\)\.out/\1/')"
assert_one "$(admit "$IMSI" "last$EXISTING" | grep -c 'installed=0')" 1 "A4: the existing claim is adopted while full"
assert_one "$(fence_count "$IMSI")" 1024 "A4: adoption allocates no new capacity"

echo ""
echo "== A5: new admission is refused at capacity =="
admit "$IMSI" "extra-new" > "$WORKF/extra.out" 2>&1
assert_one "$?" 3 "A5: the new claim is refused"
grep -q 'state=refused' "$WORKF/extra.out" \
    && pass "A5: refusal is explicit" \
    || fail "A5: refusal is not explicit"
assert_one "$(fence_count "$IMSI")" 1024 "A5: refusal adds no entry"
assert_one "$(balance_state "$IMSI")" "0 0 100000" "A5: refusal mutates no balance field"
assert_one "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}) + db.ocs_gy_request_outcomes.countDocuments({imsi:'$IMSI'}))")" 0 "A5: refusal writes no usage or outcome"

echo ""
echo "== A6: process restart preserves the admission state =="
fence_before="$(grep -h '^ADMIT rc=0' "$WORKF/last$EXISTING.out" | sed 's/.*fence=\([0-9]*\).*/\1/')"
out="$(admit "$IMSI" "last$EXISTING" | grep '^ADMIT rc=0')"
assert_one "$(echo "$out" | grep -c 'installed=0')" 1 "A6: a fresh process adopts the durable claim"
assert_one "$(echo "$out" | sed 's/.*fence=\([0-9]*\).*/\1/')" "$fence_before" "A6: the fence number is unchanged after restart"

echo ""
echo "== A7: full ledger with an applied receipt =="
# A receipt marks an applied mutation; admission must report it and add nothing.
IMSI=999000000003004
seed "$IMSI"
seed_ledger "$IMSI" 1024
m "
    db.ocs_balances.updateOne({imsi:'$IMSI'}, {\$set:{
        'gy_receipts.r000000000000000000000001': {token:'r000000000000000000000001'}}});
" >/dev/null 2>&1
out="$(admit "$IMSI" "r000000000000000000000001")"
assert_one "$(echo "$out" | grep -c 'state=already-applied')" 1 "A7: an applied receipt is reported, not re-armed"
assert_one "$(fence_count "$IMSI")" 1024 "A7: no fence entry is added for an applied mutation"

echo ""
echo "== A8: repeated contention trials are stable =="
IMSI=999000000003005
seed "$IMSI"
for trial in 1 2 3; do
    seed "$IMSI"
    seed_ledger "$IMSI" 1023
    race "$IMSI" "t$trial-" 3
    assert_one "$(count_installed "t$trial-")" 1 \
        "A8/$trial: exactly one final slot is granted"
    assert_one "$(count_refused "t$trial-")" 2 \
        "A8/$trial: the other two are refused"
    assert_one "$(fence_count "$IMSI")" 1024 \
        "A8/$trial: the bound holds under contention"
done

echo ""
echo "fence capacity: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
