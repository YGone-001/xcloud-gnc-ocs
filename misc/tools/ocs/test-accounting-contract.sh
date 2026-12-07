#!/bin/bash
# test-accounting-contract.sh — qualification of the unified accounting
# mutation contract (R1-R5): legacy token semantics, orphan claims, release
# conservation and shared-balance concurrency.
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
PASS=0
FAIL=0

pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1"; }

[ -x "$HARNESS" ] || { echo "ABORT: harness missing" >&2; exit 2; }

bal() { # imsi -> used reserved available total
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b.data_used.toString() + ' ' + b.data_reserved.toString() + ' ' +
              b.data_available.toString() + ' ' + b.data_total.toString());
    " | tr -d '\r'
}

resv() { # session field
    m "
        var r = db.ocs_reservations.findOne({session_id:'$1'});
        print(r && r['$2'] !== undefined ? String(r['$2']) : 'missing');
    " | tr -d '\r'
}

b1() { # imsi
    local d
    d="$(m "
        var r = db.ocs_balances.aggregate([
            {\$match:{imsi:'$1'}},
            {\$project:{d:{\$subtract:[
                {\$add:['\$data_used','\$data_reserved','\$data_available']},
                '\$data_total']}}}]).toArray();
        print(r[0].d.toString());
    " | tr -d '\r')"
    [ "$d" = "0" ] && pass "B1 holds for $1" || fail "B1 delta=$d for $1"
}

assert_eq() { # desc expected actual
    [ "$2" = "$3" ] && pass "$1" || fail "$1 (expected $2, got $3)"
}

seed_settle() { # token_on_balance plan_extra fence
    m "
        db.ocs_balances.deleteMany({imsi:'999000000000961'});
        db.ocs_reservations.deleteMany({session_id:'contract-gy;1'});
        db.ocs_balances.insertOne({imsi:'999000000000961',
            data_total:NumberLong(10000), data_used:NumberLong(0),
            data_reserved:NumberLong(1000), data_available:NumberLong(9000),
            settle_tokens: $1 ? ['aabbccddeeff001122334455'] : [],
            gy_fence: {$3}});
        db.ocs_reservations.insertOne({_id:ObjectId('aabbccddeeff001122334455'),
            session_id:'contract-gy;1',
            imsi:'999000000000961', apn:'internet', state:'active',
            charging_type:'data_volume', reserved_octets:NumberLong(1000),
            used_octets:NumberLong(0), released_octets:NumberLong(0),
            settle_token:'aabbccddeeff001122334455',
            settle_state:'pending', settle_used:NumberLong(0),
            settle_debit:NumberLong(100), settle_reserved:NumberLong(1000),
            settle_released:NumberLong(900), settle_overuse:NumberLong(0),
            $2});
    " >/dev/null 2>&1
}

FENCE_ROW="'aabbccddeeff001122334455':NumberLong(7)"
P3="\"settle_protocol\":NumberInt(3), \"settle_fence\":NumberLong(7)"

echo "== R2: legacy, protocol-2 and protocol-3 settlement states =="

# A: unversioned plan, token already retired -> ambiguous.
seed_settle 0 "" ""
m "db.ocs_reservations.updateOne({session_id:'contract-gy;1'},
    {\$unset:{settle_token:'', settle_state:''}});" >/dev/null 2>&1
m "db.ocs_reservations.updateOne({session_id:'contract-gy;1'},
    {\$set:{settle_token:'aabbccddeeff001122334455', settle_state:'pending'}});" >/dev/null 2>&1
OUT="$("$HARNESS" settle-contract 2>&1)"
echo "$OUT" | grep -q "settle rc=0" \
    && fail "legacy plan without token must not succeed" \
    || pass "legacy plan without token is rejected"
assert_eq "legacy ambiguity is recorded" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "legacy ambiguity leaves the balance untouched" "0 1000 9000" "$U $R $A"
b1 999000000000961

# B: unversioned plan with the token still present. At 95c9de0 the token meant
# "delta applied"; at 5196bb8 it meant "claimed, not applied". Identical
# records, opposite meanings: fail closed.
seed_settle 1 "" ""
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "legacy plan with token is not re-applied" "0 1000 9000" "$U $R $A"
assert_eq "legacy plan with token is marked for review" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"
b1 999000000000961
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "repeated legacy settlement never re-applies" "0 1000 9000" "$U $R $A"

# B2: the applied-token implementation with the delta already applied.
seed_settle 1 "" ""
m "db.ocs_balances.updateOne({imsi:'999000000000961'},{\$set:{
    data_used:NumberLong(100), data_reserved:NumberLong(0),
    data_available:NumberLong(9900)}});" >/dev/null 2>&1
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "applied-token legacy record is not charged twice" "100 0 9900" "$U $R $A"
assert_eq "applied-token legacy record is marked for review" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"
b1 999000000000961

