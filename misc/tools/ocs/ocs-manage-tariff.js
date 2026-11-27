/*
 * OCS Tariff Plan Management Script
 *
 * Usage:
 *   OCS_ACTION=list_plans   mongosh xcloud misc/tools/ocs-manage-tariff.js
 *   OCS_ACTION=list_rules   OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs-manage-tariff.js
 *   OCS_ACTION=check_rules  OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs-manage-tariff.js
 *   OCS_ACTION=upsert_rule  OCS_PLAN_ID=... OCS_RULE_ID=... OCS_APN=... ... mongosh xcloud misc/tools/ocs-manage-tariff.js
 *   OCS_ACTION=disable_rule OCS_PLAN_ID=... OCS_RULE_ID=... ... mongosh xcloud misc/tools/ocs-manage-tariff.js
 *
 * Write safety:
 *   OCS_CONFIRM_TARIFF=1 required for upsert_rule / disable_rule
 *   Without it, only dry-run output is produced.
 *
 * Environment variables:
 *   OCS_ACTION              - list_plans | list_rules | check_rules | upsert_rule | disable_rule
 *   OCS_PLAN_ID             - Plan ID (required for list_rules, check_rules, upsert_rule, disable_rule)
 *   OCS_RULE_ID             - Rule ID (required for upsert_rule, disable_rule)
 *   OCS_APN                 - APN name (required for upsert_rule)
 *   OCS_RATING_GROUP        - Rating Group (default: 0)
 *   OCS_SERVICE_IDENTIFIER  - Service Identifier (default: 0)
 *   OCS_CHARGING_TYPE       - data_volume | free | voice_time (required for upsert_rule)
 *   OCS_UNIT               - octets | seconds (default: octets, use seconds for voice_time)
 *   OCS_QUOTA_PER_GRANT     - Quota per grant in bytes (default: 10485760)
 *   OCS_VALIDITY_TIME       - Validity time in seconds (default: 300)
 *   OCS_VOLUME_THRESHOLD    - Volume threshold in bytes (default: 8388608)
 *   OCS_PRIORITY            - Rule priority (default: 100)
 *   OCS_INCLUDE_DISABLED    - Set to "1" to include disabled rules in list_rules
 *   OCS_CONFIRM_TARIFF      - Set to "1" to execute write operations
 *   OCS_OPERATOR            - Operator name for audit (default: "unknown")
 *   OCS_REASON              - Reason for audit (default: "tariff management")
 */

// ─────────────────────────────────────────────
// Environment
// ─────────────────────────────────────────────
const ACTION = (typeof process !== "undefined" && process.env && process.env.OCS_ACTION)
    ? process.env.OCS_ACTION : "";

const PLAN_ID = (typeof process !== "undefined" && process.env && process.env.OCS_PLAN_ID)
    ? process.env.OCS_PLAN_ID : "";

const RULE_ID = (typeof process !== "undefined" && process.env && process.env.OCS_RULE_ID)
    ? process.env.OCS_RULE_ID : "";

const APN = (typeof process !== "undefined" && process.env && process.env.OCS_APN)
    ? process.env.OCS_APN : "";

const RATING_GROUP = (typeof process !== "undefined" && process.env && process.env.OCS_RATING_GROUP)
    ? Number(process.env.OCS_RATING_GROUP) : 0;

const SERVICE_IDENTIFIER = (typeof process !== "undefined" && process.env && process.env.OCS_SERVICE_IDENTIFIER)
    ? Number(process.env.OCS_SERVICE_IDENTIFIER) : 0;

const CHARGING_TYPE = (typeof process !== "undefined" && process.env && process.env.OCS_CHARGING_TYPE)
    ? process.env.OCS_CHARGING_TYPE : "";

const UNIT = (typeof process !== "undefined" && process.env && process.env.OCS_UNIT)
    ? process.env.OCS_UNIT : "octets";

const QUOTA_PER_GRANT = (typeof process !== "undefined" && process.env && process.env.OCS_QUOTA_PER_GRANT)
    ? Number(process.env.OCS_QUOTA_PER_GRANT) : 10485760;

const VALIDITY_TIME = (typeof process !== "undefined" && process.env && process.env.OCS_VALIDITY_TIME)
    ? Number(process.env.OCS_VALIDITY_TIME) : 300;

