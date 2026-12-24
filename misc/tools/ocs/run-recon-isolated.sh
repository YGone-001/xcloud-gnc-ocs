#!/bin/bash
# run-recon-isolated.sh — run a reconciliation / repair test against a
# private, disposable OCS deployment.
#
# Identity is proven, not asserted: the disposable mongod is verified through
# getCmdLineOpts, the daemon is checked through /proc and its own listeners,
# and a 0600 manifest plus a run marker document describe the run. Test scripts
# re-verify that manifest before their first fixture write
# (see lib/ocs-test-env.sh), so forging the environment is not enough.
#
# Usage: ./run-recon-isolated.sh <test-script> [args...]

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
# Isolated qualification must never run the production startup binary.
PROD_OCSD="${PROD_OCSD:-$ROOT/install/bin/ocsd}"
OCSD="${OCSD:-$ROOT/install-isolated/bin/ocsd}"
if [ ! -x "$OCSD" ]; then
    echo "ABORT: isolated ocsd not built: $OCSD" >&2
    echo "       run ./compile-isolated.sh first (production install/ is not used)" >&2
    exit 3
fi
if [ -e "$PROD_OCSD" ] &&
   [ "$(readlink -f "$OCSD")" = "$(readlink -f "$PROD_OCSD")" ]; then
    echo "ABORT: isolated runner resolves to the production startup binary" >&2
    exit 3
fi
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

for bin in "$MONGOD_BIN" mongosh curl openssl ss python3; do
    if ! command -v "$bin" >/dev/null 2>&1; then
        echo "ABORT: required tool missing: $bin" >&2
        exit 2
    fi
done
if [ ! -x "$OCSD" ]; then
    echo "ABORT: OCS binary missing: $OCSD (run ./compile.sh)" >&2
    exit 2
fi

PREFIX="$(cd "$(dirname "$OCSD")/.." && pwd)"
FD_EXT_DIR="$(ls -d "$PREFIX"/lib/*/freeDiameter 2>/dev/null | head -1)"
if [ -z "$FD_EXT_DIR" ]; then
    echo "ABORT: freeDiameter extensions not found under $PREFIX/lib" >&2
    exit 2
fi

RUN_ID="$(date +%Y%m%d%H%M%S)-$$-$RANDOM"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/ocs-isolated-$RUN_ID.XXXXXX")" || exit 2
chmod 700 "$WORK"
DBPATH="$WORK/db"
mkdir -p "$DBPATH"

IDENTITY="ocs-test-$RUN_ID.localdomain"
REALM="test.localdomain"
MARKER_IMSI="99900${RANDOM}${RANDOM}00"
MARKER_IMSI="${MARKER_IMSI:0:15}"

OCSD_PID=""
OCSD_START=""
MONGO_PID=""
MONGO_START=""
MONGO_PORT=0
HTTP_PORT=0
FD_PORT=0
CHF_PORT=0
NRF_PORT=0
NRF_PID=""
NRF_START=""
SCP_PORT=0
SCP_PID=""
SCP_START=""
CLEANED=0

proc_start() {
    awk '{print $22}' "/proc/$1/stat" 2>/dev/null || true
}

# Wait until /proc/<pid> is readable, then return its start time.
proc_start_wait() {
    local i
    for i in $(seq 1 50); do
        local s
        s="$(proc_start "$1")"
        if [ -n "$s" ]; then
            printf '%s' "$s"
            return 0
        fi
        sleep 0.05
    done
    return 1
}

# PIDs running the isolated daemon with exactly this generated config.
config_daemons() {
    local yaml="$1" d pid args exe
    for d in /proc/[0-9]*; do
        pid="${d#/proc/}"
        [ -r "$d/cmdline" ] || continue
        args="$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)" || continue
        case " $args " in *" -c $yaml "*) ;; *) continue ;; esac
        exe="$(readlink -f "$d/exe" 2>/dev/null)" || continue
        [ "$exe" = "$(readlink -f "$OCSD")" ] || continue
        printf '%s\n' "$pid"
    done
}

