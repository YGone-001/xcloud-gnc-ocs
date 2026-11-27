/*
 * OCS Billing Consistency Check Script
 *
 * Usage:
 *   mongosh xcloud misc/tools/ocs-check-billing.js
 *   OCS_FIX=1 mongosh xcloud misc/tools/ocs-check-billing.js
 *
 * Checks:
 *   1. Balance invariant: data_total == data_used + data_reserved + data_available
 *   1b. Voice invariant: voice_total == voice_used + voice_reserved + voice_available
 *   1c. SMS invariant: sms_total == sms_used + sms_available
 *   2. Subscriber / balance correspondence
 *   3. Active reservation has active session
 *   4. Closed session has no active reservation
 *   5. Reservation sum matches balance.data_reserved
 *   6. Usage records idempotency uniqueness
 *   7. Reservation idempotency uniqueness
 *   8. IMS APN charged=false
 */

const FIX_MODE = (typeof process !== "undefined" &&
                  process.env && process.env.OCS_FIX === "1");

let errors = 0;
let warnings = 0;
let fixes = 0;

function log_ok(msg) { print(`[OK] ${msg}`); }
function log_err(msg) { print(`[ERR] ${msg}`); errors++; }
function log_warn(msg) { print(`[WARN] ${msg}`); warnings++; }
function log_fix(msg) { print(`[FIX] ${msg}`); fixes++; }
function log_info(msg) { print(`[INFO] ${msg}`); }

// ─────────────────────────────────────────────
// 1. Balance invariant
// ─────────────────────────────────────────────
function check_balance_invariant() {
    log_info("Checking balance invariant...");
    const balances = db.ocs_balances.find().toArray();
    let ok = 0;
    for (const b of balances) {
        const total = Number(b.data_total || 0);
        const used = Number(b.data_used || 0);
        const reserved = Number(b.data_reserved || 0);
        const available = Number(b.data_available || 0);
        const sum = used + reserved + available;

        if (total !== sum) {
            log_err(`imsi=${b.imsi} invariant failed total=${total} used=${used} reserved=${reserved} available=${available} sum=${sum} delta=${total - sum}`);
        } else {
            ok++;
        }

        if (used < 0) log_err(`imsi=${b.imsi} data_used < 0: ${used}`);
        if (reserved < 0) log_err(`imsi=${b.imsi} data_reserved < 0: ${reserved}`);
        if (available < 0) log_err(`imsi=${b.imsi} data_available < 0: ${available}`);

        // Voice balance invariant (only check if voice_total > 0)
        const vtotal = Number(b.voice_total || 0);
        if (vtotal > 0) {
            const vused = Number(b.voice_used || 0);
            const vreserved = Number(b.voice_reserved || 0);
            const vavailable = Number(b.voice_available || 0);
            const vsum = vused + vreserved + vavailable;

            if (vtotal !== vsum) {
                log_err(`imsi=${b.imsi} voice invariant failed total=${vtotal} used=${vused} reserved=${vreserved} available=${vavailable} sum=${vsum} delta=${vtotal - vsum}`);
            }
            if (vused < 0) log_err(`imsi=${b.imsi} voice_used < 0: ${vused}`);
            if (vreserved < 0) log_err(`imsi=${b.imsi} voice_reserved < 0: ${vreserved}`);
            if (vavailable < 0) log_err(`imsi=${b.imsi} voice_available < 0: ${vavailable}`);
        }

        // SMS balance invariant (only check if sms_total > 0)
        const stotal = Number(b.sms_total || 0);
        if (stotal > 0) {
            const sused = Number(b.sms_used || 0);
            const savailable = Number(b.sms_available || 0);
            const ssum = sused + savailable;

            if (stotal !== ssum) {
                log_err(`imsi=${b.imsi} sms invariant failed total=${stotal} used=${sused} available=${savailable} sum=${ssum} delta=${stotal - ssum}`);
            }
            if (sused < 0) log_err(`imsi=${b.imsi} sms_used < 0: ${sused}`);
            if (savailable < 0) log_err(`imsi=${b.imsi} sms_available < 0: ${savailable}`);
        }
    }
    if (ok === balances.length && balances.length > 0) {
        log_ok(`balances invariant (${ok} records)`);
    }
}

