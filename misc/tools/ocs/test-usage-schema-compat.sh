#!/bin/bash
# test-usage-schema-compat.sh — multi-service refusal under incompatible schemas.
#
# Runs the multi-service Usage suite under every non-qualifying schema: no
# index, legacy request-level unique index, both indexes, a partial index, a
# wrong key order and an extra unique constraint. In every case a multi-service
# INITIAL must be refused before any financial effect; single-service requests
# keep working wherever the schema cannot block them.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
FAILED=0

for schema in none legacy both partial wrong_order extra_unique; do
    echo ""
    echo "== schema: $schema =="
    OCS_TEST_USAGE_SCHEMA="$schema" "$HERE/test-multi-service-usage.sh" || FAILED=1
done

if [ "$FAILED" = "0" ]; then
    echo ""
    echo "usage schema compatibility: PASS (every non-qualifying index state refuses multi-service)"
    exit 0
fi
exit 1
