#!/bin/bash
# test-isolation-config.sh — the isolated daemon must run on generated
# configuration only, with no inherited production identity, peers or paths.
#
# Run through run-recon-isolated.sh (needs the private daemon).

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT_DIR="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT_DIR/build"

BASE="$(ocs_test_env_http)"
MANIFEST="$OCS_TEST_ISOLATION_MANIFEST"
YAML="$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['ocs_yaml'])" "$MANIFEST")"
CONF="$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['ocs_conf'])" "$MANIFEST")"
WORK="$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['workdir'])" "$MANIFEST")"
PID="$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['ocs_pid'])" "$MANIFEST")"
PROD_IP="10.10.0.139"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }

[ -f "$YAML" ] && pass "generated OCS configuration exists" \
               || fail "generated OCS configuration missing"
[ -f "$CONF" ] && pass "generated freeDiameter configuration exists" \
               || fail "generated freeDiameter configuration missing"

grep -q "$OCS_TEST_MONGODB_URI" "$YAML" \
    && pass "generated OCS config points at the disposable database" \
    || fail "database URI missing from the generated config"
grep -q "^Identity = \"ocs-test-" "$CONF" \
    && pass "freeDiameter Identity is test-only" \
    || fail "freeDiameter Identity is not test-only"
grep -q "^Realm = \"test.localdomain\"" "$CONF" \
    && pass "freeDiameter Realm is test-only" \
    || fail "freeDiameter Realm is not test-only"
grep -q '^ListenOn = "127.0.0.1"' "$CONF" \
    && pass "freeDiameter listens on loopback only" \
    || fail "freeDiameter listener is not loopback-only"
grep -q "^SecPort = 0" "$CONF" \
    && pass "secure port is explicitly disabled" \
    || fail "secure port is not explicitly disabled"
PEER_MODE="$(printenv OCS_TEST_DIAMETER_MODE || true)"
[ -n "$PEER_MODE" ] || PEER_MODE=0
peers="$(grep -ci "^ConnectPeer" "$CONF" || true)"

if [ "$PEER_MODE" = "1" ]; then
    if [ "$peers" = "1" ] && grep -q '^ConnectPeer = "gy-peer-' "$CONF"; then
        pass "explicit Diameter mode configures exactly one synthetic peer"
    else
        fail "explicit Diameter mode peer configuration is wrong ($peers)"
    fi
    grep -q 'ConnectTo = "127.0.0.1";' "$CONF"         && pass "test peer is addressed on numeric loopback"         || fail "test peer endpoint is not numeric loopback"
    if [ -n "$(printenv OCS_TEST_DIAMETER_PEER_PORT || true)" ] &&
       grep -q "Port = $OCS_TEST_DIAMETER_PEER_PORT;" "$CONF"; then
        pass "test peer port matches the verified allocation"
    else
        fail "test peer port does not match the verified allocation"
    fi
    if [ -f "$(printenv OCS_TEST_DIAMETER_PEER_CONF || true)" ] &&
       grep -q '^ListenOn = "127.0.0.1"'            "$(printenv OCS_TEST_DIAMETER_PEER_CONF || true)"; then
        pass "synthetic peer configuration binds loopback only"
    else
        fail "synthetic peer configuration is missing or not loopback-only"
    fi
else
    [ "$peers" = "0" ] && pass "database-only run configures no Diameter peer"                        || fail "database-only run unexpectedly configures $peers peer(s)"
    [ ! -f "$WORK/peer.conf" ] && pass "database-only run has no peer config"                                || fail "peer.conf exists without explicit mode"
fi
if grep -q "$PROD_IP" "$CONF" "$YAML"; then
    fail "generated configuration references a production address"
else
    pass "generated configuration references no production address"
fi

# A second writer on the same configuration must be refused before it can
# mutate the database; this is the enforceable single-writer contract that
# makes stale admission reclamation safe.
SECOND_LOG="$WORK/second-instance.log"
if timeout 10 "$ROOT_DIR/install-isolated/bin/ocsd" -c "$YAML" \
        > "$SECOND_LOG" 2>&1; then
    fail "a second OCS instance was allowed to start"
else
    pass "a second OCS instance was refused"
fi
grep -q 'another OCS instance already owns' "$SECOND_LOG" \
    && pass "the second instance was refused by the single-writer lock" \
    || fail "the second instance failed for an unexpected reason"

