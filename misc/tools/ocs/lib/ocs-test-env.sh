#!/bin/bash
# ocs-test-env.sh — shared isolation guard for OCS test scripts.
#
# A test may only mutate a MongoDB instance that this test run itself created.
# The runner (run-legacy-isolated.sh / run-recon-isolated.sh) therefore writes
# a manifest next to the disposable database, and every test script proves the
# manifest against the live instance before its first fixture write:
#
#   1. manifest exists, is 0600, owned by this user, fresh, and names this run;
#   2. the URI in the environment is exactly the manifest URI;
#   3. the database is an explicit test namespace (never xcloud / xcloud_*);
#   4. the live server reports the manifest dbPath (getCmdLineOpts);
#   5. dbPath lives inside the manifest working directory;
#   6. the manifest mongod PID is alive, has the same start time, and its
#      command line carries that dbPath and port;
#   7. the run marker document exists in that database.
#
# OCS_TEST_ISOLATION_CONFIRMED is accepted for backwards compatibility but no
# longer proves anything: it is compared with the manifest run id at most.
#
# Usage (from a test script):
#   . "$(dirname "$0")/lib/ocs-test-env.sh"
#   ocs_test_env_require
#   DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"

ocs_test_env_die() {
    echo "ABORT: $*" >&2
    exit 3
}

# Print the database name encoded in a mongodb:// URI.
ocs_test_env_dbname() {
    local uri="$1" rest db
    rest="${uri#mongodb://}"
    case "$rest" in
        */*) db="${rest#*/}" ;;
        *)   db="" ;;
    esac
    db="${db%%\?*}"
    printf '%s' "$db"
}

# Read one field of the manifest (JSON, flat object of strings/numbers).
ocs_test_env_manifest_get() {
    local key="$1"
    python3 - "$OCS_TEST_ISOLATION_MANIFEST" "$key" <<'PY'
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    doc = json.load(f)
print(doc.get(sys.argv[2], ""))
PY
}

# Process start time (field 22 of /proc/<pid>/stat) — distinguishes PID reuse.
ocs_test_env_proc_start() {
    local pid="$1"
    awk '{print $22}' "/proc/$pid/stat" 2>/dev/null || true
}

ocs_test_env_require() {
    local uri="${OCS_TEST_MONGODB_URI:-}"
    local manifest="${OCS_TEST_ISOLATION_MANIFEST:-}"
    local run_id="${OCS_TEST_RUN_ID:-}"
    local db work db_path mongo_pid mongo_start mongo_port
    local live_path exe_cmd age now mtime marker

    if [ -z "$manifest" ]; then
        ocs_test_env_die "OCS_TEST_ISOLATION_MANIFEST is not set (run through a runner)"
    fi
    if [ ! -f "$manifest" ]; then
        ocs_test_env_die "isolation manifest not found: $manifest"
    fi

    if [ "$(stat -c %u "$manifest")" != "$(id -u)" ]; then
        ocs_test_env_die "isolation manifest is not owned by the current user"
    fi
    if [ "$(stat -c %a "$manifest")" != "600" ]; then
        ocs_test_env_die "isolation manifest must be mode 600"
    fi

    now="$(date +%s)"
    mtime="$(stat -c %Y "$manifest")"
    age=$((now - mtime))
    if [ "$age" -lt 0 ] || [ "$age" -gt "${OCS_TEST_MANIFEST_MAX_AGE:-7200}" ]; then
        ocs_test_env_die "isolation manifest is stale ($age s old)"
    fi

    db="$(ocs_test_env_manifest_get db)"
    work="$(ocs_test_env_manifest_get workdir)"
    db_path="$(ocs_test_env_manifest_get db_path)"
    mongo_pid="$(ocs_test_env_manifest_get mongo_pid)"
    mongo_start="$(ocs_test_env_manifest_get mongo_start)"
    mongo_port="$(ocs_test_env_manifest_get mongo_port)"

    if [ -z "$db" ] || [ -z "$work" ] || [ -z "$db_path" ]; then
        ocs_test_env_die "isolation manifest is incomplete"
    fi
    if [ -z "$run_id" ] || [ "$(ocs_test_env_manifest_get run_id)" != "$run_id" ]; then
        ocs_test_env_die "run identity does not match the isolation manifest"
    fi
    if [ -n "${OCS_TEST_ISOLATION_CONFIRMED:-}" ] &&
       [ "$OCS_TEST_ISOLATION_CONFIRMED" != "$run_id" ]; then
        ocs_test_env_die "OCS_TEST_ISOLATION_CONFIRMED does not match the run identity"
    fi

    if [ -z "$uri" ]; then
        ocs_test_env_die "OCS_TEST_MONGODB_URI is not set (no implicit database fallback)"
    fi
    if [ "$(ocs_test_env_manifest_get uri)" != "$uri" ]; then
        ocs_test_env_die "OCS_TEST_MONGODB_URI does not match the isolation manifest"
    fi

    case "$uri" in
        mongodb://127.0.0.1:[0-9]*/*|mongodb://localhost:[0-9]*/*|mongodb://\[::1\]:[0-9]*/*) ;;
        *)
            ocs_test_env_die "OCS_TEST_MONGODB_URI must be a single loopback endpoint with a database name"
            ;;
    esac
    case "$uri" in
        *"@"*|*","*|*"?"*) ocs_test_env_die "credentials, multiple hosts or URI options are not allowed" ;;
    esac

    if [ "$(ocs_test_env_dbname "$uri")" != "$db" ]; then
        ocs_test_env_die "URI database name does not match the isolation manifest"
    fi
    case "$db" in
        xcloud|xcloud_*) ocs_test_env_die "refusing to use production database '$db'" ;;
        "") ocs_test_env_die "URI must name an explicit test database" ;;
    esac

    live_path="$(mongosh "$uri" --quiet \
        --eval 'print(db.adminCommand({getCmdLineOpts:1}).parsed.storage.dbPath)' \
        2>/dev/null | tr -d '\r')"
    if [ -z "$live_path" ]; then
        ocs_test_env_die "cannot reach the test MongoDB instance"
    fi
    if [ "$live_path" != "$db_path" ]; then
        ocs_test_env_die "MongoDB dbPath mismatch (manifest $db_path, live $live_path)"
    fi
    case "$(readlink -f "$live_path")/" in
        "$(readlink -f "$work")/"*) ;;
        *) ocs_test_env_die "dbPath is outside the runner working directory" ;;
    esac

    if [ -z "$mongo_pid" ] || [ ! -d "/proc/$mongo_pid" ]; then
        ocs_test_env_die "isolation manifest mongod PID is not running"
    fi
    if [ "$(ocs_test_env_proc_start "$mongo_pid")" != "$mongo_start" ]; then
        ocs_test_env_die "mongod process identity changed (PID reuse or stale manifest)"
    fi
    exe_cmd="$(tr '\0' ' ' < "/proc/$mongo_pid/cmdline" 2>/dev/null)"
    case "$exe_cmd" in
        *"--dbpath $db_path"*) ;;
        *) ocs_test_env_die "mongod does not own the manifest dbPath" ;;
    esac
    case "$exe_cmd" in
        *"--port $mongo_port "*) ;;
        *) ocs_test_env_die "mongod does not own the manifest port" ;;
    esac

    marker="$(mongosh "$uri" --quiet --eval \
        "print(db.ocs_test_isolation.countDocuments({_id: '$run_id', db_path: '$db_path'}))" \
        2>/dev/null | tr -d '\r')"
    if [ "$marker" != "1" ]; then
        ocs_test_env_die "run marker missing from the test database"
    fi
}