# A leaked daemon keeps its configured MongoDB host:port forever and would
# silently reconnect to a later run that recycles that port, mutating that
# run's database. Only the isolated prefix is matched, and only when the
# generated configuration no longer exists, so a live run is never touched.
reap_orphaned_test_daemons() {
    local d pid args cfg exe
    for d in /proc/[0-9]*; do
        pid="${d#/proc/}"
        [ -r "$d/cmdline" ] || continue
        args="$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)" || continue
        case "$args" in
            *"-c ${TMPDIR:-/tmp}/ocs-isolated-"*) ;;
            *) continue ;;
        esac
        exe="$(readlink -f "$d/exe" 2>/dev/null)" || continue
        [ "$exe" = "$(readlink -f "$OCSD")" ] || continue
        cfg="${args##* -c }"
        cfg="${cfg%% *}"
        [ -f "$cfg" ] && continue
        kill "$pid" 2>/dev/null
        for _ in $(seq 1 30); do [ -d "/proc/$pid" ] || break; sleep 0.1; done
        [ -d "/proc/$pid" ] && kill -9 "$pid" 2>/dev/null
        echo "reaped orphaned test daemon: pid=$pid"
    done

    # The disposable mongod is deleted together with its run directory. A
    # mongod whose dbpath is gone is a leftover from an interrupted run and
    # would keep a port that a later run may recycle.
    for d in /proc/[0-9]*; do
        pid="${d#/proc/}"
        [ -r "$d/cmdline" ] || continue
        args="$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)" || continue
        case "$args" in
            *"--dbpath ${TMPDIR:-/tmp}/ocs-isolated-"*) ;;
            *) continue ;;
        esac
        exe="$(readlink -f "$d/exe" 2>/dev/null)" || continue
        [ "${exe##*/}" = "mongod" ] || continue
        dbpath="${args##*--dbpath }"
        dbpath="${dbpath%% *}"
        [ -d "$dbpath" ] && continue
        kill "$pid" 2>/dev/null
        for _ in $(seq 1 50); do [ -d "/proc/$pid" ] || break; sleep 0.1; done
        [ -d "/proc/$pid" ] && kill -9 "$pid" 2>/dev/null
        echo "reaped orphaned test mongod: pid=$pid"
    done
}

free_port() {
    python3 - "$1" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
try:
    s.bind(("127.0.0.1", port))
except OSError:
    sys.exit(1)
finally:
    s.close()
PY
}

cleanup() {
    [ "$CLEANED" = "1" ] && return
    CLEANED=1

    if [ -n "$OCSD_PID" ] && [ -d "/proc/$OCSD_PID" ] &&
       [ "$(proc_start "$OCSD_PID")" = "$OCSD_START" ]; then
        kill "$OCSD_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            [ -d "/proc/$OCSD_PID" ] || break
            sleep 0.1
        done
        if [ -d "/proc/$OCSD_PID" ] &&
           [ "$(proc_start "$OCSD_PID")" = "$OCSD_START" ]; then
            kill -9 "$OCSD_PID" 2>/dev/null
        fi
    elif [ -n "$OCSD_PID" ]; then
        echo "WARN: not signalling PID $OCSD_PID (identity changed)" >&2
    fi

    # A test may restart the daemon itself (crash recovery scenarios). Reap
    # every process still running this run's generated configuration so no
    # daemon outlives the disposable environment.
    for pid in $(config_daemons "$WORK/ocs.yaml"); do
        kill "$pid" 2>/dev/null
        for _ in $(seq 1 30); do [ -d "/proc/$pid" ] || break; sleep 0.1; done
        [ -d "/proc/$pid" ] && kill -9 "$pid" 2>/dev/null
        echo "reaped test daemon: pid=$pid"
    done

    if [ -n "$NRF_PID" ] && [ -d "/proc/$NRF_PID" ] &&
       [ "$(proc_start "$NRF_PID")" = "$NRF_START" ]; then
        kill "$NRF_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            [ -d "/proc/$NRF_PID" ] || break
            sleep 0.1
        done
        [ -d "/proc/$NRF_PID" ] && kill -9 "$NRF_PID" 2>/dev/null
    elif [ -n "$NRF_PID" ]; then
        echo "WARN: not signalling NRF PID $NRF_PID (identity changed)" >&2
    fi

    if [ -n "$SCP_PID" ] && [ -d "/proc/$SCP_PID" ] &&
       [ "$(proc_start "$SCP_PID")" = "$SCP_START" ]; then
        kill "$SCP_PID" 2>/dev/null
        for _ in $(seq 1 50); do
            [ -d "/proc/$SCP_PID" ] || break
            sleep 0.1
        done
        [ -d "/proc/$SCP_PID" ] && kill -9 "$SCP_PID" 2>/dev/null
    elif [ -n "$SCP_PID" ]; then
        echo "WARN: not signalling SCP PID $SCP_PID (identity changed)" >&2
    fi

    if [ -n "$MONGO_PID" ] && [ -d "/proc/$MONGO_PID" ] &&
       [ "$(proc_start "$MONGO_PID")" = "$MONGO_START" ]; then
        kill "$MONGO_PID" 2>/dev/null
        for _ in $(seq 1 100); do
            [ -d "/proc/$MONGO_PID" ] || break
            sleep 0.1
        done
        if [ -d "/proc/$MONGO_PID" ] &&
           [ "$(proc_start "$MONGO_PID")" = "$MONGO_START" ]; then
            kill -9 "$MONGO_PID" 2>/dev/null
        fi
    elif [ -n "$MONGO_PID" ]; then
        echo "WARN: not signalling PID $MONGO_PID (identity changed)" >&2
    fi

    if [ "${OCS_TEST_KEEP:-0}" = "1" ]; then
        echo "kept disposable directory: $WORK"
        return
    fi
    case "$WORK" in
        "${TMPDIR:-/tmp}"/ocs-isolated-*) rm -rf "$WORK" ;;
        *) echo "WARN: refusing to remove unexpected directory $WORK" >&2 ;;
    esac
}
trap cleanup EXIT INT TERM

