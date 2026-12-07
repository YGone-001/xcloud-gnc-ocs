#!/bin/bash
# test-gy-durable-allocation.sh - durable allocation intent and recovery.
#
# Every boundary between the balance delta and the reservation document is
# exercised by killing a real harness process at a blocking test point, then
# letting the recovery sweep finish the operation. A duplicate allocation,
# a lost available balance, an unbacked grant and a double debit must all be
# impossible.
#
# Run through misc/tools/ocs/run-recon-isolated.sh.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
URI="$OCS_TEST_MONGODB_URI"
WORKA="${OCS_TEST_WORKDIR:-/tmp}/gy-alloc"
mkdir -p "$WORKA"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness missing: $HARNESS" >&2
    exit 2
fi

balance_of() {
    m "var b=db.ocs_balances.findOne({imsi:'$1'});
       print(b.data_used.toString()+' '+b.data_reserved.toString()+' '+
             b.data_available.toString());"
}
resv_count() {
    m "print(db.ocs_reservations.countDocuments({session_id:'$1'}));"
}
resv_state_count() { # session state
    m "print(db.ocs_reservations.countDocuments({session_id:'$1',
        state:'$2'}));"
}
resv_field() { # session field
    m "var r=db.ocs_reservations.findOne({session_id:'$1'});
       print(r?String(r['$2']):'missing');"
}
intent_count() {
    m "print(db.ocs_gy_allocations.countDocuments({imsi:'$1'}));"
}
intent_field() { # imsi field
    m "var r=db.ocs_gy_allocations.findOne({imsi:'$1'});
       print(r?String(r['$2']):'missing');"
}
marker_count() {
    m "var b=db.ocs_balances.findOne({imsi:'$1'});
       print(b&&b.gy_alloc_receipts?Object.keys(b.gy_alloc_receipts).length:0);"
}
invariant() { # imsi - data_total == used+reserved+available
    m "var b=db.ocs_balances.findOne({imsi:'$1'});
       var t=Number(b.data_total);
       var s=Number(b.data_used)+Number(b.data_reserved)+Number(b.data_available);
       print(t===s?'ok':'broken');"
}

seed() { # imsi available reserved
    m "
        db.ocs_subscribers.deleteMany({imsi:'$1'});
        db.ocs_balances.deleteMany({imsi:'$1'});
        db.ocs_sessions.deleteMany({imsi:'$1'});
        db.ocs_reservations.deleteMany({imsi:'$1'});
        db.ocs_gy_allocations.deleteMany({imsi:'$1'});
        db.ocs_gy_operation_archive.deleteMany({imsi:'$1'});
        db.ocs_balances.insertOne({imsi:'$1',
            data_total:NumberLong($2 + $3), data_used:NumberLong(0),
            data_reserved:NumberLong($3),
            data_available:NumberLong($2), version:NumberInt(1)});
    " >/dev/null 2>&1
}

alloc() { # imsi session grant [hook]
    "$HARNESS" gy-alloc "$1" "$2" internet 1001 1 "$3" "${4:-}" 2>&1 \
        | grep '^ALLOC'
}
recover() { # imsi
    "$HARNESS" gy-alloc-recover "$1" 2>&1 | grep '^RECOVER'
}
crash_at() { # imsi session grant point log
    local pid i
    "$HARNESS" gy-alloc "$1" "$2" internet 1001 1 "$3" "$4" \
        < <(sleep 20) > "$5" 2>&1 &
    pid=$!
    for i in $(seq 1 200); do
        grep -q "^HOOK $4" "$5" 2>/dev/null && break
        sleep 0.05
    done
    kill -9 "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    grep -c "^HOOK $4" "$5"
}