# Return the HTTP base URL of the isolated OCS instance, or abort.
# The URL must be loopback and must belong to the same run.
ocs_test_env_http() {
    local url ocs_pid ocs_start yaml port body marker_imsi owned

    ocs_test_env_require

    url="$(printenv OCS_TEST_OCS_HTTP 2>/dev/null || true)"
    if [ -z "$url" ]; then
        ocs_test_env_die "OCS_TEST_OCS_HTTP is not set (use run-recon-isolated.sh)"
    fi
    case "$url" in
        http://127.0.0.1:*|http://localhost:*|http://\[::1\]:*) ;;
        *) ocs_test_env_die "OCS_TEST_OCS_HTTP must point at a loopback host" ;;
    esac
    if [ "$(ocs_test_env_manifest_get http)" != "$url" ]; then
        ocs_test_env_die "OCS_TEST_OCS_HTTP does not match the isolation manifest"
    fi

    ocs_pid="$(ocs_test_env_manifest_get ocs_pid)"
    ocs_start="$(ocs_test_env_manifest_get ocs_start)"
    yaml="$(ocs_test_env_manifest_get ocs_yaml)"

    if [ -z "$ocs_pid" ] || [ ! -d "/proc/$ocs_pid" ]; then
        ocs_test_env_die "isolation manifest ocsd PID is not running"
    fi
    if [ "$(ocs_test_env_proc_start "$ocs_pid")" != "$ocs_start" ]; then
        ocs_test_env_die "ocsd process identity changed (PID reuse or stale manifest)"
    fi
    case "$(tr '\0' ' ' < "/proc/$ocs_pid/cmdline" 2>/dev/null)" in
        *"-c $yaml"*) ;;
        *) ocs_test_env_die "ocsd is not running with the manifest configuration" ;;
    esac

    port="${url##*:}"
    owned=0
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if ss -ltnp 2>/dev/null | grep -F "127.0.0.1:$port " | grep -q "pid=$ocs_pid,"; then
            owned=1
            break
        fi
        sleep 0.3
    done
    if [ "$owned" != "1" ]; then
        ocs_test_env_die "ocsd does not own the manifest HTTP port"
    fi

    marker_imsi="$(ocs_test_env_manifest_get marker_imsi)"
    body="$(curl -sf -m 3 "$url/subscriber-info?imsi=$marker_imsi" 2>/dev/null || true)"
    case "$body" in
        *"$marker_imsi"*) ;;
        *) ocs_test_env_die "HTTP endpoint does not serve the run marker subscriber" ;;
    esac

    printf '%s' "$url"
}
