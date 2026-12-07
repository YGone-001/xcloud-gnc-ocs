#!/bin/bash
# test-stale-worker-cross.sh — deterministic two-process stale-worker tests.
#
# Run through run-recon-isolated.sh. Process A is released only after process B
# has completed the same financial mutation, so the window under test is "the
# previous owner resumes after the new owner finished and retired its token".

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT_DIR="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT_DIR/build"

HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
IMSI_SMS="999000000000921"
IMSI_GY="999000000000922"
SID_GY="cross-process-gy;1"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/ocs-stale-cross.XXXXXX")"
PASS=0
FAIL=0

pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

cleanup() {
    exec 3>&- 2>/dev/null || true
    if [ "${OCS_TEST_KEEP:-0}" = "1" ]; then
        echo "kept test directory: $WORK"
        return
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

wait_for_hook() {
    local file="$1" point="$2"
    for _ in $(seq 1 100); do
        grep -q "^HOOK $point$" "$file" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

# ── SMS: stale worker resumes after the new owner completed ──────────
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_SMS'});
    db.ocs_charging_operations.deleteMany({imsi: '$IMSI_SMS'});
    db.ocs_usage_records.deleteMany({imsi: '$IMSI_SMS'});
    db.ocs_balances.insertOne({imsi: '$IMSI_SMS', sms_total: NumberLong(10),
        sms_used: NumberLong(0), sms_available: NumberLong(10),
        sms_pending_debits: []});
" >/dev/null 2>&1

FIFO="$WORK/sms.fifo"
mkfifo "$FIFO"
"$HARNESS" sms-cross-a < "$FIFO" > "$WORK/sms-a.log" 2>&1 &
A_PID=$!
exec 3>"$FIFO"

if wait_for_hook "$WORK/sms-a.log" "after-claim"; then
    pass "SMS worker A reached the post-ownership window"
else
    fail "SMS worker A never reached the hook"
    cat "$WORK/sms-a.log"
fi

# Age the lease so worker B is allowed to take the debit over.
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_charging_operations.updateMany(
        {imsi: '$IMSI_SMS'},
        {\$set: {debit_started_at: new Date(Date.now() - 600000).toISOString().replace(/\\.[0-9]+Z/, 'Z')}});
" >/dev/null 2>&1

"$HARNESS" sms-cross-b > "$WORK/sms-b.log" 2>&1
B_RC=$?
printf 'x' >&3
exec 3>&-
wait "$A_PID" 2>/dev/null
A_RC=$?

[ "$B_RC" = "0" ] && pass "SMS worker B completed the operation" \
                   || fail "SMS worker B failed (rc=$B_RC)"
[ "$A_RC" = "0" ] && pass "SMS worker A resumed and returned" \
                   || fail "SMS worker A failed after resume (rc=$A_RC)"

USED_SMS="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_balances.findOne({imsi:'$IMSI_SMS'}).sms_used))" \
    | tr -d '\r')"
USAGE_SMS="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI_SMS'}))" | tr -d '\r')"
MARKERS="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print((db.ocs_balances.findOne({imsi:'$IMSI_SMS'}).sms_pending_debits||[]).length)" \
    | tr -d '\r')"
STATE_SMS="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_charging_operations.findOne({imsi:'$IMSI_SMS'}).state)" | tr -d '\r')"

[ "$USED_SMS" = "1" ] && pass "exactly one SMS charge (sms_used=1)" \
                      || fail "SMS double charge (sms_used=$USED_SMS)"
[ "$USAGE_SMS" = "1" ] && pass "exactly one SMS usage record" \
                       || fail "SMS usage records=$USAGE_SMS"
[ "$MARKERS" = "0" ] && pass "no pending debit marker remains" \
                     || fail "pending markers=$MARKERS"
[ "$STATE_SMS" = "COMPLETE" ] && pass "operation is COMPLETE" \
                             || fail "operation state=$STATE_SMS"

# ── Gy: stale settlement worker resumes after the new owner settled ──
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_GY'});
    db.ocs_reservations.deleteMany({imsi: '$IMSI_GY'});
    db.ocs_balances.insertOne({imsi: '$IMSI_GY',
        data_total: NumberLong(10000), data_used: NumberLong(0),
        data_reserved: NumberLong(1000), data_available: NumberLong(9000),
        settle_tokens: []});
    db.ocs_reservations.insertOne({imsi: '$IMSI_GY',
        session_id: '$SID_GY', apn: 'cmnet', charging_type: 'data_volume',
        state: 'active', reserved_octets: NumberLong(1000),
        used_octets: NumberLong(0), released_octets: NumberLong(0),
        grant_cc_request_type: 'INITIAL', grant_cc_request_number: 0,
        created_at: new Date().toISOString(),
        updated_at: new Date().toISOString()});
