#!/bin/bash
# test-tariff-selection.sh — deterministic tariff rule selection matrix.
#
# Drives the production matcher (ocs_db_select_tariff_rule) through the real
# MongoDB code path. Every case asserts the selected rule identity, not just a
# return code, and uses fixtures whose rules would charge differently.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
BUILD_DIR="$ROOT/build-isolated"
[ -x "$BUILD_DIR/src/ocs/ocs-recon-harness" ] || BUILD_DIR="$ROOT/build"
HARNESS="$BUILD_DIR/src/ocs/ocs-recon-harness"
URI="$OCS_TEST_MONGODB_URI"
PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; FAIL=$((FAIL + 1)); }
m() { mongosh "$URI" --quiet --eval "$1"; }

[ -x "$HARNESS" ] || { echo "ABORT: harness missing" >&2; exit 2; }

seed_rules() {
    m "
        db.ocs_tariff_plans.deleteMany({plan_id:'$1'});
        db.ocs_tariff_plans.insertOne({plan_id:'$1',
            quota_per_grant:NumberLong(1000), validity_time:NumberInt(300),
            rules: $2});
    " >/dev/null 2>&1
}

select_rule() {
    "$HARNESS" tariff-select "$1" "$2" "$3" "$4" 2>/dev/null \
        | grep '^DECISION' | head -1
}

field() {
    echo "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1
}

expect() { # desc plan apn rg si status rule [level] [priority]
    local desc="$1" plan="$2" apn="$3" rg="$4" si="$5" want_st="$6"
    set +u
    local want_rule="$7" want_level="$8" want_prio="$9"
    set -u
    local out st rule level prio
    out="$(select_rule "$plan" "$apn" "$rg" "$si")"
    st="$(field "$out" status)"
    rule="$(field "$out" rule)"
    level="$(field "$out" level)"
    prio="$(field "$out" priority)"
    if [ "$st" != "$want_st" ] || [ "$rule" != "$want_rule" ]; then
        fail "$desc (status=$st rule=$rule want $want_st/$want_rule)"
        return
    fi
    if [ -n "$want_level" ] && [ "$level" != "$want_level" ]; then
        fail "$desc (level=$level want $want_level)"
        return
    fi
    if [ -n "$want_prio" ] && [ "$prio" != "$want_prio" ]; then
        fail "$desc (priority=$prio want $want_prio)"
        return
    fi
    pass "$desc"
}

R1='[{rule_id:"r1",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(1000),validity_time:NumberInt(300),
      charging_type:"data_volume"}]'

echo ""
echo "== C1/C19: single eligible rule and legacy fixture =="
seed_rules plan_single "$R1"
expect "single rule matches exactly" plan_single internet 1001 1 0 r1 3 0

echo ""
echo "== C2/C3/C4: priority and array order =="
R_PRIO='[{rule_id:"low",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(100),charging_type:"data_volume",
      priority:NumberInt(1)},
     {rule_id:"high",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(500),charging_type:"data_volume",
      priority:NumberInt(9)}]'
seed_rules plan_prio "$R_PRIO"
expect "higher priority wins" plan_prio internet 1001 1 0 high 3 9

R_PRIO_REV='[{rule_id:"high",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(500),charging_type:"data_volume",
      priority:NumberInt(9)},
     {rule_id:"low",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(100),charging_type:"data_volume",
      priority:NumberInt(1)}]'
seed_rules plan_prio_rev "$R_PRIO_REV"
expect "reversing the array does not change the winner" plan_prio_rev internet 1001 1 0 high 3 9

R3='[{rule_id:"r3",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(300),charging_type:"data_volume",
      priority:NumberInt(2)},
     {rule_id:"r1",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(100),charging_type:"data_volume",
      priority:NumberInt(2)},
     {rule_id:"r2",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(200),charging_type:"data_volume",
      priority:NumberInt(2)}]'