const VOLUME_THRESHOLD = (typeof process !== "undefined" && process.env && process.env.OCS_VOLUME_THRESHOLD)
    ? Number(process.env.OCS_VOLUME_THRESHOLD) : 8388608;

const PRIORITY = (typeof process !== "undefined" && process.env && process.env.OCS_PRIORITY)
    ? Number(process.env.OCS_PRIORITY) : 100;

const INCLUDE_DISABLED = (typeof process !== "undefined" && process.env && process.env.OCS_INCLUDE_DISABLED === "1");

const CONFIRM = (typeof process !== "undefined" && process.env && process.env.OCS_CONFIRM_TARIFF === "1");

const OPERATOR = (typeof process !== "undefined" && process.env && process.env.OCS_OPERATOR)
    ? process.env.OCS_OPERATOR : "unknown";

const REASON = (typeof process !== "undefined" && process.env && process.env.OCS_REASON)
    ? process.env.OCS_REASON : "tariff management";

const NOW = new Date().toISOString();

const VALID_CHARGING_TYPES = ["data_volume", "free", "voice_time", "sms_event"];
const VALID_UNITS = ["octets", "seconds", "events"];
const DEFAULT_RULES = ["internet_rg1001_si1", "ims_rg2001_si2", "voice_rg3001_si1", "sms_rg4001_si1"];

// ─────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────
function log_ok(msg) { print(`[OK] ${msg}`); }
function log_err(msg) { print(`[ERR] ${msg}`); }
function log_warn(msg) { print(`[WARN] ${msg}`); }
function log_info(msg) { print(`[INFO] ${msg}`); }
function log_dry(msg) { print(`[DRY-RUN] ${msg}`); }

function get_plan(plan_id) {
    return db.ocs_tariff_plans.findOne({ plan_id: plan_id });
}

function get_rule(plan, rule_id) {
    if (!plan || !plan.rules) return null;
    return plan.rules.find(r => r.rule_id === rule_id) || null;
}

function rule_to_string(r) {
    if (!r) return "(null)";
    return `rule_id=${r.rule_id} apn=${r.apn} rg=${r.rating_group || 0} si=${r.service_identifier || 0} ` +
           `charging=${r.charging_type} unit=${r.unit || "octets"} quota=${r.quota_per_grant || 0} validity=${r.validity_time || 0} ` +
           `threshold=${r.volume_threshold || 0} priority=${r.priority || 0} status=${r.status || "active"}`;
}

// ─────────────────────────────────────────────
// Action 1: list_plans
// ─────────────────────────────────────────────
function action_list_plans() {
    const plans = db.ocs_tariff_plans.find().toArray();
    if (plans.length === 0) {
        log_info("No tariff plans found.");
        return;
    }

    print("┌─────────────────────────────┬────────┬──────────┬─────────────┬───────────────────────┬───────────────────────┐");
    print("│ plan_id                     │ status │ rules    │ active      │ created_at            │ updated_at            │");
    print("├─────────────────────────────┼────────┼──────────┼─────────────┼───────────────────────┼───────────────────────┤");

    for (const p of plans) {
        const total = (p.rules || []).length;
        const active = (p.rules || []).filter(r => (r.status || "active") === "active").length;
        const pid = (p.plan_id || "").padEnd(27);
        const st = (p.status || "active").padEnd(6);
        const tc = String(total).padStart(4);
        const ac = String(active).padStart(5);
        const ca = (p.created_at || "").toString().substring(0, 21).padEnd(21);
        const ua = (p.updated_at || "").toString().substring(0, 21).padEnd(21);
        print(`│ ${pid} │ ${st} │ ${tc}     │ ${ac}        │ ${ca} │ ${ua} │`);
    }

    print("└─────────────────────────────┴────────┴──────────┴─────────────┴───────────────────────┴───────────────────────┘");
    log_ok(`${plans.length} tariff plan(s) found.`);
}