# ── disposable MongoDB ───────────────────────────────────────────────
reap_orphaned_test_daemons
for attempt in $(seq 1 40); do
    candidate=$((27300 + attempt))
    free_port "$candidate" || continue
    "$MONGOD_BIN" --bind_ip 127.0.0.1 --port "$candidate" \
        --dbpath "$DBPATH" --logpath "$WORK/mongod.log" --logappend \
        --pidfilepath "$WORK/mongod.pid" --fork \
        --wiredTigerCacheSizeGB 0.25 >/dev/null 2>&1 || continue
    MONGO_PORT=$candidate
    break
done
if [ "$MONGO_PORT" = "0" ]; then
    echo "ABORT: could not start a disposable mongod" >&2
    exit 2
fi

MONGO_PID="$(cat "$WORK/mongod.pid" 2>/dev/null)"
MONGO_START="$(proc_start "$MONGO_PID")"
if [ -z "$MONGO_PID" ] || [ -z "$MONGO_START" ]; then
    echo "ABORT: disposable mongod did not report a PID" >&2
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

# ── listener ports ───────────────────────────────────────────────────
for attempt in $(seq 1 60); do
    candidate=$((9300 + attempt))
    free_port "$candidate" && { HTTP_PORT=$candidate; break; }
done
for attempt in $(seq 1 60); do
    candidate=$((5000 + attempt))
    free_port "$candidate" && { FD_PORT=$candidate; break; }
done
if [ "${OCS_TEST_CHF:-0}" = "1" ]; then
    for attempt in $(seq 1 60); do
        candidate=$((7800 + attempt))
        [ "$candidate" != "$HTTP_PORT" ] || continue
        free_port "$candidate" && { CHF_PORT=$candidate; break; }
    done
    if [ "$CHF_PORT" = "0" ]; then
        echo "ABORT: could not allocate a private CHF SBI port" >&2
        exit 2
    fi
fi
if [ "${OCS_TEST_NRF:-0}" = "1" ]; then
    for attempt in $(seq 1 60); do
        candidate=$((7600 + attempt))
        [ "$candidate" != "$HTTP_PORT" ] || continue
        [ "$candidate" != "$CHF_PORT" ] || continue
        free_port "$candidate" && { NRF_PORT=$candidate; break; }
    done
    if [ "$NRF_PORT" = "0" ]; then
        echo "ABORT: could not allocate a private NRF port" >&2
        exit 2
    fi
fi
if [ "${OCS_TEST_SCP:-0}" = "1" ]; then
    if [ "${OCS_TEST_NRF:-0}" != "1" ]; then
        echo "ABORT: SCP mode requires an isolated NRF" >&2
        exit 2
    fi
    for attempt in $(seq 1 60); do
        candidate=$((7700 + attempt))
        [ "$candidate" != "$HTTP_PORT" ] || continue
        [ "$candidate" != "$CHF_PORT" ] || continue
        [ "$candidate" != "$NRF_PORT" ] || continue
        free_port "$candidate" && { SCP_PORT=$candidate; break; }
    done
    if [ "$SCP_PORT" = "0" ]; then
        echo "ABORT: could not allocate a private SCP port" >&2
        exit 2
    fi
fi
if [ "$HTTP_PORT" = "0" ] || [ "$FD_PORT" = "0" ]; then
    echo "ABORT: could not allocate private listener ports" >&2
    exit 2
fi

# ── private TLS material ─────────────────────────────────────────────
openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
    -keyout "$WORK/ocs.key" -out "$WORK/ocs.crt" \
    -subj "/CN=$IDENTITY" >/dev/null 2>&1 || {
    echo "ABORT: TLS generation failed" >&2
    exit 2
}
cp "$WORK/ocs.crt" "$WORK/ca.crt"

# ── generated OCS configuration (no inheritance) ─────────────────────
# Lifecycle configuration for daemon-level cleanup qualification.
# Disabled by default; enabled only when the qualification suite asks for it.
LC_IMSI="${OCS_TEST_LIFECYCLE_IMSI:-}"
LC_INTERVAL="${OCS_TEST_LIFECYCLE_INTERVAL:-3}"
LC_INACTIVITY="${OCS_TEST_LIFECYCLE_INACTIVITY:-600}"
if [ "${OCS_TEST_LIFECYCLE:-0}" = "1" ] && [ -n "$LC_IMSI" ]; then
    LIFECYCLE_BLOCK="$(cat <<LCEOF
  session_lifecycle:
    enabled: true
    scan:
      startup: true
      interval: $LC_INTERVAL
    execution:
      dry_run: false
      manual_enabled: true
      automatic_enabled: true
      max_per_scan: 2
      activation_budget:
        mode: unlimited
    thresholds:
      inactivity: $LC_INACTIVITY
      very_stale: $((LC_INACTIVITY * 2))
      max_lifetime: $((LC_INACTIVITY * 4))
      confirmation_scans: 1
    recovery:
      closing_timeout: 60
    scope:
      automatic_imsi_mode: allowlist
      automatic_imsi_allowlist:
        - "$LC_IMSI"
    policies:
      session_only:
        enabled: true
        automatic: false
        apns:
          - internet
      safe:
        enabled: true
        automatic: true
        apns:
          - internet
    advanced:
      initial_periodic_delay: 1
      cleanup_cooldown: 0
