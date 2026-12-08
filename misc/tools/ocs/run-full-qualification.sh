#!/bin/bash
# run-full-qualification.sh — canonical local isolated full qualification.
#
# Rebuilds the isolated tree from the current source, then runs every suite in
# the full group through the same registry GitHub Full CI uses.
#
# Production isolation: install/ is never written, and the production startup
# binary is hashed before and after to prove the qualification did not touch it.
#
# Execution boundary:
#   * A cooperative lock keeps two qualifications from overlapping (they bind
#     the same fixed HTTP/Diameter ports).
#   * Source identity, working-tree content and every isolated artifact are
#     fingerprinted before and after the run.
#   * The production startup binary, its inode and the live OCS process are
#     fingerprinted before and after the run.
#   * An external change to any of these invalidates the run and is reported as
#     ABORTED_EXTERNAL_INTERFERENCE, never as PASS. The lock cannot stop another
#     session that ignores it, so these checks are the real backstop.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
cd "$ROOT" || exit 3

LOCK_DIR="${TMPDIR:-/tmp}/ocs-qualification.lock"

artifact_fingerprint() {
    local bin
    for bin in "$ROOT/install-isolated/bin/ocsd" \
               "$ROOT/build-isolated/src/ocs/ocs-charging-harness" \
               "$ROOT/build-isolated/src/ocs/ocs-recon-harness" \
               "$ROOT/build-isolated/src/ocs/ocs-diameter-peer"; do
        if [ -f "$bin" ]; then
            printf '%s %s\n' "$(sha256sum "$bin" | cut -d' ' -f1)" "$bin"
        else
            printf 'missing %s\n' "$bin"
        fi
    done
}

tree_fingerprint() {
    git rev-parse HEAD
    git status --porcelain=v1
    git diff HEAD | sha256sum | cut -d' ' -f1
}

prod_fingerprint() {
    local pid
    if [ -f "$ROOT/install/bin/ocsd" ]; then
        sha256sum "$ROOT/install/bin/ocsd" | cut -d' ' -f1
        stat -c '%i' "$ROOT/install/bin/ocsd"
    else
        echo missing
    fi
    pid="$(pgrep -x ocsd | head -1 || true)"
    if [ -n "$pid" ]; then
        echo "pid=$pid exe=$(readlink -f "/proc/$pid/exe" 2>/dev/null) start=$(ps -o lstart= -p "$pid" 2>/dev/null)"
    else
        echo "pid=none"
    fi
}

acquire_lock() {
    local attempt holder_pid
    for attempt in $(seq 1 2); do
        if mkdir "$LOCK_DIR" 2>/dev/null; then
            printf '%s %s\n' "$$" "$(date -u +%s)" > "$LOCK_DIR/holder"
            trap release_lock EXIT INT TERM
            return 0
        fi
        holder_pid="$(awk '{print $1}' "$LOCK_DIR/holder" 2>/dev/null || true)"
        if [ -n "$holder_pid" ] && kill -0 "$holder_pid" 2>/dev/null; then
            echo "ABORT: another qualification is running (pid $holder_pid, lock $LOCK_DIR)" >&2
            echo "       overlapping runs bind the same fixed test ports" >&2
            return 1
        fi
        echo "removing stale qualification lock (holder '${holder_pid:-unknown}' is gone)"
        rm -rf "$LOCK_DIR"
    done
    echo "ABORT: cannot acquire $LOCK_DIR" >&2
    return 1
}

release_lock() {
    if [ -f "$LOCK_DIR/holder" ] && \
       [ "$(awk '{print $1}' "$LOCK_DIR/holder" 2>/dev/null)" = "$$" ]; then
        rm -rf "$LOCK_DIR"
    fi
}

acquire_lock || exit 6
export OCS_QUALIFICATION_LOCK_HELD=1

PROD_BIN="$ROOT/install/bin/ocsd"
prod_before="$(prod_fingerprint)"
tree_before="$(tree_fingerprint)"
HEAD="$(git rev-parse HEAD)"
DIRTY="$(git status --porcelain | wc -l)"

echo "full qualification"
echo "  source:      $HEAD"
echo "  uncommitted: $DIRTY path(s)"
echo "  production:  $(printf '%s' "$prod_before" | head -1) ($PROD_BIN)"
if [ "$DIRTY" != "0" ]; then
    echo "  note: the isolated build is compiled from the working tree, not only from HEAD"
fi
echo ""

start=$SECONDS
./compile-isolated.sh
build_rc=$?
if [ "$build_rc" != "0" ]; then
    echo "ABORT: isolated build failed (rc=$build_rc)" >&2
    exit 3
fi

OCSD="$ROOT/install-isolated/bin/ocsd"
for bin in "$OCSD" "$ROOT/build-isolated/src/ocs/ocs-charging-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-recon-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-diameter-peer" \
           "$ROOT/misc/tools/ocs/test-diameter-smoke.sh"; do
    test -e "$bin" || { echo "ABORT: missing artifact: $bin" >&2; exit 3; }
done
artifacts_before="$(artifact_fingerprint)"
echo "isolated artifacts:"
printf '%s\n' "$artifacts_before" | sed 's/^/  /'
echo ""

if [ "$(tree_fingerprint)" != "$tree_before" ]; then
    echo "ABORT: source or working tree changed during the isolated build" >&2
    exit 5
fi

rc=0
./misc/tools/ocs/run-ci-group.sh full || rc=$?
build_time=$((SECONDS - start))
echo ""
echo "full qualification: suites_rc=$rc elapsed=${build_time}s"

fail=0
prod_after="$(prod_fingerprint)"
[ "$prod_before" = "$prod_after" ] || {
    echo "ABORT: production startup binary or live process changed during qualification" >&2
    printf '  before: %s\n  after:  %s\n' "$prod_before" "$prod_after" >&2
    fail=4
}
tree_after="$(tree_fingerprint)"
[ "$tree_before" = "$tree_after" ] || {
    echo "ABORT: source or working tree changed during qualification" >&2
    fail=5
}
artifacts_after="$(artifact_fingerprint)"
[ "$artifacts_before" = "$artifacts_after" ] || {
    echo "ABORT: isolated artifacts changed during qualification" >&2
    printf '%s\n' "$artifacts_after" | sed 's/^/  /' >&2
    fail=5
}

if [ "$fail" = "5" ]; then
    echo "ABORTED_EXTERNAL_INTERFERENCE" >&2
    exit 5
fi
if [ "$fail" = "4" ]; then
    exit 4
fi
echo "production startup binary and live process unchanged:"
printf '%s\n' "$prod_after" | sed 's/^/  /'
echo "isolated artifacts unchanged"
exit "$rc"