// ─────────────────────────────────────────────
// Action 2: list_rules
// ─────────────────────────────────────────────
function action_list_rules() {
    if (!PLAN_ID) {
        log_err("OCS_PLAN_ID is required for list_rules.");
        return;
    }

    const plan = get_plan(PLAN_ID);
    if (!plan) {
        log_err(`Plan not found: ${PLAN_ID}`);
        return;
    }

    let rules = plan.rules || [];
    if (!INCLUDE_DISABLED) {
        rules = rules.filter(r => (r.status || "active") === "active");
    }

    if (rules.length === 0) {
        log_info(`No ${INCLUDE_DISABLED ? "" : "active "}rules found for plan ${PLAN_ID}.`);
        return;
    }

    print(`Plan: ${PLAN_ID}  (${rules.length} ${INCLUDE_DISABLED ? "total" : "active"} rule(s))`);
    print("");
    print("┌──────────────────────────────┬────────────┬─────┬─────┬──────────────┬──────────┬──────────────┬──────┬──────────┬────────┐");
    print("│ rule_id                      │ apn        │ rg  │ si  │ charging     │ unit     │ quota_grant  │ vt   │ thr      │ pri    │");
    print("├──────────────────────────────┼────────────┼─────┼─────┼──────────────┼──────────┼──────────────┼──────┼──────────┼────────┤");

    for (const r of rules) {
        const rid = (r.rule_id || "").padEnd(28);
        const apn = (r.apn || "").padEnd(10);
        const rg = String(r.rating_group || 0).padStart(3);
        const si = String(r.service_identifier || 0).padStart(3);
        const ct = (r.charging_type || "").padEnd(12);
        const un = (r.unit || "octets").padEnd(8);
        const qg = String(r.quota_per_grant || 0).padStart(12);
        const vt = String(r.validity_time || 0).padStart(4);
        const th = String(r.volume_threshold || 0).padStart(8);
        const pr = String(r.priority || 0).padStart(6);
        const st = (r.status || "active") !== "active" ? " [DISABLED]" : "";
        print(`│ ${rid} │ ${apn} │ ${rg} │ ${si} │ ${ct} │ ${un} │ ${qg} │ ${vt} │ ${th} │ ${pr} │${st}`);
    }

    print("└──────────────────────────────┴────────────┴─────┴─────┴──────────────┴──────────┴──────────────┴──────┴──────────┴────────┘");
    log_ok(`${rules.length} rule(s) listed.`);
}