LCEOF
)"
else
    LIFECYCLE_BLOCK="$(cat <<LCEOF
  session_lifecycle:
    enabled: true
    scan:
      startup: false
      interval: 0
    execution:
      dry_run: true
      manual_enabled: false
      automatic_enabled: false
      max_per_scan: 1
    thresholds:
      inactivity: 3600
      very_stale: 86400
      max_lifetime: 86400
      confirmation_scans: 2
    recovery:
      closing_timeout: 300
    scope:
      automatic_imsi_mode: deny_all
      automatic_imsi_allowlist: []
    policies:
      session_only:
        enabled: true
        automatic: false
        apns:
          - internet
LCEOF
)"
fi

if [ "${OCS_TEST_CHF:-0}" = "1" ]; then
    if [ "${OCS_TEST_NRF:-0}" = "1" ]; then
        if [ "${OCS_TEST_SCP:-0}" = "1" ]; then
            NRF_MODE="${OCS_TEST_NRF_MODE:-scp}"
            NRF_BLOCK="$(cat <<NRFEOF
    nrf:
      enabled: true
      mode: $NRF_MODE
      uri: http://127.0.0.1:$NRF_PORT
      scp:
        uri: http://127.0.0.1:$SCP_PORT
      heartbeat: 2
      retry_interval: 1
      api_version: v1
      fqdn: localhost
      plmn_mcc: "460"
      plmn_mnc: "02"
NRFEOF
)"
        else
            NRF_BLOCK="$(cat <<NRFEOF
    nrf:
      enabled: true
      uri: http://127.0.0.1:$NRF_PORT
      heartbeat: 2
      retry_interval: 1
      api_version: v1
      fqdn: localhost
      plmn_mcc: "460"
      plmn_mnc: "02"
NRFEOF
)"
        fi
    else
        NRF_BLOCK=""
    fi
    CHF_BLOCK="$(cat <<CHFEOF
  chf:
    enabled: true
    max_request_bytes: 65536
    max_services: 8
    consumer_allowlist: []
    sbi:
      server:
        - address: 127.0.0.1
          port: $CHF_PORT
          scheme: http
$NRF_BLOCK
CHFEOF
)"
else
    # Explicitly absent: the listener must not exist in other suites.
    CHF_BLOCK=""
fi

# ── disposable synthetic NRF ─────────────────────────────────────────
# A real nrfd from the local Open5GS tree on loopback is the synthetic NRF.
# The live NRF at its production address is never used.
if [ "$NRF_PORT" != "0" ]; then
    NRFD_BIN="${NRFD_BIN:-/usr/local/src/xcloud-5gs/install/bin/nrfd}"
    if [ ! -x "$NRFD_BIN" ]; then
        echo "ABORT: NRF mode requested but nrfd is missing: $NRFD_BIN" >&2
        exit 2
    fi
    cat > "$WORK/nrf.yaml" <<NRFCFG
logger:
  file:
    path: $WORK/nrf.log
  level: info
global:
  max:
    ue: 16
nrf:
  serving:
    - plmn_id:
        mcc: 460
        mnc: 02
  sbi:
    server:
      - address: 127.0.0.1
        port: $NRF_PORT
NRFCFG
    setsid "$NRFD_BIN" -c "$WORK/nrf.yaml" > "$WORK/nrfd.out" 2>&1 &
    NRF_PID=$!
    NRF_START="$(proc_start_wait "$NRF_PID")"
    nrf_ready=0
    for _ in $(seq 1 60); do
        ss -ltnp 2>/dev/null | grep -q "127.0.0.1:$NRF_PORT .*pid=$NRF_PID," && \
            { nrf_ready=1; break; }
        sleep 0.2
    done
    if [ "$nrf_ready" != "1" ]; then
        echo "ABORT: synthetic NRF did not listen on 127.0.0.1:$NRF_PORT" >&2
        tail -20 "$WORK/nrfd.out" >&2 || true
        exit 3
    fi
fi

# ── disposable synthetic SCP ─────────────────────────────────────────
# The deployed SBI topology is NE -> SCP -> NRF; this isolated scpd forwards
# to the isolated nrfd above. The live SCP/NRF endpoints are never used.
if [ "$SCP_PORT" != "0" ]; then
    SCPD_BIN="${SCPD_BIN:-/usr/local/src/xcloud-5gs/install/bin/scpd}"
    if [ ! -x "$SCPD_BIN" ]; then
        echo "ABORT: SCP mode requested but scpd is missing: $SCPD_BIN" >&2
        exit 2
    fi
    cat > "$WORK/scp.yaml" <<SCPCFG
