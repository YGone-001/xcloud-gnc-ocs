// ocs-adjust-balance.js — OCS balance adjustment / topup tool
//
// Usage:
//   mongosh xcloud misc/tools/ocs-adjust-balance.js
//
// Environment variables:
//   OCS_IMSI                    — target subscriber IMSI (required)
//   OCS_ADD_DATA=<bytes>        — add to total and available
//   OCS_SUB_DATA=<bytes>        — subtract from available (and total)
//   OCS_SET_TOTAL=<bytes>       — set absolute total
//   OCS_SET_AVAILABLE=<bytes>   — set absolute available (recalc total)
//   OCS_REASON="reason text"    — reason for audit log (default: "manual adjustment")
//   OCS_OPERATOR="admin"        — operator identity for audit log (default: "unknown")
//   OCS_CONFIRM_ADJUST=1        — execute real adjustment (otherwise dry-run)
//   OCS_ALLOW_ACTIVE_RESERVATION=1 — allow adjustment with active reservations
//
// Safety:
//   - Default is DRY-RUN: no database modifications
//   - Only ONE action per invocation (add/sub/set_total/set_available)
//   - Active reservations block adjustment unless OCS_ALLOW_ACTIVE_RESERVATION=1
//   - Balance invariant enforced: data_total = data_used + data_reserved + data_available
//   - No negative balances allowed
//   - Every real adjustment writes an audit event to ocs_events

