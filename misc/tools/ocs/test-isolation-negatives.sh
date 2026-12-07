#!/bin/bash
# test-isolation-negatives.sh — the isolation guard must reject unverified
# environments, and a rejection must leave the decoy database untouched.
#
# Every case uses a disposable decoy mongod started here. No case touches the
# production database or the production OCS.

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
MONGOD_BIN="${MONGOD_BIN:-mongod}"
TEST_DB="ocs_isolation_negative"

PASS=0
FAIL=0

pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

if [ ! -x "$HARNESS" ]; then
    echo "ABORT: harness not built ($HARNESS)" >&2
    echo "       ninja -C '$ROOT/build' src/ocs/ocs-recon-harness" >&2
    exit 2
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/ocs-isolation-negative.XXXXXX")"
DBPATH="$WORK/db"
mkdir -p "$DBPATH"
PORT=0
MONGO_PID=""
MONGO_START=""

cleanup() {
    if [ -n "$MONGO_PID" ] && [ -d "/proc/$MONGO_PID" ] &&
       [ "$(awk '{print $22}' "/proc/$MONGO_PID/stat" 2>/dev/null)" = "$MONGO_START" ]; then
        kill "$MONGO_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            [ -d "/proc/$MONGO_PID" ] || break
            sleep 0.1
        done
        kill -9 "$MONGO_PID" 2>/dev/null
    fi
    if [ -n "$SECOND_PID" ] && [ -d "/proc/$SECOND_PID" ]; then
        kill "$SECOND_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            [ -d "/proc/$SECOND_PID" ] || break
            sleep 0.1
        done
        if [ -d "/proc/$SECOND_PID" ] &&
           [ "$(awk '{print $22}' "/proc/$SECOND_PID/stat" 2>/dev/null)" = "$(awk '{print $22}' "/proc/$SECOND_PID/stat" 2>/dev/null)" ]; then
            kill -9 "$SECOND_PID" 2>/dev/null
        fi
    fi
    case "$WORK" in
        "${TMPDIR:-/tmp}"/ocs-isolation-negative.*) rm -rf "$WORK" ;;
    esac
}
trap cleanup EXIT INT TERM

for attempt in $(seq 1 30); do
    candidate=$((27400 + attempt))
    "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$candidate" \
        --dbpath "$DBPATH" --logpath "$WORK/mongod.log" --logappend \
        --pidfilepath "$WORK/mongod.pid" --fork \
        --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1 || continue
    PORT=$candidate
    break
done
if [ "$PORT" = "0" ]; then
    echo "ABORT: could not start the decoy mongod" >&2
    exit 2
fi
MONGO_PID="$(cat "$WORK/mongod.pid")"
MONGO_START="$(awk '{print $22}' "/proc/$MONGO_PID/stat")"
URI="mongodb://127.0.0.1:$PORT/$TEST_DB"

# A second, unrelated disposable instance: a correct-looking URI for it must
# still be rejected because the manifest describes the first instance.
SECOND_PORT=0
SECOND_PID=""
mkdir -p "$WORK/db2"
for attempt in $(seq 1 30); do
    candidate=$((27440 + attempt))
    "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$candidate"         --dbpath "$WORK/db2" --logpath "$WORK/mongod2.log" --logappend         --pidfilepath "$WORK/mongod2.pid" --fork         --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1 || continue
    SECOND_PORT=$candidate
    SECOND_PID="$(cat "$WORK/mongod2.pid")"
    break
done

counts() {
    mongosh "$URI" --quiet --eval "
        print(JSON.stringify({
            anomalies: db.ocs_reconciliation_anomalies.countDocuments({}),
            balances: db.ocs_balances.countDocuments({}),
            marker: db.ocs_test_isolation.countDocuments({})
        }));
    " 2>/dev/null | tr -d '\r'
}

write_manifest() {
    local path="$1" run_id="$2" db="$3" uri="$4" db_path="$5" pid="$6" start="$7" port="$8"
    python3 - "$path" "$run_id" "$db" "$uri" "$db_path" "$pid" "$start" "$port" <<'PY'
import json, sys
path, run_id, db, uri, db_path, pid, start, port = sys.argv[1:9]
doc = {"run_id": run_id, "workdir": db_path.rsplit("/", 1)[0], "db": db,
       "uri": uri, "db_path": db_path, "mongo_pid": pid,
       "mongo_start": start, "mongo_port": port}
with open(path, "w", encoding="utf-8") as f:
    json.dump(doc, f)
PY
    chmod 600 "$path"
}

expect_reject() {
    local desc="$1" expected_rc="$2"
    shift 2
    local before after rc
    before="$(counts)"
    "$@" >/dev/null 2>&1
    rc=$?
    after="$(counts)"
    if [ "$rc" = "$expected_rc" ] && [ "$before" = "$after" ]; then
        pass "$desc (rc=$rc, no mutation)"
    else
        fail "$desc (rc=$rc expected=$expected_rc, before=$before after=$after)"
    fi
}

