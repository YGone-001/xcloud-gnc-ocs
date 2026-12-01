#!/bin/bash
# run-recon-isolated.sh — run a reconciliation / repair test against a
# disposable OCS deployment.
#
# The reconciliation tests need a live OCS (they drive /reconciliation,
# /reconciliation/scan and /reconciliation/history). Pointing them at the
# production daemon writes synthetic subscribers into the production database,
# so this wrapper provisions a private pair instead:
#
#   1. a throw-away mongod (random loopback port, temporary dbPath, verified
#      through getCmdLineOpts before anything runs);
#   2. a private ocsd from install/bin with a generated config: the test
#      database, a private metrics port, its own Diameter port and log file.
#
# It then exports the test contract and runs the script:
#
#   OCS_TEST_MONGODB_URI=mongodb://127.0.0.1:<port>/ocs_recon_test
#   OCS_TEST_OCS_HTTP=http://127.0.0.1:<http-port>
#   OCS_TEST_ISOLATION_CONFIRMED=1
#
# Everything is torn down afterwards; only this run's temporary directory is
# removed. The production database, the production daemon and MongoDB are
# never touched.
#
# Usage: ./run-recon-isolated.sh <test-script> [args...]

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
OCSD="${OCSD:-$ROOT/install/bin/ocsd}"
OCS_YAML="${OCS_YAML:-$ROOT/install/etc/xcloud/ocs.yaml}"
FD_CONF="${FD_CONF:-$ROOT/install/etc/freeDiameter/ocs.conf}"
MONGOD_BIN="${MONGOD_BIN:-mongod}"
TEST_DB="ocs_recon_test"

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

SCRIPT="$(cd "$(dirname "$SCRIPT")" && pwd)/$(basename "$SCRIPT")"

for f in "$OCSD" "$OCS_YAML" "$FD_CONF"; do
    if [ ! -f "$f" ]; then
        echo "ABORT: missing $f (run ./compile.sh first)" >&2
        exit 2
    fi
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/ocs-recon-test.XXXXXX")"
DBPATH="$WORK/db"
mkdir -p "$DBPATH"

OCSD_PID=""
MONGO_PORT=0
HTTP_PORT=0

cleanup() {
    if [ -n "$OCSD_PID" ] && kill -0 "$OCSD_PID" 2>/dev/null; then
        kill "$OCSD_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            kill -0 "$OCSD_PID" 2>/dev/null || break
            sleep 0.1
        done
        kill -9 "$OCSD_PID" 2>/dev/null
    fi
    if [ -f "$WORK/mongod.pid" ]; then
        MPID="$(cat "$WORK/mongod.pid" 2>/dev/null)"
        if [ -n "$MPID" ] && kill -0 "$MPID" 2>/dev/null; then
            kill "$MPID" 2>/dev/null
            for _ in $(seq 1 50); do
                kill -0 "$MPID" 2>/dev/null || break
                sleep 0.1
            done
            kill -9 "$MPID" 2>/dev/null
        fi
    fi
    if [ "${OCS_TEST_KEEP:-0}" = "1" ]; then
        echo "kept disposable directory: $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT INT TERM

# ── disposable MongoDB ───────────────────────────────────────────────
for attempt in $(seq 1 20); do
    MONGO_PORT=$((27200 + attempt))
    "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$MONGO_PORT" \
        --dbpath "$DBPATH" --logpath "$WORK/mongod.log" --logappend \
        --pidfilepath "$WORK/mongod.pid" --fork \
        --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1 || { MONGO_PORT=0; continue; }
    break
done

if [ "$MONGO_PORT" = "0" ]; then
    echo "ABORT: could not start a disposable mongod" >&2
    exit 2
fi

reported="$(mongosh "mongodb://127.0.0.1:$MONGO_PORT/admin" --quiet \
    --eval 'print(db.adminCommand({getCmdLineOpts:1}).parsed.storage.dbPath)' \
    2>/dev/null | tr -d '\r')"
if [ "$reported" != "$DBPATH" ]; then
    echo "ABORT: isolated mongod dbPath mismatch (expected $DBPATH, got '$reported')" >&2
    exit 3
fi

URI="mongodb://127.0.0.1:$MONGO_PORT/$TEST_DB"

