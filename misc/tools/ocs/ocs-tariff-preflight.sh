#!/bin/bash
# Read-only tariff compatibility preflight.
# Usage: ocs-tariff-preflight.sh [mongodb-uri]
# Never writes: only reads plans, subscribers and recent request outcomes.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
URI="${1:-${OCS_TARIFF_URI:-${OCS_TEST_MONGODB_URI:-}}}"
if [ -z "$URI" ]; then
    echo "ABORT: pass a MongoDB URI or set OCS_TARIFF_URI" >&2
    exit 2
fi
case "$URI" in
    *xcloud*) ;;
    *) ;;
esac
mongosh "$URI" --quiet --file "$HERE/ocs-tariff-preflight.js"
exit $?