" >/dev/null 2>&1

FIFO2="$WORK/gy.fifo"
mkfifo "$FIFO2"
"$HARNESS" settle-cross-a < "$FIFO2" > "$WORK/gy-a.log" 2>&1 &
GA_PID=$!
exec 4>"$FIFO2"

if wait_for_hook "$WORK/gy-a.log" "after-settle-claim"; then
    pass "Gy worker A reached the post-plan window"
else
    fail "Gy worker A never reached the hook"
    cat "$WORK/gy-a.log"
fi

"$HARNESS" settle-cross-b > "$WORK/gy-b.log" 2>&1
GB_RC=$?
printf 'x' >&4
exec 4>&-
wait "$GA_PID" 2>/dev/null
GA_RC=$?

[ "$GB_RC" = "0" ] && pass "Gy worker B completed the settlement" \
                    || fail "Gy worker B failed (rc=$GB_RC)"
[ "$GA_RC" = "0" ] && pass "Gy worker A resumed and returned" \
                    || fail "Gy worker A failed after resume (rc=$GA_RC)"

read -r USED_GY RES_GY AVAIL_GY < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI_GY'});
    print(Number(b.data_used), Number(b.data_reserved), Number(b.data_available));
" | tr -d '\r')
GY_STATE="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_reservations.findOne({imsi:'$IMSI_GY'}).state)" | tr -d '\r')"

[ "$USED_GY" = "100" ] && pass "exactly one Gy debit (data_used=100)" \
                       || fail "Gy double debit (data_used=$USED_GY)"
[ "$RES_GY" = "0" ] && pass "reservation released once (data_reserved=0)" \
                    || fail "data_reserved=$RES_GY"
[ "$AVAIL_GY" = "9900" ] && pass "balance restored correctly (data_available=9900)" \
                          || fail "data_available=$AVAIL_GY"
[ "$GY_STATE" = "settled" ] && pass "reservation is settled" \
                            || fail "reservation state=$GY_STATE"


# ── Explicit release: stale worker resumes after the new owner released ──
IMSI_REL="999000000000923"
SID_REL="cross-process-release;1"
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_REL'});
    db.ocs_reservations.deleteMany({imsi: '$IMSI_REL'});
    db.ocs_balances.insertOne({imsi: '$IMSI_REL',
        data_total: NumberLong(10000), data_used: NumberLong(0),
        data_reserved: NumberLong(1000), data_available: NumberLong(9000),
        settle_tokens: []});
    db.ocs_reservations.insertOne({imsi: '$IMSI_REL',
        session_id: '$SID_REL', apn: 'cmnet', charging_type: 'data_volume',
        state: 'active', reserved_octets: NumberLong(1000),
        used_octets: NumberLong(200), released_octets: NumberLong(0),
        grant_cc_request_type: 'INITIAL', grant_cc_request_number: 0,
        created_at: new Date().toISOString(),
        updated_at: new Date().toISOString()});
" >/dev/null 2>&1

FIFO3="$WORK/rel.fifo"
mkfifo "$FIFO3"
"$HARNESS" release-cross-a < "$FIFO3" > "$WORK/rel-a.log" 2>&1 &
RA_PID=$!
exec 5>"$FIFO3"

if wait_for_hook "$WORK/rel-a.log" "after-release-claim"; then
    pass "release worker A reached the post-claim window"
else
    fail "release worker A never reached the hook"
fi

"$HARNESS" release-cross-b > "$WORK/rel-b.log" 2>&1
RB_RC=$?
printf 'x' >&5
exec 5>&-
wait "$RA_PID" 2>/dev/null
RA_RC=$?

[ "$RB_RC" = "0" ] && pass "release worker B completed" \
                    || fail "release worker B failed (rc=$RB_RC)"
[ "$RA_RC" = "0" ] && pass "release worker A resumed and returned" \
                    || fail "release worker A failed after resume (rc=$RA_RC)"

