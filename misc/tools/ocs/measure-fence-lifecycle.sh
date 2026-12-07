#!/bin/bash
# measurements under an isolated OCS/MongoDB (not a test suite)
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT="$(cd "$HERE/../../.." && pwd)"
H="$ROOT/build-isolated/src/ocs/ocs-recon-harness"
URI="$OCS_TEST_MONGODB_URI"
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

IMSI=999000000003900
m "
 db.ocs_balances.deleteMany({imsi:'$IMSI'});
 db.ocs_balances.insertOne({imsi:'$IMSI',data_total:NumberLong(100000),
   data_used:NumberLong(0),data_reserved:NumberLong(0),
   data_available:NumberLong(100000),version:NumberInt(1)});" >/dev/null

for occ in 0 512 1023; do
  m "
   var b=db.ocs_balances.findOne({imsi:'$IMSI'});
   var f=($occ===0)?{}:(b.gy_fence||{});
   if ($occ>0){for(var i=0;i<$occ;i++) f['k'+String(i).padStart(23,'0')]=NumberLong(i+1);}
   db.ocs_balances.updateOne({imsi:'$IMSI'},{\$set:{gy_fence:f}});" >/dev/null 2>&1
  size=$(m "var r=db.ocs_balances.aggregate([{\$match:{imsi:'$IMSI'}},{\$project:{s:{\$bsonSize:'\$\$ROOT'}}}]).toArray(); print(r[0].s);")
  echo "occupancy=$occ balance_bson_bytes=$size"
done

# admission latency at empty and near-full ledger
for occ in 0 1023; do
  m "
   var f={};
   for(var i=0;i<occ;i++) f['k'+String(i).padStart(23,'0')]=NumberLong(i+1);
   db.ocs_balances.updateOne({imsi:'$IMSI'},{\$set:{gy_fence:f}});" >/dev/null 2>&1
  start=$(date +%s%N)
  for i in 1 2 3 4 5; do "$H" fence-admit "$IMSI" "measure-$occ-$i" >/dev/null 2>&1; done
  end=$(date +%s%N)
  echo "admission_avg_ms occ=$occ $(( (end-start)/5000000 ))"
done

# settlement + retirement latency
IMSI2=999000000003901
total_ns=0
for i in 1 2 3 4 5; do
  m "
   db.ocs_balances.deleteMany({imsi:'$IMSI2'});
   db.ocs_balances.insertOne({imsi:'$IMSI2',data_total:NumberLong(100000),
     data_used:NumberLong(0),data_reserved:NumberLong(1000),
     data_available:NumberLong(99000),version:NumberInt(1)});
   db.ocs_reservations.deleteMany({session_id:'measure-$i;1'});
   db.ocs_reservations.insertOne({session_id:'measure-$i;1',imsi:'$IMSI2',
     apn:'internet',charging_type:'data_volume',
     reserved_octets:NumberLong(1000),used_octets:NumberLong(0),
     granted_octets:NumberLong(1000),state:'active',
     rating_group:NumberLong(1001),service_identifier:NumberLong(1),
     created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});" >/dev/null 2>&1
  s=$(date +%s%N)
  "$H" gy-settle "$IMSI2" "measure-$i;1" 100 >/dev/null 2>&1
  e=$(date +%s%N)
  total_ns=$((total_ns + (e - s)))
done
echo "settle_plus_retire_avg_ms $(( total_ns/5000000 ))"
echo "fence_after_cycles=$(m "var b=db.ocs_balances.findOne({imsi:'$IMSI2'}); print(b.gy_fence?Object.keys(b.gy_fence).length:0);")"
echo "archive_bytes=$(m "var r=db.ocs_gy_operation_archive.aggregate([{\$match:{imsi:'$IMSI2'}},{\$limit:1},{\$project:{s:{\$bsonSize:'\$\$ROOT'}}}]).toArray(); print(r.length?r[0].s:0);")"
