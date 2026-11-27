// ocs-record-manual-reconciliation-audit.js — Retroactive audit-only event for manual balance corrections
//
// Records a retroactive audit event in ocs_events for historical manual balance
// corrections that were performed directly via mongosh without standard audit trail.
//
// This tool ONLY writes to ocs_events. It does NOT modify:
//   - ocs_balances
//   - ocs_sessions
//   - ocs_reservations
//   - ocs_usage_records
//
// Usage — PLAN (read-only):
//   mongosh xcloud misc/tools/ocs-record-manual-reconciliation-audit.js \
//     --eval 'var OCS_IMSI="417010000000001"; var OCS_PLAN=1'
//
// Usage — APPLY (execute):
//   mongosh xcloud misc/tools/ocs-record-manual-reconciliation-audit.js \
//     --eval 'var OCS_IMSI="417010000000001"; var OCS_APPLY=1; var OCS_CONFIRM_IMSI="417010000000001"'
//
// Environment variables (alternative to --eval):
//   OCS_IMSI                    — target IMSI (required)
//   OCS_PLAN=1                  — preview only (default)
//   OCS_APPLY=1                 — write audit event
//   OCS_CONFIRM_IMSI            — must match OCS_IMSI exactly for apply
//   OCS_RESOURCE                — resource type (default: data_volume)
//   OCS_REASON_CODE             — reason code for the correction
//   OCS_REASON                  — human-readable reason
//   OCS_BEFORE                  — JSON string of before values
//   OCS_AFTER                   — JSON string of after values
//   OCS_SOURCE                  — who performed the original operation
//   OCS_REFERENCE               — phase/commit reference
//   OCS_ORIGINAL_OPERATION_AT   — ISO timestamp of original operation (null if unknown)
//   OCS_ORIGINAL_OPERATION_TIME_KNOWN — "true" or "false"
//   OCS_IDEMPOTENCY_KEY         — unique key for deduplication
//   OCS_METADATA_GAP            — "true" if version/updated_at not properly managed
//   OCS_METADATA_GAP_FIELDS     — JSON array of affected fields
//   OCS_COMMIT_CONTEXT          — commit hash where the original change was made