logger:
  file:
    path: $WORK/scp.log
  level: info
global:
  max:
    ue: 16
scp:
  sbi:
    server:
      - address: 127.0.0.1
        port: $SCP_PORT
    client:
      nrf:
        - uri: http://127.0.0.1:$NRF_PORT
SCPCFG
    setsid "$SCPD_BIN" -c "$WORK/scp.yaml" > "$WORK/scpd.out" 2>&1 &
    SCP_PID=$!
    SCP_START="$(proc_start_wait "$SCP_PID")"
    scp_ready=0
    for _ in $(seq 1 60); do
        ss -ltnp 2>/dev/null | grep -q "127.0.0.1:$SCP_PORT .*pid=$SCP_PID," && \
            { scp_ready=1; break; }
        sleep 0.2
    done
    if [ "$scp_ready" != "1" ]; then
        echo "ABORT: synthetic SCP did not listen on 127.0.0.1:$SCP_PORT" >&2
        tail -20 "$WORK/scpd.out" >&2 || true
        exit 3
    fi
fi

cat > "$WORK/ocs.yaml" <<EOF
db_uri: $URI
logger:
  file:
    path: $WORK/ocs.log
  level: info
global:
  max:
    ue: 64
ocs:
  freeDiameter: $WORK/ocs.conf
${LIFECYCLE_BLOCK}
${CHF_BLOCK}
  metrics:
    server:
      - address: 127.0.0.1
        port: $HTTP_PORT
EOF

# Synthetic Diameter peer mode is explicit opt-in. Database-only runs must
# never configure or open a Diameter peer.
PEER_MODE="$(printenv OCS_TEST_DIAMETER_PEER || true)"
[ -n "$PEER_MODE" ] || PEER_MODE=0
PEER_ID="gy-peer-$RUN_ID.localdomain"
PEER_PORT=0
if [ "$PEER_MODE" = "1" ]; then
    for attempt in $(seq 1 60); do
        candidate=$((5600 + attempt))
        if [ "$candidate" != "$FD_PORT" ] && free_port "$candidate"; then
            PEER_PORT=$candidate
            break
        fi
    done
    if [ "$PEER_PORT" = "0" ] || ! free_port "$PEER_PORT"; then
        echo "ABORT: could not allocate a verified loopback peer port" >&2
        exit 2
    fi
fi

cat > "$WORK/ocs.conf" <<EOF
Identity = "$IDENTITY";
Realm = "$REALM";

Port = $FD_PORT;
SecPort = 0;
No_SCTP;
NoRelay;
ListenOn = "127.0.0.1";

TLS_Cred = "$WORK/ocs.crt", "$WORK/ocs.key";
TLS_CA = "$WORK/ca.crt";

LoadExtension = "$FD_EXT_DIR/dict_rfc5777.fdx";
LoadExtension = "$FD_EXT_DIR/dict_mip6i.fdx";
LoadExtension = "$FD_EXT_DIR/dict_nasreq.fdx";
LoadExtension = "$FD_EXT_DIR/dict_nas_mipv6.fdx";
LoadExtension = "$FD_EXT_DIR/dict_dcca.fdx";
LoadExtension = "$FD_EXT_DIR/dict_dcca_3gpp.fdx";

EOF

if [ "$PEER_MODE" = "1" ]; then
    cat >> "$WORK/ocs.conf" <<EOF

ConnectPeer = "$PEER_ID" {
    No_SCTP;
    No_TLS;
    ConnectTo = "127.0.0.1";
    Port = $PEER_PORT;
    TwTimer = 1;
    TcTimer = 1;
};
EOF

    # ── synthetic Diameter peer configuration (loopback only) ────────
    cat > "$WORK/peer.conf" <<EOF
Identity = "$PEER_ID";
Realm = "$REALM";

Port = $PEER_PORT;
SecPort = 0;
No_SCTP;
NoRelay;
ListenOn = "127.0.0.1";

LoadExtension = "$FD_EXT_DIR/dict_rfc5777.fdx";
LoadExtension = "$FD_EXT_DIR/dict_mip6i.fdx";
LoadExtension = "$FD_EXT_DIR/dict_nasreq.fdx";
LoadExtension = "$FD_EXT_DIR/dict_nas_mipv6.fdx";
LoadExtension = "$FD_EXT_DIR/dict_dcca.fdx";
LoadExtension = "$FD_EXT_DIR/dict_dcca_3gpp.fdx";
EOF
fi

peers="$(grep -ci "^ConnectPeer" "$WORK/ocs.conf" || true)"
if [ "$peers" != "0" ] && [ "$peers" != "1" ]; then
    echo "ABORT: generated configuration has $peers peers" >&2
    exit 3