RUN_ID="neg-run-$$"
MANIFEST="$WORK/isolation.json"
write_manifest "$MANIFEST" "$RUN_ID" "$TEST_DB" "$URI" "$DBPATH" \
    "$MONGO_PID" "$MONGO_START" "$PORT"
mongosh "$URI" --quiet --eval "
    db.ocs_test_isolation.replaceOne({_id: '$RUN_ID'},
        {_id: '$RUN_ID', db_path: '$DBPATH', workdir: '$WORK'},
        {upsert: true});
" >/dev/null 2>&1

expect_reject "direct harness invocation without any environment" 2 \
    env -u OCS_TEST_MONGODB_URI -u OCS_TEST_RUN_ID \
        -u OCS_TEST_ISOLATION_MANIFEST "$HARNESS" history-db

expect_reject "OCS_TEST_ISOLATION_CONFIRMED alone is not enough" 2 \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_CONFIRMED=1 \
        "$HARNESS" history-db

expect_reject "run id mismatch is rejected" 2 \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_MANIFEST="$MANIFEST" \
        OCS_TEST_RUN_ID="some-other-run" "$HARNESS" history-db

expect_reject "database name mismatch is rejected" 2 \
    env OCS_TEST_MONGODB_URI="mongodb://127.0.0.1:$PORT/ocs_somewhere_else" \
        OCS_TEST_ISOLATION_MANIFEST="$MANIFEST" OCS_TEST_RUN_ID="$RUN_ID" \
        "$HARNESS" history-db

expect_reject "production database name is rejected" 2 \
    env OCS_TEST_MONGODB_URI="mongodb://127.0.0.1:$PORT/xcloud" \
        OCS_TEST_ISOLATION_MANIFEST="$MANIFEST" OCS_TEST_RUN_ID="$RUN_ID" \
        "$HARNESS" history-db

WRONG_PATH_MANIFEST="$WORK/wrong-path.json"
write_manifest "$WRONG_PATH_MANIFEST" "$RUN_ID" "$TEST_DB" "$URI" \
    "$WORK/other-db" "$MONGO_PID" "$MONGO_START" "$PORT"
expect_reject "manifest dbPath mismatch is rejected" 2 \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_MANIFEST="$WRONG_PATH_MANIFEST" \
        OCS_TEST_RUN_ID="$RUN_ID" "$HARNESS" history-db

WRONG_PID_MANIFEST="$WORK/wrong-pid.json"
write_manifest "$WRONG_PID_MANIFEST" "$RUN_ID" "$TEST_DB" "$URI" "$DBPATH" \
    "$$" "1" "$PORT"
expect_reject "manifest process identity mismatch is rejected" 2 \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_MANIFEST="$WRONG_PID_MANIFEST" \
        OCS_TEST_RUN_ID="$RUN_ID" "$HARNESS" history-db

STALE_MANIFEST="$WORK/stale.json"
cp "$MANIFEST" "$STALE_MANIFEST"
touch -d "3 hours ago" "$STALE_MANIFEST"
expect_reject "stale manifest is rejected" 3 \
    bash -c 'set -e; . "$1"; ocs_test_env_require' _ "$HERE/lib/ocs-test-env.sh" \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_MANIFEST="$STALE_MANIFEST" \
        OCS_TEST_RUN_ID="$RUN_ID"

if [ "$SECOND_PORT" != "0" ]; then
    expect_reject "URI for another disposable instance is rejected" 2 \
        env OCS_TEST_MONGODB_URI="mongodb://127.0.0.1:$SECOND_PORT/$TEST_DB" \
            OCS_TEST_ISOLATION_MANIFEST="$MANIFEST" OCS_TEST_RUN_ID="$RUN_ID" \
            "$HARNESS" history-db
else
    fail "second disposable instance could not be started"
fi

expect_reject "shell guard rejects forged environment" 3 \
    bash -c 'set -e; . "$1"; ocs_test_env_require' _ "$HERE/lib/ocs-test-env.sh" \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_CONFIRMED=1

expect_reject "HTTP endpoint outside the run is rejected" 3 \
    bash -c 'set -e; . "$1"; ocs_test_env_http >/dev/null' _ "$HERE/lib/ocs-test-env.sh" \
    env OCS_TEST_MONGODB_URI="$URI" OCS_TEST_ISOLATION_MANIFEST="$MANIFEST" \
        OCS_TEST_RUN_ID="$RUN_ID" OCS_TEST_OCS_HTTP="http://127.0.0.1:9"

echo ""
echo "isolation negatives: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
