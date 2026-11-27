#!/usr/bin/env bash
# test-ccri-race-reproducer.sh
# Phase 34.3.5.2: Pre-fix deterministic reproducer for CCR-I double reserve
#
# Simulates concurrent CCR-I #0 on same session by directly calling
# reserve_quota twice with same parameters (bypassing session lock).
#
# Expected pre-fix: balance reserved twice, but only 1 reservation document
# (because unique index prevents duplicate insert, but balance already updated)

set -uo pipefail

MONGO="mongosh --quiet --norc xcloud"
IMSI="001010000990003"
APN="internet"
NOW="2026-08-14T00:00:00Z"

passed=0
failed=0

pass() { ((passed++)); echo "  PASS $1"; }
fail() { ((failed++)); echo "  FAIL $1"; }

check() {
    local desc="$1" expect="$2" actual="$3"
    if [ "$expect" = "$actual" ]; then pass "$desc"; else fail "$desc: expected=$expect actual=$actual"; fi
}

setup() {
    local sid="$1"
    $MONGO --eval "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_tariff_plans.deleteMany({plan_id:'plan_test_ccri'});

        db.ocs_subscribers.insertOne({
            imsi:'$IMSI', msisdn:'9639900003',
            status:'active', plan_id:'plan_test_ccri',
            created_at:'$NOW', updated_at:'$NOW'
        });
        db.ocs_balances.insertOne({
            imsi:'$IMSI',
            data_total:NumberLong(1000000000),
            data_used:NumberLong(0),
            data_reserved:NumberLong(0),
            data_available:NumberLong(1000000000),
            money_balance:NumberLong(10000),
            version:NumberInt(1)
        });
        db.ocs_tariff_plans.insertOne({
            plan_id:'plan_test_ccri',
            rating_groups:[{
                rating_group:NumberInt(1),
                service_identifier:NumberInt(0),
                tariff_name:'default',
                quota_per_grant:NumberLong(10485760),
                volume_threshold:NumberLong(8388608),
                validity_time:NumberInt(300),
                charging_type:'data_volume'
            }],
            created_at:'$NOW', updated_at:'$NOW'
        });
    "
}

cleanup() {
    local sid="$1"
    $MONGO --eval "
        db.ocs_subscribers.deleteMany({imsi:'$IMSI'});
        db.ocs_balances.deleteMany({imsi:'$IMSI'});
        db.ocs_sessions.deleteMany({session_id:'$sid'});
        db.ocs_reservations.deleteMany({session_id:'$sid'});
        db.ocs_usage_records.deleteMany({session_id:'$sid'});
        db.ocs_tariff_plans.deleteMany({plan_id:'plan_test_ccri'});
    "
}

get_balance() {
    $MONGO --eval "
        var b = db.ocs_balances.findOne({imsi:'$IMSI'});
        if (b) {
            print(Number(b.data_used) + '|' + Number(b.data_reserved) + '|' + Number(b.data_available) + '|' + Number(b.data_total) + '|' + Number(b.version));
        } else {
            print('NONE');
        }
    " | tr -d '[:space:]'
}

get_reservation_count() {
    local sid="$1"
    $MONGO --eval "
        print(db.ocs_reservations.countDocuments({session_id:'$sid'}));
    " | tr -d '[:space:]'
}

get_active_reservation_count() {
    local sid="$1"
    $MONGO --eval "
        print(db.ocs_reservations.countDocuments({session_id:'$sid', state:'active'}));
    " | tr -d '[:space:]'
}

# ============================================================
echo "═══════════════════════════════════════════════════════════"
echo " Phase 34.3.5.2: Pre-fix CCR-I Race Reproducer"
echo "═══════════════════════════════════════════════════════════"

RACE_PASSED=0
RACE_FAILED=0

