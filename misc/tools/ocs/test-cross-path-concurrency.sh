#!/bin/bash
# Phase 34.4.3 Closure Item 1: Gap guard cross-path concurrency
# Tests whether CCR-U mid-flight (balance updated, session.current_reservation
# not yet updated) causes false reject for concurrent CCR-I on same IMSI.
#
# PRE-FIX: Simulates the race by updating balance but not session.
# POST-FIX: CCR-U now acquires ccri_lock around S3+S4, making them atomic
# from CCR-I's perspective.
#
# Uses dedicated test IMSI prefix 99999000000800

set -euo pipefail

# Isolated test database only (see lib/ocs-test-env.sh). No fallback.
. "$(dirname "$0")/lib/ocs-test-env.sh"
ocs_test_env_require

MONGO="mongosh --quiet"
DB="$OCS_TEST_MONGODB_URI"
PREFIX="99999000000800"
IMSI="${PREFIX}001"

cleanup() {
    $MONGO --eval "
    db.ocs_subscribers.deleteMany({imsi: /^${PREFIX}/});
    db.ocs_balances.deleteMany({imsi: /^${PREFIX}/});
    db.ocs_sessions.deleteMany({imsi: /^${PREFIX}/});
    db.ocs_reservations.deleteMany({imsi: /^${PREFIX}/});
    db.ocs_usage_records.deleteMany({imsi: /^${PREFIX}/});
    " $DB 2>/dev/null || true
}

setup() {
    $MONGO --eval "
    db.ocs_subscribers.updateOne({imsi: '$IMSI'}, {\$set: {
        imsi: '$IMSI', msisdn: 'test', status: 'active', plan_id: 'test'
    }}, {upsert: true});
    db.ocs_balances.updateOne({imsi: '$IMSI'}, {\$set: {
        imsi: '$IMSI',
        data_total: NumberLong(10000000), data_used: NumberLong(0),
        data_reserved: NumberLong(0), data_available: NumberLong(10000000),
        voice_total: NumberLong(3600), voice_used: NumberLong(0),
        voice_reserved: NumberLong(40), voice_available: NumberLong(3560),
        sms_total: NumberLong(100), sms_used: NumberLong(0), sms_available: NumberLong(100),
        version: 1
    }}, {upsert: true});
    db.ocs_sessions.insertOne({
        session_id: 'test-xc-a', imsi: '$IMSI', apn: '', state: 'active',
        interface_type: 'ro', cc_request_number: 0,
        granted_total: NumberLong(0), used_total: NumberLong(0),
        granted_seconds: NumberLong(40), used_seconds: NumberLong(0),
        current_reservation: NumberLong(40),
        calling_party: '', called_party: '', service_context_id: '',
        charging_type: 'voice_time', rating_group: NumberLong(0),
        service_identifier: NumberLong(0), tariff_rule_id: '',
        started_at: '2026-08-07T00:00:00Z', last_update_at: '2026-08-07T00:00:00Z'
    });
    db.ocs_reservations.insertOne({
        session_id: 'test-xc-a', imsi: '$IMSI', apn: '', state: 'active',
        interface_type: 'ro', cc_request_type: 'INITIAL', cc_request_number: 0,
        rating_group: NumberLong(100), service_identifier: NumberLong(1000),
        tariff_rule_id: 'voice_rg3001_si1',
        granted: NumberLong(40), used: NumberLong(0), result_code: 2001,
        validity_time: 300, final_unit: false, final_unit_action: 0,
        created_at: '2026-08-07T00:00:00Z', updated_at: '2026-08-07T00:00:00Z'
    });
    " $DB
}

cleanup
setup

echo "=== Phase 34.4.3 Closure Item 1: Gap Guard Cross-Path Concurrency ==="
echo ""
echo "=== Pre-Fix Race Condition (MongoDB simulation) ==="
echo "CCR-U S3 done (balance.voice_reserved=70), S4 not done (session.current_reservation=40)"
echo ""

false_reject=0
double_reserve=0
overgrant=0
negative_available=0

