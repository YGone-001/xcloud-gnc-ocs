#!/bin/bash
# test-ro-marker-lifecycle.sh — Ro voice operation marker retirement.
#
# Completed UPDATE/TERMINATION operations move their hot balance markers into
# ocs_ro_voice_operation_archive. Replay before and after retirement, repeated
# retirement, conflicting payload and sustained charging must all leave the
# balance document bounded and the financial history accessible.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    ISO_MANIFEST="$(printenv OCS_TEST_ISOLATION_MANIFEST || true)"
    if [ -n "$ISO_MANIFEST" ]; then
        echo "ABORT: Diameter mode is required but not enabled" >&2
        exit 2
    fi
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-diameter-peer" ] || BUILD_DIR="$ROOT/build"
PEER="${OCS_DIAMETER_PEER_BIN:-$BUILD_DIR/src/ocs/ocs-diameter-peer}"
URI="$OCS_TEST_MONGODB_URI"
IMSI="${OCS_TEST_RO_LIFECYCLE_IMSI:-999000000005800}"
SID="ro-life;1"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=ro-lifecycle::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

peer_run() { # name sid [args...]
    local name="$1" sid="$2"
    shift 2
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" \
        --service-context 32260@3gpp.org --unit time "$@" 2>&1)"
    PEER_RC=$?
    [ "$PEER_RC" = "0" ] && pass "$name: peer completed" \
        || fail "$name: peer exit $PEER_RC"
}
peer_u_field() {
    printf '%s\n' "$PEER_OUT" | awk -v f="$1" '
        $1=="RESULT" && $2=="U" {
            for (i=1;i<=NF;i++) if ($i ~ ("^" f "=")) {
                sub(f "=", "", $i); print $i
            }
        }'
}

peer_expect_fail() {
    local name="$1" sid="$2"
    shift 2
    PEER_OUT="$(timeout 90 "$PEER" \
        --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
        --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
        --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
        --imsi "$IMSI" --apn internet --session "$sid" \
        --service-context 32260@3gpp.org --unit time "$@" 2>&1)"
    PEER_RC=$?
    [ "$PEER_RC" != "0" ] && pass "$name: request was refused" \
        || fail "$name: request was unexpectedly accepted"
}
balance_line() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Number(b.voice_used)+' '+Number(b.voice_reserved)+' '+
             Number(b.voice_available));"
}
marker_count() {
    m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(Object.keys(b).filter(function(k){
           return k.indexOf('ro_voice_') === 0; }).length);"
}
archive_count() {
    m "print(db.ocs_ro_voice_operation_archive.countDocuments({imsi:'$IMSI'}))"
}
bson_size() {
    local js
    js=$(printf 'var r=db.ocs_balances.aggregate([{$match:{imsi:"%s"}},{$project:{s:{$bsonSize:"$$ROOT"}}}]).toArray(); print(r[0].s)' "$IMSI")
    mongosh "$URI" --quiet --eval "$js" | tr -d '\r'
}
usage_count() { m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))"; }

echo ""
echo "== Ro marker lifecycle =="
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_ro_voice_operation_archive.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'ro_life_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'ro_life_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(0), data_used:NumberLong(0),
        data_reserved:NumberLong(0), data_available:NumberLong(0),
        voice_total:NumberLong(3600), voice_used:NumberLong(0),
        voice_reserved:NumberLong(0), voice_available:NumberLong(3600),
        sms_total:NumberLong(0), sms_used:NumberLong(0),
        sms_available:NumberLong(0), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'ro_life_plan',
        quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
        rules:[{rule_id:'rl1', apn:'ims', rating_group:NumberInt(1001),
            service_identifier:NumberInt(1), unit:'seconds',
            quota_per_grant:NumberLong(60), validity_time:NumberInt(300),
            charging_type:'voice_time'}]});
" >/dev/null 2>&1

peer_run baseline "$SID" --requested 60 --update-used 30 --terminate-used 10
eq "$(balance_line)" "40 0 3560" "completed call debited exactly 40 seconds"
eq "$(usage_count)" "2" "UPDATE and TERMINATION Usage rows exist"
eq "$(marker_count)" "0" "completed operations retired every hot marker"
eq "$(archive_count)" "2" "both completed operations are archived"
SIZE_AFTER="$(bson_size)"
if [ "$SIZE_AFTER" -le 512 ]; then
    pass "balance document stays bounded after retirement (${SIZE_AFTER} bytes)"
else
    fail "balance document grew after retirement (${SIZE_AFTER} bytes)"
fi

eq "$(m "var a=db.ocs_ro_voice_operation_archive.findOne({imsi:'$IMSI',used:30});
       print(a ? a.used+' '+a.after+' '+a.interface_type : 'missing');")" \
    "30 30 ro" "archived UPDATE keeps its used/after evidence"
eq "$(m "print(db.ocs_ro_voice_operation_archive.countDocuments({imsi:'$IMSI',release:{\$exists:true}}))")" \
    "1" "archived TERMINATION keeps its released evidence"

# Replay the completed UPDATE after retirement. The Usage row is the durable
# replay evidence; no marker may be recreated and no balance may change.
peer_run replay-after-retire "$SID" --skip-initial --skip-terminate \
    --update-used 30 --start-number 1
eq "$(balance_line)" "40 0 3560" "replay after retirement changed no balance"
eq "$(marker_count)" "0" "replay after retirement created no marker"
eq "$(archive_count)" "2" "replay after retirement did not duplicate history"
eq "$(usage_count)" "2" "replay after retirement added no Usage row"
eq "$(peer_u_field granted)" "0" "closed-session replay advertises no usable grant"

# The same operation identity with a different payload is not a replay.
peer_expect_fail conflict "$SID" --skip-initial --skip-terminate \
    --update-used 31 --start-number 1
eq "$(balance_line)" "40 0 3560" "conflicting replay changed no balance"
eq "$(marker_count)" "0" "conflicting replay created no marker"
eq "$(archive_count)" "2" "conflicting replay did not duplicate history"

# Repeated retirement is idempotent.
peer_run replay-again "$SID" --skip-initial --skip-terminate \
    --update-used 30 --start-number 1
eq "$(archive_count)" "2" "repeated replay left the archive unchanged"
eq "$(marker_count)" "0" "repeated replay left the balance clean"
eq "$(peer_u_field granted)" "0" "repeated replay advertises no usable grant"

# Sustained charging must not grow the balance document.
SIZE_BEFORE_STRESS="$(bson_size)"
for i in $(seq 1 10); do
    peer_run "call-$i" "ro-life-$i;1" \
        --requested 60 --update-used 10 --terminate-used 5
    [ "$(marker_count)" = "0" ] || fail "call-$i: hot marker left behind"
done
SIZE_AFTER_STRESS="$(bson_size)"
eq "$SIZE_AFTER_STRESS" "$SIZE_BEFORE_STRESS" \
    "ten further calls left the balance document size unchanged"
eq "$(archive_count)" "22" "every completed operation is archived exactly once"
eq "$(marker_count)" "0" "sustained charging left no hot marker"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print((Number(b.voice_used)+Number(b.voice_reserved)+
              Number(b.voice_available))===Number(b.voice_total));")" \
    "true" "voice invariant holds after sustained charging"

echo ""
echo "Ro marker lifecycle: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