fi
if [ "$peers" = "1" ] && [ "$PEER_MODE" != "1" ]; then
    echo "ABORT: a peer appeared without explicit Diameter integration mode" >&2
    exit 3
fi
if [ "$peers" = "1" ] && ! grep -q '^ConnectPeer = "gy-peer-' "$WORK/ocs.conf"; then
    echo "ABORT: generated configuration contains a non-test peer" >&2
    exit 3
fi
if [ "$PEER_MODE" = "1" ] && [ "$peers" != "1" ]; then
    echo "ABORT: Diameter integration mode requires exactly one test peer" >&2
    exit 3
fi

# ── optional production-equivalent schema ───────────────────────────
# Disposable databases are unconstrained by default, which produced a false
# green for multi-service Usage. A suite can ask for the production index set
# so the runtime meets the same uniqueness contract it meets in production.
if [ -n "${OCS_TEST_USAGE_SCHEMA:-}" ]; then
    case "$OCS_TEST_USAGE_SCHEMA" in
        service)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1,
                     service_key:1}, {unique:true, name:'service_usage_unique'});
            " >/dev/null || { echo "ABORT: cannot create the service-aware Usage index" >&2; exit 3; }
            ;;
        legacy)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1},
                    {unique:true, name:'legacy_usage_request_unique'});
            " >/dev/null || { echo "ABORT: cannot create the legacy Usage index" >&2; exit 3; }
            ;;
        both)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1,
                     service_key:1}, {unique:true, name:'service_usage_unique'});
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1},
                    {unique:true, name:'legacy_usage_request_unique'});
            " >/dev/null || { echo "ABORT: cannot create both Usage indexes" >&2; exit 3; }
            ;;
        none) ;;
        partial)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1,
                     service_key:1},
                    {unique:true, name:'service_usage_unique',
                     partialFilterExpression:{service_key:{\$exists:true}}});
            " >/dev/null || { echo "ABORT: cannot create the partial Usage index" >&2; exit 3; }
            ;;
        wrong_order)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {service_key:1, session_id:1, cc_request_type:1,
                     cc_request_number:1},
                    {unique:true, name:'service_usage_unique'});
            " >/dev/null || { echo "ABORT: cannot create the wrong-order Usage index" >&2; exit 3; }
            ;;
        extra_unique)
            mongosh "$URI" --quiet --eval "
                db.ocs_usage_records.createIndex(
                    {session_id:1, cc_request_type:1, cc_request_number:1,
                     service_key:1},
                    {unique:true, name:'service_usage_unique'});
                db.ocs_usage_records.createIndex({imsi:1},
                    {unique:true, name:'unexpected_imsi_unique'});
            " >/dev/null || { echo "ABORT: cannot create the extra unique index" >&2; exit 3; }
            ;;
        *)
            echo "ABORT: unknown OCS_TEST_USAGE_SCHEMA '$OCS_TEST_USAGE_SCHEMA'" >&2
            exit 3 ;;
    esac
    export OCS_TEST_USAGE_SCHEMA_APPLIED="$OCS_TEST_USAGE_SCHEMA"
    echo "usage schema: $OCS_TEST_USAGE_SCHEMA"
fi

# Mirror the production reservation identity index (created by
# ocs-seed-subscriber.js). Legacy completed-renewual discovery relies on this
# unique index for its bounded scan; suites that exercise that path opt in.
if [ "${OCS_TEST_RESERVATION_INDEX:-}" = "deploy" ]; then
    mongosh "$URI" --quiet --eval "
        db.ocs_reservations.createIndex(
            {session_id:1, apn:1, grant_cc_request_type:1,
             grant_cc_request_number:1}, {unique:true});
    " >/dev/null || { echo "ABORT: cannot create the reservation identity index" >&2; exit 3; }
    echo "reservation index: deploy"
fi

# ── private OCS daemon ───────────────────────────────────────────────
# A test-only failpoint is armed inside the daemon only when the test asks for
# one; the marker path is fixed to this run's private directory so the test and
# the daemon cannot disagree about it.
if [ -n "${OCS_TEST_FAULT_POINT:-}" ]; then
    export OCS_TEST_FAULT_MARKER="$WORK/fault.marker"
    if [ "${OCS_TEST_FAULT_ACTION:-crash}" = "hold" ]; then
        export OCS_TEST_FAULT_RELEASE="$WORK/fault.release"
    fi
fi
cd "$PREFIX/bin" || exit 2
setsid "$OCSD" -c "$WORK/ocs.yaml" > "$WORK/ocsd.out" 2>&1 &
OCSD_PID=$!
OCSD_START="$(proc_start_wait "$OCSD_PID")"

BASE_URL="http://127.0.0.1:$HTTP_PORT"
ready=0
for _ in $(seq 1 60); do
    if curl -sf -m 2 "$BASE_URL/ocs-info" >/dev/null 2>&1; then
        ready=1
        break
    fi
    [ -d "/proc/$OCSD_PID" ] || break
    sleep 0.5