read -r REL_AVAIL REL_RES REL_RELEASED < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI_REL'});
    print(Number(b.data_available), Number(b.data_reserved), 0);
" | tr -d '\r')
REL_STATE="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_reservations.findOne({imsi:'$IMSI_REL'}).state)" | tr -d '\r')"
REL_RET="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_reservations.findOne({imsi:'$IMSI_REL'}).released_octets))" | tr -d '\r')"

[ "$REL_AVAIL" = "9800" ] && pass "quota returned once (data_available=9800)" \
                         || fail "data_available=$REL_AVAIL"
[ "$REL_RES" = "0" ] && pass "reservation released once (data_reserved=0)" \
                     || fail "data_reserved=$REL_RES"
[ "$REL_STATE" = "released" ] && pass "reservation state is released" \
                             || fail "reservation state=$REL_STATE"
[ "$REL_RET" = "800" ] && pass "released_octets records 800" \
                      || fail "released_octets=$REL_RET"


# ── SMS claim recreation after terminal completion ───────────────────
IMSI_RC="999000000000924"
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_RC'});
    db.ocs_charging_operations.deleteMany({imsi: '$IMSI_RC'});
    db.ocs_usage_records.deleteMany({imsi: '$IMSI_RC'});
    db.ocs_balances.insertOne({imsi: '$IMSI_RC', sms_total: NumberLong(10),
        sms_used: NumberLong(0), sms_available: NumberLong(10),
        sms_pending_debits: [], sms_applied_debits: []});
" >/dev/null 2>&1

FIFO4="$WORK/rc.fifo"
mkfifo "$FIFO4"
"$HARNESS" sms-reclaim-a < "$FIFO4" > "$WORK/rc-a.log" 2>&1 &
RCA_PID=$!
exec 6>"$FIFO4"

if wait_for_hook "$WORK/rc-a.log" "before-claim"; then
    pass "reclaim worker paused before the balance claim"
else
    fail "reclaim worker never reached the pre-claim window"
fi

mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_charging_operations.updateMany(
        {imsi: '$IMSI_RC'},
        {\$set: {debit_started_at:
            new Date(Date.now() - 600000).toISOString().replace(/\\.[0-9]+Z/, 'Z')}});
" >/dev/null 2>&1

"$HARNESS" sms-reclaim-b > "$WORK/rc-b.log" 2>&1
RCB_RC=$?
printf 'x' >&6
exec 6>&-
wait "$RCA_PID" 2>/dev/null
RCA_RC=$?

[ "$RCB_RC" = "0" ] && pass "reclaim worker B completed the charge" \
                     || fail "reclaim worker B failed (rc=$RCB_RC)"
[ "$RCA_RC" = "0" ] && pass "reclaim worker A resumed and exited cleanly" \
                     || fail "reclaim worker A failed (rc=$RCA_RC)"

RC_USED="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_balances.findOne({imsi:'$IMSI_RC'}).sms_used))" | tr -d '\r')"
RC_USAGE="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI_RC'}))" | tr -d '\r')"
RC_PEND="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print((db.ocs_balances.findOne({imsi:'$IMSI_RC'}).sms_pending_debits||[]).length)" | tr -d '\r')"
RC_APPL="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print((db.ocs_balances.findOne({imsi:'$IMSI_RC'}).sms_applied_debits||[]).length)" | tr -d '\r')"

[ "$RC_USED" = "1" ] && pass "terminal claim is not recreated (sms_used=1)" \
                     || fail "claim recreated: sms_used=$RC_USED"
[ "$RC_USAGE" = "1" ] && pass "one usage record for the reclaimed operation" \
                      || fail "usage records=$RC_USAGE"
[ "$RC_PEND" = "0" ] && [ "$RC_APPL" = "0" ] && pass "no tokens left behind" \
                    || fail "tokens pending=$RC_PEND applied=$RC_APPL"


# ── SMS: worker resumes after revalidation, before the delta ─────────
IMSI_PR="999000000000925"
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_PR'});
    db.ocs_charging_operations.deleteMany({imsi: '$IMSI_PR'});
    db.ocs_usage_records.deleteMany({imsi: '$IMSI_PR'});
    db.ocs_balances.insertOne({imsi: '$IMSI_PR', sms_total: NumberLong(10),
        sms_used: NumberLong(0), sms_available: NumberLong(10),
        sms_pending_debits: [], sms_applied_debits: []});
