#!/bin/bash
# test-gy-renew-replay-guard.sh — DB-layer guards for releasing the exact
# renewal admission after a durable protocol-5 source settlement.
#
# Seeds synthetic durable source/target/outcome/receipt documents and calls the
# real production renewal function through ocs-recon-harness. It proves that
# only matching, fully durable evidence releases the exact admission token,
# while mismatched or staged-incomplete evidence leaves every token and ledger
# record untouched. Real daemon crash/replay coverage lives in
# test-gy-after-archive-recovery.sh / test-daemon-crash-recovery.sh.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
if [ -z "${OCS_TEST_ISOLATION_MANIFEST:-}" ]; then
    exec env OCS_TEST_GUARD_OUTER=1 \
        "$HERE/run-recon-isolated.sh" "$0" "$@"
fi

. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

ROOT="$(cd "$HERE/../../.." && pwd)"
HARNESS="${OCS_RECON_HARNESS:-$ROOT/build-isolated/src/ocs/ocs-recon-harness}"
URI="$OCS_TEST_MONGODB_URI"
WORK="${OCS_TEST_WORKDIR:-/tmp}"
IMSI="999000000005210"
SID="renew-replay-guard;1"
SID_B="renew-replay-guard-b;1"
APN="internet"
RG=1001
SI=1
SERVICE_KEY="apn:696e7465726e6574|rg:1001|si:1"
OP="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
FP="bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
SRC="111111111111111111111111"
TGT="222222222222222222222222"
REQID="renew-replay-guard-outcome"

PASS=0
FAIL=0
pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() {
    echo "FAIL  $1"
    FAIL=$((FAIL + 1))
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        printf '::error title=renew-replay-guard::%s\n' "$(printf '%s' "$1" | tr '\n' ' ')"
    fi
}
eq() { [ "$1" = "$2" ] && pass "$3" || fail "$3 (expected $2, got $1)"; }
m() { mongosh "$URI" --quiet --eval "$1" | tr -d '\r'; }

[ -x "$HARNESS" ] || { echo "ABORT: harness missing: $HARNESS" >&2; exit 2; }

admit_id() { # session service_key op fp
    python3 - "$1" "$2" "$3" "$4" <<'PY'
import hashlib,sys
s,h,o,f=sys.argv[1:5]
print(hashlib.sha256(("gy.renew-admit|%s|%s|%s|%s"%(s,h,o,f)).encode()).hexdigest()[:24])
PY
}
OWN_ADMIT="$(admit_id "$SID" "$SERVICE_KEY" "$OP" "$FP")"
OTHER_ADMIT="aaaaaaaaaaaaaaaaaaaaaaab"
B_ADMIT="bbbbbbbbbbbbbbbbbbbbbbbb"