# B3: a settled reservation that still carries its token is terminal.
m "
    db.ocs_balances.deleteMany({imsi:'999000000000961'});
    db.ocs_reservations.deleteMany({session_id:'contract-gy;1'});
    db.ocs_balances.insertOne({imsi:'999000000000961',
        data_total:NumberLong(10000), data_used:NumberLong(100),
        data_reserved:NumberLong(0), data_available:NumberLong(9900),
        settle_tokens:['aabbccddeeff001122334455']});
    db.ocs_reservations.insertOne({_id:ObjectId('aabbccddeeff001122334455'),
        session_id:'contract-gy;1',
        imsi:'999000000000961', apn:'internet', state:'settled',
        charging_type:'data_volume', reserved_octets:NumberLong(1000),
        used_octets:NumberLong(100), settle_token:'aabbccddeeff001122334455',
        settle_state:'settled', settle_protocol:NumberInt(3),
        settle_fence:NumberLong(7)});
" >/dev/null 2>&1
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "terminal record with a residual token is untouched" "100 0 9900" "$U $R $A"
assert_eq "terminal record keeps its token as evidence" 1 \
    "$(m "print(db.ocs_balances.findOne({imsi:'999000000000961'}).settle_tokens.length)" | tr -d '\r')"

# C: protocol-2 plan without a token. Protocol 2 predates the fence, so the
# record cannot be fenced and must fail closed in both token states.
seed_settle 0 "\"settle_protocol\":NumberInt(2)" ""
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "protocol-2 plan without token applies nothing" "0 1000 9000" "$U $R $A"
assert_eq "protocol-2 plan without token is flagged" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"

# D: protocol-2 plan with a token.
seed_settle 1 "\"settle_protocol\":NumberInt(2)" ""
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "protocol-2 plan with token is not applied" "0 1000 9000" "$U $R $A"
assert_eq "protocol-2 plan with token is flagged" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"

# E: protocol-3 plan with a matching fence -> apply exactly once.
seed_settle 1 "$P3" "$FENCE_ROW"
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "protocol-3 plan applies exactly once" "100 0 9900" "$U $R $A"
assert_eq "protocol-3 reservation settled" settled "$(resv 'contract-gy;1' state)"
assert_eq "protocol-3 receipt retired" 0 \
    "$(m "print(Object.keys(db.ocs_balances.findOne({imsi:'999000000000961'}).gy_receipts||{}).length)" | tr -d '\r')"
assert_eq "protocol-3 fence retired from the hot state" 0 \
    "$(m "print(Object.keys(db.ocs_balances.findOne({imsi:'999000000000961'}).gy_fence||{}).length)" | tr -d '\r')"
b1 999000000000961
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "protocol-3 replay is idempotent" "100 0 9900" "$U $R $A"

# F: protocol-3 plan whose receipt proves the mutation already ran.
seed_settle 0 "$P3" "$FENCE_ROW"
m "db.ocs_balances.updateOne({imsi:'999000000000961'},{\$set:{
    gy_receipts:{'aabbccddeeff001122334455':{token:'aabbccddeeff001122334455',
        protocol:NumberInt(3), fence:NumberLong(7), debit:NumberLong(100),
        reserved:NumberLong(1000), released:NumberLong(900),
        used:NumberLong(100)}}}});" >/dev/null 2>&1
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "receipt without a delta finalises only" "0 1000 9000" "$U $R $A"
assert_eq "receipt recovery settles the reservation" settled \
    "$(resv 'contract-gy;1' state)"
assert_eq "receipt retired after recovery" 0 \
    "$(m "print(Object.keys(db.ocs_balances.findOne({imsi:'999000000000961'}).gy_receipts||{}).length)" | tr -d '\r')"

# G: protocol-3 plan with no token and no receipt is contradictory.
seed_settle 0 "$P3" "$FENCE_ROW"
"$HARNESS" settle-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "missing token without receipt applies nothing" "0 1000 9000" "$U $R $A"
assert_eq "missing token without receipt is flagged" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"

