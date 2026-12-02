#!/bin/bash
# test-repair-index.sh — the Repair Engine must not run without the unique
# operation index that fences duplicate claims.
#
# Run through misc/tools/ocs/run-recon-isolated.sh.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

exec "$HERE/../../../build/src/ocs/ocs-recon-harness" repair-index