echo ""
echo "== C1: one grant, one reservation, one balance move =="
IMSI=999000000004001
seed "$IMSI" 100000 0
OUT="$(alloc "$IMSI" c1\;1 600)"
eq "$OUT" "ALLOC rc=0 granted=600 before=100000 after=99400" "C1: grant applied"
eq "$(balance_of "$IMSI")" "0 600 99400" "C1: balance moved exactly once"
eq "$(resv_count "c1;1")" 1 "C1: one reservation"
eq "$(resv_field "c1;1" state)" active "C1: reservation active"
eq "$(resv_field "c1;1" reserved_octets)" 600 "C1: reservation carries the grant"
eq "$(intent_count "$IMSI")" 1 "C1: one intent document"
eq "$(intent_field "$IMSI" state)" committed "C1: intent committed"
eq "$(intent_field "$IMSI" actual_octets)" 600 "C1: intent records the grant"
eq "$(marker_count "$IMSI")" 0 "C1: no marker left on the balance"
eq "$(invariant "$IMSI")" ok "C1: balance invariant holds"

echo ""
echo "== C2: retry of the same allocation is idempotent =="
OUT="$(alloc "$IMSI" c1\;1 600)"
eq "$OUT" "ALLOC rc=0 granted=600 before=99400 after=99400" \
    "C2: retry reports the committed grant"
eq "$(balance_of "$IMSI")" "0 600 99400" "C2: retry charges nothing again"
eq "$(resv_count "c1;1")" 1 "C2: retry creates no duplicate reservation"
eq "$(intent_count "$IMSI")" 1 "C2: retry creates no duplicate intent"

echo ""
echo "== C3: a grant larger than the balance is capped, never negative =="
IMSI=999000000004002
seed "$IMSI" 400 0
OUT="$(alloc "$IMSI" c3\;1 1000)"
eq "$OUT" "ALLOC rc=0 granted=400 before=400 after=0" "C3: grant capped by availability"
eq "$(balance_of "$IMSI")" "0 400 0" "C3: no negative availability"
eq "$(invariant "$IMSI")" ok "C3: invariant holds after capping"

echo ""
echo "== C4: no quota means no reservation and no mutation =="
IMSI=999000000004003
seed "$IMSI" 0 0
OUT="$(alloc "$IMSI" c4\;1 500)"
eq "$OUT" "ALLOC rc=-1 granted=0 before=0 after=0" "C4: allocation refused"
eq "$(balance_of "$IMSI")" "0 0 0" "C4: balance untouched"
eq "$(resv_state_count 'c4;1' active)" 0 "C4: no active reservation created"
eq "$(resv_state_count 'c4;1' abandoned)" 1 "C4: the failed attempt is recorded"
eq "$(intent_field "$IMSI" state)" abandoned "C4: intent abandoned"
eq "$(invariant "$IMSI")" ok "C4: invariant holds"

echo ""
echo "== C5: crash after the intent, before any financial mutation =="
IMSI=999000000004004
seed "$IMSI" 100000 0
eq "$(crash_at "$IMSI" c5\;1 700 after-alloc-intent "$WORKA/c5.log")" 1 \
    "C5: process died at the intent boundary"
eq "$(balance_of "$IMSI")" "0 0 100000" "C5: no money moved before recovery"
eq "$(resv_state_count 'c5;1' active)" 0 "C5: no active reservation yet"
eq "$(recover "$IMSI")" "RECOVER driven=1" "C5: recovery drove the intent"
eq "$(balance_of "$IMSI")" "0 700 99300" "C5: recovery applied the grant exactly once"
eq "$(resv_state_count 'c5;1' active)" 1 "C5: reservation finished"
eq "$(marker_count "$IMSI")" 0 "C5: marker retired"
eq "$(invariant "$IMSI")" ok "C5: invariant holds"
OUT="$(alloc "$IMSI" c5\;1 700)"
eq "$OUT" "ALLOC rc=0 granted=700 before=99300 after=99300" \
    "C5: caller retry after recovery is a no-op"
eq "$(balance_of "$IMSI")" "0 700 99300" "C5: retry did not debit twice"

