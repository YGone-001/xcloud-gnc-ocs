#!/bin/bash
# test-gy-service-identity.sh — canonical Gy service identity, Unsigned32
# boundaries, grant policy and service-aware persistence foundations.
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

out_of() {
    "$HARNESS" "$@" 2>/dev/null |
        grep -E '^(KEY|EQUAL|GRANT|RESERVE|FIND|IDS)' | head -1
}
field() { echo "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }

echo ""
echo "== identity: keys and boundaries =="
K_ABSENT="$(out_of service-identity internet 0 0 1 0 internet 0 0 1 1)"
K_ZERO="$(out_of service-identity internet 0 1 1 0 internet 0 0 1 1)"
K_INTMAX="$(out_of service-identity internet 2147483647 1 1 1 internet 0 0 1 1)"
K_INTMAX1="$(out_of service-identity internet 2147483648 1 1 1 internet 0 0 1 1)"
K_UINTMAX="$(out_of service-identity internet 4294967295 1 1 1 internet 0 0 1 1)"

KA="$(field "$K_ABSENT" KEY)"
KZ="$(field "$K_ZERO" KEY)"
K1="$(field "$K_INTMAX" KEY)"
K2="$(field "$K_INTMAX1" KEY)"
K3="$(field "$K_UINTMAX" KEY)"

[ "$KA" != "$KZ" ] && pass "absent and explicit-zero RG have distinct keys" \
                    || fail "absent and explicit-zero RG collide: $KA"
[ "$K1" != "$K2" ] && [ "$K2" != "$K3" ] && pass "UINT32 boundaries stay distinct" \
                                      || fail "boundary keys collide"
echo "$K3" | grep -q 'rg:4294967295' \
    && pass "UINT32_MAX is preserved as an unsigned identifier" \
    || fail "UINT32_MAX lost in key: $K3"
echo "$K2" | grep -q 'rg:2147483648' \
    && pass "2^31 is preserved (no negative conversion)" \
    || fail "2^31 lost in key: $K2"

EQ_SAME="$(out_of service-identity internet 1001 1 1 1 internet 1001 1 1 1)"
[ "$(field "$EQ_SAME" EQUAL)" = "1" ] && pass "identical identities compare equal" \
                                     || fail "identity equality broken"
EQ_DIFF="$(out_of service-identity internet 1001 1 1 1 internet 1002 1 1 1)"
[ "$(field "$EQ_DIFF" EQUAL)" = "0" ] && pass "different RG compare unequal" \
                                     || fail "identity inequality broken"
CMP="$(field "$EQ_DIFF" CMP)"
[ "$CMP" = "-1" ] && pass "identity ordering is total and stable" \
                  || fail "identity cmp=$CMP"

echo ""
echo "== identity: absent vs present Service-Identifier =="
SI_ABS="$(out_of service-identity internet 1001 1 0 0 internet 1001 1 0 1)"
[ "$(field "$SI_ABS" EQUAL)" = "0" ] && pass "absent and zero SI are distinct" \
                                    || fail "absent and zero SI collide"

echo ""
echo "== grant policy =="
G="$(out_of grant-policy 1000 300 0 0 0 0)"
[ "$(field "$G" value)" = "1000" ] && [ "$(field "$G" source)" = "0" ] \
    && pass "plan default grant applies without a rule override" \
    || fail "plan default wrong: $G"
G="$(out_of grant-policy 1000 300 700 1 0 0)"
[ "$(field "$G" value)" = "700" ] && [ "$(field "$G" source)" = "1" ] \
    && pass "rule override replaces the plan grant" \
    || fail "rule override wrong: $G"
G="$(out_of grant-policy 1000 300 0 1 0 0)"
[ "$(field "$G" value)" = "0" ] && [ "$(field "$G" source)" = "2" ] \
    && pass "explicit zero grant is preserved" || fail "zero grant wrong: $G"
G="$(out_of grant-policy 1000 300 -5 1 0 0)"
[ "$(field "$G" valid)" = "0" ] && pass "negative rule grant is invalid" \
                               || fail "negative grant accepted: $G"
G="$(out_of grant-policy 1000 300 700 1 120 1)"
[ "$(field "$G" validity)" = "120" ] && pass "rule validity overrides the plan" \
                                    || fail "rule validity wrong: $G"
G="$(out_of grant-policy 1000 300 700 1 4294967296 1)"
[ "$(field "$G" valid)" = "0" ] && pass "out-of-range validity is invalid" \
                               || fail "out-of-range validity accepted: $G"
G="$(out_of grant-policy -1 300 0 0 0 0)"
[ "$(field "$G" valid)" = "0" ] && pass "negative plan grant is invalid" \
                               || fail "negative plan grant accepted: $G"

echo ""
echo "== service-aware reservation identity =="
IMSI=999000000000991
m "
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.insertOne({imsi:'$IMSI', data_total:NumberLong(100000),
        data_used:NumberLong(0), data_reserved:NumberLong(0),
        data_available:NumberLong(100000), version:NumberInt(1)});
" >/dev/null 2>&1

R1="$(out_of reserve-service "$IMSI" 'svc;1' internet 1001 1 400)"
R2="$(out_of reserve-service "$IMSI" 'svc;1' internet 1002 1 300)"
[ "$(field "$R1" rc)" = "0" ] && [ "$(field "$R2" rc)" = "0" ] \
    && pass "two services reserve in one session" \
    || fail "second reservation failed: $R1 / $R2"

F1="$(out_of find-service 'svc;1' internet 1001 1)"
F2="$(out_of find-service 'svc;1' internet 1002 1)"
F3="$(out_of find-service 'svc;1' internet 1003 1)"
[ "$(field "$F1" reserved)" = "400" ] && [ "$(field "$F2" reserved)" = "300" ] \
    && pass "each service has an independent active reservation" \
    || fail "service lookup mismatch: $F1 / $F2"
[ "$(field "$F3" rc)" != "0" ] && pass "unknown service is not found" \
                              || fail "unknown service matched: $F3"

BAL="$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    print(b.data_reserved.toString()+' '+b.data_available.toString());" | tr -d '\r')"
[ "$BAL" = "700 99300" ] && pass "both reservations are backed by the balance" \
                        || fail "balance after two reservations: $BAL"

