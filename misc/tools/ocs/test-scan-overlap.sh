#!/usr/bin/env bash
# test-scan-overlap.sh — scan overlap protection.
#
# The concurrent overlap test used to be exposed as
#   /reconciliation/scan-overlap-test?delay=N
# on the production metrics port, driven by /tmp/ocs_test_scan_* files. Both
# are gone: the endpoint is no longer registered, the real scan path no longer
# touches /tmp, and the guard is exercised in-process by the C harness through
# ocs_recon_scanner_test_overlap(delay_ms).
#
# Assertions (unchanged):
#   A_RUNNING              — Worker A completed
#   B_REJECTED             — Worker B was rejected while A held the lock
#   B_NO_EXEC              — Worker B executed zero scans
#   B_FAIL_FLAG            — Worker B reported failure
#   C_ACCEPTED             — Worker C ran after the lock was released
#
# Usage: test-scan-overlap.sh [delay_ms]     (delay is informational only)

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

if ! "$HARNESS" scan-overlap; then
    echo "scan overlap guard: FAIL"
    exit 1
fi

echo "scan overlap guard: PASS (A ran, B rejected, C accepted after release)"