// ─────────────────────────────────────────────
// Action 3: check_rules
// ─────────────────────────────────────────────
function action_check_rules() {
    if (!PLAN_ID) {
        log_err("OCS_PLAN_ID is required for check_rules.");
        return { ok: false, errors: 1, warnings: 0 };
    }

    const plan = get_plan(PLAN_ID);
    if (!plan) {
        log_err(`Plan not found: ${PLAN_ID}`);
        return { ok: false, errors: 1, warnings: 0 };
    }

    let checkErrors = 0;
    let checkWarnings = 0;
    const checks = [];

    const allRules = plan.rules || [];
    const activeRules = allRules.filter(r => (r.status || "active") === "active");

    // Check 1: rule_id unique
    {
        const seen = new Map();
        let dupes = 0;
        for (const r of allRules) {
            const id = r.rule_id || "(no rule_id)";
            seen.set(id, (seen.get(id) || 0) + 1);
        }
        for (const [id, count] of seen) {
            if (count > 1) {
                log_err(`rule_id "${id}" appears ${count} times.`);
                dupes++;
                checkErrors++;
            }
        }
        checks.push({ name: "rule_id_unique", status: dupes === 0 ? "ok" : "error", errors: dupes });
    }

    // Check 2: apn exists
    {
        let missing = 0;
        for (const r of activeRules) {
            if (!r.apn || r.apn.trim() === "") {
                log_err(`rule_id=${r.rule_id} has empty apn.`);
                missing++;
                checkErrors++;
            }
        }
        checks.push({ name: "apn_exists", status: missing === 0 ? "ok" : "error", errors: missing });
    }

    // Check 3: charging_type valid
    {
        let invalid = 0;
        for (const r of activeRules) {
            if (!VALID_CHARGING_TYPES.includes(r.charging_type)) {
                log_err(`rule_id=${r.rule_id} invalid charging_type="${r.charging_type}" (expected: ${VALID_CHARGING_TYPES.join(", ")})`);
                invalid++;
                checkErrors++;
            }
        }
        checks.push({ name: "charging_type_valid", status: invalid === 0 ? "ok" : "error", errors: invalid });
    }

    // Check 4: data_volume rule has quota fields
    {
        let missing = 0;
        for (const r of activeRules) {
            if (r.charging_type === "data_volume") {
                if (!r.quota_per_grant || Number(r.quota_per_grant) <= 0) {
                    log_err(`rule_id=${r.rule_id} charging_type=data_volume but quota_per_grant=${r.quota_per_grant || 0}`);
                    missing++;
                    checkErrors++;
                }
                if (!r.validity_time || Number(r.validity_time) <= 0) {
                    log_err(`rule_id=${r.rule_id} charging_type=data_volume but validity_time=${r.validity_time || 0}`);
                    missing++;
                    checkErrors++;
                }
                if (!r.volume_threshold || Number(r.volume_threshold) <= 0) {
                    log_err(`rule_id=${r.rule_id} charging_type=data_volume but volume_threshold=${r.volume_threshold || 0}`);
                    missing++;
                    checkErrors++;
                }
            }
        }
        checks.push({ name: "data_volume_quota_fields", status: missing === 0 ? "ok" : "error", errors: missing });
    }

    // Check 4b: voice_time rule has quota fields
    {
        let missing = 0;
        for (const r of activeRules) {
            if (r.charging_type === "voice_time") {
                if (!r.quota_per_grant || Number(r.quota_per_grant) <= 0) {
                    log_err(`rule_id=${r.rule_id} charging_type=voice_time but quota_per_grant=${r.quota_per_grant || 0}`);
                    missing++;
                    checkErrors++;
                }
                if (!r.validity_time || Number(r.validity_time) <= 0) {
                    log_err(`rule_id=${r.rule_id} charging_type=voice_time but validity_time=${r.validity_time || 0}`);
                    missing++;
                    checkErrors++;
                }
                if (r.unit !== "seconds") {
                    log_warn(`rule_id=${r.rule_id} charging_type=voice_time but unit="${r.unit || ""}" (expected: seconds)`);
                    checkWarnings++;
                }
            }
        }
        checks.push({ name: "voice_time_quota_fields", status: missing === 0 ? "ok" : "error", errors: missing });
    }

    // Check 4d: sms_event quota fields
    {
        let missing = 0;
        for (const r of activeRules) {
            if (r.charging_type !== "sms_event") continue;
            if (!r.quota_per_grant || Number(r.quota_per_grant) <= 0) {
                log_err(`rule_id=${r.rule_id} charging_type=sms_event but quota_per_grant=${r.quota_per_grant || 0}`);
                missing++;
                checkErrors++;
            }
            if (r.unit !== "events") {
                log_warn(`rule_id=${r.rule_id} charging_type=sms_event but unit="${r.unit || ""}" (expected: events)`);
                checkWarnings++;
            }
        }
        checks.push({ name: "sms_event_fields", status: missing === 0 ? "ok" : "error", errors: missing });
    }

    // Check 5: free rule note
    {
        let freeCount = 0;
        for (const r of activeRules) {
            if (r.charging_type === "free") {
                freeCount++;
            }
        }
        if (freeCount > 0) {
            log_info(`${freeCount} free rule(s) found — will not create data_volume reservation.`);
        }
        checks.push({ name: "free_rule_note", status: "ok", errors: 0, note: `${freeCount} free rule(s)` });
    }

    // Check 6: duplicate matching rules
    {
        let dupes = 0;
        // Group by (apn, rating_group, service_identifier) for active rules
        const matchMap = new Map();
        for (const r of activeRules) {
            const apn = r.apn || "";
            const rg = Number(r.rating_group || 0);
            const si = Number(r.service_identifier || 0);

            // Exact match: apn+rg+si
            if (rg > 0 && si > 0) {
                const key1 = `${apn}|${rg}|${si}`;
                const existing1 = matchMap.get(key1);
                if (existing1) {
                    log_err(`duplicate match: rule_id=${existing1.rule_id} and rule_id=${r.rule_id} both match apn=${apn} rg=${rg} si=${si}`);
                    dupes++;
                    checkErrors++;
                }
                matchMap.set(key1, r);
            }

            // Partial match: apn+rg (rg>0, si=0)
            if (rg > 0) {
                const key2 = `${apn}|${rg}|*`;
                const existing2 = matchMap.get(key2);
                if (existing2) {
                    log_warn(`overlap: rule_id=${existing2.rule_id} and rule_id=${r.rule_id} both match apn=${apn} rg=${rg} (different si)`);
                    checkWarnings++;
                } else {
                    matchMap.set(key2, r);
                }
            }

            // APN-only: apn (rg=0)
            if (rg === 0) {
                const key3 = `${apn}|*|*`;
                const existing3 = matchMap.get(key3);
                if (existing3) {
                    log_err(`duplicate match: rule_id=${existing3.rule_id} and rule_id=${r.rule_id} both match apn=${apn} (apn-only)`);
                    dupes++;
                    checkErrors++;
                }
                matchMap.set(key3, r);
            }
        }
        checks.push({ name: "no_duplicate_match", status: dupes === 0 ? "ok" : "error", errors: dupes });
    }

    // Check 7: default internet rule exists
    {
        let found = false;
        for (const r of activeRules) {
            if (r.apn === "internet" && r.charging_type === "data_volume") {
                found = true;
                break;
            }
        }
        if (!found) {
            log_err("No active data_volume rule for APN=internet. CCR-I for internet will fail.");
            checkErrors++;
        }
        checks.push({ name: "default_internet_rule", status: found ? "ok" : "error", errors: found ? 0 : 1 });
    }

    // Check 8: default ims rule exists
    {
        let found = false;
        for (const r of activeRules) {
            if (r.apn === "ims" && r.charging_type === "free") {
                found = true;
                break;
            }
        }
        if (!found) {
            log_err("No active free rule for APN=ims. CCR-I for IMS will fail.");
            checkErrors++;
        }
        checks.push({ name: "default_ims_rule", status: found ? "ok" : "error", errors: found ? 0 : 1 });
    }

    // Check 9: priority is numeric
    {
        let bad = 0;
        for (const r of allRules) {
            if (r.priority !== undefined && r.priority !== null && isNaN(Number(r.priority))) {
                log_err(`rule_id=${r.rule_id} priority is not numeric: "${r.priority}"`);
                bad++;
                checkErrors++;
            }
        }
        checks.push({ name: "priority_numeric", status: bad === 0 ? "ok" : "error", errors: bad });
    }

    // Check 10: disabled rules note
    {
        const disabled = allRules.filter(r => (r.status || "active") === "disabled");
        if (disabled.length > 0) {
            log_info(`${disabled.length} disabled rule(s) found (not participating in matching).`);
            for (const r of disabled) {
                log_info(`  disabled: rule_id=${r.rule_id} apn=${r.apn}`);
            }
        }
        checks.push({ name: "disabled_rules_note", status: "ok", errors: 0, note: `${disabled.length} disabled rule(s)` });
    }

    const result = {
        ok: checkErrors === 0,
        errors: checkErrors,
        warnings: checkWarnings,
        plan_id: PLAN_ID,
        checks: checks
    };

    print("");
    print(JSON.stringify({ tariff_check: result }, null, 2));

    if (checkErrors === 0) {
        log_ok(`check_rules passed (0 errors, ${checkWarnings} warnings).`);
    } else {
        log_err(`check_rules failed (${checkErrors} errors, ${checkWarnings} warnings).`);
    }

    return result;
}

