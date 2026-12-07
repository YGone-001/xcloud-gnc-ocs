#!/usr/bin/env bash
# test-repair-review-closure.sh
# Repair review recommendation closure — synthetic plan matrix.
#
# The synthetic review generator used to be reachable as
#   /repair-review?synthetic=1&test_db=...
# which exposed a test facility on the production HTTP port. It now lives in
# the C harness (misc/tools/ocs/harness/ocs-recon-harness.c) and is exercised
# in-process: no HTTP route, no database, no production risk.
#
# CRITICAL RULE: HIGH_CONFIDENCE MUST NEVER be AUTO_ELIGIBLE
# Only PROVEN + SAFE_AUTO + automatic_allowed + CAS_SINGLE can be AUTO_ELIGIBLE,
# and only outside production; in production the same plan is blocked.
#
# This is a CURRENT_REGRESSION suite.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="${OCS_RECON_HARNESS:-$BUILD_DIR/src/ocs/ocs-recon-harness}"

if [ ! -x "$HARNESS" ]; then
    echo "building ocs-recon-harness ..."
    ninja -C "$ROOT/build" src/ocs/ocs-recon-harness >/dev/null
fi

if [ ! -x "$HARNESS" ]; then
    echo "FATAL: harness not available at $HARNESS" >&2
    echo "  Build it with: ninja -C build src/ocs/ocs-recon-harness" >&2
    exit 1
fi

"$HARNESS" review-closure