// ─────────────────────────────────────────────
// 2. Subscriber / balance correspondence
// ─────────────────────────────────────────────
function check_subscriber_balance() {
    log_info("Checking subscriber/balance correspondence...");
    const subs = db.ocs_subscribers.find({ status: "active" }).toArray();
    const bals = db.ocs_balances.find().toArray();

    const subMap = new Map();
    for (const s of subs) subMap.set(s.imsi, true);

    const balMap = new Map();
    for (const b of bals) balMap.set(b.imsi, true);

    let ok = 0;
    for (const s of subs) {
        if (!balMap.has(s.imsi)) {
            log_err(`subscriber imsi=${s.imsi} has no balance`);
        } else {
            ok++;
        }
    }

    for (const b of bals) {
        if (!subMap.has(b.imsi)) {
            log_warn(`balance imsi=${b.imsi} has no active subscriber`);
        }
    }

    if (ok === subs.length && subs.length > 0) {
        log_ok(`subscriber/balance correspondence (${subs.length} subscribers)`);
    }
}

// ─────────────────────────────────────────────
// 3. Active reservation has active session
// ─────────────────────────────────────────────
function check_reservation_session() {
    log_info("Checking active reservation → active session...");
    const activeRes = db.ocs_reservations.find({ state: "active" }).toArray();
    let ok = 0;

    for (const r of activeRes) {
        const sess = db.ocs_sessions.findOne({
            session_id: r.session_id,
            state: "active"
        });
        if (!sess) {
            log_err(`reservation session_id=${r.session_id} apn=${r.apn} state=active but session not active or missing`);
        } else {
            ok++;
        }
    }

    if (ok === activeRes.length) {
        log_ok(`active reservation → active session (${activeRes.length} reservations)`);
    }
}

// ─────────────────────────────────────────────
// 4. Closed session has no active reservation
// ─────────────────────────────────────────────
function check_closed_session_reservation() {
    log_info("Checking closed session → no active reservation...");
    const closedSess = db.ocs_sessions.find({ state: "closed" }).toArray();
    let ok = 0;

    for (const s of closedSess) {
        const activeRes = db.ocs_reservations.findOne({
            session_id: s.session_id,
            state: "active"
        });
        if (activeRes) {
            log_err(`session_id=${s.session_id} state=closed but has active reservation apn=${activeRes.apn}`);
            if (FIX_MODE) {
                db.ocs_reservations.updateMany(
                    { session_id: s.session_id, state: "active" },
                    { $set: { state: "closed", updated_at: new Date().toISOString(), closed_at: new Date().toISOString() } }
                );
                log_fix(`closed ${db.ocs_reservations.countDocuments({ session_id: s.session_id, state: "closed" })} active reservations for session_id=${s.session_id}`);
            }
        } else {
            ok++;
        }
    }

    if (ok === closedSess.length) {
        log_ok(`closed session → no active reservation (${closedSess.length} sessions)`);
    }
}

// ─────────────────────────────────────────────
// 5. Reservation sum matches balance.data_reserved
// ─────────────────────────────────────────────
function check_reservation_sum() {
    log_info("Checking reservation sum vs balance.data_reserved...");
    const balances = db.ocs_balances.find().toArray();
    let ok = 0;

    for (const b of balances) {
        const pipeline = [
            { $match: { imsi: b.imsi, state: "active" } },
            { $group: { _id: null, total: { $sum: "$reserved_octets" } } }
        ];
        const result = db.ocs_reservations.aggregate(pipeline).toArray();
        const sumReserved = result.length > 0 ? Number(result[0].total) : 0;
        const balanceReserved = Number(b.data_reserved || 0);

        if (sumReserved !== balanceReserved) {
            log_err(`imsi=${b.imsi} data_reserved mismatch balance=${balanceReserved} active_reservations=${sumReserved} delta=${balanceReserved - sumReserved}`);
        } else {
            ok++;
        }
    }

    if (ok === balances.length && balances.length > 0) {
        log_ok(`reservation sum (${balances.length} balances)`);
    }
}

