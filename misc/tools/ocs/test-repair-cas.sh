#!/bin/bash
# test-repair-cas.sh — actual C Repair Engine apply path on a verified
# disposable environment (guard, CAS, duplicate claim, eligibility matrix).
#
# Run through misc/tools/ocs/run-recon-isolated.sh.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require
ROOT_DIR="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT_DIR/build"

exec "$BUILD_DIR/src/ocs/ocs-recon-harness" repair-cas
