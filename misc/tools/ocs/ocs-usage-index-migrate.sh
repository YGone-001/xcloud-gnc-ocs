#!/bin/bash
# ocs-usage-index-migrate.sh — Usage index migration, preflight and apply.
#
# The legacy unique index {session_id, cc_request_type, cc_request_number}
# cannot hold one Usage row per service. This tool inspects a database, reports
# exactly what a migration would do, and (with --apply) performs the reversible
# part: drop the legacy index and create the service-aware one.
#
# It never touches documents and never runs against a database it was not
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

LEGACY="$(m "
    var found=false;
    db.ocs_usage_records.getIndexes().forEach(function(ix){
        var k=Object.keys(ix.key);
        if (ix.unique && k.length===3 && k[0]==='session_id' &&
            k[1]==='cc_request_type' && k[2]==='cc_request_number') found=true;
    });
    print(found);
")"
SERVICE="$(m "
    var found=false;
    db.ocs_usage_records.getIndexes().forEach(function(ix){
        var k=Object.keys(ix.key);
        if (ix.unique && k.indexOf('service_key')>=0) found=true;
    });
    print(found);
")"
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
echo "  docs without key:    $NO_KEY"
echo "  duplicate identities: $DUPES"

if [ -n "$JSON" ]; then
    python3 - "$JSON" "$URI" "$TOTAL" "$LEGACY" "$SERVICE" "$NO_KEY" "$DUPES" "$APPLY" <<'PY'
import json, sys, datetime
(path, uri, total, legacy, service, nokey, dupes, apply) = sys.argv[1:9]
doc = {"generated_at": datetime.datetime.utcnow().isoformat() + "Z",
       "uri": uri, "documents": int(total),
       "legacy_request_index": legacy == "true",
       "service_aware_index": service == "true",
       "documents_without_service_key": int(nokey),
       "duplicate_identities": int(dupes), "apply": apply == "1",
       "action": ("noop" if service == "true" and legacy != "true" else
                  ("refused_duplicates" if int(dupes) > 0 else
                   ("apply" if apply == "1" else "preflight_only")))}
open(path, "w").write(json.dumps(doc, indent=1) + "\n")
PY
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
    echo "preflight only: re-run with --apply to drop the legacy index and"
    echo "create the service-aware one (documents are never modified)"
    exit 0
fi

# Apply. The legacy index is dropped first because its presence rejects the
# second service row; the service-aware index is created right after. Both
# steps are idempotent, so an interrupted run can simply be repeated.
if [ "$LEGACY" = "true" ]; then
    m "
        db.ocs_usage_records.getIndexes().forEach(function(ix){
            var k=Object.keys(ix.key);
            if (ix.unique && k.length===3 && k[0]==='session_id' &&
                k[1]==='cc_request_type' && k[2]==='cc_request_number') {
                db.ocs_usage_records.dropIndex(ix.name);
            }
        });
    " >/dev/null || { echo "ABORT: dropping the legacy index failed" >&2; exit 5; }
fi
if [ "$SERVICE" != "true" ]; then
    m "db.ocs_usage_records.createIndex(
          {session_id:1, cc_request_type:1, cc_request_number:1, service_key:1},
          {unique:true, name:'service_usage_unique'});" >/dev/null ||
        { echo "ABORT: creating the service-aware index failed" >&2; exit 5; }
fi

m "
    var legacy=false, service=false;
    db.ocs_usage_records.getIndexes().forEach(function(ix){
        var k=Object.keys(ix.key);
        if (ix.unique && k.length===3 && k[0]==='session_id' &&
            k[1]==='cc_request_type' && k[2]==='cc_request_number') legacy=true;
        if (ix.unique && k.indexOf('service_key')>=0) service=true;
    });
    print('legacy='+legacy+' service='+service);
" | while read -r line; do echo "  after apply: $line"; done

echo "migration applied"
echo "rollback boundary: the legacy index can be recreated only while no"
echo "request has more than one Usage row; otherwise restoration would fail."
exit 0