seed_fixture() { # mode
    local mode="$1"
    m "
    db.ocs_balances.deleteMany({imsi:'$IMSI'});
    db.ocs_sessions.deleteMany({imsi:'$IMSI'});
    db.ocs_reservations.deleteMany({imsi:'$IMSI'});
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_allocations.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_request_outcomes.deleteMany({imsi:'$IMSI'});
    db.ocs_gy_operation_archive.deleteMany({imsi:'$IMSI'});

    var now='2026-12-23T08:00:00Z';
    var admissions={};
    admissions['$OWN_ADMIT']={at:NumberLong(1766476800), instance:'old-instance'};
    var ad_count=1;
    if ('$mode' === 'valid-isolation') {
        admissions['$OTHER_ADMIT']={at:NumberLong(1766476800), instance:'other-instance'};
        ad_count=2;
    }
    db.ocs_sessions.insertOne({session_id:'$SID', imsi:'$IMSI', apn:'$APN',
        state:'active', interface_type:'gy', admission_count:ad_count,
        admissions:admissions, created_at:now, updated_at:now});
    if ('$mode' === 'valid-isolation') {
        var b={};
        b['$B_ADMIT']={at:NumberLong(1766476800), instance:'other-session'};
        db.ocs_sessions.insertOne({session_id:'$SID_B', imsi:'$IMSI', apn:'internet',
            state:'active', interface_type:'gy', admission_count:1,
            admissions:b, created_at:now, updated_at:now});
    }

    var fence={};
    fence['$SRC']=NumberLong(1);
    db.ocs_balances.insertOne({imsi:'$IMSI',
        data_total:NumberLong(10000), data_used:NumberLong(400),
        data_reserved:NumberLong(('$mode' === 'bad-balance') ? 0 : 1000),
        data_available:NumberLong(('$mode' === 'bad-balance') ? 9600 : 8600),
        version:NumberLong(1), mutation_seq:NumberLong(1),
        gy_fence:fence, gy_receipts:{}, settle_tokens:[],
        created_at:now, updated_at:now});

    db.ocs_reservations.insertOne({_id:ObjectId('$SRC'),
        session_id:'$SID', imsi:'$IMSI', apn:'$APN',
        service_key:'$SERVICE_KEY', charging_type:'data_volume',
        grant_cc_request_type:'INITIAL', grant_cc_request_number:NumberInt(0),
        reserved_octets:NumberLong(1000), used_octets:NumberLong(400),
        released_octets:NumberLong(0), overuse_octets:NumberLong(0),
        granted_octets:NumberLong(1000), result_code:NumberInt(2001),
        validity_time:NumberInt(300), final_unit:false, final_unit_action:NumberInt(0),
        rating_group:NumberLong(1001), service_identifier:NumberLong(1),
        rating_group_present:true, service_identifier_present:true,
        tariff_rule_id:'r1', state:'settled',
        settle_state:('$mode' === 'source-staged') ? 'applied' : 'settled',
        settle_protocol:NumberInt(5),
        settle_operation_id:'$OP', settle_usage_fingerprint:'$FP',
        settle_used:NumberLong(400), settle_debit:NumberLong(400),
        settle_reserved:NumberLong(1000), settle_released:NumberLong(-400),
        settle_overuse:NumberLong(0), settle_fence:NumberLong(1),
        renew_granted_octets:NumberLong(1000),
        renew_carried_octets:NumberLong(600),
        renew_target_reserved_octets:NumberLong(1000),
        renew_target_reservation_id:'$TGT',
        created_at:now, updated_at:now, settled_at:now});

    if ('$mode' !== 'missing-target') {
        db.ocs_reservations.insertOne({_id:ObjectId('$TGT'),
            session_id:'$SID', imsi:'$IMSI', apn:'$APN',
            service_key:('$mode' === 'target-service-mismatch') ?
                'apn:696e7465726e6574|rg:1002|si:1' : '$SERVICE_KEY',
            charging_type:'data_volume',
            grant_cc_request_type:'UPDATE', grant_cc_request_number:NumberInt(1),
            reserved_octets:NumberLong(1000), granted_octets:NumberLong(1000),
            carried_octets:NumberLong(600), used_octets:NumberLong(0),
            released_octets:NumberLong(0), overuse_octets:NumberLong(0),
            result_code:NumberInt(2001), validity_time:NumberInt(300),
            final_unit:false, final_unit_action:NumberInt(0),
            rating_group:NumberLong(1001), service_identifier:NumberLong(1),
            rating_group_present:true, service_identifier_present:true,
            tariff_rule_id:'r1', state:'active',
            renew_source_reservation_id:'$SRC',
            renew_operation_id:('$mode' === 'target-op-mismatch') ?
                'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc' : '$OP',
            renew_usage_fingerprint:'$FP',
            renew_source_used_octets:NumberLong(400),
            renew_source_reserved_octets:NumberLong(1000),
            created_at:now, updated_at:now});
    }

    if ('$mode' !== 'missing-outcome') {
        db.ocs_gy_request_outcomes.insertOne({_id:'$REQID', fingerprint:'req-fp',
            session_id:'$SID', imsi:'$IMSI', apn:'$APN',
            cc_request_type:NumberInt(2), cc_request_number:NumberInt(1),
            cca_result:NumberInt(('$mode' === 'outcome-failed') ? 5012 : 0),
            state:NumberInt(('$mode' === 'outcome-failed') ? 2 : 0),
            created_at:now, updated_at:now,
            groups:[{service_key:'$SERVICE_KEY', rating_group:NumberInt(1001),
                service_identifier:NumberInt(1), rg_present:true, si_present:true,
                mutation_id:('$mode' === 'outcome-group-mismatch') ?
                    'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd' : '$OP',
                usage_fingerprint:'$FP', service_state:NumberInt(0),
                used_octets:NumberLong(400), requested_octets:NumberLong(0)}]});
    }

    if ('$mode' === 'valid-receipt' || '$mode' === 'bad-receipt') {
        var rp={};
        rp['$SRC']={token:'$SRC',
            protocol:NumberInt(('$mode' === 'bad-receipt') ? 3 : 5),
            operation_id:('$mode' === 'bad-receipt') ?
                'eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee' : '$OP',
            usage_fingerprint:'$FP', renew_target:'$TGT',
            renew_reserved:NumberLong(1000), renew_granted:NumberLong(1000),
            renew_carried:NumberLong(600), fence:NumberLong(1),
            debit:NumberLong(400), reserved:NumberLong(1000),
            released:NumberLong(-400), used:NumberLong(400)};
        db.ocs_balances.updateOne({imsi:'$IMSI'},
            {\$set:{gy_receipts:rp, settle_tokens:['$SRC']}});
    }
    " >/dev/null 2>&1
}