seed_rules plan_perm_a "$R3"
expect "conflicting equal-priority rules are ambiguous" plan_perm_a internet 1001 1 2 - "" ""
seed_rules plan_perm_b '[{rule_id:"r1",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(100),charging_type:"data_volume",priority:NumberInt(2)},{rule_id:"r2",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(200),charging_type:"data_volume",priority:NumberInt(2)},{rule_id:"r3",apn:"internet",rating_group:NumberInt(1001),service_identifier:NumberInt(1),unit:"octets",quota_per_grant:NumberLong(300),charging_type:"data_volume",priority:NumberInt(2)}]'
expect "ambiguity is order independent" plan_perm_b internet 1001 1 2 - "" ""

echo ""
echo "== C5: specificity outranks priority =="
R_SPEC='[{rule_id:"generic",apn:"internet",rating_group:NumberInt(0),
      service_identifier:NumberInt(0),unit:"octets",
      quota_per_grant:NumberLong(5000),charging_type:"data_volume",
      priority:NumberInt(99)},
     {rule_id:"exact",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(100),charging_type:"data_volume",
      priority:NumberInt(0)}]'
seed_rules plan_spec "$R_SPEC"
expect "exact rule beats a higher-priority generic rule" plan_spec internet 1001 1 0 exact 3 0

echo ""
echo "== C6: equivalent duplicates resolve by identity =="
R_EQ='[{rule_id:"beta",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(1000),charging_type:"data_volume"},
     {rule_id:"alpha",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(1000),charging_type:"data_volume"}]'
seed_rules plan_eq "$R_EQ"
expect "equivalent duplicates choose the smallest id" plan_eq internet 1001 1 0 alpha 3 0

echo ""
echo "== C8/C9: explicit mismatches never match =="
seed_rules plan_rg_mismatch '[{rule_id:"other_rg",apn:"internet",
      rating_group:NumberInt(2002),service_identifier:NumberInt(1),
      unit:"octets",quota_per_grant:NumberLong(100),
      charging_type:"data_volume"}]'
expect "explicit Rating-Group mismatch is not eligible" plan_rg_mismatch \
    internet 1001 1 1 - "" ""
seed_rules plan_si_mismatch '[{rule_id:"other_si",apn:"internet",
      rating_group:NumberInt(1001),service_identifier:NumberInt(2),
      unit:"octets",quota_per_grant:NumberLong(100),
      charging_type:"data_volume"}]'
expect "explicit Service-Identifier mismatch is not eligible" plan_si_mismatch \
    internet 1001 1 1 - "" ""
expect "a different explicit SI is not a generic fallback" plan_si_mismatch \
    internet 1001 0 1 - "" ""
expect "a different explicit RG is not a fallback when RG is absent" \
    plan_rg_mismatch internet 0 0 1 - "" ""

echo ""
echo "== C10/C11/C12: generic fallbacks and absent identifiers =="
R_GEN='[{rule_id:"rg_only",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(0),unit:"octets",
      quota_per_grant:NumberLong(700),charging_type:"data_volume"},
     {rule_id:"generic",apn:"internet",rating_group:NumberInt(0),
      service_identifier:NumberInt(0),unit:"octets",
      quota_per_grant:NumberLong(900),charging_type:"data_volume"}]'
seed_rules plan_gen "$R_GEN"
expect "generic Service-Identifier is a fallback" plan_gen internet 1001 5 0 rg_only 2 0
expect "generic Rating-Group is the last fallback" plan_gen internet 3003 7 0 generic 0 0
expect "absent Rating-Group selects only the generic rule" plan_gen internet 0 0 0 generic 0 0
seed_rules plan_si_only '[{rule_id:"si_only",apn:"internet",
      rating_group:NumberInt(0),service_identifier:NumberInt(2),
      unit:"octets",quota_per_grant:NumberLong(50),
      charging_type:"data_volume"}]'
expect "absent Service-Identifier does not use a specific SI rule" \
    plan_si_only internet 0 0 1 - "" ""

