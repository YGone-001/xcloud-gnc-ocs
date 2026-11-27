// ocs-reset-cycle.js — OCS billing cycle reset tool
//
// Usage:
//   mongosh xcloud misc/tools/ocs-reset-cycle.js
//
// Environment variables:
//   OCS_IMSI              — target subscriber IMSI (default: 417010000000003)
//   OCS_ALL_ACTIVE=1      — reset all active subscribers (requires OCS_CONFIRM_RESET=1)
//   OCS_CONFIRM_RESET=1   — execute real reset (otherwise dry-run only)
//   OCS_CLOSE_ACTIVE_SESSIONS=1 — close active sessions during reset
//   OCS_CLEAR_RESERVATIONS=1    — clear active reservations during reset
//   OCS_DATA_TOTAL        — new cycle data total in bytes (default: 10737418240 = 10GB)
//
// Safety:
//   - Default is DRY-RUN: no database modifications
//   - Single IMSI: OCS_IMSI=... OCS_CONFIRM_RESET=1
//   - All active: OCS_ALL_ACTIVE=1 OCS_CONFIRM_RESET=1 (both required)
//   - Active reservations block reset unless OCS_CLEAR_RESERVATIONS=1
//   - Active sessions generate warning unless OCS_CLOSE_ACTIVE_SESSIONS=1