# A different configuration path pointing at the same database must also be
# refused; otherwise the config-file lock alone would be bypassable.
cp "$YAML" "$WORK/alias.yaml"
ALIAS_LOG="$WORK/alias-instance.log"
if timeout 10 "$ROOT_DIR/install-isolated/bin/ocsd" -c "$WORK/alias.yaml" \
        > "$ALIAS_LOG" 2>&1; then
    fail "a second writer with an aliased configuration was allowed"
else
    pass "a second writer with an aliased configuration was refused"
fi
grep -q 'another OCS instance already owns database' "$ALIAS_LOG" \
    && pass "the alias was refused by the database-scoped writer lock" \
    || fail "the alias was not refused by the database-scoped lock"

# The same database reached through different supported URI spellings must be
# refused too: host case, localhost versus 127.0.0.1, and query options do not
# create a second financial writer.
MONGO_PORT_ALIAS="$(printf '%s' "$OCS_TEST_MONGODB_URI" | \
    sed -E 's|^[^:]+://([^@]*@)?[^:/]+:([0-9]+)/.*|\2|')"
try_alias_uri() {
    local label="$1" uri="$2"
    cp "$YAML" "$WORK/uri-alias.yaml"
    sed -i "s|^db_uri:.*|db_uri: $uri|" "$WORK/uri-alias.yaml"
    URI_LOG="$WORK/uri-alias.log"
    if timeout 10 "$ROOT_DIR/install-isolated/bin/ocsd" \
            -c "$WORK/uri-alias.yaml" > "$URI_LOG" 2>&1; then
        fail "a second writer using $label was allowed"
    elif grep -q 'another OCS instance already owns database' "$URI_LOG"; then
        pass "a second writer using $label was refused"
    else
        fail "a second writer using $label failed for an unexpected reason"
    fi
}
if [ -n "$MONGO_PORT_ALIAS" ]; then
    for HOST in localhost LOCALHOST; do
        URI_VARIANT="$(printf '%s' "$OCS_TEST_MONGODB_URI" | \
            sed -E "s|^[^:]+://([^@]*@)?[^:/]+:[0-9]+|mongodb://${HOST}:${MONGO_PORT_ALIAS}|")"
        try_alias_uri "'${HOST}'" "$URI_VARIANT"
    done
    URI_VARIANT="$(printf '%s' "$OCS_TEST_MONGODB_URI" | \
        sed -E "s|^[^:]+://([^@]*@)?[^:/]+:[0-9]+|mongodb://[::1]:${MONGO_PORT_ALIAS}|")"
    try_alias_uri "IPv6 loopback" "$URI_VARIANT"
    try_alias_uri "an explicit query option" \
        "${OCS_TEST_MONGODB_URI}?retryWrites=false"
fi
if grep -E "^TLS_(Cred|CA)" "$CONF" | grep -vq "$WORK"; then
    fail "TLS material is outside the run directory"
else
    pass "TLS material is private to the run"
fi

# Runtime: listeners owned by the daemon, no non-loopback TCP peers.
ports="$(python3 -c "
import json,sys
d=json.load(open(sys.argv[1]))
print(d['mongo_port'], d['diameter_port'], d['http'].rsplit(':',1)[1])
" "$MANIFEST")"
set -- $ports
MONGO_PORT="$1"; FD_PORT="$2"; HTTP_PORT="$3"
for p in "$FD_PORT" "$HTTP_PORT"; do
    owned=0
    for _ in $(seq 1 25); do
        if ss -ltnp 2>/dev/null | grep -q "127.0.0.1:$p .*pid=$PID,"; then
            owned=1
            break
        fi
        sleep 0.2
    done
    if [ "$owned" = "1" ]; then
        pass "listener $p is owned by the isolated daemon"
    else
        fail "listener $p is not owned by the isolated daemon"
    fi
done
if ss -tnp 2>/dev/null | grep "pid=$PID," | grep -q "127.0.0.1:$MONGO_PORT"; then
    pass "daemon is connected to the disposable MongoDB"
else
    fail "daemon is not connected to the disposable MongoDB"
fi
peers="$(ss -tnp 2>/dev/null | grep "pid=$PID," | awk '{print $5}' | \
         grep -v '^127\.0\.0\.1:' | grep -v '^\[::1\]:' || true)"
if [ -z "$peers" ]; then
    pass "daemon has no non-loopback peers"
else
    fail "daemon peers: $peers"
fi

# A verified environment must also accept fixture writes.
if "$BUILD_DIR/src/ocs/ocs-recon-harness" isolation-probe >/dev/null 2>&1; then
    pass "verified environment accepts a fixture write"
else
    fail "verified environment rejected a legitimate fixture write"
fi

echo ""
echo "isolation config: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