echo ""
echo "== C13: explicit zero vs absent =="
seed_rules plan_zero '[{rule_id:"zero",apn:"internet",
      rating_group:NumberInt(0),service_identifier:NumberInt(0),
      unit:"octets",quota_per_grant:NumberLong(10),
      charging_type:"data_volume"}]'
expect "zero identifiers match a zero request" plan_zero internet 0 0 0 zero 0 0

echo ""
echo "== C14: no eligible rule =="
seed_rules plan_none '[{rule_id:"cmnet",apn:"cmnet",
      rating_group:NumberInt(1001),service_identifier:NumberInt(1),
      unit:"octets",quota_per_grant:NumberLong(10),
      charging_type:"data_volume"}]'
expect "different APN is not eligible" plan_none internet 1001 1 1 - "" ""
out="$(select_rule plan_missing internet 1001 1)"
[ "$(field "$out" status)" = "1" ] && pass "missing plan reports NO_MATCH" \
                                  || fail "missing plan status=$(field "$out" status)"

echo ""
echo "== C15/C16: invalid priority and identity =="
seed_rules plan_badprio '[{rule_id:"bad",apn:"internet",
      rating_group:NumberInt(1001),service_identifier:NumberInt(1),
      unit:"octets",quota_per_grant:NumberLong(10),
      charging_type:"data_volume",priority:"high"}]'
out="$(select_rule plan_badprio internet 1001 1)"
st="$(field "$out" status)"; flags="$(field "$out" flags)"
[ "$st" = "0" ] && [ "$((flags & 4))" = "4" ] \
    && pass "invalid priority falls back to zero and is flagged" \
    || fail "invalid priority status=$st flags=$flags"
seed_rules plan_dup '[{rule_id:"dup",apn:"internet",
      rating_group:NumberInt(1001),service_identifier:NumberInt(1),
      unit:"octets",quota_per_grant:NumberLong(10),
      charging_type:"data_volume"},
     {rule_id:"dup",apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(10),charging_type:"data_volume"}]'
out="$(select_rule plan_dup internet 1001 1)"
flags="$(field "$out" flags)"
[ "$((flags & 2))" = "2" ] && pass "duplicate rule id is flagged" \
                          || fail "duplicate rule id flags=$flags"
seed_rules plan_noid '[{apn:"internet",rating_group:NumberInt(1001),
      service_identifier:NumberInt(1),unit:"octets",
      quota_per_grant:NumberLong(10),charging_type:"data_volume"}]'
out="$(select_rule plan_noid internet 1001 1)"
flags="$(field "$out" flags)"
[ "$((flags & 1))" = "1" ] && pass "missing rule id is flagged" \
                          || fail "missing rule id flags=$flags"

echo ""
echo "== C17/C18: dimension and large quota =="
seed_rules plan_voice '[{rule_id:"voice",apn:"ims",
      rating_group:NumberInt(1001),service_identifier:NumberInt(1),
      unit:"seconds",quota_per_grant:NumberLong(60),
      charging_type:"voice_time"}]'
out="$(select_rule plan_voice ims 1001 1)"
[ "$(field "$out" charging_type)" = "voice_time" ] \
    && pass "selection exposes the rule charging dimension" \
    || fail "charging_type=$(field "$out" charging_type)"
BIG=4611686018427387904
seed_rules plan_big "[{rule_id:\"big\",apn:\"internet\",
      rating_group:NumberInt(1001),service_identifier:NumberInt(1),
      unit:\"octets\",quota_per_grant:NumberLong($BIG),
      charging_type:\"data_volume\"}]"
out="$(select_rule plan_big internet 1001 1)"
[ "$(field "$out" quota)" = "$BIG" ] \
    && pass "large quota survives selection exactly" \
    || fail "quota=$(field "$out" quota)"

echo ""
echo "== C20: repeated selection is stable =="
a="$(select_rule plan_prio internet 1001 1)"
b="$(select_rule plan_prio internet 1001 1)"
[ "$a" = "$b" ] && pass "repeated selection is identical" \
                || fail "selection changed between calls"

echo ""
echo "tariff selection: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