echo ""
echo "== C6: crash after the balance delta, before activation =="
IMSI=999000000004005
seed "$IMSI" 100000 0
eq "$(crash_at "$IMSI" c6\;1 800 after-alloc-balance "$WORKA/c6.log")" 1 \
    "C6: process died after the delta"
eq "$(balance_of "$IMSI")" "0 800 99200" "C6: delta is durable"
eq "$(marker_count "$IMSI")" 1 "C6: balance marker proves the delta"
eq "$(resv_state_count 'c6;1' active)" 0 "C6: reservation not active yet"
eq "$(recover "$IMSI")" "RECOVER driven=1" "C6: recovery completed forward"
eq "$(balance_of "$IMSI")" "0 800 99200" "C6: recovery did not debit again"
eq "$(resv_state_count 'c6;1' active)" 1 "C6: reservation activated"
eq "$(resv_field "c6;1" reserved_octets)" 800 "C6: reservation carries the applied amount"
eq "$(marker_count "$IMSI")" 0 "C6: marker retired"
eq "$(invariant "$IMSI")" ok "C6: invariant holds"

echo ""
echo "== C7: crash before activation leaves no active reservation =="
IMSI=999000000004006
seed "$IMSI" 100000 0
eq "$(crash_at "$IMSI" c7\;1 900 before-alloc-activate "$WORKA/c7.log")" 1 \
    "C7: process died before activation"
eq "$(resv_state_count 'c7;1' active)" 0 "C7: reservation still allocating"
eq "$(recover "$IMSI")" "RECOVER driven=1" "C7: recovery activated it"
eq "$(resv_state_count 'c7;1' active)" 1 "C7: one active reservation"
eq "$(balance_of "$IMSI")" "0 900 99100" "C7: one delta only"

echo ""
echo "== C8: crash after activation, before the marker is retired =="
IMSI=999000000004007
seed "$IMSI" 100000 0
eq "$(crash_at "$IMSI" c8\;1 1000 after-alloc-activate "$WORKA/c8.log")" 1 \
    "C8: process died after activation"
eq "$(resv_state_count 'c8;1' active)" 1 "C8: reservation active"
eq "$(marker_count "$IMSI")" 1 "C8: marker pending retirement"
eq "$(recover "$IMSI")" "RECOVER driven=1" "C8: recovery cleaned up"
eq "$(marker_count "$IMSI")" 0 "C8: marker retired"
eq "$(balance_of "$IMSI")" "0 1000 99000" "C8: balance unchanged by cleanup"
eq "$(intent_field "$IMSI" state)" committed "C8: intent committed"

echo ""
echo "== C9: applied delta with the reservation missing is rebuilt from the intent =="
IMSI=999000000004008
seed "$IMSI" 100000 0
eq "$(crash_at "$IMSI" c9\;1 500 after-alloc-balance "$WORKA/c9.log")" 1 \
    "C9: delta applied, reservation not activated"
m "db.ocs_reservations.deleteMany({session_id:'c9;1'});" >/dev/null 2>&1
eq "$(resv_count "c9;1")" 0 "C9: reservation is absent"
eq "$(marker_count "$IMSI")" 1 "C9: the delta is still provable"
eq "$(recover "$IMSI")" "RECOVER driven=1" "C9: recovery rebuilt the reservation"
eq "$(resv_count "c9;1")" 1 "C9: reservation recreated"
eq "$(resv_field "c9;1" state)" active "C9: recreated reservation is active"
eq "$(resv_field "c9;1" reserved_octets)" 500 "C9: recreated with the applied amount"
eq "$(balance_of "$IMSI")" "0 500 99500" "C9: no second delta"
eq "$(marker_count "$IMSI")" 0 "C9: marker retired"
eq "$(invariant "$IMSI")" ok "C9: invariant holds"