" >/dev/null 2>&1

FIFO5="$WORK/pr.fifo"
mkfifo "$FIFO5"
"$HARNESS" sms-postreval-a < "$FIFO5" > "$WORK/pr-a.log" 2>&1 &
PRA_PID=$!
exec 7>"$FIFO5"

if wait_for_hook "$WORK/pr-a.log" "after-revalidate"; then
    pass "post-revalidation worker paused after a durable claim"
else
    fail "post-revalidation worker never reached the window"
fi

IMSI_PR="$IMSI_PR" mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval '
    var i = process.env.IMSI_PR;
    db.ocs_charging_operations.updateMany(
        {imsi: i},
        {$set: {debit_started_at:
            new Date(Date.now() - 600000).toISOString().replace(/\.[0-9]+Z/, "Z")}});
' >/dev/null 2>&1

"$HARNESS" sms-postreval-b > "$WORK/pr-b.log" 2>&1
PRB_RC=$?
printf 'x' >&7
exec 7>&-
wait "$PRA_PID" 2>/dev/null
PRA_RC=$?

[ "$PRB_RC" = "0" ] && pass "post-revalidation worker B completed" \
                     || fail "post-revalidation worker B failed (rc=$PRB_RC)"
[ "$PRA_RC" = "0" ] && pass "post-revalidation worker A exited cleanly" \
                     || fail "post-revalidation worker A failed (rc=$PRA_RC)"

PR_USED="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_balances.findOne({imsi:'$IMSI_PR'}).sms_used))" | tr -d '\r')"
PR_USAGE="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI_PR'}))" | tr -d '\r')"

[ "$PR_USED" = "1" ] && pass "one debit after the post-revalidation race" \
                     || fail "post-revalidation double debit: sms_used=$PR_USED"
[ "$PR_USAGE" = "1" ] && pass "one usage record after the post-revalidation race" \
                      || fail "post-revalidation usage records=$PR_USAGE"

# ── Gy release: crash after the delta, before the terminal update ────
IMSI_RD="999000000000926"
SID_RD="cross-process-release-delta;1"
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_RD'});
    db.ocs_reservations.deleteMany({imsi: '$IMSI_RD'});
    db.ocs_balances.insertOne({imsi: '$IMSI_RD',
        data_total: NumberLong(10000), data_used: NumberLong(0),
        data_reserved: NumberLong(1000), data_available: NumberLong(9000),
        settle_tokens: []});
    db.ocs_reservations.insertOne({imsi: '$IMSI_RD',
        session_id: '$SID_RD', apn: 'cmnet', charging_type: 'data_volume',
        state: 'active', reserved_octets: NumberLong(1000),
        used_octets: NumberLong(200), released_octets: NumberLong(0),
        grant_cc_request_type: 'INITIAL', grant_cc_request_number: 0,
        created_at: new Date().toISOString(),
        updated_at: new Date().toISOString()});
" >/dev/null 2>&1

FIFO6="$WORK/rd.fifo"
mkfifo "$FIFO6"
"$HARNESS" release-delta-a < "$FIFO6" > "$WORK/rd-a.log" 2>&1 &
RDA_PID=$!
exec 8>"$FIFO6"

if wait_for_hook "$WORK/rd-a.log" "after-release-delta"; then
    pass "release worker paused after the balance delta"
else
    fail "release worker never reached the post-delta window"
fi

"$HARNESS" release-delta-b > "$WORK/rd-b.log" 2>&1
printf 'x' >&8
exec 8>&-
wait "$RDA_PID" 2>/dev/null

read -r RD_AVAIL RD_RES < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI_RD'});
    print(Number(b.data_available), Number(b.data_reserved));
" | tr -d '\r')
RD_STATE="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_reservations.findOne({imsi:'$IMSI_RD'}).state)" | tr -d '\r')"

[ "$RD_AVAIL" = "9800" ] && pass "release delta applied once after recovery (available=9800)" \
                         || fail "release delta reapplied (available=$RD_AVAIL)"
[ "$RD_RES" = "0" ] && pass "reserved returned once (data_reserved=0)" \
                    || fail "data_reserved=$RD_RES"
[ "$RD_STATE" = "released" ] && pass "reservation terminal after recovery" \
                             || fail "reservation state=$RD_STATE"