// ─────────────────────────────────────────────
// 6. Usage records idempotency uniqueness
// ─────────────────────────────────────────────
function check_usage_idempotency() {
    log_info("Checking usage records idempotency...");
    const pipeline = [
        { $group: {
            _id: {
                session_id: "$session_id",
                cc_request_type: "$cc_request_type",
                cc_request_number: "$cc_request_number"
            },
            count: { $sum: 1 }
        }},
        { $match: { count: { $gt: 1 } } }
    ];
    const dupes = db.ocs_usage_records.aggregate(pipeline).toArray();

    if (dupes.length > 0) {
        for (const d of dupes) {
            log_err(`usage_records duplicate session_id=${d._id.session_id} type=${d._id.cc_request_type} number=${d._id.cc_request_number} count=${d.count}`);
        }
    } else {
        log_ok("usage records idempotency");
    }
}

// ─────────────────────────────────────────────
// 7. Reservation idempotency uniqueness
// ─────────────────────────────────────────────
function check_reservation_idempotency() {
    log_info("Checking reservation idempotency...");
    const pipeline = [
        { $group: {
            _id: {
                session_id: "$session_id",
                apn: "$apn",
                grant_cc_request_type: "$grant_cc_request_type",
                grant_cc_request_number: "$grant_cc_request_number"
            },
            count: { $sum: 1 }
        }},
        { $match: { count: { $gt: 1 } } }
    ];
    const dupes = db.ocs_reservations.aggregate(pipeline).toArray();

    if (dupes.length > 0) {
        for (const d of dupes) {
            log_err(`reservations duplicate session_id=${d._id.session_id} apn=${d._id.apn} type=${d._id.grant_cc_request_type} number=${d._id.grant_cc_request_number} count=${d.count}`);
        }
    } else {
        log_ok("reservation idempotency");
    }
}

// ─────────────────────────────────────────────
// 8. IMS APN charged check
// ─────────────────────────────────────────────
function check_ims_charged() {
    log_info("Checking IMS APN charged...");
    const imsUsage = db.ocs_usage_records.find({ apn: "ims" }).toArray();
    let ok = 0;

    for (const u of imsUsage) {
        if (u.charging_type === "free" && u.charged === true) {
            log_err(`usage_record _id=${u._id} apn=ims charging_type=free but charged=true`);
        } else {
            ok++;
        }
    }

    const imsRes = db.ocs_reservations.find({ apn: "ims" }).toArray();
    if (imsRes.length > 0) {
        for (const r of imsRes) {
            log_err(`reservation _id=${r._id} apn=ims should not exist (charging_type should be free)`);
        }
    } else {
        ok++;
    }

    if (ok === imsUsage.length + 1) {
        log_ok(`IMS APN (${imsUsage.length} usage records, 0 reservations)`);
    }
}

// ─────────────────────────────────────────────
// Main
// ─────────────────────────────────────────────
print("═══════════════════════════════════════════");
print(" OCS Billing Consistency Check");
print(` Mode: ${FIX_MODE ? "FIX" : "REPORT"}`);
print(` Time: ${new Date().toISOString()}`);
print("═══════════════════════════════════════════");
print("");

check_balance_invariant();
print("");
check_subscriber_balance();
print("");
check_reservation_session();
print("");
check_closed_session_reservation();
print("");
check_reservation_sum();
print("");
check_usage_idempotency();
print("");
check_reservation_idempotency();
print("");
check_ims_charged();

print("");
print("═══════════════════════════════════════════");
print(" Summary");
print("═══════════════════════════════════════════");
print(`  errors:   ${errors}`);
print(`  warnings: ${warnings}`);
if (FIX_MODE) {
    print(`  fixes:    ${fixes}`);
}
print("═══════════════════════════════════════════");

if (errors > 0) {
    print("");
    print("To fix issues, run with OCS_FIX=1:");
    print("  OCS_FIX=1 mongosh xcloud misc/tools/ocs-check-billing.js");
}