// ─────────────────────────────────────────────
// Action 4: upsert_rule
// ─────────────────────────────────────────────
function action_upsert_rule() {
    if (!PLAN_ID) {
        log_err("OCS_PLAN_ID is required for upsert_rule.");
        return;
    }
    if (!RULE_ID) {
        log_err("OCS_RULE_ID is required for upsert_rule.");
        return;
    }
    if (!APN) {
        log_err("OCS_APN is required for upsert_rule.");
        return;
    }
    if (!CHARGING_TYPE) {
        log_err("OCS_CHARGING_TYPE is required for upsert_rule.");
        return;
    }
    if (!VALID_CHARGING_TYPES.includes(CHARGING_TYPE)) {
        log_err(`OCS_CHARGING_TYPE="${CHARGING_TYPE}" invalid. Expected: ${VALID_CHARGING_TYPES.join(", ")}`);
        return;
    }
    if (!VALID_UNITS.includes(UNIT)) {
        log_err(`OCS_UNIT="${UNIT}" invalid. Expected: ${VALID_UNITS.join(", ")}`);
        return;
    }
    if ((CHARGING_TYPE === "data_volume" || CHARGING_TYPE === "voice_time") && QUOTA_PER_GRANT <= 0) {
        log_err("OCS_QUOTA_PER_GRANT must be > 0 for data_volume/voice_time charging.");
        return;
    }

    const plan = get_plan(PLAN_ID);
    if (!plan) {
        log_err(`Plan not found: ${PLAN_ID}`);
        return;
    }

    // Pre-check
    log_info("Running pre-check...");
    print("");
    const preCheck = action_check_rules();
    print("");

    // Build new rule
    const newRule = {
        rule_id: RULE_ID,
        apn: APN,
        rating_group: NumberLong(String(RATING_GROUP)),
        service_identifier: NumberLong(String(SERVICE_IDENTIFIER)),
        unit: UNIT,
        quota_per_grant: NumberLong(String(QUOTA_PER_GRANT)),
        validity_time: VALIDITY_TIME,
        volume_threshold: NumberLong(String(VOLUME_THRESHOLD)),
        charging_type: CHARGING_TYPE,
        priority: PRIORITY,
        status: "active"
    };

    // Find existing rule
    const existingRule = get_rule(plan, RULE_ID);
    const isUpdate = existingRule !== null;

    log_info(`${isUpdate ? "Update" : "Insert"} rule:`);
    print(`  ${rule_to_string(newRule)}`);
    if (isUpdate) {
        print(`  Before: ${rule_to_string(existingRule)}`);
    }

    if (!CONFIRM) {
        log_dry("OCS_CONFIRM_TARIFF=1 not set. No changes written.");
        log_dry(`Would ${isUpdate ? "update" : "insert"} rule_id=${RULE_ID} in plan_id=${PLAN_ID}`);
        return;
    }

    // Execute upsert
    let result;
    if (isUpdate) {
        // Update existing rule in the array
        result = db.ocs_tariff_plans.updateOne(
            { plan_id: PLAN_ID, "rules.rule_id": RULE_ID },
            {
                $set: {
                    "rules.$.apn": newRule.apn,
                    "rules.$.rating_group": newRule.rating_group,
                    "rules.$.service_identifier": newRule.service_identifier,
                    "rules.$.unit": newRule.unit,
                    "rules.$.quota_per_grant": newRule.quota_per_grant,
                    "rules.$.validity_time": newRule.validity_time,
                    "rules.$.volume_threshold": newRule.volume_threshold,
                    "rules.$.charging_type": newRule.charging_type,
                    "rules.$.priority": newRule.priority,
                    "rules.$.status": newRule.status,
                    updated_at: NOW
                }
            }
        );
    } else {
        // Insert new rule into the array
        result = db.ocs_tariff_plans.updateOne(
            { plan_id: PLAN_ID },
            {
                $push: { rules: newRule },
                $set: { updated_at: NOW }
            }
        );
    }

    if (result.modifiedCount > 0 || result.matchedCount > 0) {
        log_ok(`${isUpdate ? "Updated" : "Inserted"} rule_id=${RULE_ID} in plan_id=${PLAN_ID}`);

        // Post-check
        log_info("Running post-check...");
        print("");
        action_check_rules();
        print("");

        // Audit event
        db.ocs_events.insertOne({
            event_type: "tariff_rule_upsert",
            plan_id: PLAN_ID,
            rule_id: RULE_ID,
            before: existingRule || null,
            after: newRule,
            operator: OPERATOR,
            reason: REASON,
            created_at: NOW
        });
        log_ok("Audit event written to ocs_events.");
    } else {
        log_err(`Failed to ${isUpdate ? "update" : "insert"} rule. No document matched.`);
    }
}

