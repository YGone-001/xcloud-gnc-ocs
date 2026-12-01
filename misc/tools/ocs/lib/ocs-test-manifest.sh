#!/bin/bash
# ocs-test-manifest.sh — write the per-run isolation manifest for scripts that
# manage their own disposable MongoDB (instead of using a runner).
#
# Usage:
#   . "$(dirname "$0")/lib/ocs-test-manifest.sh"
#   ocs_test_manifest_write <uri> <db> <db_path> <port> <pid> <workdir>
#
# It records the run id, the disposable instance identity, writes the marker
# document into the test database, and exports OCS_TEST_RUN_ID /
# OCS_TEST_ISOLATION_MANIFEST. The shared guard (ocs-test-env.sh) re-verifies
# everything against the live server before a test may mutate it.

ocs_test_manifest_write() {
    local uri="$1" db="$2" db_path="$3" port="$4" pid="$5" workdir="$6"
    local manifest="$workdir/isolation.json" run_id start

    start="$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null)"
    if [ -z "$start" ]; then
        echo "ABORT: cannot read the mongod start time" >&2
        exit 3
    fi

    OCS_TEST_RUN_ID="$(date +%Y%m%d%H%M%S)-$$-$RANDOM"
    export OCS_TEST_RUN_ID
    export OCS_TEST_MONGODB_URI="$uri"
    export OCS_TEST_ISOLATION_MANIFEST="$manifest"
    export OCS_TEST_ISOLATION_CONFIRMED="$OCS_TEST_RUN_ID"

    mongosh "$uri" --quiet --eval "
        db.ocs_test_isolation.replaceOne(
            { _id: '$OCS_TEST_RUN_ID' },
            { _id: '$OCS_TEST_RUN_ID', db_path: '$db_path',
              workdir: '$workdir', created_at: new Date().toISOString() },
            { upsert: true });
    " >/dev/null 2>&1

    python3 - "$manifest" "$OCS_TEST_RUN_ID" "$workdir" "$db" "$uri" \
        "$db_path" "$pid" "$start" "$port" <<'PY'
import json, sys
path, run_id, work, db, uri, db_path, pid, start, port = sys.argv[1:10]
doc = {
    "run_id": run_id,
    "workdir": work,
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
    chmod 600 "$manifest"
}