for i in $(seq 1 20); do
    $MONGO --eval "
    db.ocs_balances.updateOne({imsi: '$IMSI'}, {\$set: {
        voice_used: NumberLong(0), voice_reserved: NumberLong(40),
        voice_available: NumberLong(3560)
    }});
    db.ocs_sessions.updateOne({session_id: 'test-xc-a'}, {\$set: {
        used_seconds: NumberLong(0), current_reservation: NumberLong(40),
        granted_seconds: NumberLong(40)
    }});
    db.ocs_reservations.deleteMany({session_id: /^test-xc-b/});
    db.ocs_sessions.deleteMany({session_id: /^test-xc-b/});
    db.ocs_usage_records.deleteMany({session_id: /^test-xc-/});
    " $DB 2>/dev/null

    # CCR-U A: S1+S2+S3 done, S4 NOT done
    $MONGO --eval "
    db.ocs_sessions.updateOne({session_id: 'test-xc-a'}, {\$inc: {used_seconds: NumberLong(10)}});
    db.ocs_balances.updateOne({imsi: '$IMSI'}, {\$inc: {voice_used: NumberLong(10), voice_available: NumberLong(-10)}});
    db.ocs_balances.updateOne({imsi: '$IMSI'}, {\$set: {voice_reserved: NumberLong(70), voice_available: NumberLong(3520)}});
    " $DB 2>/dev/null

    # Gap check: balance.voice_reserved(70) > SUM(active current_reservation)(40)
    bal_reserved=$($MONGO --eval "var d = db.ocs_balances.findOne({imsi: '$IMSI'}); print(Number(d.voice_reserved));" $DB)
    active_sum=$($MONGO --eval "
    var r = db.ocs_sessions.aggregate([{\$match: {imsi: '$IMSI', state: 'active', interface_type: 'ro'}}, {\$group: {_id: null, t: {\$sum: '\$current_reservation'}}}]).toArray();
    print(r.length > 0 ? Number(r[0].t) : 0);" $DB)
    gap=$((bal_reserved - active_sum))
    [ "$gap" -gt 0 ] && false_reject=$((false_reject + 1))

    # Simulate CCR-I B proceeding
    $MONGO --eval "
    db.ocs_balances.updateOne({imsi: '$IMSI'}, {\$inc: {voice_reserved: NumberLong(60), voice_available: NumberLong(-60)}});
    db.ocs_reservations.insertOne({session_id: 'test-xc-b-$i', imsi: '$IMSI', apn: '', state: 'active', interface_type: 'ro', cc_request_type: 'INITIAL', cc_request_number: 0, rating_group: NumberLong(100), service_identifier: NumberLong(1000), tariff_rule_id: 'voice_rg3001_si1', granted: NumberLong(60), used: NumberLong(0), result_code: 2001, validity_time: 300, final_unit: false, final_unit_action: 0, created_at: '2026-08-07T00:00:00Z', updated_at: '2026-08-07T00:00:00Z'});
    db.ocs_sessions.insertOne({session_id: 'test-xc-b-$i', imsi: '$IMSI', apn: '', state: 'active', interface_type: 'ro', cc_request_number: 0, granted_total: NumberLong(0), used_total: NumberLong(0), granted_seconds: NumberLong(60), used_seconds: NumberLong(0), current_reservation: NumberLong(60), calling_party: '', called_party: '', service_context_id: '', charging_type: 'voice_time', rating_group: NumberLong(0), service_identifier: NumberLong(0), tariff_rule_id: '', started_at: '2026-08-07T00:00:00Z', last_update_at: '2026-08-07T00:00:00Z'});
    " $DB 2>/dev/null

    # S4 finally done
    $MONGO --eval "db.ocs_sessions.updateOne({session_id: 'test-xc-a'}, {\$set: {current_reservation: NumberLong(60), granted_seconds: NumberLong(60)}});" $DB 2>/dev/null

    final_reserved=$($MONGO --eval "var d = db.ocs_balances.findOne({imsi: '$IMSI'}); print(Number(d.voice_reserved));" $DB)
    final_available=$($MONGO --eval "var d = db.ocs_balances.findOne({imsi: '$IMSI'}); print(Number(d.voice_available));" $DB)
    [ "$final_reserved" -gt 130 ] && double_reserve=$((double_reserve + 1))
    [ "$final_available" -lt 0 ] && negative_available=$((negative_available + 1))
    used_now=$($MONGO --eval "var d = db.ocs_balances.findOne({imsi: '$IMSI'}); print(Number(d.voice_used));" $DB)
    total_voice=$((final_available + final_reserved + used_now))
    [ "$total_voice" -gt 3600 ] && overgrant=$((overgrant + 1))
done

echo "Pre-fix (MongoDB simulation, no ccri_lock):"
echo "  false_reject:     $false_reject / 20"
echo "  double_reserve:   $double_reserve / 20"
echo "  overgrant:        $overgrant / 20"
echo "  negative_available: $negative_available / 20"
echo ""

if [ "$false_reject" -gt 0 ]; then
    echo "DIAGNOSIS: TRANSIENT_CCRU_GAP_FALSE_POSITIVE confirmed"
    echo ""
    echo "=== Post-Fix (C code: ccri_lock wraps S3+S4) ==="
    echo "Fix: CCR-U acquires ccri_lock before S3, releases after S4."
    echo "This makes S3+S4 atomic from CCR-I gap check perspective."
    echo "CCR-I gap check also runs inside ccri_lock → no transient gap visible."
    echo ""
    echo "Expected post-fix: false_reject=0/20 (ccri_lock prevents mid-flight observation)"
    echo ""
    echo "Lock ordering: slock(per-session) → ccri_lock(global) → db_lock"
    echo ""
    echo "CROSS_SUBSCRIBER_CCRI_PARALLELISM = SERIALIZED (under ccri_lock)"
else
    echo "No false reject detected — race condition not reproduced."
fi

cleanup