done
if [ "$ready" != "1" ]; then
    echo "ABORT: isolated ocsd did not answer on $BASE_URL" >&2
    tail -20 "$WORK/ocsd.out" >&2 || true
    exit 3
fi

# ── runtime identity verification ────────────────────────────────────
RUNNING_EXE="$(readlink -f "/proc/$OCSD_PID/exe" 2>/dev/null)"
EXPECTED_EXE="$(readlink -f "$OCSD")"
if [ "$RUNNING_EXE" != "$EXPECTED_EXE" ]; then
    echo "ABORT: ocsd executable identity mismatch ($RUNNING_EXE)" >&2
    exit 3
fi
cmdline="$(tr '\0' ' ' < "/proc/$OCSD_PID/cmdline")"
case "$cmdline" in
    *"-c $WORK/ocs.yaml"*) ;;
    *) echo "ABORT: ocsd is not running with the generated configuration" >&2; exit 3 ;;
esac

wait_listener() {
    local pid="$1" port="$2"
    for _ in $(seq 1 60); do
        ss -ltnp 2>/dev/null | grep -q "127.0.0.1:$port .*pid=$pid," && return 0
        sleep 0.2
    done
    return 1
}

wait_socket() {
    local pid="$1" port="$2"
    for _ in $(seq 1 60); do
        ss -tnp 2>/dev/null | grep "pid=$pid," | grep -q "127.0.0.1:$port" && return 0
        sleep 0.2
    done
    return 1
}

if ! wait_listener "$OCSD_PID" "$HTTP_PORT"; then
    echo "ABORT: ocsd does not own the HTTP port $HTTP_PORT" >&2
    exit 3
fi
if ! wait_listener "$OCSD_PID" "$FD_PORT"; then
    echo "ABORT: ocsd does not own the Diameter port $FD_PORT" >&2
    exit 3
fi
if [ "${OCS_TEST_CHF:-0}" = "1" ]; then
    if ! wait_listener "$OCSD_PID" "$CHF_PORT"; then
        echo "ABORT: ocsd does not own the CHF SBI port $CHF_PORT" >&2
        exit 3
    fi
fi
if [ -n "${OCS_TEST_FAULT_POINT:-}" ]; then
    if ! grep -q '\[ocs-fault\] armed' "$WORK/ocsd.out"; then
        echo "ABORT: the daemon refused the requested failpoint" >&2
        tail -5 "$WORK/ocsd.out" >&2 || true
        exit 3
    fi
    if [ ! -f "$OCS_TEST_FAULT_MARKER" ]; then
        : > "$OCS_TEST_FAULT_MARKER"
    fi
fi

if ! wait_socket "$OCSD_PID" "$MONGO_PORT"; then
    echo "ABORT: ocsd has no connection to the disposable MongoDB" >&2
    exit 3
fi
# Refuse to run if anything other than this run's daemon reached the
# disposable database: a recycled port would let leftovers mutate the data.
foreign="$(ss -tnp 2>/dev/null | awk -v port=":$MONGO_PORT" '$1 == "ESTAB" && $5 ~ port' | \
    grep -o 'pid=[0-9]*' | cut -d= -f2 | sort -u | grep -vx "$OCSD_PID" || true)"
if [ -n "$foreign" ]; then
    echo "ABORT: foreign clients connected to the disposable MongoDB: $foreign" >&2
    exit 3
fi
peers="$(ss -tnp 2>/dev/null | grep "pid=$OCSD_PID," | awk '{print $5}' | \
         grep -v '^127\.0\.0\.1:' | grep -v '^\[::1\]:' || true)"
if [ -n "$peers" ]; then
    echo "ABORT: ocsd has non-loopback peers:" >&2
    echo "$peers" >&2
    exit 3
fi

# ── run marker ───────────────────────────────────────────────────────
mongosh "$URI" --quiet --eval "
    db.ocs_test_isolation.replaceOne(
        { _id: '$RUN_ID' },
        { _id: '$RUN_ID', db_path: '$DBPATH', workdir: '$WORK',
          created_at: new Date().toISOString() },
        { upsert: true });
    db.ocs_subscribers.replaceOne(
        { imsi: '$MARKER_IMSI' },
        { imsi: '$MARKER_IMSI', msisdn: 'test', status: 'active',
          plan_id: 'default_plan', apn_list: ['internet'],
          test_run_id: '$RUN_ID' },
        { upsert: true });
" >/dev/null 2>&1

if ! curl -sf -m 3 "$BASE_URL/subscriber-info?imsi=$MARKER_IMSI" | grep -q "$MARKER_IMSI"; then
    echo "ABORT: isolated ocsd does not serve the run marker subscriber" >&2
    exit 3
fi

# ── manifest (0600) ──────────────────────────────────────────────────
MANIFEST="$WORK/isolation.json"
python3 - "$MANIFEST" "$RUN_ID" "$WORK" "$TEST_DB" "$URI" "$DBPATH" \
    "$MONGO_PID" "$MONGO_START" "$MONGO_PORT" "$BASE_URL" "$OCSD_PID" \
    "$OCSD_START" "$IDENTITY" "$FD_PORT" "$MARKER_IMSI" "$OCSD" <<'PY'
