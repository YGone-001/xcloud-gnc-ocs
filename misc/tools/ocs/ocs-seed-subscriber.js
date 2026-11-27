/*
 * OCS Seed Subscriber Script
 *
 * Usage:
 *   mongosh xcloud misc/tools/ocs-seed-subscriber.js
 *   OCS_IMSI=417010000000003 mongosh xcloud misc/tools/ocs-seed-subscriber.js
 *   OCS_RESET_BALANCE=1 mongosh xcloud misc/tools/ocs-seed-subscriber.js
 *
 * Environment variables:
 *   OCS_IMSI         - IMSI (default: 417010000000003)
 *   OCS_PLAN_ID      - Plan ID (default: plan_default_10gb)
 *   OCS_DATA_TOTAL   - Total data in bytes (default: 10737418240 = 10GB)
 *   OCS_VOICE_TOTAL  - Total voice seconds (default: 3600)
 *   OCS_SMS_TOTAL    - Total SMS count (default: 100)
 *   OCS_RESET_BALANCE - Set to "1" to reset balance to full
 */

const IMSI = (typeof process !== "undefined" && process.env && process.env.OCS_IMSI)
    ? process.env.OCS_IMSI : "417010000000003";
const PLAN_ID = (typeof process !== "undefined" && process.env && process.env.OCS_PLAN_ID)
    ? process.env.OCS_PLAN_ID : "plan_default_10gb";
const DATA_TOTAL = (typeof process !== "undefined" && process.env && process.env.OCS_DATA_TOTAL)
    ? NumberLong(process.env.OCS_DATA_TOTAL) : NumberLong("10737418240");
const VOICE_TOTAL = (typeof process !== "undefined" && process.env && process.env.OCS_VOICE_TOTAL)
    ? NumberLong(process.env.OCS_VOICE_TOTAL) : NumberLong("3600");
const SMS_TOTAL = (typeof process !== "undefined" && process.env && process.env.OCS_SMS_TOTAL)
    ? NumberLong(process.env.OCS_SMS_TOTAL) : NumberLong("100");
const RESET_BALANCE = (typeof process !== "undefined" && process.env && process.env.OCS_RESET_BALANCE === "1");

const MSISDN = "963932000003";
const NOW = new Date().toISOString();

// ─────────────────────────────────────────────
// 1. Ensure indexes
// ─────────────────────────────────────────────
function ensure_indexes() {
    // ocs_tariff_plans
    try { db.ocs_tariff_plans.createIndex({ plan_id: 1 }, { unique: true }); } catch(e) {}
    // ocs_subscribers
    try { db.ocs_subscribers.createIndex({ imsi: 1 }, { unique: true }); } catch(e) {}
    // ocs_balances
    try { db.ocs_balances.createIndex({ imsi: 1 }, { unique: true }); } catch(e) {}
    // ocs_sessions
    try { db.ocs_sessions.createIndex({ session_id: 1 }, { unique: true }); } catch(e) {}
    // ocs_usage_records
    try { db.ocs_usage_records.createIndex({ session_id: 1, cc_request_type: 1, cc_request_number: 1 }, { unique: true }); } catch(e) {}
    // ocs_reservations
    try { db.ocs_reservations.createIndex({ session_id: 1, apn: 1, grant_cc_request_type: 1, grant_cc_request_number: 1 }, { unique: true }); } catch(e) {}
    try { db.ocs_reservations.createIndex({ session_id: 1, apn: 1, state: 1 }); } catch(e) {}
    try { db.ocs_reservations.createIndex({ imsi: 1, state: 1 }); } catch(e) {}

    print("[OK] ensured indexes");
}

// ─────────────────────────────────────────────
// 2. Upsert tariff plan
// ─────────────────────────────────────────────
function upsert_tariff_plan() {
    const plan = {
        plan_id: PLAN_ID,
        quota_per_grant: NumberLong("10485760"),
        validity_time: 300,
        volume_threshold: NumberLong("8388608"),
        rules: [
            {
                rule_id: "internet_rg1001_si1",
                apn: "internet",
                rating_group: NumberLong("1001"),
                service_identifier: NumberLong("1"),
                unit: "octets",
                quota_per_grant: NumberLong("10485760"),
                validity_time: 300,
                volume_threshold: NumberLong("8388608"),
                charging_type: "data_volume",
                priority: 100
            },
            {
                rule_id: "ims_rg2001_si2",
                apn: "ims",
                rating_group: NumberLong("2001"),
                service_identifier: NumberLong("2"),
                unit: "octets",
                quota_per_grant: NumberLong("10485760"),
                validity_time: 300,
                volume_threshold: NumberLong("8388608"),
                charging_type: "free",
                priority: 100
            },
            {
                rule_id: "voice_rg3001_si1",
                apn: "ims",
                rating_group: NumberLong("3001"),
                service_identifier: NumberLong("1"),
                unit: "seconds",
                quota_per_grant: NumberLong("60"),
                validity_time: 300,
                volume_threshold: NumberLong("0"),
                charging_type: "voice_time",
                priority: 90
            },
            {
                rule_id: "sms_rg4001_si1",
                apn: "ims",
                rating_group: NumberLong("4001"),
                service_identifier: NumberLong("1"),
                unit: "events",
                quota_per_grant: NumberLong("1"),
                validity_time: 0,
                volume_threshold: NumberLong("0"),
                charging_type: "sms_event",
                priority: 100,
                status: "active"
            }
        ],
        updated_at: NOW
    };

    db.ocs_tariff_plans.updateOne(
        { plan_id: PLAN_ID },
        { $set: plan, $setOnInsert: { created_at: NOW } },
        { upsert: true }
    );

    print(`[OK] upsert tariff plan ${PLAN_ID}`);
}