snapshot() {
    m "
    var b=db.ocs_balances.findOne({imsi:'$IMSI'});
    var s=db.ocs_sessions.findOne({session_id:'$SID'});
    var sb=db.ocs_sessions.findOne({session_id:'$SID_B'});
    var fence=b.gy_fence?Object.keys(b.gy_fence).length:0;
    var receipts=b.gy_receipts?Object.keys(b.gy_receipts).length:0;
    var toks=b.settle_tokens?b.settle_tokens.length:0;
    var arch=db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'});
    var usage=db.ocs_usage_records.countDocuments({imsi:'$IMSI'});
    var res=db.ocs_reservations.countDocuments({imsi:'$IMSI'});
    var tgt=db.ocs_reservations.findOne({_id:ObjectId('$TGT')});
    print('bal='+b.data_used+'/'+b.data_reserved+'/'+b.data_available+'/'+b.data_total+
        ' fence='+fence+' receipts='+receipts+' settle_tokens='+toks+
        ' archive='+arch+' usage='+usage+' resv='+res+
        ' target='+(tgt?tgt.state:'missing')+
        ' sidA='+s.state+'/'+(s.admission_count||0)+'/'+(s.admissions?Object.keys(s.admissions).length:0)+
        ' sidB='+(sb?sb.state+'/'+(sb.admission_count||0)+'/'+(sb.admissions?Object.keys(sb.admissions).length:0):'missing'));
    "
}

run_case() { # name mode expected_rc
    local name="$1" mode="$2" expect="$3"
    seed_fixture "$mode"
    local before after rc_line rc
    before="$(snapshot)"
    rc_line="$("$HARNESS" renew-replay-release "$IMSI" "$SID" "$APN" "$RG" "$SI" 400 "$OP" "$FP" 2>&1 | grep '^REPLAY ' | tail -1)"
    rc="$(printf '%s\n' "$rc_line" | sed -n 's/^REPLAY rc=\([0-9-]*\).*/\1/p')"
    after="$(snapshot)"
    echo "  case $name: rc=$rc $rc_line"
    eq "$rc" "$expect" "$name: renewal replay return code"
    if [ "$expect" = "0" ]; then
        if [ "$mode" = "valid-isolation" ]; then
            eq "$after" "bal=400/1000/8600/10000 fence=0 receipts=0 settle_tokens=0 archive=1 usage=0 resv=2 target=active sidA=active/1/1 sidB=active/1/1" \
                "$name: only this operation token released, other service/session tokens remain"
            eq "$(m "print(Object.keys(db.ocs_sessions.findOne({session_id:'$SID'}).admissions).join(','))")" \
                "$OTHER_ADMIT" "$name: exact remaining service token identity"
            eq "$(m "print(Object.keys(db.ocs_sessions.findOne({session_id:'$SID_B'}).admissions).join(','))")" \
                "$B_ADMIT" "$name: other session token identity untouched"
        else
            eq "$after" "bal=400/1000/8600/10000 fence=0 receipts=0 settle_tokens=0 archive=1 usage=0 resv=2 target=active sidA=active/0/0 sidB=missing" \
                "$name: exact admission released, receipt/fence cleaned, ledger unchanged"
        fi
    else
        eq "$after" "$before" "$name: mismatched/incomplete evidence changed nothing"
        eq "$(m "var s=db.ocs_sessions.findOne({session_id:'$SID'}); print((s.admissions||{})['$OWN_ADMIT']?1:0)")" \
            "1" "$name: operation admission token retained"
        eq "$(m "print(db.ocs_gy_operation_archive.countDocuments({imsi:'$IMSI'}))")" \
            "0" "$name: no archive/retirement fabricated"
    fi
}

echo ""
echo "== G05 DB-layer renewal replay admission guard =="

run_case "valid-own" "valid" "0"
run_case "valid-with-receipt" "valid-receipt" "0"
run_case "valid-token-isolation" "valid-isolation" "0"

# Negative guard matrix: every case keeps the exact token and durable state.
run_case "source-staged-incomplete" "source-staged" "9"
run_case "target-missing" "missing-target" "9"
run_case "target-version-mismatch" "target-op-mismatch" "9"
run_case "target-service-mismatch" "target-service-mismatch" "9"
run_case "outcome-missing" "missing-outcome" "9"
run_case "outcome-incomplete-state" "outcome-failed" "9"
run_case "outcome-group-mismatch" "outcome-group-mismatch" "9"
run_case "receipt-mismatch" "bad-receipt" "9"
run_case "balance-inconsistent" "bad-balance" "9"

echo ""
echo "renew-replay-guard: passed=$PASS failed=$FAIL"
[ "$FAIL" = "0" ] || exit 1
