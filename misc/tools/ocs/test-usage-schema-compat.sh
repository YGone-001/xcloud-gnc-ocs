#!/bin/bash
# test-usage-schema-compat.sh — multi-service refusal under incompatible schemas.
#
# Runs the multi-service Usage suite twice: with the legacy request-level unique
# index and with both indexes present. In both cases a multi-service request
# must be refused before any financial effect, while single-service requests
# keep working.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
FAILED=0

for schema in legacy both; do
    echo ""
    echo "== schema: $schema =="
    OCS_TEST_USAGE_SCHEMA="$schema" "$HERE/test-multi-service-usage.sh" || FAILED=1
done

if [ "$FAILED" = "0" ]; then
    echo ""
    echo "usage schema compatibility: PASS (legacy and dual index refuse multi-service)"
    exit 0
fi
exit 1