# ── Settlement vs release mutual exclusion ───────────────────────────
IMSI_MX="999000000000927"
SID_MX="mutex-gy;1"
for holder in release_token settle_token; do
    mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
        db.ocs_balances.deleteMany({imsi: '$IMSI_MX'});
        db.ocs_reservations.deleteMany({imsi: '$IMSI_MX'});
        db.ocs_balances.insertOne({imsi: '$IMSI_MX',
            data_total: NumberLong(10000), data_used: NumberLong(0),
            data_reserved: NumberLong(1000), data_available: NumberLong(9000),
            settle_tokens: []});
        db.ocs_reservations.insertOne({imsi: '$IMSI_MX',
            session_id: '$SID_MX', apn: 'cmnet', charging_type: 'data_volume',
            state: 'active', reserved_octets: NumberLong(1000),
            used_octets: NumberLong(200), released_octets: NumberLong(0),
            $holder: 'holder-token', settle_state: 'pending',
            created_at: new Date().toISOString(),
            updated_at: new Date().toISOString()});
    " >/dev/null 2>&1

    if [ "$holder" = "release_token" ]; then
        OUT="$("$HARNESS" settle-mutex 2>&1)"
    else
        OUT="$("$HARNESS" release-mutex 2>&1)"
    fi
    RC="$(echo "$OUT" | grep -oE 'rc=[-0-9]+' | head -1)"

    read -r MX_USED MX_RES MX_AVAIL < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
        var b = db.ocs_balances.findOne({imsi: '$IMSI_MX'});
        print(Number(b.data_used), Number(b.data_reserved), Number(b.data_available));
    " | tr -d '\r')

    if [ "$RC" != "rc=0" ]; then
        pass "mutation refused while $holder is held ($RC)"
    else
        fail "mutation not refused while $holder is held"
    fi
    if [ "$MX_USED" = "0" ] && [ "$MX_RES" = "1000" ] && [ "$MX_AVAIL" = "9000" ]; then
        pass "balance untouched while $holder is held"
    else
        fail "balance changed: used=$MX_USED res=$MX_RES avail=$MX_AVAIL"
    fi
done


# ── SMS: three workers, claim resurrection (R1) ──────────────────────
IMSI_3W="999000000000928"
SID_3W="cross-process-sms-three;1"
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_balances.deleteMany({imsi: '$IMSI_3W'});
    db.ocs_charging_operations.deleteMany({imsi: '$IMSI_3W'});
    db.ocs_usage_records.deleteMany({imsi: '$IMSI_3W'});
    db.ocs_balances.insertOne({imsi: '$IMSI_3W', sms_total: NumberLong(10),
        sms_used: NumberLong(0), sms_available: NumberLong(10),
        sms_pending_debits: [], sms_applied_debits: [],
        sms_claims: {}, sms_receipts: {}});
" >/dev/null 2>&1

FIFO_A="$WORK/3w-a.fifo"
FIFO_C="$WORK/3w-c.fifo"
mkfifo "$FIFO_A" "$FIFO_C"
"$HARNESS" sms-three-a < "$FIFO_A" > "$WORK/3w-a.log" 2>&1 &
A3_PID=$!
exec 7>"$FIFO_A"

if wait_for_hook "$WORK/3w-a.log" "after-revalidate"; then
    pass "R1: worker A holds the claim after revalidation"
else
    fail "R1: worker A never reached after-revalidate"
    cat "$WORK/3w-a.log"
fi

# Let C take the lease over; it pauses before creating its claim.
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_charging_operations.updateMany(
        {imsi: '$IMSI_3W'},
        {\$set: {debit_started_at:
            new Date(Date.now() - 600000).toISOString().replace(/\.[0-9]+Z/, 'Z')}});
" >/dev/null 2>&1

"$HARNESS" sms-three-c < "$FIFO_C" > "$WORK/3w-c.log" 2>&1 &
C3_PID=$!
exec 8>"$FIFO_C"

if wait_for_hook "$WORK/3w-c.log" "before-claim"; then
    pass "R1: worker C took over and paused before its claim"
else
    fail "R1: worker C never reached before-claim"
    cat "$WORK/3w-c.log"
fi

# Let B take the next lease, charge and complete.
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    db.ocs_charging_operations.updateMany(
        {imsi: '$IMSI_3W'},
        {\$set: {debit_started_at:
            new Date(Date.now() - 600000).toISOString().replace(/\.[0-9]+Z/, 'Z')}});