# ── generated OCS configuration ──────────────────────────────────────
for attempt in $(seq 1 20); do
    HTTP_PORT=$((9200 + attempt))
    if ! ss -ltn 2>/dev/null | awk '{print $4}' | grep -q ":$HTTP_PORT\$"; then
        break
    fi
    HTTP_PORT=0
done
if [ "$HTTP_PORT" = "0" ]; then
    echo "ABORT: could not find a free HTTP port" >&2
    exit 2
fi

FD_PORT=$((4900 + (HTTP_PORT - 9200) * 2))

sed -e "s|^db_uri:.*|db_uri: $URI|" \
    -e "s|127.0.0.17|127.0.0.1|" \
    -e "s|port: 9090|port: $HTTP_PORT|" \
    -e "s|freeDiameter: .*|freeDiameter: $WORK/ocs.conf|" \
    -e "s|^\( *\)path: .*ocs.log|\1path: $WORK/ocs.log|" \
    "$OCS_YAML" > "$WORK/ocs.yaml"

# Private TLS material so the runner does not depend on the deployment's
# certificates (CI has none) and does not read them either.
IDENTITY="$(sed -n 's/^Identity *= *"\(.*\)".*/\1/p' "$FD_CONF" | head -1)"
[ -n "$IDENTITY" ] || IDENTITY="ocs.localdomain"

if command -v openssl >/dev/null 2>&1; then
    openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
        -keyout "$WORK/ocs.key" -out "$WORK/ocs.crt" \
        -subj "/CN=$IDENTITY" >/dev/null 2>&1
    cp "$WORK/ocs.crt" "$WORK/ca.crt"
fi

sed -e "s|^Port = .*|Port = $FD_PORT;|" \
    -e "s|^SecPort = .*|SecPort = 0;|" \
    -e "s|^ListenOn = .*|ListenOn = \"127.0.0.1\";|" \
    -e "s|^TLS_Cred = .*|TLS_Cred = \"$WORK/ocs.crt\", \"$WORK/ocs.key\";|" \
    -e "s|^TLS_CA = .*|TLS_CA = \"$WORK/ca.crt\";|" \
    "$FD_CONF" > "$WORK/ocs.conf"

if ! grep -q "db_uri: $URI" "$WORK/ocs.yaml"; then
    echo "ABORT: failed to generate the isolated OCS configuration" >&2
    exit 3
fi

# ── private ocsd ─────────────────────────────────────────────────────
cd "$ROOT/install/bin" || exit 2
setsid "$OCSD" -c "$WORK/ocs.yaml" > "$WORK/ocsd.out" 2>&1 &
OCSD_PID=$!

BASE_URL="http://127.0.0.1:$HTTP_PORT"
ready=0
for _ in $(seq 1 40); do
    if curl -sf -m 2 "$BASE_URL/ocs-info" >/dev/null 2>&1; then
        ready=1
        break
    fi
    kill -0 "$OCSD_PID" 2>/dev/null || break
    sleep 0.5
done

if [ "$ready" != "1" ]; then
    echo "ABORT: isolated ocsd did not answer on $BASE_URL" >&2
    tail -20 "$WORK/ocsd.out" >&2 || true
    exit 3
fi

# Identity check: a subscriber that exists only in the disposable database
# must be visible through this daemon. If the daemon were reading the
# production database the lookup would fail.
mongosh "$URI" --quiet --eval '
    db.ocs_subscribers.insertOne({
        imsi: "999000000000999",
        status: "active",
        plan_id: "default_plan",
        apn_list: ["internet"]
    });
' >/dev/null 2>&1

if ! curl -sf -m 2 "$BASE_URL/subscriber-info?imsi=999000000000999" \
        | grep -q "999000000000999"; then
    echo "ABORT: isolated ocsd is not reading $TEST_DB" >&2
    exit 3
fi

export OCS_TEST_MONGODB_URI="$URI"
export OCS_TEST_OCS_HTTP="$BASE_URL"
export OCS_TEST_ISOLATION_CONFIRMED=1

echo "isolated mongod: port=$MONGO_PORT db=$TEST_DB"
echo "isolated ocsd:   pid=$OCSD_PID http=$BASE_URL diameter=127.0.0.1:$FD_PORT"
echo ""

bash "$SCRIPT" "$@"
rc=$?

exit $rc