(function () {
    "use strict";

    var IMSI = process.env.OCS_IMSI || "417010000000003";
    var ALL_ACTIVE = process.env.OCS_ALL_ACTIVE === "1";
    var CONFIRM = process.env.OCS_CONFIRM_RESET === "1";
    var CLOSE_SESSIONS = process.env.OCS_CLOSE_ACTIVE_SESSIONS === "1";
    var CLEAR_RESERVATIONS = process.env.OCS_CLEAR_RESERVATIONS === "1";
    var DATA_TOTAL = Number(process.env.OCS_DATA_TOTAL || 10737418240); // 10GB default

    var SUCCESS = 0;
    var FAILED = 0;
    var BLOCKED_RESERVATION = 0;
    var WARN_SESSION = 0;

    // --- helpers ---

    function fmt(bytes) {
        if (bytes >= 1073741824) return (bytes / 1073741824).toFixed(2) + " GB";
        if (bytes >= 1048576) return (bytes / 1048576).toFixed(2) + " MB";
        if (bytes >= 1024) return (bytes / 1024).toFixed(2) + " KB";
        return bytes + " B";
    }

    function now() {
        return new Date();
    }

    function closeReservationsBySession(sessionId) {
        var count = 0;
        while (true) {
            var r = db.ocs_reservations.findOneAndUpdate(
                { session_id: sessionId, state: "active" },
                { $set: { state: "closed_by_cycle_reset", closed_at: now() } }
            );
            if (!r) break;
            count++;
        }
        return count;
    }

    // --- main logic ---

    print("=== OCS Cycle Reset ===");
    print("Mode:           " + (ALL_ACTIVE ? "ALL ACTIVE SUBSCRIBERS" : "single IMSI " + IMSI));
    print("Execute:        " + (CONFIRM ? "REAL RESET" : "DRY-RUN (use OCS_CONFIRM_RESET=1 to execute)"));
    print("Data total:     " + fmt(DATA_TOTAL));
    if (CLOSE_SESSIONS) print("Close sessions: YES");
    if (CLEAR_RESERVATIONS) print("Clear reservations: YES");
    print("");

    // Safety check: ALL_ACTIVE requires CONFIRM
    if (ALL_ACTIVE && !CONFIRM) {
        print("[ERR]  OCS_ALL_ACTIVE=1 requires OCS_CONFIRM_RESET=1");
        print("       This is a safety guard against accidental mass reset.");
        print("       Use: OCS_ALL_ACTIVE=1 OCS_CONFIRM_RESET=1 mongosh ...");
        quit(1);
    }

    // Collect target IMSIs
    var targets = [];
    if (ALL_ACTIVE) {
        var subs = db.ocs_subscribers.find({ status: "active" }).toArray();
        for (var i = 0; i < subs.length; i++) {
            targets.push(subs[i].imsi);
        }
        print("[INFO] Found " + targets.length + " active subscribers");
    } else {
        targets.push(IMSI);
    }

    // Process each IMSI
    for (var t = 0; t < targets.length; t++) {
        var imsi = targets[t];
        print("--- IMSI " + imsi + " ---");

        // 1. Check subscriber exists
        var sub = db.ocs_subscribers.findOne({ imsi: imsi });
        if (!sub) {
            print("[ERR]  Subscriber not found");
            FAILED++;
            continue;
        }
        print("[OK]   Subscriber: plan_id=" + sub.plan_id + " status=" + sub.status);

        // 2. Read current balance
        var bal = db.ocs_balances.findOne({ imsi: imsi });
        if (!bal) {
            print("[ERR]  Balance document not found");
            FAILED++;
            continue;
        }
        print("[OK]   Current: total=" + fmt(bal.data_total) + " used=" + fmt(bal.data_used) +
              " reserved=" + fmt(bal.data_reserved) + " available=" + fmt(bal.data_available) +
              " version=" + bal.version);

        // 3. Check active reservations
        var activeReservations = db.ocs_reservations.find({ imsi: imsi, state: "active" }).toArray();
        if (activeReservations.length > 0) {
            print("[WARN] Active reservations: " + activeReservations.length);
            for (var ri = 0; ri < activeReservations.length; ri++) {
                var rr = activeReservations[ri];
                print("       session=" + rr.session_id + " apn=" + rr.apn +
                      " type=" + rr.grant_cc_request_type + " granted=" + fmt(rr.granted_octets));
            }
            if (!CLEAR_RESERVATIONS) {
                if (!CONFIRM) {
                    print("[DRY-RUN] Would be blocked (active reservations exist)");
                    print("[DRY-RUN] Use OCS_CLEAR_RESERVATIONS=1 to clear them");
                    BLOCKED_RESERVATION++;
                    continue;
                } else {
                    print("[ERR]  BLOCKED: active reservations exist, use OCS_CLEAR_RESERVATIONS=1");
                    BLOCKED_RESERVATION++;
                    continue;
                }
            }
        }

        // 4. Check active sessions
        var activeSessions = db.ocs_sessions.find({ imsi: imsi, state: "active" }).toArray();
        if (activeSessions.length > 0) {
            print("[WARN] Active sessions: " + activeSessions.length);
            for (var si = 0; si < activeSessions.length; si++) {
                var ss = activeSessions[si];
                print("       session=" + ss.session_id + " apn=" + ss.apn);
            }
            if (!CLOSE_SESSIONS) {
                print("[WARN] Sessions will NOT be closed (use OCS_CLOSE_ACTIVE_SESSIONS=1)");
                WARN_SESSION++;
            }
        }

        // Dry-run: just report
        if (!CONFIRM) {
            print("[DRY-RUN] Would reset balance:");
            print("          total=" + fmt(DATA_TOTAL) + " used=0 reserved=0 available=" + fmt(DATA_TOTAL));
            if (CLEAR_RESERVATIONS && activeReservations.length > 0)
                print("[DRY-RUN] Would close " + activeReservations.length + " active reservations");
            if (CLOSE_SESSIONS && activeSessions.length > 0)
                print("[DRY-RUN] Would close " + activeSessions.length + " active sessions");
            SUCCESS++;
            continue;
        }

        // --- Execute real reset ---

        // 5. Clear reservations if requested
        var closedRes = 0;
        if (CLEAR_RESERVATIONS) {
            for (var ci = 0; ci < activeReservations.length; ci++) {
                closedRes += closeReservationsBySession(activeReservations[ci].session_id);
            }
            if (closedRes > 0) {
                // Recalculate data_reserved after clearing
                var newReserved = 0;
                var remaining = db.ocs_reservations.find({ imsi: imsi, state: "active" }).toArray();
                for (var nr = 0; nr < remaining.length; nr++) {
                    newReserved += remaining[nr].granted_octets;
                }
                // Fix balance: return reserved to available
                db.ocs_balances.updateOne(
                    { imsi: imsi },
                    {
                        $set: {
                            data_reserved: NumberLong(String(newReserved)),
                            updated_at: now()
                        },
                        $inc: { version: 1 }
                    }
                );
                print("[OK]   Closed " + closedRes + " reservations, reserved reset to " + fmt(newReserved));
            }
        }

        // 6. Close sessions if requested
        var closedSess = 0;
        if (CLOSE_SESSIONS) {
            for (var csi = 0; csi < activeSessions.length; csi++) {
                db.ocs_sessions.updateOne(
                    { session_id: activeSessions[csi].session_id, state: "active" },
                    {
                        $set: {
                            state: "closed_by_cycle_reset",
                            closed_at: now()
                        }
                    }
                );
                closedSess++;
                // Also close any remaining reservations for this session
                if (!CLEAR_RESERVATIONS) {
                    closeReservationsBySession(activeSessions[csi].session_id);
                }
            }
            if (closedSess > 0) {
                print("[OK]   Closed " + closedSess + " sessions (state=closed_by_cycle_reset)");
            }
        }

        // 7. Reset balance
        var balanceBefore = db.ocs_balances.findOne({ imsi: imsi });
        db.ocs_balances.updateOne(
            { imsi: imsi },
            {
                $set: {
                    data_total: NumberLong(String(DATA_TOTAL)),
                    data_used: NumberLong("0"),
                    data_reserved: NumberLong("0"),
                    data_available: NumberLong(String(DATA_TOTAL)),
                    cycle_start_at: now(),
                    cycle_reset_at: now(),
                    updated_at: now()
                },
                $inc: { version: 1 }
            }
        );
        print("[OK]   Balance reset: total=" + fmt(DATA_TOTAL) + " used=0 reserved=0 available=" + fmt(DATA_TOTAL));

        // 8. Log event
        db.ocs_events.insertOne({
            imsi: imsi,
            event_type: "cycle_reset",
            data_total: NumberLong(String(DATA_TOTAL)),
            previous_used: balanceBefore ? balanceBefore.data_used : NumberLong("0"),
            previous_reserved: balanceBefore ? balanceBefore.data_reserved : NumberLong("0"),
            closed_sessions: closedSess,
            closed_reservations: closedRes,
            created_at: now()
        });

        SUCCESS++;
        print("[OK]   Cycle reset complete");
    }

    // --- Summary ---
    print("");
    print("=== Summary ===");
    print("Total processed:     " + targets.length);
    print("Successful:          " + SUCCESS);
    print("Failed:              " + FAILED);
    print("Blocked (reserv.):   " + BLOCKED_RESERVATION);
    print("Warnings (session):  " + WARN_SESSION);
    print("");
    print("Run billing check:");
    print("mongosh xcloud misc/tools/ocs-check-billing.js");
})();
