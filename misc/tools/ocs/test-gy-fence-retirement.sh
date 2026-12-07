#!/bin/bash
# test-gy-fence-retirement.sh — durable operation retirement and historical
# evidence lifecycle.
#
# A terminal operation must leave the bounded hot state (fence + receipt maps)
# while its exact identity and financial result stay queryable in
# ocs_gy_operation_archive. Admission must then answer any retransmission as
# already applied, never as a new operation, and unresolved operations must
# never be retired.
#
# Run through misc/tools/ocs/run-recon-isolated.sh.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
URI="$OCS_TEST_MONGODB_URI"
WORKR="${OCS_TEST_WORKDIR:-/tmp}/fence-retire"
mkdir -p "$WORKR"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness missing: $HARNESS (run ./compile-isolated.sh)" >&2
    exit 2
fi

balance_of() {
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b.data_used.toString() + ' ' + b.data_reserved.toString() +
              ' ' + b.data_available.toString());
    "
}
fence_count() {
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b && b.gy_fence ? Object.keys(b.gy_fence).length : 0);
    "
}
receipt_count() {
    m "
        var b = db.ocs_balances.findOne({imsi:'$1'});
        print(b && b.gy_receipts ? Object.keys(b.gy_receipts).length : 0);
    "
}
archive_count() {
    m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$1'}));"
}
archive_field() { # imsi token field
    m "
        var a = db.ocs_gy_operation_archive.findOne({_id:'$2'});
        print(a ? String(a['$3']) : 'missing');
    "
}
resv_state() { # session
    m "
        var r = db.ocs_reservations.findOne({session_id:'$1'});
        print(r ? r.state : 'missing');
    "
}
resv_id() {
    m "
        var r = db.ocs_reservations.findOne({session_id:'$1'});
        print(r ? r._id.toString() : 'missing');
    "
}

seed_case() { # imsi session reserved
    m "
        db.ocs_subscribers.deleteMany({imsi:'$1'});
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_sessions.deleteMany({session_id:'$2'});
        db.ocs_reservations.deleteMany({session_id:'$2'});
        db.ocs_gy_operation_archive.deleteMany({imsi:'$1'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong(100000), data_used:NumberLong(0),
            data_reserved:NumberLong($3),
            data_available:NumberLong(100000 - $3), version:NumberInt(1)});
        db.ocs_reservations.insertOne({session_id:'$2', imsi:'$1',
            apn:'internet', charging_type:'data_volume',
            service_key:'apn:696e7465726e6574|rg:1001|si:1',
            grant_cc_request_type:'INITIAL',
            grant_cc_request_number:NumberInt(0),
            reserved_octets:NumberLong($3), used_octets:NumberLong(0),
            released_octets:NumberLong(0), overuse_octets:NumberLong(0),
            granted_octets:NumberLong($3), result_code:NumberInt(2001),
            validity_time:NumberInt(300), final_unit:false,
            final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
            service_identifier:NumberLong(1),
            rating_group_present:true, service_identifier_present:true,
            tariff_rule_id:'r1', state:'active',
            created_at:'2026-01-01T00:00:00Z',
            updated_at:'2026-01-01T00:00:00Z'});
    " >/dev/null 2>&1
}

settle() { # imsi session used
    "$HARNESS" gy-settle "$1" "$2" "$3" 2>&1 | grep '^settle rc='
}
admit() { # imsi token
    "$HARNESS" fence-admit "$1" "$2" 2>&1 | grep '^ADMIT'
}

echo ""
echo "== B1: settlement retires the hot operation into the archive =="
IMSI=999000000003101
SID="retire-b1;1"
seed_case "$IMSI" "$SID" 1000
RID="$(resv_id "$SID")"
eq "$RID" "$(m "print(db.ocs_reservations.findOne({session_id:'$SID'})._id.toString())")" \
    "B1: reservation identity captured"