// ─────────────────────────────────────────────
// 3. Upsert subscriber
// ─────────────────────────────────────────────
function upsert_subscriber() {
    const sub = {
        imsi: IMSI,
        msisdn: MSISDN,
        status: "active",
        plan_id: PLAN_ID,
        updated_at: NOW
    };

    db.ocs_subscribers.updateOne(
        { imsi: IMSI },
        { $set: sub, $setOnInsert: { created_at: NOW } },
        { upsert: true }
    );

    print(`[OK] upsert subscriber imsi=${IMSI}`);
}

// ─────────────────────────────────────────────
// 4. Upsert balance
// ─────────────────────────────────────────────
function upsert_balance() {
    const existing = db.ocs_balances.findOne({ imsi: IMSI });

    if (existing && !RESET_BALANCE) {
        print(`[OK] upsert balance imsi=${IMSI} (existing, not reset)`);
        print(`[INFO] data_total=${existing.data_total} data_used=${existing.data_used} data_reserved=${existing.data_reserved} data_available=${existing.data_available}`);
        return;
    }

    if (RESET_BALANCE) {
        // Clean active reservations for this IMSI
        const activeRes = db.ocs_reservations.countDocuments({ imsi: IMSI, state: "active" });
        if (activeRes > 0) {
            db.ocs_reservations.updateMany(
                { imsi: IMSI, state: "active" },
                { $set: { state: "closed", updated_at: NOW, closed_at: NOW } }
            );
            print(`[INFO] closed ${activeRes} active reservations for imsi=${IMSI}`);
        }
    }

    const bal = {
        imsi: IMSI,
        data_total: DATA_TOTAL,
        data_used: NumberLong("0"),
        data_reserved: NumberLong("0"),
        data_available: DATA_TOTAL,
        voice_total: VOICE_TOTAL,
        voice_used: NumberLong("0"),
        voice_reserved: NumberLong("0"),
        voice_available: VOICE_TOTAL,
        sms_total: SMS_TOTAL,
        sms_used: NumberLong("0"),
        sms_available: SMS_TOTAL,
        money_balance: NumberLong("0"),
        plan_id: PLAN_ID,
        version: 1,
        status: "active",
        updated_at: NOW
    };

    db.ocs_balances.updateOne(
        { imsi: IMSI },
        { $set: bal, $setOnInsert: { created_at: NOW } },
        { upsert: true }
    );

    print(`[OK] upsert balance imsi=${IMSI}`);
    print(`[INFO] data_total=${DATA_TOTAL} data_used=0 data_reserved=0 data_available=${DATA_TOTAL}`);
    print(`[INFO] voice_total=${VOICE_TOTAL} voice_used=0 voice_reserved=0 voice_available=${VOICE_TOTAL}`);
    print(`[INFO] sms_total=${SMS_TOTAL} sms_used=0 sms_available=${SMS_TOTAL}`);
}

// ─────────────────────────────────────────────
// Main
// ─────────────────────────────────────────────
print("═══════════════════════════════════════════");
print(" OCS Seed Subscriber");
print(` Time: ${NOW}`);
print("═══════════════════════════════════════════");
print("");

ensure_indexes();
print("");
upsert_tariff_plan();
print("");
upsert_subscriber();
print("");
upsert_balance();

print("");
print("═══════════════════════════════════════════");
print(" Summary");
print("═══════════════════════════════════════════");
print(`  imsi=${IMSI}`);
print(`  plan_id=${PLAN_ID}`);
print(`  data_total=${DATA_TOTAL}`);
print(`  voice_total=${VOICE_TOTAL}`);
print(`  sms_total=${SMS_TOTAL}`);
print(`  reset_balance=${RESET_BALANCE}`);
print("═══════════════════════════════════════════");
