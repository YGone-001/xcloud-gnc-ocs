#!/bin/bash
# ocs-usage-index-migrate.sh — Usage index migration, preflight and apply.
#
# The legacy unique index {session_id, cc_request_type, cc_request_number}
# cannot hold one Usage row per service. This tool inspects a database, reports
# exactly what a migration would do, and (with --apply) performs the protected
# transition:
#
#   1. verify the current definitions (key order, unique, no partial/sparse/
#      collation/non-ready flags, no unrecognized unique index)
#   2. reject duplicate service identities (read-only)
#   3. create the service-aware unique index while the legacy index still exists
#   4. verify the new index is present and usable
#   5. only then drop the exact legacy index
#   6. verify the final schema
#
# While both indexes exist the daemon reports schema state 3 and refuses new
# multi-service admission, so the interval between steps 3 and 5 is a safe
# fail-closed state rather than an unprotected window. An interrupted run can
# simply be repeated: step 3 is idempotent and step 5 resumes at the drop.
#
# The tool never touches documents and never runs against a database it was not
# explicitly pointed at. Production execution requires separate authorization.
#
# Usage:
#   ocs-usage-index-migrate.sh --uri mongodb://127.0.0.1:27017/db [--apply] [--json FILE]
set -uo pipefail

URI=""
APPLY=0
JSON=""
while [ $# -gt 0 ]; do
    case "$1" in
        --uri) URI="$2"; shift 2 ;;
        --apply) APPLY=1; shift ;;
        --json) JSON="$2"; shift 2 ;;
        *) echo "usage: $0 --uri URI [--apply] [--json FILE]" >&2; exit 2 ;;
    esac
done
[ -n "$URI" ] || { echo "ABORT: --uri is required" >&2; exit 2; }
case "$URI" in
    mongodb://127.0.0.1:*|mongodb://localhost:*) ;;
    *) echo "ABORT: refusing a non-loopback URI ($URI)" >&2; exit 3 ;;
esac

m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

INDEX_INFO="$(m '
    function usable(ix) {
        return ix.unique === true &&
            !ix.partialFilterExpression &&
            ix.sparse !== true &&
            !ix.collation &&
            ix.hidden !== true &&
            ix.valid !== false &&
            ix.buildInProgress !== true;
    }
    var legacy = false, service = false, other = false;
    db.ocs_usage_records.getIndexes().forEach(function(ix) {
        if (ix.name === "_id_") return;
        if (ix.unique !== true) return;
        var k = Object.keys(ix.key);
        if (!usable(ix)) { other = true; return; }
        if (k.length === 4 && k[0] === "session_id" &&
            k[1] === "cc_request_type" && k[2] === "cc_request_number" &&
            k[3] === "service_key") service = true;
        else if (k.length === 3 && k[0] === "session_id" &&
            k[1] === "cc_request_type" && k[2] === "cc_request_number")
            legacy = true;
        else other = true;
    });
    print(legacy + " " + service + " " + other);
')"
read -r LEGACY SERVICE OTHER <<< "$INDEX_INFO"

TOTAL="$(m "print(db.ocs_usage_records.countDocuments({}))")"
NO_KEY="$(m "print(db.ocs_usage_records.countDocuments({service_key:{\$exists:false}}))")"
DUPES="$(m "
    var r=db.ocs_usage_records.aggregate([
        {\$group:{_id:{s:'\$session_id',t:'\$cc_request_type',
                      n:'\$cc_request_number',k:'\$service_key'},
                  c:{\$sum:1}}},
        {\$match:{c:{\$gt:1}}}
    ]).toArray();
    print(r.length);
")"

echo "usage index migration preflight"
echo "  uri:                 $URI"
echo "  documents:           $TOTAL"
echo "  legacy index:        $LEGACY"
echo "  service-aware index: $SERVICE"
echo "  ambiguous unique:    $OTHER"
echo "  docs without key:    $NO_KEY"
echo "  duplicate identities: $DUPES"

if [ -n "$JSON" ]; then
    python3 - "$JSON" "$URI" "$TOTAL" "$LEGACY" "$SERVICE" "$OTHER" "$NO_KEY" "$DUPES" "$APPLY" <<'PY'
import json, sys, datetime
(path, uri, total, legacy, service, other, nokey, dupes, apply) = sys.argv[1:10]
if other == "true":
    action = "refused_ambiguous_index"