settle "$IMSI" "$SID" 100 > "$WORKR/b1.out" 2>&1
eq "$(cat "$WORKR/b1.out" | grep -c '^settle rc=0')" 1 "B1: settlement succeeded"
eq "$(balance_of "$IMSI")" "100 0 99900" "B1: balance reflects the terminal debit"
eq "$(resv_state "$SID")" settled "B1: reservation is terminal"
eq "$(fence_count "$IMSI")" 0 "B1: the fence left the hot state"
eq "$(receipt_count "$IMSI")" 0 "B1: no receipt remains in the balance"
eq "$(archive_count "$IMSI")" 1 "B1: exactly one historical record"
eq "$(archive_field "$IMSI" "$RID" terminal_state)" settled "B1: archive records the terminal state"
eq "$(archive_field "$IMSI" "$RID" debit_octets)" 100 "B1: archive records the exact debit"
eq "$(archive_field "$IMSI" "$RID" released_octets)" 900 "B1: archive records the exact release"
eq "$(archive_field "$IMSI" "$RID" reservation_id)" "$RID" "B1: archive keeps the operation identity"

echo ""
echo "== B2: a retired operation can never be re-admitted =="
OUT="$(admit "$IMSI" "$RID")"
eq "$(echo "$OUT" | grep -c 'state=already-applied')" 1 \
    "B2: the retired identity is answered as already applied"
eq "$(fence_count "$IMSI")" 0 "B2: no hot entry is resurrected"
eq "$(balance_of "$IMSI")" "100 0 99900" "B2: no balance change"
eq "$(archive_count "$IMSI")" 1 "B2: no duplicate historical record"

echo ""
echo "== B3: replay of a settled reservation is refused, not re-applied =="
settle "$IMSI" "$SID" 100 > "$WORKR/b3.out" 2>&1
eq "$(grep -c '^settle rc=0' "$WORKR/b3.out")" 0 \
    "B3: the second settlement is not reported as a success"
eq "$(balance_of "$IMSI")" "100 0 99900" "B3: replay charges nothing again"
eq "$(archive_count "$IMSI")" 1 "B3: replay writes no new archive record"

echo ""
echo "== B4: repeated settle/retire reuse the bounded hot state =="
IMSI=999000000003102
CYCLES=30
m "
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(100000), data_used:NumberLong(0),
        data_reserved:NumberLong(0),
        data_available:NumberLong(100000), version:NumberInt(1)});
" >/dev/null 2>&1
i=1
while [ "$i" -le "$CYCLES" ]; do
    m "
        db.ocs_reservations.insertOne({session_id:'retire-cycle-$i;1',
            imsi:'$IMSI', apn:'internet', charging_type:'data_volume',
            service_key:'apn:696e7465726e6574|rg:1001|si:1',
            grant_cc_request_type:'INITIAL',
            grant_cc_request_number:NumberInt(0),
            reserved_octets:NumberLong(1000), used_octets:NumberLong(0),
            granted_octets:NumberLong(1000), result_code:NumberInt(2001),
            validity_time:NumberInt(300), final_unit:false,
            final_unit_action:NumberInt(0), rating_group:NumberLong(1001),
            service_identifier:NumberLong(1),
            tariff_rule_id:'r1', state:'active',
            created_at:'2026-01-01T00:00:00Z',
            updated_at:'2026-01-01T00:00:00Z'});
        db.ocs_balances.updateOne({imsi:'$IMSI'}, {\$inc:{
            data_reserved:NumberLong(1000),
            data_available:NumberLong(-1000)}});
    " >/dev/null 2>&1
    settle "$IMSI" "retire-cycle-$i;1" 10 > /dev/null 2>&1
    i=$((i + 1))
done
eq "$(fence_count "$IMSI")" 0 "B4: every completed operation left the hot state"
eq "$(receipt_count "$IMSI")" 0 "B4: no receipt accumulated"
eq "$(archive_count "$IMSI")" "$CYCLES" "B4: one historical record per operation"
eq "$(balance_of "$IMSI")" "300 0 99700" "B4: 30 operations charged exactly"
eq "$(m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI', terminal_state:'settled'}))")" \
    "$CYCLES" "B4: every historical record is terminal"