echo ""
echo "== future unique index contract (disposable only) =="
m "
    db.ocs_reservations.createIndex(
        {session_id:1, apn:1, service_key:1, grant_cc_request_type:1,
         grant_cc_request_number:1},
        {unique:true, name:'uniq_svc_grant',
         partialFilterExpression:{state:'active'}});
" >/dev/null 2>&1
DUP="$(out_of reserve-service "$IMSI" 'svc;1' internet 1001 1 50)"
[ "$(field "$DUP" rc)" != "0" ] && pass "duplicate active service grant is rejected" \
                              || fail "duplicate active grant accepted: $DUP"
BAL="$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    print(b.data_reserved.toString()+' '+b.data_available.toString());" | tr -d '\r')"
[ "$BAL" = "700 99300" ] && pass "duplicate grant rolled the balance back" \
                        || fail "balance after duplicate: $BAL"

echo ""
echo "== per-service identity strings =="
ID1="$(out_of service-ids 999000000000991 'svc;1' internet 1001 1 2 1)"
ID2="$(out_of service-ids 999000000000991 'svc;1' internet 1002 1 2 1)"
G1="$(field "$ID1" grant)"; G2="$(field "$ID2" grant)"
U1="$(field "$ID1" usage)"; U2="$(field "$ID2" usage)"
[ "$G1" != "$G2" ] && [ "$U1" != "$U2" ] \
    && pass "grant and usage identities are service-scoped" \
    || fail "service identities collide"
LG1="$(printf '%s' "$G1" | wc -c)"
[ "$LG1" = "64" ] && pass "identity digest is 64 hex characters" \
                  || fail "identity length $LG1"

echo ""
echo "gy service identity: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
