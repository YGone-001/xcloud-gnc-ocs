#!/bin/bash
# test-usage-index-migration.sh — Usage index migration on a disposable database.
#
# Starts from the production-equivalent legacy index, runs the read-only
# preflight, applies the migration, repeats it (idempotency), verifies that no
# document was touched, and then proves a two-service request persists two Usage
# rows and settles correctly.
set -uo pipefail

PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
if [ "$PEER_MODE" != "1" ]; then
    HERE="$(cd "$(dirname "$0")" && pwd)"
    exec env OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA=legacy \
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
MIGRATE="$HERE/ocs-usage-index-migrate.sh"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
IMSI="999000000005500"
JSON_OUT="$WORK/usage-migration.json"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=usage-migration::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

echo ""
echo "== usage index migration =="

# Synthetic historical shapes: two modern rows for different requests and one
# legacy row without service_key (a document the migration must not rewrite).
m "
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.insertOne({session_id:'hist;1', imsi:'$IMSI',
        cc_request_type:'UPDATE', cc_request_number:1, total_octets:NumberLong(10),
        granted_octets:NumberLong(100), charging_type:'data_volume',
        result_code:2001, service_key:'apn:696e7465726e6574|rg:1001|si:1',
        created_at:'2026-12-01T00:00:00Z'});
    db.ocs_usage_records.insertOne({session_id:'hist;2', imsi:'$IMSI',
        cc_request_type:'UPDATE', cc_request_number:1, total_octets:NumberLong(20),
        granted_octets:NumberLong(100), charging_type:'data_volume',
        result_code:2001, service_key:'apn:696e7465726e6574|rg:1002|si:1',
        created_at:'2026-12-01T00:00:00Z'});
    db.ocs_usage_records.insertOne({session_id:'hist;3', imsi:'$IMSI',
        cc_request_type:'TERMINATION', cc_request_number:2,
        total_octets:NumberLong(30), granted_octets:NumberLong(0),
        charging_type:'data_volume', result_code:2001,
        created_at:'2026-12-01T00:00:00Z'});
" >/dev/null 2>&1
BEFORE="$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")"
eq "$BEFORE" "3" "historical fixture written"

"$MIGRATE" --uri "$URI" --json "$JSON_OUT" > "$WORK/migrate-preflight.log" 2>&1
eq "$?" "0" "read-only preflight succeeded"
grep -q 'legacy index:        true' "$WORK/migrate-preflight.log" \
    && pass "preflight sees the legacy index" \
    || fail "preflight did not report the legacy index"
grep -q 'docs without key:    1' "$WORK/migrate-preflight.log" \
    && pass "preflight counts the legacy document" \
    || fail "preflight did not count the legacy document"
grep -q '"action": "preflight_only"' "$JSON_OUT" \
    && pass "preflight wrote the audit JSON" \
    || fail "preflight JSON missing"

"$MIGRATE" --uri "$URI" --apply > "$WORK/migrate-apply.log" 2>&1
eq "$?" "0" "migration applied"
CREATE_LINE="$(grep -n 'stage=service-index-ready' "$WORK/migrate-apply.log" | cut -d: -f1)"
DROP_LINE="$(grep -n 'stage=legacy-index-dropped' "$WORK/migrate-apply.log" | cut -d: -f1)"
if [ -n "$CREATE_LINE" ] && [ -n "$DROP_LINE" ] && [ "$CREATE_LINE" -lt "$DROP_LINE" ]; then
    pass "the service index was verified before the legacy index was dropped"
else
    fail "migration stage order is unsafe (create=$CREATE_LINE drop=$DROP_LINE)"
fi
eq "$(m "var legacy=false,service=false;
       db.ocs_usage_records.getIndexes().forEach(function(ix){
         var k=Object.keys(ix.key);
         if (ix.unique && k.length===3) legacy=true;
         if (ix.unique && k.indexOf('service_key')>=0) service=true;});
       print(legacy+' '+service);")" "false true" \
    "legacy index dropped and service-aware index created"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI'}))")" "$BEFORE" \
    "migration did not touch documents"
eq "$(m "print(db.ocs_usage_records.countDocuments({imsi:'$IMSI',service_key:{\$exists:false}}))")" "1" \
    "the legacy document is preserved as-is"

"$MIGRATE" --uri "$URI" --apply > "$WORK/migrate-again.log" 2>&1
eq "$?" "0" "second apply is a no-op"
grep -q 'stage=service-index-ready' "$WORK/migrate-again.log" \
    && fail "already migrated run repeated schema work" \
    || pass "already migrated run performed no schema work"

