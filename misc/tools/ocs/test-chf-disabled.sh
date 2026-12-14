#!/bin/bash
# test-chf-disabled.sh — CHF must be absent unless explicitly configured.
#
# Runs inside a default isolated deployment (no OCS_TEST_CHF): the
# administrative /chf-info endpoint must report a disabled service, no Nchf
# listener may exist, and the Gy/administrative runtime must be unaffected.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

BASE="$OCS_TEST_OCS_HTTP"
WORK="$OCS_TEST_WORKDIR"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=chf-disabled::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }

info() { curl -sS -m 5 "$BASE/chf-info"; }
jinfo() { python3 -c "
import json,sys
d=json.load(sys.stdin)['chf_info']
cur=d
for p in sys.argv[1].split('.'):
    if isinstance(cur,list):
        cur=cur[int(p)]
    else:
        cur=cur.get(p) if isinstance(cur,dict) else None
    if cur is None:
        print('MISSING'); sys.exit(0)
print(cur)
" "$1"; }

eq "$(info | jinfo enabled)" "False" "CHF disabled by default"
eq "$(info | jinfo started)" "False" "CHF listener is not started"
eq "$(info | jinfo port)" "0" "CHF listener advertises no port"
eq "$(info | jinfo nfProfile)" "MISSING" "No CHF NF profile is advertised"
eq "$(info | jinfo nrfRegistrationState)" "DISABLED" "NRF registration disabled"

if [ -f "$WORK/ocs.yaml" ] && grep -q '^  chf:' "$WORK/ocs.yaml"; then
    fail "Generated configuration accidentally enables CHF"
else
    pass "Generated configuration has no CHF section"
fi

if [ -f "$WORK/ocsd.out" ] && grep -q '\[ocs-chf\] enabled' "$WORK/ocsd.out"; then
    fail "Disabled daemon logged an enabled CHF listener"
else
    pass "Disabled daemon logged no CHF listener"
fi

eq "$(curl -sS -m 5 "$BASE/ocs-info" | python3 -c "
import json,sys
print(json.load(sys.stdin)['ocs_info']['status'])")" "ok" \
   "Existing administrative endpoint unaffected"

echo
echo "chf-disabled: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ] || exit 1
exit 0