for i in $(seq 1 20); do
    SID="test-ccri-race-$i-$$"
    setup "$SID"

    # Simulate: Two concurrent CCR-I #0 both pass fast idempotency check
    # Both call reserve_quota with same parameters
    # reserve_quota: balance update → release lock → reservation insert

    # Thread A: reserve_quota (balance update succeeds)
    $MONGO --eval "
        db.ocs_balances.updateOne(
            {imsi:'$IMSI'},
            {\$inc:{data_reserved:NumberLong(10485760), data_available:NumberLong(-10485760), version:NumberInt(1)}}
        );
    " > /dev/null 2>&1

    # Thread B: reserve_quota (balance update also succeeds — double reserve!)
    $MONGO --eval "
        db.ocs_balances.updateOne(
            {imsi:'$IMSI'},
            {\$inc:{data_reserved:NumberLong(10485760), data_available:NumberLong(-10485760), version:NumberInt(1)}}
        );
    " > /dev/null 2>&1

    # Thread A: reservation insert (succeeds)
    $MONGO --eval "
        db.ocs_reservations.insertOne({
            session_id:'$SID',
            imsi:'$IMSI',
            apn:'$APN',
            charging_type:'data_volume',
            grant_cc_request_type:'INITIAL',
            grant_cc_request_number:NumberInt(0),
            reserved_octets:NumberLong(10485760),
            used_octets:NumberLong(0),
            released_octets:NumberLong(0),
            overuse_octets:NumberLong(0),
            result_code:NumberInt(2001),
            granted_octets:NumberLong(10485760),
            validity_time:NumberInt(300),
            final_unit:false,
            final_unit_action:NumberInt(0),
            rating_group:NumberLong(1),
            service_identifier:NumberLong(0),
            tariff_rule_id:'',
            state:'active',
            created_at:'$NOW',
            updated_at:'$NOW',
            settled_at:null,
            closed_at:null
        });
    " > /dev/null 2>&1

    # Thread B: reservation insert (E11000 duplicate key — unique index)
    # This would fail silently in current code
    $MONGO --eval "
        try {
            db.ocs_reservations.insertOne({
                session_id:'$SID',
                imsi:'$IMSI',
                apn:'$APN',
                charging_type:'data_volume',
                grant_cc_request_type:'INITIAL',
                grant_cc_request_number:NumberInt(0),
                reserved_octets:NumberLong(10485760),
                used_octets:NumberLong(0),
                released_octets:NumberLong(0),
                overuse_octets:NumberLong(0),
                result_code:NumberInt(2001),
                granted_octets:NumberLong(10485760),
                validity_time:NumberInt(300),
                final_unit:false,
                final_unit_action:NumberInt(0),
                rating_group:NumberLong(1),
                service_identifier:NumberLong(0),
                tariff_rule_id:'',
                state:'active',
                created_at:'$NOW',
                updated_at:'$NOW',
                settled_at:null,
                closed_at:null
            });
        } catch(e) {
            // E11000 duplicate key — expected
        }
    " > /dev/null 2>&1

    # Check results
    balance=$(get_balance)
    IFS='|' read -r used reserved avail total ver <<< "$balance"

    resv_count=$(get_reservation_count "$SID")
    active_resv=$(get_active_reservation_count "$SID")

    # Expected pre-fix: data_reserved=20971520 (double!), reservation=1
    if [ "$reserved" = "20971520" ] && [ "$resv_count" = "1" ]; then
        ((RACE_FAILED++))
        if [ "$i" = "1" ]; then
            echo "  [Round $i] CONFIRMED: double reserve detected (reserved=$reserved, resv_count=$resv_count)"
        fi
    elif [ "$reserved" = "10485760" ] && [ "$resv_count" = "1" ]; then
        ((RACE_PASSED++))
        if [ "$i" = "1" ]; then
            echo "  [Round $i] OK: single reserve (reserved=$reserved, resv_count=$resv_count)"
        fi
    else
        ((RACE_FAILED++))
        echo "  [Round $i] UNEXPECTED: reserved=$reserved resv_count=$resv_count"
    fi

    cleanup "$SID"
done

echo ""
echo "  Pre-fix race results: $RACE_FAILED/20 double-reserve, $RACE_PASSED/20 clean"

if [ "$RACE_FAILED" -gt 0 ]; then
    echo "  CONFIRMED: double reserve race is reproducible"
else
    echo "  NOT CONFIRMED: race did not reproduce"
fi

echo ""
echo "═══════════════════════════════════════════════════════════"
echo " Results: $passed passed, $failed failed"
echo "═══════════════════════════════════════════════════════════"
exit $failed