(function () {
    "use strict";

    // ========== CONFIGURATION ==========

    var IMSI = (typeof OCS_IMSI !== 'undefined') ? OCS_IMSI : "";
    var DO_PLAN = (typeof OCS_PLAN !== 'undefined') ? !!OCS_PLAN : false;
    var DO_APPLY = (typeof OCS_APPLY !== 'undefined') ? !!OCS_APPLY : false;
    var CONFIRM_IMSI = (typeof OCS_CONFIRM_IMSI !== 'undefined') ? OCS_CONFIRM_IMSI : "";

    var RESOURCE = (typeof OCS_RESOURCE !== 'undefined') ? OCS_RESOURCE : "data_volume";
    var REASON_CODE = (typeof OCS_REASON_CODE !== 'undefined') ? OCS_REASON_CODE : "";
    var REASON = (typeof OCS_REASON !== 'undefined') ? OCS_REASON : "";
    var BEFORE_JSON = (typeof OCS_BEFORE !== 'undefined') ? OCS_BEFORE : "{}";
    var AFTER_JSON = (typeof OCS_AFTER !== 'undefined') ? OCS_AFTER : "{}";
    var SOURCE = (typeof OCS_SOURCE !== 'undefined') ? OCS_SOURCE : "mongosh_direct_update";
    var REFERENCE = (typeof OCS_REFERENCE !== 'undefined') ? OCS_REFERENCE : "";
    var ORIGINAL_OP_AT = (typeof OCS_ORIGINAL_OPERATION_AT !== 'undefined') ? OCS_ORIGINAL_OPERATION_AT : null;
    var ORIGINAL_OP_KNOWN = (typeof OCS_ORIGINAL_OPERATION_TIME_KNOWN !== 'undefined')
        ? OCS_ORIGINAL_OPERATION_TIME_KNOWN === "true" : false;
    var IDEMPOTENCY_KEY = (typeof OCS_IDEMPOTENCY_KEY !== 'undefined') ? OCS_IDEMPOTENCY_KEY : "";
    var METADATA_GAP = (typeof OCS_METADATA_GAP !== 'undefined')
        ? OCS_METADATA_GAP === "true" : false;
    var METADATA_GAP_FIELDS_JSON = (typeof OCS_METADATA_GAP_FIELDS !== 'undefined')
        ? OCS_METADATA_GAP_FIELDS : "[]";
    var COMMIT_CONTEXT = (typeof OCS_COMMIT_CONTEXT !== 'undefined') ? OCS_COMMIT_CONTEXT : "";

    var NOW = new Date();

    // ========== VALIDATION ==========

    if (!IMSI) {
        print("[ERROR] OCS_IMSI is required");
        quit(1);
    }

    if (!DO_PLAN && !DO_APPLY) {
        DO_PLAN = true; // default to plan
    }

    if (DO_APPLY && CONFIRM_IMSI !== IMSI) {
        print("[ERROR] OCS_CONFIRM_IMSI must exactly match OCS_IMSI");
        print("  OCS_IMSI:        " + IMSI);
        print("  OCS_CONFIRM_IMSI: " + CONFIRM_IMSI);
        quit(1);
    }

    if (!REASON_CODE) {
        print("[ERROR] OCS_REASON_CODE is required");
        quit(1);
    }

    if (!REASON) {
        print("[ERROR] OCS_REASON is required");
        quit(1);
    }

    if (!IDEMPOTENCY_KEY) {
        print("[ERROR] OCS_IDEMPOTENCY_KEY is required");
        quit(1);
    }

    // Parse JSON fields
    var before, after, delta, metadataGapFields;
    try {
        before = JSON.parse(BEFORE_JSON);
        after = JSON.parse(AFTER_JSON);
        metadataGapFields = JSON.parse(METADATA_GAP_FIELDS_JSON);
    } catch (e) {
        print("[ERROR] Invalid JSON in OCS_BEFORE, OCS_AFTER, or OCS_METADATA_GAP_FIELDS: " + e.message);
        quit(1);
    }

    // Calculate delta
    delta = {};
    var allKeys = {};
    for (var k in before) { if (before.hasOwnProperty(k)) allKeys[k] = true; }
    for (var k in after) { if (after.hasOwnProperty(k)) allKeys[k] = true; }
    for (var k in allKeys) {
        if (allKeys.hasOwnProperty(k)) {
            var bVal = (typeof before[k] === 'number') ? before[k] : 0;
            var aVal = (typeof after[k] === 'number') ? after[k] : 0;
            delta[k] = aVal - bVal;
        }
    }

    // ========== CHECK EXISTING ==========

    var existing = db.ocs_events.findOne({
        event_type: "manual_balance_reconciliation_audit",
        idempotency_key: IDEMPOTENCY_KEY
    });

    if (existing) {
        print("[INFO] Audit event already recorded");
        print("  idempotency_key: " + IDEMPOTENCY_KEY);
        print("  event_id: " + existing._id);
        print("  recorded_at: " + existing.recorded_at);
        print("");
        print("already_recorded: true");
        print("event_inserted: 0");
        print("database_writes: 0");
        quit(0);
    }

    // ========== BUILD EVENT ==========

    var eventDoc = {
        event_type: "manual_balance_reconciliation_audit",
        audit_mode: "retroactive",
        event_effect: "audit_only",

        imsi: IMSI,
        resource: RESOURCE,

        source: SOURCE,
        reason_code: REASON_CODE,
        reason: REASON,

        before: before,
        after: after,
        delta: delta,

        documented_operation: {
            balance_update_performed: true,
            performed_by_this_event: false
        },

        original_operation_at: ORIGINAL_OP_KNOWN ? ORIGINAL_OP_AT : null,
        original_operation_time_known: ORIGINAL_OP_KNOWN,

        recorded_at: NOW.toISOString(),
        recorded_by: "ocs-record-manual-reconciliation-audit",

        metadata_gap: METADATA_GAP,
        metadata_gap_fields: METADATA_GAP ? metadataGapFields : [],

        reference: REFERENCE,
        commit_context: COMMIT_CONTEXT,

        idempotency_key: IDEMPOTENCY_KEY,

        created_at: NOW.toISOString()
    };

    // ========== PLAN MODE ==========

    if (DO_PLAN) {
        print("[INFO] Mode: PLAN (read-only)");
        print("[INFO] IMSI: " + IMSI);
        print("[INFO] Timestamp: " + NOW.toISOString());
        print("");
        print("========================================");
        print("  AUDIT-ONLY RECONCILIATION PLAN");
        print("========================================");
        print("");
        print("  BALANCE WILL NOT BE MODIFIED");
        print("  SESSION WILL NOT BE MODIFIED");
        print("  RESERVATION WILL NOT BE MODIFIED");
        print("  USAGE WILL NOT BE CREATED");
        print("  AUDIT EVENT ONLY");
        print("");
        print("IMSI:               " + IMSI);
        print("Resource:           " + RESOURCE);
        print("Reason Code:        " + REASON_CODE);
        print("Reason:             " + REASON);
        print("Source:             " + SOURCE);
        print("Reference:          " + REFERENCE);
        print("Commit Context:     " + COMMIT_CONTEXT);
        print("Idempotency Key:    " + IDEMPOTENCY_KEY);
        print("");
        print("Before:             " + JSON.stringify(before));
        print("After:              " + JSON.stringify(after));
        print("Delta:              " + JSON.stringify(delta));
        print("");
        print("Original Op Time:   " + (ORIGINAL_OP_KNOWN ? ORIGINAL_OP_AT : "unknown (null)"));
        print("Time Known:         " + ORIGINAL_OP_KNOWN);
        print("Metadata Gap:       " + METADATA_GAP);
        if (METADATA_GAP) {
            print("Gap Fields:         " + JSON.stringify(metadataGapFields));
        }
        print("");
        print("Recorded At:        " + NOW.toISOString());
        print("Recorded By:        ocs-record-manual-reconciliation-audit");
        print("");
        print("========================================");
        print("  PLAN ONLY — no database changes");
        print("========================================");
        print("");
        print("EVENT_JSON:");
        printjson(eventDoc);
        quit(0);
    }

    // ========== APPLY MODE ==========

    print("[INFO] Mode: APPLY (execute)");
    print("[INFO] IMSI: " + IMSI);
    print("[INFO] Timestamp: " + NOW.toISOString());

    // Check for idempotency again (race protection)
    var recheck = db.ocs_events.findOne({
        event_type: "manual_balance_reconciliation_audit",
        idempotency_key: IDEMPOTENCY_KEY
    });

    if (recheck) {
        print("[INFO] Event was recorded between plan and apply");
        print("already_recorded: true");
        print("event_inserted: 0");
        print("database_writes: 0");
        quit(0);
    }

    // Insert with $setOnInsert for true idempotency
    var result = db.ocs_events.updateOne(
        {
            event_type: "manual_balance_reconciliation_audit",
            idempotency_key: IDEMPOTENCY_KEY
        },
        { $setOnInsert: eventDoc },
        { upsert: true }
    );

    var inserted = (result.upsertedCount === 1);

    print("");
    print("========================================");
    print("  AUDIT RESULT");
    print("========================================");
    print("");
    print("IMSI:               " + IMSI);
    print("Event Type:         manual_balance_reconciliation_audit");
    print("Audit Mode:         retroactive");
    print("Event Effect:       audit_only");
    print("Idempotency Key:    " + IDEMPOTENCY_KEY);
    print("");

    if (inserted) {
        print("result: success");
        print("event_inserted: 1");
        print("database_writes: 1");
    } else {
        print("already_recorded: true");
        print("event_inserted: 0");
        print("database_writes: 0");
    }

    // Verify: count events for this IMSI
    var count = db.ocs_events.countDocuments({
        imsi: IMSI,
        event_type: "manual_balance_reconciliation_audit"
    });
    print("total_audit_events_for_imsi: " + count);

    // Verify balance unchanged
    var bal = db.ocs_balances.findOne({imsi: IMSI});
    if (bal) {
        print("");
        print("Balance (unchanged):");
        print("  data_total:     " + bal.data_total);
        print("  data_used:      " + bal.data_used);
        print("  data_reserved:  " + bal.data_reserved);
        print("  data_available: " + bal.data_available);
    }
})();