elif int(dupes) > 0:
    action = "refused_duplicates"
elif service == "true" and legacy != "true":
    action = "noop"
elif apply == "1":
    action = "apply"
else:
    action = "preflight_only"
doc = {"generated_at": datetime.datetime.utcnow().isoformat() + "Z",
       "uri": uri, "documents": int(total),
       "legacy_request_index": legacy == "true",
       "service_aware_index": service == "true",
       "ambiguous_unique_index": other == "true",
       "documents_without_service_key": int(nokey),
       "duplicate_identities": int(dupes), "apply": apply == "1",
       "action": action}
open(path, "w").write(json.dumps(doc, indent=1) + "\n")
PY
fi

if [ "$OTHER" = "true" ]; then
    echo "ABORT: an unrecognized, partial, sparse, collated or non-ready unique" >&2
    echo "       index exists. Resolve it before migrating." >&2
    exit 4
fi
if [ "$DUPES" != "0" ]; then
    echo "ABORT: duplicate Usage identities already exist; creating the" >&2
    echo "       service-aware unique index would fail. Resolve them first." >&2
    exit 4
fi

if [ "$SERVICE" = "true" ] && [ "$LEGACY" != "true" ]; then
    echo "already migrated: service-aware index only"
    exit 0
fi

if [ "$APPLY" != "1" ]; then
    echo "preflight only: re-run with --apply to create the service-aware"
    echo "index first and drop the legacy index only after verification"
    exit 0
fi

service_present() {
    m "
        var ok = false;
        db.ocs_usage_records.getIndexes().forEach(function(ix) {
            var k = Object.keys(ix.key);
            if (ix.name === 'service_usage_unique' && ix.unique === true &&
                !ix.partialFilterExpression && ix.sparse !== true &&
                !ix.collation && ix.hidden !== true && ix.valid !== false &&
                ix.buildInProgress !== true &&
                k.length === 4 && k[0] === 'session_id' &&
                k[1] === 'cc_request_type' && k[2] === 'cc_request_number' &&
                k[3] === 'service_key') ok = true;
        });
        print(ok);
    "
}

if [ "$SERVICE" != "true" ]; then
    m "
        db.ocs_usage_records.createIndex(
            {session_id:1, cc_request_type:1, cc_request_number:1,
             service_key:1},
            {unique:true, name:'service_usage_unique'});
    " >/dev/null || { echo "ABORT: creating the service-aware index failed" >&2; exit 5; }
fi
[ "$(service_present)" = "true" ] ||
    { echo "ABORT: service-aware index is not usable after creation" >&2; exit 5; }
echo "stage=service-index-ready"

if [ "$LEGACY" = "true" ]; then
    m "
        db.ocs_usage_records.getIndexes().forEach(function(ix) {
            var k = Object.keys(ix.key);
            if (ix.unique === true && k.length === 3 &&
                k[0] === 'session_id' && k[1] === 'cc_request_type' &&
                k[2] === 'cc_request_number') {
                db.ocs_usage_records.dropIndex(ix.name);
            }
        });
    " >/dev/null || { echo "ABORT: dropping the legacy index failed" >&2; exit 5; }
    echo "stage=legacy-index-dropped"
fi

FINAL="$(m "
    var legacy = false, service = false;
    db.ocs_usage_records.getIndexes().forEach(function(ix) {
        var k = Object.keys(ix.key);
        if (ix.unique === true && k.length === 3 &&
            k[0] === 'session_id' && k[1] === 'cc_request_type' &&
            k[2] === 'cc_request_number') legacy = true;
        if (ix.name === 'service_usage_unique' && ix.unique === true &&
            k.length === 4 && k[3] === 'service_key') service = true;
    });
    print(legacy + ' ' + service);
")"
read -r FINAL_LEGACY FINAL_SERVICE <<< "$FINAL"
if [ "$FINAL_LEGACY" != "false" ] || [ "$FINAL_SERVICE" != "true" ]; then
    echo "ABORT: final schema verification failed ($FINAL)" >&2
    exit 5
fi

echo "migration applied"
echo "rollback boundary: the legacy index can be recreated only while no"
echo "request has more than one Usage row; otherwise restoration would fail."
exit 0