echo ""
echo "== B5: capacity pressure retires terminal debris but keeps unresolved evidence =="
IMSI=999000000003103
m "
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({session_id:'retire-crash;1'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(100000), data_used:NumberLong(0),
        data_reserved:NumberLong(0),
        data_available:NumberLong(100000), version:NumberInt(1)});
    db.ocs_reservations.insertOne({session_id:'retire-crash;1',
        imsi:'$IMSI', apn:'internet', charging_type:'data_volume',
        reserved_octets:NumberLong(1000), used_octets:NumberLong(200),
        granted_octets:NumberLong(1000), state:'settled',
        settle_state:'settled', settle_token:'x', settle_protocol:NumberInt(3),
        settle_fence:NumberLong(42), rating_group:NumberLong(1001),
        service_identifier:NumberLong(1),
        created_at:'2026-01-01T00:00:00Z',
        updated_at:'2026-01-01T00:00:00Z'});
" >/dev/null 2>&1
CRASH_RID="$(resv_id 'retire-crash;1')"
m "
    var f = {};
    for (var i = 0; i < 1023; i++)
        f['j' + String(i).padStart(23, '0')] = NumberLong(i + 1);
    f['$CRASH_RID'] = NumberLong(42);
    db.ocs_balances.updateOne({imsi:'$IMSI'},
        {\$set:{gy_fence:f, mutation_seq:NumberLong(2000)}});
" >/dev/null 2>&1
eq "$(fence_count "$IMSI")" 1024 "B5: hot state is exactly at the admission limit"
OUT="$(admit "$IMSI" "newtok-0000000000000001")"
eq "$(echo "$OUT" | grep -c 'installed=1')" 1 \
    "B5: admission succeeds after retiring terminal debris"
eq "$(fence_count "$IMSI")" 1024 "B5: one retired, one admitted, bound holds"
eq "$(archive_field "$IMSI" "$CRASH_RID" terminal_state)" settled \
    "B5: the terminal operation was archived before removal"
eq "$(m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'}))")" 1 \
    "B5: only the terminal operation was archived"
eq "$(m "print(Object.keys(db.ocs_balances.findOne({imsi:'$IMSI'}).gy_fence).filter(function(k){return k[0]==='j'}).length)")" 1023 \
    "B5: unresolved claims are retained"

echo ""
echo "== B6: stale worker after retirement cannot apply =="
IMSI=999000000003104
SID="retire-stale;1"
seed_case "$IMSI" "$SID" 1000
RID="$(resv_id "$SID")"
settle "$IMSI" "$SID" 100 > /dev/null 2>&1
BEFORE="$(balance_of "$IMSI")"
# Re-drive the retired operation through the settlement driver: the reservation
# is terminal, so nothing may be applied even though the fence is gone.
settle "$IMSI" "$SID" 500 > "$WORKR/b6.out" 2>&1
eq "$(balance_of "$IMSI")" "$BEFORE" "B6: a late worker cannot reapply the mutation"
eq "$(archive_field "$IMSI" "$RID" debit_octets)" 100 "B6: the historical debit is unchanged"


echo ""
echo "== B7: a fence re-installed after retirement is retired again =="
# Reproduces the documented claim/retirement race deterministically: the
# archive lookup sees nothing (archive removed), the fence is re-installed for
# an operation that is already terminal. Admission must not leave hot state.
IMSI=999000000003105
SID="retire-race;1"
seed_case "$IMSI" "$SID" 1000
RID="$(resv_id "$SID")"
settle "$IMSI" "$SID" 100 > /dev/null 2>&1
eq "$(fence_count "$IMSI")" 0 "B7: baseline has no hot fence"
eq "$(archive_count "$IMSI")" 1 "B7: baseline archive present"
m "db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});" >/dev/null 2>&1
m "var f={}; f['$RID']=NumberLong(99);
   db.ocs_balances.updateOne({imsi:'$IMSI'}, {\$set:{gy_fence:f}});" >/dev/null 2>&1
eq "$(fence_count "$IMSI")" 1 "B7: fence re-installed for a terminal operation"
OUT="$(admit "$IMSI" "$RID")"
eq "$(echo "$OUT" | grep -c 'state=already-applied')" 1 \
    "B7: the terminal operation is answered as already applied"
eq "$(fence_count "$IMSI")" 0 "B7: the reinstalled fence was retired"
eq "$(archive_count "$IMSI")" 1 "B7: historical evidence restored, not lost"
eq "$(balance_of "$IMSI")" "100 0 99900" "B7: no financial effect"
echo ""
echo "fence retirement: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