# Interrupted migration: both indexes exist (service verified, legacy still
# present). This is the state left by a crash after step 3; state 3 must be
# refused by the runtime, and the tool must resume by dropping only the legacy
# index.
m "
    db.ocs_usage_records.createIndex(
        {session_id:1, cc_request_type:1, cc_request_number:1},
        {unique:true, name:'legacy_usage_request_unique'});
" >/dev/null 2>&1
eq "$(m "var b=false,s=false;
       db.ocs_usage_records.getIndexes().forEach(function(ix){
         var k=Object.keys(ix.key);
         if(ix.unique && k.length===3) b=true;
         if(ix.unique && k.length===4) s=true;});
       print(b+' '+s);")" "true true" \
    "both indexes represent the interrupted create boundary"
"$MIGRATE" --uri "$URI" --apply > "$WORK/migrate-resume.log" 2>&1
eq "$?" "0" "migration resumed from the dual-index state"
grep -q 'stage=legacy-index-dropped' "$WORK/migrate-resume.log" \
    && pass "resume dropped the legacy index" \
    || fail "resume did not drop the legacy index"
eq "$(m "var b=false,s=false;
       db.ocs_usage_records.getIndexes().forEach(function(ix){
         var k=Object.keys(ix.key);
         if(ix.unique && k.length===3) b=true;
         if(ix.unique && k.length===4) s=true;});
       print(b+' '+s);")" "false true" \
    "resume ended at the service-aware schema"
grep -q 'already migrated' "$WORK/migrate-again.log" \
    && pass "second apply reported no work" \
    || fail "second apply did not report idempotency"

# The migrated schema must now carry a real two-service request.
m "
    db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_tariff_plans.deleteMany({plan_id:'mig_plan'});
    db.ocs_subscribers.insertOne({imsi:'$IMSI', msisdn:'999000000000',
        status:'active', plan_id:'mig_plan'});
    db.ocs_balances.insertOne({imsi:'$IMSI', data_total:NumberLong('10000'),
        data_used:NumberLong('0'), data_reserved:NumberLong('0'),
        data_available:NumberLong('10000'), version:NumberInt(1)});
    db.ocs_tariff_plans.insertOne({plan_id:'mig_plan',
        quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
        rules:[{rule_id:'a', apn:'internet', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
                charging_type:'data_volume'},
               {rule_id:'b', apn:'internet', rating_group:NumberInt(1002),
                service_identifier:NumberInt(1), unit:'octets',
                quota_per_grant:NumberLong('1000'), validity_time:NumberInt(300),
                charging_type:'data_volume'}]});
" >/dev/null 2>&1

timeout 90 "$PEER" --conf "$OCS_TEST_DIAMETER_PEER_CONF" \
    --ocs-id "$OCS_TEST_DIAMETER_OCS_ID" \
    --ocs-realm "$OCS_TEST_DIAMETER_OCS_REALM" \
    --imsi "$IMSI" --apn internet --session 'mig;1' \
    --mscc 1001:1:1000:0 --mscc 1002:1:1000:0 \
    --mscc-t 1001:1:0:200 --mscc-t 1002:1:0:300 \
    > "$WORK/migrate-peer.log" 2>&1
eq "$?" "0" "two-service lifecycle completed after migration"
eq "$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI'});
       print(b.data_used.toString()+' '+b.data_reserved.toString());")" "500 0" \
    "settlement after migration debited 200+300 once"
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'mig;1'}))")" "2" \
    "both services persisted their Usage"

# Duplicate identities must block the migration instead of dropping the legacy
# index and then failing to create the new one.
m "
    db.ocs_usage_records.dropIndex('service_usage_unique');
    var row = db.ocs_usage_records.findOne({session_id:'mig;1'});
    delete row._id;
    db.ocs_usage_records.insertOne(row);
" >/dev/null 2>&1
eq "$(m "print(db.ocs_usage_records.countDocuments({session_id:'mig;1'}))")" "3" \
    "duplicate identity fixture created"
"$MIGRATE" --uri "$URI" --apply > "$WORK/migrate-dupes.log" 2>&1
eq "$?" "4" "migration refused duplicate identities"
eq "$(m "var s=false;
       db.ocs_usage_records.getIndexes().forEach(function(ix){
         if(ix.unique && Object.keys(ix.key).length===4) s=true;});
       print(s);")" "false" \
    "refused migration created no index"
m "
    var rows = db.ocs_usage_records.find({session_id:'mig;1'}).toArray();
    db.ocs_usage_records.deleteOne({_id: rows[rows.length-1]._id});
    db.ocs_usage_records.createIndex(
        {session_id:1, cc_request_type:1, cc_request_number:1, service_key:1},
        {unique:true, name:'service_usage_unique'});
" >/dev/null 2>&1

echo ""
echo "usage index migration: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