// ─────────────────────────────────────────────
// Action 5: disable_rule
// ─────────────────────────────────────────────
function action_disable_rule() {
    if (!PLAN_ID) {
        log_err("OCS_PLAN_ID is required for disable_rule.");
        return;
    }
    if (!RULE_ID) {
        log_err("OCS_RULE_ID is required for disable_rule.");
        return;
    }

    const plan = get_plan(PLAN_ID);
    if (!plan) {
        log_err(`Plan not found: ${PLAN_ID}`);
        return;
    }

    const existingRule = get_rule(plan, RULE_ID);
    if (!existingRule) {
        log_err(`Rule not found: rule_id=${RULE_ID} in plan_id=${PLAN_ID}`);
        return;
    }

    if ((existingRule.status || "active") === "disabled") {
        log_warn(`Rule already disabled: rule_id=${RULE_ID}`);
        return;
    }

    // Check if this is a default rule
    const isDefault = DEFAULT_RULES.includes(RULE_ID);
    if (isDefault) {
        log_warn(`⚠ rule_id=${RULE_ID} is a DEFAULT rule!`);
        log_warn(`Disabling it may break charging for APN=${existingRule.apn}.`);
    }

    log_info("Current rule:");
    print(`  ${rule_to_string(existingRule)}`);
    print("");

    // Simulate disable and check
    log_info("Simulating disable and running check_rules...");
    print("");

    // Temporarily mark as disabled for check
    const origStatus = existingRule.status;
    existingRule.status = "disabled";

    // Run checks manually (can't modify DB for dry-run check)
    let simErrors = 0;
    const activeRules = (plan.rules || []).filter(r => {
        if (r.rule_id === RULE_ID) return false; // exclude the rule being disabled
        return (r.status || "active") === "active";
    });

    // Check default internet rule
    const hasInternet = activeRules.some(r => r.apn === "internet" && r.charging_type === "data_volume");
    if (!hasInternet) {
        log_err("After disable: No active data_volume rule for APN=internet!");
        simErrors++;
    }

    // Check default ims rule
    const hasIms = activeRules.some(r => r.apn === "ims" && r.charging_type === "free");
    if (!hasIms) {
        log_err("After disable: No active free rule for APN=ims!");
        simErrors++;
    }

    // Restore
    existingRule.status = origStatus;

    if (simErrors > 0) {
        log_err(`Cannot disable rule_id=${RULE_ID}: would cause ${simErrors} check error(s).`);
        log_err("Disable rejected to protect default rules.");
        return;
    }

    if (isDefault) {
        log_warn("Proceeding with default rule disable (operator acknowledged).");
    }

    if (!CONFIRM) {
        log_dry("OCS_CONFIRM_TARIFF=1 not set. No changes written.");
        log_dry(`Would disable rule_id=${RULE_ID} in plan_id=${PLAN_ID}`);
        return;
    }

    // Execute disable
    const result = db.ocs_tariff_plans.updateOne(
        { plan_id: PLAN_ID, "rules.rule_id": RULE_ID },
        {
            $set: {
                "rules.$.status": "disabled",
                updated_at: NOW
            }
        }
    );

    if (result.modifiedCount > 0) {
        log_ok(`Disabled rule_id=${RULE_ID} in plan_id=${PLAN_ID}`);

        // Post-check
        log_info("Running post-check...");
        print("");
        action_check_rules();
        print("");

        // Audit event
        db.ocs_events.insertOne({
            event_type: "tariff_rule_disable",
            plan_id: PLAN_ID,
            rule_id: RULE_ID,
            before: existingRule,
            after: { ...existingRule, status: "disabled" },
            operator: OPERATOR,
            reason: REASON,
            created_at: NOW
        });
        log_ok("Audit event written to ocs_events.");
    } else {
        log_err("Failed to disable rule. No document matched.");
    }
}

