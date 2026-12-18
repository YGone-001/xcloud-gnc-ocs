#!/bin/bash
# test-daemon-crash-matrix.sh — every durable interruption window, one run each.
#
# Each point is executed in its own disposable environment: the daemon is
# started with that failpoint armed, the request crashes it at the boundary,
# the state is inspected, a fresh daemon recovers it and the same request is
# retransmitted. The inner scenario asserts exactly-once financial effect.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
cd "$ROOT" || exit 3

RUNNER="$HERE/run-recon-isolated.sh"
INNER="$HERE/test-daemon-crash-recovery.sh"

# point:shape
POINTS=(
    "after-outcome-begin:initial"
    "after-alloc-intent:initial"
    "after-alloc-claim:initial"
    "after-alloc-balance:initial"
    "before-alloc-activate:initial"
    "after-alloc-activate:initial"
    "after-alloc-receipt-retire:initial"
    "after-alloc-commit:initial"
    "after-service-grant:initial"
    "before-outcome-finish:initial"
    "after-outcome-finish:initial"
    "after-renew-admit:update"
    "after-settle-claim:update"
    "after-settle-delta:update"
    "before-settle-finalise:update"
    "after-service-settle:update"
    "after-archive:update"
)

# A filtered list (OCS_CRASH_POINTS="point:shape,point:shape") is used by the
# lightweight Fast CI entry; the unfiltered list is the Full matrix.
if [ -n "${OCS_CRASH_POINTS:-}" ]; then
    IFS=',' read -r -a POINTS <<< "$OCS_CRASH_POINTS"
fi

TOTAL=0
FAILED=0
RESULTS=()

for spec in "${POINTS[@]}"; do
    point="${spec%%:*}"
    shape="${spec##*:}"
    echo "::group::daemon crash $point ($shape)"
    start=$SECONDS
    # Run the scenario directly: it re-executes itself through the isolated
    # runner in Diameter mode, exactly like the other protocol suites.
    OCS_TEST_FAULT_POINT="$point" OCS_TEST_FAULT_ACTION=crash \
        OCS_TEST_FAULT_SHAPE="$shape" \
        "$INNER" 2>&1 | tee "/tmp/daemon-crash-$point.log"
    rc=${PIPESTATUS[0]}
    elapsed=$((SECONDS - start))
    TOTAL=$((TOTAL + elapsed))
    echo "::endgroup::"
    if [ "$rc" = "0" ]; then
        echo "PASS  $point ($shape, ${elapsed}s)"
        RESULTS+=("| $point | $shape | PASS | ${elapsed}s |")
    else
        echo "FAIL  $point ($shape, rc=$rc, ${elapsed}s)"
        echo "::error title=daemon-crash-$point::failed (rc=$rc)"
        RESULTS+=("| $point | $shape | FAIL | ${elapsed}s |")
        FAILED=$((FAILED + 1))
    fi
done

echo ""
echo "daemon crash matrix: points=${#POINTS[@]} failed=$FAILED duration=${TOTAL}s"
printf '%s\n' "${RESULTS[@]}"

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
        echo "## Daemon crash recovery matrix"
        echo ""
        echo "| Failpoint | Shape | Result | Duration |"
        echo "|---|---|---|---|"
        printf '%s\n' "${RESULTS[@]}"
    } >> "$GITHUB_STEP_SUMMARY"
fi

[ "$FAILED" = "0" ] || exit 1