echo ""
echo "== C10: corrupted intents are quarantined, never guessed =="
IMSI=999000000004009
seed "$IMSI" 100000 0
# The intent has no APN: it cannot be finished and must be quarantined.
m "db.ocs_gy_allocations.insertOne({_id:'deadbeefdeadbeefdeadbeef',
     imsi:'$IMSI', session_id:'c10;1',
     service_key:'apn:696e7465726e6574|rg:1001|si:1',
     grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
     requested_octets:NumberLong(500), actual_octets:NumberLong(0),
     state:'allocating', created_at:'2026-01-01T00:00:00Z'});" >/dev/null 2>&1
eq "$(recover "$IMSI")" "RECOVER driven=0" "C10: unusable intent not driven"
eq "$(balance_of "$IMSI")" "0 0 100000" "C10: quarantine mutates nothing"
eq "$(intent_field "$IMSI" state)" recovery_required "C10: intent quarantined"

echo ""
echo "== C11: two processes for one identity cannot both allocate =="
IMSI=999000000004010
seed "$IMSI" 100000 0
"$HARNESS" gy-alloc "$IMSI" c11\;1 internet 1001 1 600 > "$WORKA/c11a.log" 2>&1 &
P1=$!
"$HARNESS" gy-alloc "$IMSI" c11\;1 internet 1001 1 600 > "$WORKA/c11b.log" 2>&1 &
P2=$!
wait "$P1"; wait "$P2"
eq "$(grep -h '^ALLOC rc=0 granted=600' "$WORKA/c11a.log" "$WORKA/c11b.log" | wc -l | tr -d ' ')" 2 \
    "C11: both processes observe the same committed grant"
eq "$(balance_of "$IMSI")" "0 600 99400" "C11: exactly one delta"
eq "$(resv_count "c11;1")" 1 "C11: exactly one reservation"
eq "$(intent_count "$IMSI")" 1 "C11: exactly one intent"
eq "$(invariant "$IMSI")" ok "C11: invariant holds"

echo ""
echo "== C12: session sweep settles every service reservation =="
IMSI=999000000004011
seed "$IMSI" 97900 2100
m "
  for (var i = 0; i < 3; i++) {
    db.ocs_reservations.insertOne({session_id:'c12;1', imsi:'$IMSI',
      apn:'internet', charging_type:'data_volume',
      service_key:'apn:696e7465726e6574|rg:100' + (1+i) + '|si:1',
      grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(i),
      reserved_octets:NumberLong(700), used_octets:NumberLong(0),
      granted_octets:NumberLong(700), result_code:NumberInt(2001),
      validity_time:NumberInt(300), final_unit:false,
      final_unit_action:NumberInt(0), rating_group:NumberLong(1001+i),
      service_identifier:NumberLong(1), tariff_rule_id:'r1',
      state:'active', created_at:'2026-01-01T00:00:0' + i + 'Z',
      updated_at:'2026-01-01T00:00:0' + i + 'Z'});
  }" >/dev/null 2>&1
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'c12;1',state:'active'}))")" \
    3 "C12: three active reservations"
OUT="$("$HARNESS" gy-sweep "$IMSI" c12\;1 2>&1 | grep '^SWEEP')"
eq "$OUT" "SWEEP rc=0 settled=3 failed=0" "C12: sweep settled all three"
eq "$(m "print(db.ocs_reservations.countDocuments({session_id:'c12;1',state:'active'}))")" \
    0 "C12: no active reservation left"
eq "$(balance_of "$IMSI")" "0 0 100000" "C12: reserved quota returned"
eq "$(invariant "$IMSI")" ok "C12: invariant holds"
OUT="$("$HARNESS" gy-sweep "$IMSI" c12\;1 2>&1 | grep '^SWEEP')"
eq "$OUT" "SWEEP rc=0 settled=0 failed=0" "C12: repeated sweep is a no-op"
eq "$(balance_of "$IMSI")" "0 0 100000" "C12: repeated sweep returns nothing twice"

echo ""
echo "durable allocation: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