// ─────────────────────────────────────────────
// Main
// ─────────────────────────────────────────────
print("═══════════════════════════════════════════");
print(" OCS Tariff Plan Management");
print(` Action: ${ACTION || "(not specified)"}`);
print(` Time: ${NOW}`);
print(` Confirm: ${CONFIRM ? "YES" : "NO (dry-run)"}`);
print("═══════════════════════════════════════════");
print("");

switch (ACTION) {
    case "list_plans":
        action_list_plans();
        break;
    case "list_rules":
        action_list_rules();
        break;
    case "check_rules":
        action_check_rules();
        break;
    case "upsert_rule":
        action_upsert_rule();
        break;
    case "disable_rule":
        action_disable_rule();
        break;
    default:
        log_err(`Unknown OCS_ACTION: "${ACTION}"`);
        print("");
        print("Valid actions:");
        print("  list_plans    - List all tariff plans");
        print("  list_rules    - List rules for a plan");
        print("  check_rules   - Validate rules for consistency");
        print("  upsert_rule   - Add or update a rule (dry-run by default)");
        print("  disable_rule  - Disable a rule (dry-run by default)");
        print("");
        print("Examples:");
        print("  OCS_ACTION=list_plans mongosh xcloud misc/tools/ocs-manage-tariff.js");
        print("  OCS_ACTION=list_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs-manage-tariff.js");
        print("  OCS_ACTION=check_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs-manage-tariff.js");
        break;
}

print("");
print("═══════════════════════════════════════════");
print(" Done");
print("═══════════════════════════════════════════");
