#!/bin/bash
# run-full-qualification.sh — canonical local isolated full qualification.
#
# Rebuilds the isolated tree from the current source, then runs every suite in
# the full group through the same registry GitHub Full CI uses.
#
# Production isolation: install/ is never written, and the production startup
# binary is hashed before and after to prove the qualification did not touch it.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
cd "$ROOT"

PROD_BIN="$ROOT/install/bin/ocsd"
prod_before="-"
[ -f "$PROD_BIN" ] && prod_before="$(sha256sum "$PROD_BIN" | cut -d' ' -f1)"

HEAD="$(git rev-parse HEAD)"
DIRTY="$(git status --porcelain | wc -l)"
echo "full qualification"
echo "  source:      $HEAD"
echo "  uncommitted: $DIRTY path(s)"
echo "  production:  $PROD_BIN sha256=$prod_before"
if [ "$DIRTY" != "0" ]; then
    echo "  note: the isolated build is compiled from the working tree, not only from HEAD"
fi
echo ""

start=$SECONDS
./compile-isolated.sh

OCSD="$ROOT/install-isolated/bin/ocsd"
for bin in "$OCSD" "$ROOT/build-isolated/src/ocs/ocs-charging-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-recon-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-diameter-peer"; do
    test -x "$bin" || { echo "ABORT: missing artifact: $bin" >&2; exit 3; }
done

./misc/tools/ocs/run-ci-group.sh full
rc=$?
build_time=$((SECONDS - start))
echo ""
echo "full qualification: rc=$rc elapsed=${build_time}s"

prod_after="-"
[ -f "$PROD_BIN" ] && prod_after="$(sha256sum "$PROD_BIN" | cut -d' ' -f1)"
if [ "$prod_before" != "$prod_after" ]; then
    echo "ABORT: production startup binary changed during qualification" >&2
    exit 4
fi
echo "production startup binary unchanged: $prod_after"
exit "$rc"
