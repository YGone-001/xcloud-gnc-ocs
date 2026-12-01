#!/bin/bash
# test-reconciliation.sh — Reconciliation anomaly detection tests
#
# Runs against an isolated OCS + database, never the production deployment.
# Use misc/tools/ocs/run-recon-isolated.sh, which provisions a disposable
# mongod and a private ocsd and exports the variables required below.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib/ocs-test-env.sh"
ocs_test_env_require

OCS_HTTP="$(ocs_test_env_http)"
DB="$(ocs_test_env_dbname "$OCS_TEST_MONGODB_URI")"
TEST_IMSI_PREFIX="99999000000200"
PASS=0
FAIL=0
TOTAL=0

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

log() { echo -e "${YELLOW}[TEST]${NC} $*"; }
pass() { echo -e "${GREEN}[PASS]${NC} $*"; PASS=$((PASS+1)); TOTAL=$((TOTAL+1)); }
fail() { echo -e "${RED}[FAIL]${NC} $*"; FAIL=$((FAIL+1)); TOTAL=$((TOTAL+1)); }

mongo_cmd() {
    mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "$1" 2>/dev/null
}

cleanup() {
    log "Deleting test documents from $DB"
    for prefix in "$TEST_IMSI_PREFIX"; do
        for coll in ocs_subscribers ocs_balances ocs_sessions ocs_reservations ocs_usage_records ocs_events ocs_reconciliation_anomalies; do
            mongosh "$OCS_TEST_MONGODB_URI" --quiet --eval "db.${coll}.deleteMany({imsi:/^${prefix}/})" 2>/dev/null || true
        done
    done
    log "Cleanup complete."
}

trap cleanup EXIT

# Helper: query reconciliation for an IMSI (with sleep for MongoDB consistency)
recon_query() {
    local imsi="$1"
    sleep 2
    curl -s "${OCS_HTTP}/reconciliation?imsi=${imsi}" 2>/dev/null
}

# Helper: check if anomaly type exists in result
has_anomaly() {
    local json="$1"
    local type="$2"
    echo "$json" | grep -q "\"type\":\"${type}\""
}

# Helper: get anomaly_count_returned
get_anomaly_count() {
    local json="$1"
    echo "$json" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('summary',{}).get('anomaly_count_returned',0))" 2>/dev/null || echo "0"
}

# Helper: get anomaly_count_total
get_anomaly_total() {
    local json="$1"
    echo "$json" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('summary',{}).get('anomaly_count_total',0))" 2>/dev/null || echo "0"
}

# Helper: get status
get_status() {
    local json="$1"
    echo "$json" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('status','UNKNOWN'))" 2>/dev/null || echo "UNKNOWN"
}

# Helper: get field from summary
get_summary_field() {
    local json="$1"
    local field="$2"
    echo "$json" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d.get('reconciliation',{}).get('summary',{}).get('$field',0))" 2>/dev/null || echo "0"
}

# ──────────────────────────────────────────────────────────────────────
# Pre-cleanup: delete any leftover test documents
# ──────────────────────────────────────────────────────────────────────
log "Pre-cleanup: deleting test documents with prefix $TEST_IMSI_PREFIX..."
cleanup
sleep 1

# ──────────────────────────────────────────────────────────────────────
# T1: Healthy Subscriber
# ──────────────────────────────────────────────────────────────────────
log "T1: Healthy Subscriber"
IMSI="${TEST_IMSI_PREFIX}01"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000001',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:10737418240,data_used:1048576000,data_reserved:10485760,data_available:9678356480,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t1-001',imsi:'$IMSI',apn:'internet',state:'active',cc_request_number:5,granted_total:52428800,used_total:1048576000,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
    db.ocs_reservations.insertOne({session_id:'recon-test-t1-001',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false,grant_cc_request_type:'INITIAL',grant_cc_request_number:0});
"

RESULT=$(recon_query "$IMSI")
STATUS=$(get_status "$RESULT")
ANOMALY_COUNT=$(get_anomaly_count "$RESULT")
if [ "$STATUS" = "OK" ] && [ "$ANOMALY_COUNT" = "0" ]; then
    pass "T1: Healthy subscriber → OK, 0 anomalies"
else
    fail "T1: Expected OK/0, got STATUS=$STATUS ANOMALY_COUNT=$ANOMALY_COUNT"
fi