# Overuse settlement whose extra debit exceeds availability must fail closed.
m "
    db.ocs_balances.deleteMany({imsi:'999000000000961'});
    db.ocs_reservations.deleteMany({session_id:'contract-gy;1'});
    db.ocs_balances.insertOne({imsi:'999000000000961',
        data_total:NumberLong(1100), data_used:NumberLong(0),
        data_reserved:NumberLong(1000), data_available:NumberLong(100),
        settle_tokens:['aabbccddeeff001122334455'],
        gy_fence:{'aabbccddeeff001122334455':NumberLong(7)}});
    db.ocs_reservations.insertOne({_id:ObjectId('aabbccddeeff001122334455'),
        session_id:'contract-gy;1',
        imsi:'999000000000961', apn:'internet', state:'active',
        charging_type:'data_volume', reserved_octets:NumberLong(500),
        used_octets:NumberLong(0),
        settle_token:'aabbccddeeff001122334455', settle_state:'pending',
        settle_used:NumberLong(800), settle_debit:NumberLong(800),
        settle_reserved:NumberLong(500), settle_released:NumberLong(-300),
        settle_overuse:NumberLong(300), settle_protocol:NumberInt(3),
        settle_fence:NumberLong(7)});
" >/dev/null 2>&1
OUT="$("$HARNESS" settle-contract 2>&1)"
echo "$OUT" | grep -q "settle rc=0" \
    && fail "overuse settlement must not succeed on stale availability" \
    || pass "overuse settlement is refused when availability is short"
assert_eq "overuse settlement is marked for review" recovery_required \
    "$(resv 'contract-gy;1' settle_state)"
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "overuse settlement leaves a non-negative balance" "0 1000 100" "$U $R $A"
b1 999000000000961

echo ""
echo "== R3: orphan balance claim =="

seed_settle 1 "$P3" "$FENCE_ROW"
m "db.ocs_balances.updateOne({imsi:'999000000000961'},
    {\$push:{settle_tokens:'ffffffffffffffffffffffff'}});" >/dev/null 2>&1
"$HARNESS" settle-contract >/dev/null 2>&1
ORPHAN="$(m "
    var b = db.ocs_balances.findOne({imsi:'999000000000961'});
    print(b.settle_tokens.filter(function(t){return t==='ffffffffffffffffffffffff';}).length);
" | tr -d '\r')"
TOKENS="$(m "print(db.ocs_balances.findOne({imsi:'999000000000961'}).settle_tokens.length)" | tr -d '\r')"
assert_eq "orphan claim survives and is not consumed by another settlement" 1 "$ORPHAN"
assert_eq "only the orphan token remains" 1 "$TOKENS"
read -r U R A T <<<"$(bal 999000000000961)"
assert_eq "orphan claim does not alter the settlement result" "100 0 9900" "$U $R $A"

echo ""
echo "== R4: release conservation =="

seed_release() { # used_octets balance_used balance_total
    m "
        db.ocs_balances.deleteMany({imsi:'999000000000962'});
        db.ocs_reservations.deleteMany({session_id:'contract-rel;1'});
        db.ocs_balances.insertOne({imsi:'999000000000962',
            data_total:NumberLong('$3'), data_used:NumberLong('$2'),
            data_reserved:NumberLong(1000), data_available:NumberLong('$3'-1000-'$2'),
            settle_tokens:[]});
        db.ocs_reservations.insertOne({session_id:'contract-rel;1',
            imsi:'999000000000962', apn:'cmnet', state:'active',
            charging_type:'data_volume', reserved_octets:NumberLong(1000),
            used_octets:NumberLong('$1'), released_octets:NumberLong(0)});
    " >/dev/null 2>&1
}

seed_release 0 0 10000
"$HARNESS" release-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "unused release returns the whole reservation" "0 0 10000" "$U $R $A"
assert_eq "unused release records released_octets" 1000 "$(resv 'contract-rel;1' released_octets)"
b1 999000000000962

seed_release 200 0 10000
"$HARNESS" release-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "partially used release charges the reported usage" "200 0 9800" "$U $R $A"
assert_eq "partially used release records the returned quota" 800 "$(resv 'contract-rel;1' released_octets)"
assert_eq "partially used release records the settled usage" 200 "$(resv 'contract-rel;1' settled_used_octets)"
b1 999000000000962

"$HARNESS" release-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "repeated release is a no-op" "200 0 9800" "$U $R $A"

# Legacy release plan without protocol and without a balance token.
seed_release 200 0 10000
m "db.ocs_reservations.updateOne({session_id:'contract-rel;1'},{\$set:{
    release_token:'bbbbbbbbbbbbbbbbbbbbbbbb', release_state:'pending',
    release_return:NumberLong(800), release_used:NumberLong(200)}});" >/dev/null 2>&1
"$HARNESS" release-contract >/dev/null 2>&1
assert_eq "legacy release plan without token needs review" recovery_required \
    "$(resv 'contract-rel;1' release_state)"
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "legacy release ambiguity keeps the balance" "0 1000 9000" "$U $R $A"
b1 999000000000962