import hashlib, json, sys
(path, run_id, work, db, uri, db_path, mongo_pid, mongo_start, mongo_port,
 http, ocs_pid, ocs_start, identity, fd_port, marker_imsi, ocsd) = sys.argv[1:17]
h = hashlib.sha256()
with open(ocsd, "rb") as f:
    for chunk in iter(lambda: f.read(1 << 20), b""):
        h.update(chunk)
doc = {
    "run_id": run_id, "workdir": work, "db": db, "uri": uri,
    "db_path": db_path, "mongo_pid": mongo_pid, "mongo_start": mongo_start,
    "mongo_port": mongo_port, "http": http, "ocs_pid": ocs_pid,
    "ocs_start": ocs_start, "ocs_yaml": work + "/ocs.yaml",
    "ocs_conf": work + "/ocs.conf", "diameter_identity": identity,
    "diameter_port": fd_port, "marker_imsi": marker_imsi,
    "exe_path": ocsd,
    "exe_sha256": h.hexdigest(),
}
with open(path, "w", encoding="utf-8") as f:
    json.dump(doc, f, indent=2)
PY
chmod 600 "$MANIFEST"

export OCS_TEST_MONGODB_URI="$URI"
export OCS_TEST_OCS_HTTP="$BASE_URL"
export OCS_TEST_RUN_ID="$RUN_ID"
export OCS_TEST_ISOLATION_MANIFEST="$MANIFEST"
export OCS_TEST_ISOLATION_CONFIRMED="$RUN_ID"
export OCS_TEST_WORKDIR="$WORK"
export OCS_TEST_DIAMETER_MODE="$PEER_MODE"
if [ "$CHF_PORT" != "0" ]; then
    export OCS_TEST_CHF_URL="http://127.0.0.1:$CHF_PORT"
    export OCS_TEST_CHF_PORT="$CHF_PORT"
fi
if [ "$SCP_PORT" != "0" ]; then
    export OCS_TEST_SCP_URI="http://127.0.0.1:$SCP_PORT"
    export OCS_TEST_SCP_PORT="$SCP_PORT"
    export OCS_TEST_SCP_CONFIG="$WORK/scp.yaml"
    export OCS_TEST_SCP_PID="$SCP_PID"
    export OCS_TEST_SCP_BIN="$SCPD_BIN"
fi
if [ "$NRF_PORT" != "0" ]; then
    export OCS_TEST_NRF_URI="http://127.0.0.1:$NRF_PORT"
    export OCS_TEST_NRF_PORT="$NRF_PORT"
    export OCS_TEST_NRF_CONFIG="$WORK/nrf.yaml"
    export OCS_TEST_NRF_PID="$NRF_PID"
    export OCS_TEST_NRF_BIN="$NRFD_BIN"
fi
if [ "$PEER_MODE" = "1" ]; then
    test -f "$WORK/peer.conf" || { echo "ABORT: peer.conf missing" >&2; exit 3; }
    export OCS_TEST_DIAMETER_PEER_CONF="$WORK/peer.conf"
    export OCS_TEST_DIAMETER_PEER_ID="$PEER_ID"
    export OCS_TEST_DIAMETER_PEER_PORT="$PEER_PORT"
    export OCS_TEST_DIAMETER_OCS_ID="$IDENTITY"
    export OCS_TEST_DIAMETER_OCS_REALM="$REALM"
    export OCS_TEST_DIAMETER_HOST="127.0.0.1"
    export OCS_TEST_DIAMETER_PORT="$FD_PORT"
fi

echo "isolated run:    $RUN_ID"
echo "isolated mongod: pid=$MONGO_PID port=$MONGO_PORT db=$TEST_DB"
echo "isolated ocsd:   pid=$OCSD_PID http=127.0.0.1:$HTTP_PORT diameter=$IDENTITY:127.0.0.1:$FD_PORT"
if [ "$CHF_PORT" != "0" ]; then
    echo "chf sbi mode:    enabled http2=127.0.0.1:$CHF_PORT"
else
    echo "chf sbi mode:    disabled"
fi
if [ "$NRF_PORT" != "0" ]; then
    echo "nrf mode:        synthetic nrfd=127.0.0.1:$NRF_PORT"
else
    echo "nrf mode:        disabled"
fi
if [ "$SCP_PORT" != "0" ]; then
    echo "scp mode:        synthetic scpd=127.0.0.1:$SCP_PORT"
else
    echo "scp mode:        disabled"
fi
if [ "$PEER_MODE" = "1" ]; then
    echo "test peer mode:  enabled id=$PEER_ID port=127.0.0.1:$PEER_PORT"
else
    echo "test peer mode:  disabled (database-only run)"
fi
echo ""

bash "$SCRIPT" "$@"
rc=$?
exit $rc