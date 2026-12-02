#!/bin/bash
# run-legacy-isolated.sh — run an existing OCS test script against a
# disposable MongoDB instance.
#
# The legacy scripts under misc/tools/ocs were written against a live system
# database. They are now required to use OCS_TEST_MONGODB_URI, so this wrapper
# starts a throw-away mongod (random loopback port, temporary dbPath), proves
# the instance is the one it created, then runs the script.
#
# Usage: ./run-legacy-isolated.sh <script> [args...]

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
MONGOD_BIN="${MONGOD_BIN:-mongod}"
TEST_DB="ocs_legacy_test"

if [ $# -lt 1 ]; then
    echo "usage: $0 <test-script> [args...]" >&2
    exit 2
fi

SCRIPT="$1"
shift

if [ ! -f "$SCRIPT" ]; then
    if [ -f "$HERE/$SCRIPT" ]; then
        SCRIPT="$HERE/$SCRIPT"
    else
        echo "ABORT: test script not found: $SCRIPT" >&2
        exit 2
    fi
fi

DBPATH="$(mktemp -d "${TMPDIR:-/tmp}/ocs-legacy-test.XXXXXX")"
LOGPATH="$DBPATH/mongod.log"
PIDFILE="$DBPATH/mongod.pid"
PORT=0

cleanup() {
    if [ -f "$PIDFILE" ]; then
        pid="$(cat "$PIDFILE" 2>/dev/null)"
        if [ -n "$pid" ] && [ -d "/proc/$pid" ] &&
           [ "$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null)" = "$MONGO_START" ]; then
            kill "$pid" 2>/dev/null
            for _ in $(seq 1 50); do
                kill -0 "$pid" 2>/dev/null || break
                sleep 0.1
            done
            if kill -0 "$pid" 2>/dev/null &&
               [ "$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null)" = "$MONGO_START" ]; then
                kill -9 "$pid" 2>/dev/null
            fi
        elif [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
            echo "WARN: not signalling PID $pid (identity changed)" >&2
        fi
    fi
    if [ "${OCS_TEST_KEEP:-0}" = "1" ]; then
        echo "kept disposable dbPath: $DBPATH"
    else
        rm -rf "$DBPATH"
    fi
}
trap cleanup EXIT

for attempt in $(seq 1 20); do
    PORT=$((27150 + attempt))
    "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$PORT" \
        --dbpath "$DBPATH" --logpath "$LOGPATH" --logappend \
        --pidfilepath "$PIDFILE" --fork \
        --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1 && break
    PORT=0
done

if [ "$PORT" = "0" ]; then
    echo "ABORT: could not start a disposable mongod" >&2
    exit 2
fi

reported="$(mongosh "mongodb://127.0.0.1:$PORT/admin" --quiet \
    --eval 'print(db.adminCommand({getCmdLineOpts:1}).parsed.storage.dbPath)' \
    2>/dev/null | tr -d '\r')"
if [ "$reported" != "$DBPATH" ]; then
    echo "ABORT: isolated mongod dbPath mismatch (expected $DBPATH, got '$reported')" >&2
    exit 3
fi

MONGO_PID="$(cat "$PIDFILE" 2>/dev/null)"
MONGO_START="$(awk '{print $22}' "/proc/$MONGO_PID/stat" 2>/dev/null)"
RUN_ID="$(date +%Y%m%d%H%M%S)-$$-$RANDOM"
URI="mongodb://127.0.0.1:$PORT/$TEST_DB"
MANIFEST="$DBPATH/../isolation.json"

mongosh "$URI" --quiet --eval "
    db.ocs_test_isolation.replaceOne(
        { _id: '$RUN_ID' },
        { _id: '$RUN_ID', db_path: '$DBPATH', workdir: '$DBPATH/..',
          created_at: new Date().toISOString() },
        { upsert: true });
" >/dev/null 2>&1

python3 - "$MANIFEST" "$RUN_ID" "$DBPATH" "$TEST_DB" "$URI" "$MONGO_PID" "$MONGO_START" "$PORT" <<'PY'
import json, sys
path, run_id, db_path, db, uri, pid, start, port = sys.argv[1:9]
doc = {
    "run_id": run_id,
    "workdir": db_path.rsplit("/", 1)[0],
    "db": db,
    "uri": uri,
    "db_path": db_path,
    "mongo_pid": pid,
    "mongo_start": start,
    "mongo_port": port,
}
with open(path, "w", encoding="utf-8") as f:
    json.dump(doc, f, indent=2)
PY
chmod 600 "$MANIFEST"

export OCS_TEST_MONGODB_URI="$URI"
export OCS_TEST_RUN_ID="$RUN_ID"
export OCS_TEST_ISOLATION_MANIFEST="$MANIFEST"
export OCS_TEST_ISOLATION_CONFIRMED="$RUN_ID"

# Apply the index set that misc/tools/ocs/ocs-seed-subscriber.js installs for a
# deployed OCS database (unique idempotency keys included).
mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval '
    function ui(c, k, o) {
        try { db.getCollection(c).createIndex(k, o); } catch (e) {}
    }
    ui("ocs_subscribers", {imsi:1}, {unique:true});
    ui("ocs_balances", {imsi:1}, {unique:true});
    ui("ocs_sessions", {session_id:1}, {unique:true});
    ui("ocs_usage_records",
       {session_id:1, cc_request_type:1, cc_request_number:1}, {unique:true});
    ui("ocs_reservations",
       {session_id:1, apn:1, grant_cc_request_type:1, grant_cc_request_number:1},
       {unique:true});
    ui("ocs_reservations", {session_id:1, apn:1, state:1}, {});
    ui("ocs_reservations", {imsi:1, state:1}, {});
    ui("ocs_tariff_plans", {plan_id:1}, {unique:true});
' >/dev/null 2>&1

echo "isolated mongod: port=$PORT db=$TEST_DB"
bash "$SCRIPT" "$@"