# Legacy release plan whose token is still on the balance: under the claim
# implementation it was never applied; under any applied-token variant it was.
seed_release 200 0 10000
m "db.ocs_reservations.updateOne({session_id:'contract-rel;1'},{\$set:{
    release_token:'cccccccccccccccccccccccc', release_state:'pending',
    release_return:NumberLong(800), release_used:NumberLong(200)}});
   db.ocs_balances.updateOne({imsi:'999000000000962'},
    {\$push:{settle_tokens:'cccccccccccccccccccccccc'}});" >/dev/null 2>&1
"$HARNESS" release-contract >/dev/null 2>&1
assert_eq "legacy release plan with token needs review" recovery_required \
    "$(resv 'contract-rel;1' release_state)"
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "legacy release with token does not return quota again" "0 1000 9000" "$U $R $A"
b1 999000000000962

# Overuse greater than the remaining availability must fail closed.
seed_release 1500 0 1200
"$HARNESS" release-contract >/dev/null 2>&1
read -r U R A T <<<"$(bal 999000000000962)"
assert_eq "overuse release cannot drive availability negative" 200 "$A"
assert_eq "overuse release is marked for review" recovery_required \
    "$(resv 'contract-rel;1' release_state)"
b1 999000000000962

echo ""
echo "== R2: legacy SMS pending-only marker =="

OPID="$(python3 -c "import hashlib;print(hashlib.sha256(b'sms|999000000000963|contract-sms;1|4|0').hexdigest())")"
m "
    db.ocs_balances.deleteMany({imsi:'999000000000963'});
    db.ocs_charging_operations.deleteMany({imsi:'999000000000963'});
    db.ocs_balances.insertOne({imsi:'999000000000963', sms_total:NumberLong(10),
        sms_used:NumberLong(1), sms_available:NumberLong(9),
        sms_pending_debits:['$OPID:1'], sms_applied_debits:[]});
" >/dev/null 2>&1
"$HARNESS" sms-legacy-compensate >/dev/null 2>&1
USED_SMS="$(m "print(Number(db.ocs_balances.findOne({imsi:'999000000000963'}).sms_used))" | tr -d '\r')"
AVAIL_SMS="$(m "print(Number(db.ocs_balances.findOne({imsi:'999000000000963'}).sms_available))" | tr -d '\r')"
LEFT="$(m "
    var b=db.ocs_balances.findOne({imsi:'999000000000963'});
    print((b.sms_pending_debits||[]).length + (b.sms_applied_debits||[]).length);
" | tr -d '\r')"
assert_eq "legacy pending marker is refunded once" "0 10" "$USED_SMS $AVAIL_SMS"
assert_eq "legacy refund consumes its marker" 0 "$LEFT"

echo ""
echo "== R5: shared-balance reservation concurrency =="

m "
    db.ocs_balances.deleteMany({imsi:'999000000000964'});
    db.ocs_reservations.deleteMany({imsi:'999000000000964'});
    db.ocs_balances.insertOne({imsi:'999000000000964',
        data_total:NumberLong(1000), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(1000)});
" >/dev/null 2>&1

"$HARNESS" reserve-contract "contract-res-a;1" 600 > "$OCS_TEST_WORKDIR/res-a.log" 2>&1 &
RA=$!
"$HARNESS" reserve-contract "contract-res-b;1" 600 > "$OCS_TEST_WORKDIR/res-b.log" 2>&1 &
RB=$!
wait $RA; RCA=$?
wait $RB; RCB=$?
GA="$(grep -o 'granted=[0-9]*' "$OCS_TEST_WORKDIR/res-a.log" | cut -d= -f2)"
GB="$(grep -o 'granted=[0-9]*' "$OCS_TEST_WORKDIR/res-b.log" | cut -d= -f2)"
read -r U R A T <<<"$(bal 999000000000964)"
assert_eq "both concurrent reservations succeed" "0 0" "$RCA $RCB"
assert_eq "concurrent grants never exceed the balance" 1000 "$((GA + GB))"
assert_eq "balance after concurrent reservation" "0 1000 0" "$U $R $A"
b1 999000000000964

"$HARNESS" reserve-contract "contract-res-c;1" 100 > "$OCS_TEST_WORKDIR/res-c.log" 2>&1
grep -q "reserve rc=0" "$OCS_TEST_WORKDIR/res-c.log" \
    && fail "reservation succeeded with no availability" \
    || pass "reservation is refused when nothing is available"
read -r U R A T <<<"$(bal 999000000000964)"
assert_eq "refused reservation leaves the balance" "0 1000 0" "$U $R $A"

echo ""
echo "accounting contract: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