" >/dev/null 2>&1

"$HARNESS" sms-three-b > "$WORK/3w-b.log" 2>&1
B3_RC=$?
[ "$B3_RC" = "0" ] && pass "R1: worker B completed the charge" \
                    || fail "R1: worker B failed (rc=$B3_RC)"
grep -q "apply rc=0" "$WORK/3w-b.log" \
    && pass "R1: B applied exactly one debit" \
    || fail "R1: B did not apply the debit"

USED_B="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_balances.findOne({imsi:'$IMSI_3W'}).sms_used))" \
    | tr -d '\r')"
[ "$USED_B" = "1" ] && pass "R1: one charge after B completes" \
                    || fail "R1: sms_used after B = $USED_B"

# Release C: it creates its same-generation claim, then pauses again.
if kill -0 "$C3_PID" 2>/dev/null; then printf 'x' >&8; fi
if wait_for_hook "$WORK/3w-c.log" "after-claim"; then
    pass "R1: worker C recreated its claim and paused before revalidation"
else
    fail "R1: worker C never reached after-claim"
    cat "$WORK/3w-c.log"
fi

CLAIMS="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Object.keys(db.ocs_balances.findOne({imsi:'$IMSI_3W'}).sms_claims||{}).length)" \
    | tr -d '\r')"
[ "$CLAIMS" = "1" ] && pass "R1: exactly one keyed claim exists" \
                    || fail "R1: keyed claims=$CLAIMS"

# Release A: its old-generation token must no longer match.
if kill -0 "$A3_PID" 2>/dev/null; then printf 'x' >&7; fi
exec 7>&-
wait "$A3_PID" 2>/dev/null
A3_RC=$?
[ "$A3_RC" = "0" ] && pass "R1: worker A resumed and exited" \
                   || fail "R1: worker A failed (rc=$A3_RC)"

USED_A="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(Number(db.ocs_balances.findOne({imsi:'$IMSI_3W'}).sms_used))" \
    | tr -d '\r')"
[ "$USED_A" = "1" ] && pass "R1: A's stale token cannot charge again" \
                    || fail "R1: double charge after A resumed (sms_used=$USED_A)"
grep -q "apply rc=5" "$WORK/3w-a.log" \
    && pass "R1: A observed the completed operation" \
    || fail "R1: A did not report ALREADY_COMPLETE ($(grep 'apply rc=' "$WORK/3w-a.log"))"

# Release C: revalidation must withdraw its claim without a charge.
if kill -0 "$C3_PID" 2>/dev/null; then printf 'x' >&8; fi
exec 8>&-
wait "$C3_PID" 2>/dev/null
C3_RC=$?
[ "$C3_RC" = "0" ] && pass "R1: worker C resumed and exited" \
                   || fail "R1: worker C failed (rc=$C3_RC)"

read -r USED_3W AVAIL_3W < <(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI_3W'});
    print(Number(b.sms_used), Number(b.sms_available));
" | tr -d '\r')
USAGE_3W="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI_3W'}))" | tr -d '\r')"
STATE_3W="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval \
    "print(db.ocs_charging_operations.findOne({imsi:'$IMSI_3W'}).state)" | tr -d '\r')"
LEFTOVER="$(mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "
    var b = db.ocs_balances.findOne({imsi: '$IMSI_3W'});
    print((b.sms_pending_debits||[]).length + (b.sms_applied_debits||[]).length +
          Object.keys(b.sms_claims||{}).length +
          Object.keys(b.sms_receipts||{}).length);
" | tr -d '\r')"

[ "$USED_3W" = "1" ] && pass "R1: exactly one debit survives all three workers" \
                     || fail "R1: final sms_used=$USED_3W"
[ "$AVAIL_3W" = "9" ] && pass "R1: balance reflects one charge" \
                      || fail "R1: sms_available=$AVAIL_3W"
[ "$USAGE_3W" = "1" ] && pass "R1: exactly one usage record" \
                      || fail "R1: usage records=$USAGE_3W"
[ "$STATE_3W" = "COMPLETE" ] && pass "R1: terminal state is COMPLETE" \
                             || fail "R1: op state=$STATE_3W"
[ "$LEFTOVER" = "0" ] && pass "R1: no claim, receipt or marker left behind" \
                      || fail "R1: residual tokens=$LEFTOVER"

echo ""
echo "stale-worker cross-process: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