(function () {
    "use strict";

    var IMSI = process.env.OCS_IMSI;
    var ADD_DATA = process.env.OCS_ADD_DATA ? NumberLong(process.env.OCS_ADD_DATA) : null;
    var SUB_DATA = process.env.OCS_SUB_DATA ? NumberLong(process.env.OCS_SUB_DATA) : null;
    var SET_TOTAL = process.env.OCS_SET_TOTAL ? NumberLong(process.env.OCS_SET_TOTAL) : null;
    var SET_AVAILABLE = process.env.OCS_SET_AVAILABLE ? NumberLong(process.env.OCS_SET_AVAILABLE) : null;
    var REASON = process.env.OCS_REASON || "manual adjustment";
    var OPERATOR = process.env.OCS_OPERATOR || "unknown";
    var CONFIRM = process.env.OCS_CONFIRM_ADJUST === "1";
    var ALLOW_RESERV = process.env.OCS_ALLOW_ACTIVE_RESERVATION === "1";

    var ERRORS = 0;
    var ZERO = NumberLong("0");

    // --- helpers ---

    function fmt(longVal) {
        var bytes = Number(longVal);
        if (bytes >= 1073741824) return (bytes / 1073741824).toFixed(2) + " GB";
        if (bytes >= 1048576) return (bytes / 1048576).toFixed(2) + " MB";
        if (bytes >= 1024) return (bytes / 1024).toFixed(2) + " KB";
        return bytes + " B";
    }

    function die(msg) {
        print("[ERR]  " + msg);
        ERRORS++;
        quit(1);
    }

    function printBalance(label, bal) {
        print(label + ":");
        print("  total=" + fmt(bal.data_total) + " used=" + fmt(bal.data_used) +
              " reserved=" + fmt(bal.data_reserved) + " available=" + fmt(bal.data_available));
    }

    // --- validation ---

    if (!IMSI) die("OCS_IMSI is required");

    // Count actions
    var actions = [];
    if (ADD_DATA !== null) actions.push("OCS_ADD_DATA");
    if (SUB_DATA !== null) actions.push("OCS_SUB_DATA");
    if (SET_TOTAL !== null) actions.push("OCS_SET_TOTAL");
    if (SET_AVAILABLE !== null) actions.push("OCS_SET_AVAILABLE");

    if (actions.length === 0) die("No action specified. Use one of: OCS_ADD_DATA, OCS_SUB_DATA, OCS_SET_TOTAL, OCS_SET_AVAILABLE");
    if (actions.length > 1) die("Multiple actions specified (" + actions.join(", ") + "). Only one action per invocation is allowed.");

    var action = actions[0];
    var delta = ZERO;

    // Validate action values
    if (ADD_DATA !== null && Number(ADD_DATA) <= 0) die("OCS_ADD_DATA must be positive");
    if (SUB_DATA !== null && Number(SUB_DATA) <= 0) die("OCS_SUB_DATA must be positive");
    if (SET_TOTAL !== null && Number(SET_TOTAL) < 0) die("OCS_SET_TOTAL must be non-negative");
    if (SET_AVAILABLE !== null && Number(SET_AVAILABLE) < 0) die("OCS_SET_AVAILABLE must be non-negative");

    // --- main ---

    print("=== OCS Balance Adjustment ===");
    print("IMSI:     " + IMSI);
    print("Action:   " + action);
    if (ADD_DATA !== null) print("Add:      " + fmt(ADD_DATA));
    if (SUB_DATA !== null) print("Subtract: " + fmt(SUB_DATA));
    if (SET_TOTAL !== null) print("Set total:     " + fmt(SET_TOTAL));
    if (SET_AVAILABLE !== null) print("Set available: " + fmt(SET_AVAILABLE));
    print("Reason:   " + REASON);
    print("Operator: " + OPERATOR);
    print("Execute:  " + (CONFIRM ? "REAL ADJUSTMENT" : "DRY-RUN (use OCS_CONFIRM_ADJUST=1 to apply)"));
    print("");

    // 1. Check subscriber
    var sub = db.ocs_subscribers.findOne({ imsi: IMSI });
    if (!sub) die("Subscriber not found: imsi=" + IMSI);
    print("[OK]   Subscriber: plan_id=" + sub.plan_id + " status=" + sub.status);

    // 2. Read current balance
    var bal = db.ocs_balances.findOne({ imsi: IMSI });
    if (!bal) die("Balance not found: imsi=" + IMSI);
    printBalance("Before", bal);

    // 3. Check active reservations
    var activeReservations = db.ocs_reservations.find({ imsi: IMSI, state: "active" }).toArray();
    if (activeReservations.length > 0) {
        print("[WARN] Active reservations: " + activeReservations.length);
        for (var ri = 0; ri < activeReservations.length; ri++) {
            var rr = activeReservations[ri];
            print("       session=" + rr.session_id + " apn=" + rr.apn + " granted=" + fmt(rr.granted_octets));
        }
        if (!ALLOW_RESERV) {
            if (!CONFIRM) {
                print("[DRY-RUN] Would be blocked (active reservations exist)");
                print("[DRY-RUN] Use OCS_ALLOW_ACTIVE_RESERVATION=1 to proceed");
                quit(0);
            } else {
                die("Active reservations exist. Use OCS_ALLOW_ACTIVE_RESERVATION=1 to proceed.");
            }
        }
        print("[WARN] Proceeding with active reservations (OCS_ALLOW_ACTIVE_RESERVATION=1)");
    }

    // 4. Calculate new values (all NumberLong)
    var newTotal = bal.data_total;
    var newUsed = bal.data_used;
    var newReserved = bal.data_reserved;
    var newAvailable = bal.data_available;

    if (action === "OCS_ADD_DATA") {
        delta = ADD_DATA;
        newTotal = bal.data_total.add(ADD_DATA);
        newAvailable = bal.data_available.add(ADD_DATA);
    } else if (action === "OCS_SUB_DATA") {
        delta = NumberLong("-" + process.env.OCS_SUB_DATA);
        if (bal.data_available < SUB_DATA) {
            die("Insufficient available balance: available=" + fmt(bal.data_available) + " requested=" + fmt(SUB_DATA));
        }
        newAvailable = bal.data_available.sub(SUB_DATA);
        newTotal = bal.data_total.sub(SUB_DATA);
    } else if (action === "OCS_SET_TOTAL") {
        var committed = bal.data_used.add(bal.data_reserved);
        if (SET_TOTAL < committed) {
            die("Cannot set total below committed: total=" + fmt(SET_TOTAL) + " < used+reserved=" + fmt(committed));
        }
        delta = SET_TOTAL.sub(bal.data_total);
        newTotal = SET_TOTAL;
        newAvailable = SET_TOTAL.sub(committed);
    } else if (action === "OCS_SET_AVAILABLE") {
        delta = SET_AVAILABLE.sub(bal.data_available);
        newAvailable = SET_AVAILABLE;
        newTotal = bal.data_used.add(bal.data_reserved).add(SET_AVAILABLE);
    }

    // 5. Enforce non-negative
    if (Number(newTotal) < 0) die("Resulting data_total would be negative: " + newTotal);
    if (Number(newUsed) < 0) die("Resulting data_used would be negative: " + newUsed);
    if (Number(newReserved) < 0) die("Resulting data_reserved would be negative: " + newReserved);
    if (Number(newAvailable) < 0) die("Resulting data_available would be negative: " + newAvailable);

    // 6. Verify invariant: total = used + reserved + available
    var sumCheck = newUsed.add(newReserved).add(newAvailable);
    if (!newTotal.equals(sumCheck)) {
        die("Invariant violation: total=" + newTotal + " != used+reserved+available=" + sumCheck);
    }

    // Print result
    print("");
    printBalance("After", { data_total: newTotal, data_used: newUsed, data_reserved: newReserved, data_available: newAvailable });
    print("Delta:   " + (Number(delta) >= 0 ? "+" : "") + fmt(delta));
    print("");

    // Dry-run exit
    if (!CONFIRM) {
        print("[DRY-RUN] No changes made. Set OCS_CONFIRM_ADJUST=1 to apply.");
        quit(0);
    }

    // --- Execute ---

    // 7. Update balance
    var before = {
        data_total: bal.data_total,
        data_used: bal.data_used,
        data_reserved: bal.data_reserved,
        data_available: bal.data_available
    };

    db.ocs_balances.updateOne(
        { imsi: IMSI },
        {
            $set: {
                data_total: newTotal,
                data_used: newUsed,
                data_reserved: newReserved,
                data_available: newAvailable,
                updated_at: new Date()
            },
            $inc: { version: 1 }
        }
    );
    print("[OK]   Balance adjusted");

    // 8. Write audit event
    db.ocs_events.insertOne({
        imsi: IMSI,
        type: "balance_adjust",
        action: action.toLowerCase().replace("ocs_", ""),
        before: {
            data_total: before.data_total,
            data_used: before.data_used,
            data_reserved: before.data_reserved,
            data_available: before.data_available
        },
        after: {
            data_total: newTotal,
            data_used: newUsed,
            data_reserved: newReserved,
            data_available: newAvailable
        },
        delta: delta,
        reason: REASON,
        operator: OPERATOR,
        created_at: new Date()
    });
    print("[OK]   Audit event written");

    // 9. Verify
    var verify = db.ocs_balances.findOne({ imsi: IMSI });
    var verifySum = verify.data_used.add(verify.data_reserved).add(verify.data_available);
    if (!verify.data_total.equals(verifySum)) {
        print("[ERR]  Post-adjustment invariant check FAILED");
        ERRORS++;
    } else {
        print("[OK]   Post-adjustment invariant verified");
    }

    // --- Summary ---
    print("");
    print("=== Summary ===");
    print("  IMSI:     " + IMSI);
    print("  Action:   " + action);
    print("  Delta:    " + (Number(delta) >= 0 ? "+" : "") + fmt(delta));
    print("  Errors:   " + ERRORS);
    print("");
    print("Run billing check:");
    print("mongosh xcloud misc/tools/ocs-check-billing.js");
})();