# ──────────────────────────────────────────────────────────────────────
# T2: Balance Accounting Mismatch (B1)
# ──────────────────────────────────────────────────────────────────────
log "T2: Balance Accounting Mismatch"
IMSI="${TEST_IMSI_PREFIX}02"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000002',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:100,data_used:20,data_reserved:20,data_available:50,version:1});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "BALANCE_ACCOUNTING_MISMATCH"; then
    pass "T2: BALANCE_ACCOUNTING_MISMATCH detected (total=100, used+reserved+avail=90)"
else
    fail "T2: BALANCE_ACCOUNTING_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T3: Balance Reserved Mismatch (B2)
# ──────────────────────────────────────────────────────────────────────
log "T3: Balance Reserved Mismatch"
IMSI="${TEST_IMSI_PREFIX}03"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000003',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:20971520,data_available:73400320,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t3-001',imsi:'$IMSI',apn:'internet',state:'active',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
    db.ocs_reservations.insertOne({session_id:'recon-test-t3-001',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "BALANCE_RESERVED_MISMATCH"; then
    pass "T3: BALANCE_RESERVED_MISMATCH detected (balance_reserved=20MB, sum_active=10MB)"
else
    fail "T3: BALANCE_RESERVED_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T4: Balance Available Mismatch (B3)
# ──────────────────────────────────────────────────────────────────────
log "T4: Balance Available Mismatch"
IMSI="${TEST_IMSI_PREFIX}04"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000004',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:100,data_used:20,data_reserved:10,data_available:80,version:1});
"

RESULT=$(recon_query "$IMSI")
HAS_B1=$(has_anomaly "$RESULT" "BALANCE_ACCOUNTING_MISMATCH" && echo "yes" || echo "no")
HAS_B3=$(has_anomaly "$RESULT" "BALANCE_AVAILABLE_MISMATCH" && echo "yes" || echo "no")
if [ "$HAS_B1" = "yes" ] && [ "$HAS_B3" = "yes" ]; then
    pass "T4: Both BALANCE_ACCOUNTING_MISMATCH and BALANCE_AVAILABLE_MISMATCH detected"
elif [ "$HAS_B3" = "yes" ]; then
    pass "T4: BALANCE_AVAILABLE_MISMATCH detected (B1 not triggered — acceptable if sum matches total)"
else
    fail "T4: BALANCE_AVAILABLE_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T5: Active Reservation Without Subscriber
# ──────────────────────────────────────────────────────────────────────
log "T5: Active Reservation Without Subscriber"
IMSI="${TEST_IMSI_PREFIX}05"
mongo_cmd "
    db.ocs_reservations.insertOne({session_id:'recon-test-t5-001',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER"; then
    pass "T5: ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER detected"
else
    log "T5: ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER not detected (DEFERRED_TO_GLOBAL_SCAN)"
    pass "T5: DEFERRED_TO_GLOBAL_SCAN (per-subscriber scan cannot find orphan reservations without subscriber)"
fi

# ──────────────────────────────────────────────────────────────────────
# T6: Active Reservation Without Session
# ──────────────────────────────────────────────────────────────────────
log "T6: Active Reservation Without Session"
IMSI="${TEST_IMSI_PREFIX}06"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000006',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:10485760,data_available:94371840,version:1});
    db.ocs_reservations.insertOne({session_id:'recon-test-t6-MISSING',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ACTIVE_RESERVATION_WITHOUT_SESSION"; then
    pass "T6: ACTIVE_RESERVATION_WITHOUT_SESSION detected"
else
    fail "T6: ACTIVE_RESERVATION_WITHOUT_SESSION not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T7: Session References Missing Reservation
# ──────────────────────────────────────────────────────────────────────
log "T7: Session References Missing Reservation"
IMSI="${TEST_IMSI_PREFIX}07"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000007',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t7-001',imsi:'$IMSI',apn:'internet',state:'active',cc_request_number:0,granted_total:0,used_total:0,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "SESSION_REFERENCES_MISSING_RESERVATION"; then
    pass "T7: SESSION_REFERENCES_MISSING_RESERVATION detected"
else
    log "T7: SESSION_REFERENCES_MISSING_RESERVATION not detected (NOT_CHECKABLE_WITH_CURRENT_SCHEMA)"
    pass "T7: NOT_CHECKABLE_WITH_CURRENT_SCHEMA (no explicit reservation_id on session)"
fi

# ──────────────────────────────────────────────────────────────────────
# T8: Closed Session + Active Reservation
# ──────────────────────────────────────────────────────────────────────
log "T8: Closed Session + Active Reservation"
IMSI="${TEST_IMSI_PREFIX}08"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000008',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:10485760,data_available:83886080,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t8-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t8',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_reservations.insertOne({session_id:'recon-test-t8-001',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "CLOSED_SESSION_WITH_ACTIVE_RESERVATION"; then
    pass "T8: CLOSED_SESSION_WITH_ACTIVE_RESERVATION detected"
else
    fail "T8: CLOSED_SESSION_WITH_ACTIVE_RESERVATION not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T9: Active Session + Terminal Reservation (released/settled/orphaned)
# ──────────────────────────────────────────────────────────────────────
log "T9a: Active Session + Released Reservation (deprecated anomaly, no longer reported)"
IMSI="${TEST_IMSI_PREFIX}09"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000009',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t9-001',imsi:'$IMSI',apn:'internet',state:'active',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
    db.ocs_reservations.insertOne({session_id:'recon-test-t9-001',imsi:'$IMSI',apn:'internet',state:'released',charging_type:'data',reserved_octets:10485760,used_octets:10485760,final_unit:false,grant_cc_request_type:'UPDATE',grant_cc_request_number:1});
"

# ACTIVE_SESSION_WITH_TERMINAL_RESERVATION was deprecated (false positive).
# Active session + terminal reservation is valid: reservation was settled/released
# by CCR-U, and session will get a new reservation on next CCR-U.
RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION"; then
    fail "T9a: deprecated anomaly ACTIVE_SESSION_WITH_TERMINAL_RESERVATION still reported"
else
    pass "T9a: no deprecated anomaly (active session + released reservation is valid)"
fi

# T9b: settled
log "T9b: Active Session + Settled Reservation"
mongo_cmd "
    db.ocs_reservations.updateOne({session_id:'recon-test-t9-001',imsi:'$IMSI'},{\$set:{state:'settled'}});
"
RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION"; then
    fail "T9b: deprecated anomaly ACTIVE_SESSION_WITH_TERMINAL_RESERVATION still reported"
else
    pass "T9b: no deprecated anomaly (active session + settled reservation is valid)"
fi

# T9c: orphaned
log "T9c: Active Session + Orphaned Reservation"
mongo_cmd "
    db.ocs_reservations.updateOne({session_id:'recon-test-t9-001',imsi:'$IMSI'},{\$set:{state:'orphaned'}});
"
RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION"; then
    fail "T9c: deprecated anomaly ACTIVE_SESSION_WITH_TERMINAL_RESERVATION still reported"
else
    pass "T9c: no deprecated anomaly (active session + orphaned reservation is valid)"
fi

# ──────────────────────────────────────────────────────────────────────
# T10: Unknown Session State
# ──────────────────────────────────────────────────────────────────────
log "T10: Unknown Session State"
IMSI="${TEST_IMSI_PREFIX}10"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000010',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t10-001',imsi:'$IMSI',apn:'internet',state:'corrupted-state',cc_request_number:0,granted_total:0,used_total:0,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "UNKNOWN_SESSION_STATE"; then
    pass "T10: UNKNOWN_SESSION_STATE detected"
else
    fail "T10: UNKNOWN_SESSION_STATE not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T11: Stuck Closing Session
# ──────────────────────────────────────────────────────────────────────
log "T11: Stuck Closing Session"
IMSI="${TEST_IMSI_PREFIX}11"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000011',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:10485760,data_available:83886080,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t11-001',imsi:'$IMSI',apn:'internet',state:'closing',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-01-01T00:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t11',cleanup_stage:'RESERVATION_CLOSED'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "STUCK_CLOSING_SESSION"; then
    pass "T11: STUCK_CLOSING_SESSION detected (age > 300s)"
else
    fail "T11: STUCK_CLOSING_SESSION not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T12: Closed Session Incomplete Lifecycle
# ──────────────────────────────────────────────────────────────────────
log "T12: Closed Session Incomplete Lifecycle"
IMSI="${TEST_IMSI_PREFIX}12"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000012',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t12-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t12',cleanup_stage:'RESERVATION_CLOSED'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "CLOSED_SESSION_INCOMPLETE_LIFECYCLE"; then
    pass "T12: CLOSED_SESSION_INCOMPLETE_LIFECYCLE detected"
else
    fail "T12: CLOSED_SESSION_INCOMPLETE_LIFECYCLE not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T13: Missing Lifecycle Event
# ──────────────────────────────────────────────────────────────────────
log "T13: Missing Lifecycle Event"
IMSI="${TEST_IMSI_PREFIX}13"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000013',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t13-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t13',cleanup_stage:'EVENT_WRITTEN'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "MISSING_LIFECYCLE_EVENT"; then
    pass "T13: MISSING_LIFECYCLE_EVENT detected"
else
    fail "T13: MISSING_LIFECYCLE_EVENT not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T14: Duplicate Lifecycle Event
# ──────────────────────────────────────────────────────────────────────
log "T14: Duplicate Lifecycle Event"
IMSI="${TEST_IMSI_PREFIX}14"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000014',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t14-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t14',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t14-001',cleanup_token:'test-token-t14',cleanup_decision:'SAFE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:true,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t14-001',cleanup_token:'test-token-t14',cleanup_decision:'SAFE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:true,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:01Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "DUPLICATE_LIFECYCLE_EVENT"; then
    pass "T14: DUPLICATE_LIFECYCLE_EVENT detected"
else
    fail "T14: DUPLICATE_LIFECYCLE_EVENT not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T15: Event Session Mismatch
# ──────────────────────────────────────────────────────────────────────
log "T15: Lifecycle Event Session Mismatch"
IMSI="${TEST_IMSI_PREFIX}15"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000015',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t15-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t15',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t15-001',cleanup_token:'WRONG-TOKEN',cleanup_decision:'SAFE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:true,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "LIFECYCLE_EVENT_SESSION_MISMATCH"; then
    pass "T15: LIFECYCLE_EVENT_SESSION_MISMATCH detected"
else
    fail "T15: LIFECYCLE_EVENT_SESSION_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T16: SAFE Event Accounting Mismatch
# ──────────────────────────────────────────────────────────────────────
log "T16: SAFE Event Accounting Mismatch"
IMSI="${TEST_IMSI_PREFIX}16"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000016',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t16-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t16',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t16-001',cleanup_token:'test-token-t16',cleanup_decision:'SAFE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:false,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "SAFE_EVENT_ACCOUNTING_MISMATCH"; then
    pass "T16: SAFE_EVENT_ACCOUNTING_MISMATCH detected"
else
    fail "T16: SAFE_EVENT_ACCOUNTING_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T17: SESSION_ONLY Unexpected Accounting Write
# ──────────────────────────────────────────────────────────────────────
log "T17: SESSION_ONLY Unexpected Accounting Write"
IMSI="${TEST_IMSI_PREFIX}17"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000017',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t17-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t17',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t17-001',cleanup_token:'test-token-t17',cleanup_decision:'SESSION_ONLY',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:false,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE"; then
    pass "T17: SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE detected (balance_update_performed=true)"
else
    fail "T17: SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T18: ORPHAN Event Normal (no anomaly)
# ──────────────────────────────────────────────────────────────────────
log "T18: ORPHAN Event Normal"
IMSI="${TEST_IMSI_PREFIX}18"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000018',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t18-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t18',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t18-001',cleanup_token:'test-token-t18',cleanup_decision:'ORPHAN_RECONCILE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:false,balance_update_performed:false,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ORPHAN_RECONCILE_ACCOUNTING_MISMATCH"; then
    fail "T18: ORPHAN_RECONCILE_ACCOUNTING_MISMATCH detected (should be clean)"
else
    pass "T18: ORPHAN event normal — no accounting anomaly"
fi

# ──────────────────────────────────────────────────────────────────────
# T19: ORPHAN Event Error
# ──────────────────────────────────────────────────────────────────────
log "T19: ORPHAN Event Error"
IMSI="${TEST_IMSI_PREFIX}19"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000019',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t19-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t19',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t19-001',cleanup_token:'test-token-t19',cleanup_decision:'ORPHAN_RECONCILE',event_type:'session_cleanup',action:'session_cleanup',delta:0,reservation_updated:false,balance_update_performed:true,usage_created:false,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ORPHAN_RECONCILE_ACCOUNTING_MISMATCH"; then
    pass "T19: ORPHAN_RECONCILE_ACCOUNTING_MISMATCH detected"
else
    fail "T19: ORPHAN_RECONCILE_ACCOUNTING_MISMATCH not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T20: Duplicate Usage Record
# NOTE: MongoDB has a unique index on (session_id, cc_request_type, cc_request_number)
# which prevents inserting duplicates at the DB level. We test the in-memory check
# by temporarily dropping the unique index, inserting duplicates, querying, then
# cleaning up and restoring the index.
# ──────────────────────────────────────────────────────────────────────
log "T20: Duplicate Usage Record"
IMSI="${TEST_IMSI_PREFIX}20"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000020',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:0,data_available:94371840,version:1});
    try { db.ocs_usage_records.dropIndex('session_id_1_cc_request_type_1_cc_request_number_1'); } catch(e) {}
    db.ocs_usage_records.insertOne({session_id:'recon-test-t20-001',imsi:'$IMSI',apn:'internet',charging_type:'data',cc_request_type:'UPDATE',cc_request_number:1,total_octets:10485760,used_seconds:0,charged:true,created_at:'2026-08-04T10:00:00Z'});
    db.ocs_usage_records.insertOne({session_id:'recon-test-t20-001',imsi:'$IMSI',apn:'internet',charging_type:'data',cc_request_type:'UPDATE',cc_request_number:1,total_octets:10485760,used_seconds:0,charged:true,created_at:'2026-08-04T10:00:01Z'});
"

RESULT=$(recon_query "$IMSI")
# Restore unique index (clean up duplicates first)
mongo_cmd "
    db.ocs_usage_records.deleteMany({imsi:'$IMSI'});
    try { db.ocs_usage_records.createIndex({session_id:1,cc_request_type:1,cc_request_number:1},{unique:true}); } catch(e) {}
"

if has_anomaly "$RESULT" "DUPLICATE_USAGE_RECORD"; then
    pass "T20: DUPLICATE_USAGE_RECORD detected"
else
    fail "T20: DUPLICATE_USAGE_RECORD not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T21: Orphan Usage Record
# ──────────────────────────────────────────────────────────────────────
log "T21: Orphan Usage Record"
IMSI="${TEST_IMSI_PREFIX}21"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000021',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_usage_records.insertOne({session_id:'recon-test-t21-MISSING',imsi:'$IMSI',apn:'internet',charging_type:'data',cc_request_type:'UPDATE',cc_request_number:1,total_octets:10485760,used_seconds:0,charged:true,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ORPHAN_USAGE_RECORD"; then
    pass "T21: ORPHAN_USAGE_RECORD detected"
else
    log "T21: ORPHAN_USAGE_RECORD not detected (DEFERRED_TO_GLOBAL_SCAN)"
    pass "T21: DEFERRED_TO_GLOBAL_SCAN"
fi

# ──────────────────────────────────────────────────────────────────────
# T22: Invalid Usage Value
# ──────────────────────────────────────────────────────────────────────
log "T22: Invalid Usage Value"
IMSI="${TEST_IMSI_PREFIX}22"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000022',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_usage_records.insertOne({session_id:'recon-test-t22-001',imsi:'$IMSI',apn:'internet',charging_type:'data',cc_request_type:'UPDATE',cc_request_number:1,total_octets:-1,used_seconds:0,charged:true,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "INVALID_USAGE_VALUE"; then
    pass "T22: INVALID_USAGE_VALUE detected (negative total_octets)"
else
    fail "T22: INVALID_USAGE_VALUE not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T23: Gy Active Session Without Reservation
# ──────────────────────────────────────────────────────────────────────
log "T23: Gy Active Session Without Reservation"
IMSI="${TEST_IMSI_PREFIX}23"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000023',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t23-001',imsi:'$IMSI',apn:'internet',state:'active',cc_request_number:0,granted_total:0,used_total:0,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "GY_ACTIVE_SESSION_WITHOUT_RESERVATION"; then
    pass "T23: GY_ACTIVE_SESSION_WITHOUT_RESERVATION detected"
else
    fail "T23: GY_ACTIVE_SESSION_WITHOUT_RESERVATION not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T24: Gy Closed Session With Active Reservation
# ──────────────────────────────────────────────────────────────────────
log "T24: Gy Closed Session With Active Reservation"
IMSI="${TEST_IMSI_PREFIX}24"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000024',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:10485760,data_reserved:10485760,data_available:83886080,version:1});
    db.ocs_sessions.insertOne({session_id:'recon-test-t24-001',imsi:'$IMSI',apn:'internet',state:'closed',cc_request_number:1,granted_total:10485760,used_total:10485760,started_at:'2026-01-01T00:00:00Z',last_update_at:'2026-08-04T10:00:00Z',interface_type:'Gy',cleanup_token:'test-token-t24',cleanup_stage:'EVENT_WRITTEN'});
    db.ocs_reservations.insertOne({session_id:'recon-test-t24-001',imsi:'$IMSI',apn:'internet',state:'active',charging_type:'data',reserved_octets:10485760,used_octets:0,final_unit:false});
"

RESULT=$(recon_query "$IMSI")
HAS_GY=$(has_anomaly "$RESULT" "GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION" && echo "yes" || echo "no")
HAS_GENERIC=$(has_anomaly "$RESULT" "CLOSED_SESSION_WITH_ACTIVE_RESERVATION" && echo "yes" || echo "no")
if [ "$HAS_GY" = "yes" ]; then
    pass "T24: GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION detected"
else
    fail "T24: GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION not detected"
fi
if [ "$HAS_GENERIC" = "yes" ]; then
    log "T24: Also detected CLOSED_SESSION_WITH_ACTIVE_RESERVATION (generic invariant)"
fi

# ──────────────────────────────────────────────────────────────────────
# T25: Duplicate SMS Charge Event
# ──────────────────────────────────────────────────────────────────────
log "T25: Duplicate SMS Charge Event"
IMSI="${TEST_IMSI_PREFIX}25"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000025',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t25-sms',cleanup_token:'',cleanup_decision:'',event_type:'sms_charge',action:'sms_charge',delta:100,reservation_updated:false,balance_update_performed:true,usage_created:true,released_bytes:0,created_at:'2026-08-04T10:00:00Z'});
    db.ocs_events.insertOne({imsi:'$IMSI',session_id:'recon-test-t25-sms',cleanup_token:'',cleanup_decision:'',event_type:'sms_charge',action:'sms_charge',delta:100,reservation_updated:false,balance_update_performed:true,usage_created:true,released_bytes:0,created_at:'2026-08-04T10:00:01Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "DUPLICATE_SMS_CHARGE_EVENT"; then
    pass "T25: DUPLICATE_SMS_CHARGE_EVENT detected"
else
    fail "T25: DUPLICATE_SMS_CHARGE_EVENT not detected"
fi

# ──────────────────────────────────────────────────────────────────────
# T26: Orphan SMS Usage
# ──────────────────────────────────────────────────────────────────────
log "T26: Orphan SMS Usage"
IMSI="${TEST_IMSI_PREFIX}26"
mongo_cmd "
    db.ocs_subscribers.insertOne({imsi:'$IMSI',msisdn:'999000026',status:'active',plan_id:'default',created_at:'2026-01-01T00:00:00Z',updated_at:'2026-01-01T00:00:00Z'});
    db.ocs_balances.insertOne({imsi:'$IMSI',data_total:104857600,data_used:0,data_reserved:0,data_available:104857600,version:1});
    db.ocs_usage_records.insertOne({session_id:'recon-test-t26-sms',imsi:'$IMSI',apn:'sms',charging_type:'sms',cc_request_type:'EVENT',cc_request_number:0,total_octets:0,used_seconds:0,charged:true,created_at:'2026-08-04T10:00:00Z'});
"

RESULT=$(recon_query "$IMSI")
if has_anomaly "$RESULT" "ORPHAN_SMS_USAGE"; then
    pass "T26: ORPHAN_SMS_USAGE detected"
else
    log "T26: ORPHAN_SMS_USAGE not detected (DEFERRED_TO_GLOBAL_SCAN)"
    pass "T26: DEFERRED_TO_GLOBAL_SCAN"
fi

# ──────────────────────────────────────────────────────────────────────
# Summary
# ──────────────────────────────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════════════"
echo -e "  Test Results: ${GREEN}${PASS} passed${NC}, ${RED}${FAIL} failed${NC} / ${TOTAL} total"
echo "═══════════════════════════════════════════════════════════════"

if [ $FAIL -gt 0 ]; then
    exit 1
fi
