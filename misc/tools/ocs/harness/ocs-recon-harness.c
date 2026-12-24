/*
 * Copyright (C) 2026 by YGone
 *
 * ocs-recon-harness — reconciliation / repair-review test harness.
 *
 * Links the production libocs and exercises the reconciliation history,
 * repair review and scan-overlap code paths directly. It replaces the two
 * test-only facilities that used to be reachable from the production HTTP
 * surface:
 *
 *   - the ?synthetic=1 review generator (repair-review.c)
 *   - /reconciliation/scan-overlap-test
 *
 * Usage: ocs-recon-harness <scenario>
 *
 *   review-closure   review recommendation matrix, no database required
 *   scan-overlap     concurrent scan overlap guard, no database required
 *   repair-guard     repair apply eligibility, no database required
 *   history-db       anomaly history + isolation switch (needs
 *                    OCS_TEST_MONGODB_URI)
 *
 * The database name in OCS_TEST_MONGODB_URI must be an explicit test
 * namespace; production database names are refused.
 *
 * Exit status: 0 = all checks passed, 1 = at least one check failed,
 *              2 = harness/environment error.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ogs-core.h"
#include "ogs-dbi.h"

#include "ocs-context.h"
#include "ocs-db.h"
#include "ocs-gy-service.h"
#include "ocs-gy-exec.h"
#include "reconciliation-history.h"
#include "reconciliation-scanner.h"
#include "repair-engine.h"
#include "repair-review.h"
#include "ocs-sms-op.h"
#include "ocs-harness-isolation.h"

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

static int checks_done;
static int checks_failed;

#define CHECK(cond, ...)                                                  \
    do {                                                                  \
        checks_done++;                                                    \
        if (cond) {                                                       \
            printf("  [PASS] ");                                          \
            printf(__VA_ARGS__);                                          \
            printf("\n");                                                 \
        } else {                                                          \
            checks_failed++;                                              \
            printf("  [FAIL] ");                                          \
            printf(__VA_ARGS__);                                          \
            printf("\n");                                                 \
        }                                                                 \
    } while (0)

/* ── helpers ─────────────────────────────────────────────────────── */

static bool has_reason(const ocs_repair_review_t *review, const char *reason)
{
    for (int i = 0; i < review->blocked_reason_count; i++) {
        if (strcmp(review->blocked_reasons[i], reason) == 0)
            return true;
    }
    return false;
}

static void gen(ocs_repair_action_type_t action,
        ocs_repair_confidence_t conf, ocs_repair_exec_safety_t exec,
        bool auto_allowed, bool manual_allowed,
        ocs_repair_review_t *review)
{
    memset(review, 0, sizeof(*review));
    ocs_repair_review_generate_from_plan(action, conf, exec,
            OCS_REPAIR_APP_CAS_SINGLE, auto_allowed, manual_allowed,
            "ocs_balances", "doc-1", review);
}

/* ── review-closure ──────────────────────────────────────────────── */

static void scenario_review_closure(void)
{
    ocs_repair_review_t review;

    /* Default production guard: no engine init means apply is blocked. */
    CHECK(!ocs_repair_is_apply_allowed(),
            "default state blocks repair apply");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_PROVEN,
            OCS_REPAIR_EXEC_SAFE_AUTO, true, true, &review);
    CHECK(review.recommendation == OCS_REVIEW_PRODUCTION_BLOCKED,
            "PROVEN+SAFE_AUTO is PRODUCTION_APPLY_DISABLED in production");
    CHECK(has_reason(&review, "PRODUCTION_APPLY_DISABLED"),
            "production block records its reason");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_HIGH,
            OCS_REPAIR_EXEC_SAFE_AUTO, true, true, &review);
    CHECK(review.recommendation != OCS_REVIEW_AUTO_ELIGIBLE,
            "HIGH_CONFIDENCE is never AUTO_ELIGIBLE");
    CHECK(has_reason(&review, "HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO"),
            "HIGH+SAFE_AUTO records HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_HIGH,
            OCS_REPAIR_EXEC_SAFE_AUTO, true, false, &review);
    CHECK(review.recommendation == OCS_REVIEW_NO_SAFE_REPAIR,
            "HIGH+SAFE_AUTO without manual_allowed is NO_SAFE_REPAIR");
    CHECK(has_reason(&review, "MANUAL_NOT_ALLOWED"),
            "manual=false records MANUAL_NOT_ALLOWED");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_HIGH,
            OCS_REPAIR_EXEC_SAFE_MANUAL, true, true, &review);
    CHECK(review.recommendation == OCS_REVIEW_MANUAL_REVIEW_REQUIRED,
            "HIGH+SAFE_MANUAL is MANUAL_REVIEW_REQUIRED");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_PROVEN,
            OCS_REPAIR_EXEC_SAFE_MANUAL, true, true, &review);
    CHECK(review.recommendation == OCS_REVIEW_MANUAL_REVIEW_REQUIRED,
            "PROVEN+SAFE_MANUAL is MANUAL_REVIEW_REQUIRED");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_AMBIGUOUS,
            OCS_REPAIR_EXEC_NOT_SAFE, true, true, &review);
    CHECK(review.recommendation == OCS_REVIEW_NO_SAFE_REPAIR,
            "AMBIGUOUS+NOT_SAFE is NO_SAFE_REPAIR");

    /* Stable identity and JSON shape */
    ocs_repair_review_t a, b;
    gen(OCS_REPAIR_ACTION_RESERVATION_STATE, OCS_REPAIR_CONFIDENCE_PROVEN,
            OCS_REPAIR_EXEC_SAFE_MANUAL, true, true, &a);
    gen(OCS_REPAIR_ACTION_RESERVATION_STATE, OCS_REPAIR_CONFIDENCE_PROVEN,
            OCS_REPAIR_EXEC_SAFE_MANUAL, true, true, &b);
    CHECK(strcmp(a.review_id, b.review_id) == 0,
            "review_id is stable across regeneration");

    char json[16384];
    size_t n = ocs_repair_review_json(&a, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"review_id\"") &&
            strstr(json, "\"recommendation\"") &&
            strstr(json, "PENDING_REVIEW"),
            "review JSON keeps review_id/recommendation/state");

    /* Explicit non-production override — harness process only. */
    ocs_repair_engine_term();
    ocs_repair_engine_init(false, NULL);
    CHECK(ocs_repair_is_apply_allowed(),
            "explicit non-production override allows apply");

    gen(OCS_REPAIR_ACTION_BALANCE_DELTA, OCS_REPAIR_CONFIDENCE_PROVEN,
            OCS_REPAIR_EXEC_SAFE_AUTO, true, true, &review);
    CHECK(review.recommendation == OCS_REVIEW_AUTO_ELIGIBLE,
            "PROVEN+SAFE_AUTO is AUTO_ELIGIBLE only outside production");

    ocs_repair_engine_term();
}

/* ── scan-overlap ────────────────────────────────────────────────── */

static void scenario_scan_overlap(void)
{
    ocs_recon_scanner_init();

    int rv = ocs_recon_scanner_test_overlap(1200);
    CHECK(rv == 0, "overlap guard rejects a concurrent scan and releases the lock");

    ocs_recon_scanner_final();
}

/* ── repair-guard ────────────────────────────────────────────────── */

static void scenario_repair_guard(const char *uri)
{
    CHECK(!ocs_repair_is_apply_allowed(),
            "uninitialised engine blocks apply (production default)");

    ocs_repair_engine_term();
    ocs_repair_engine_init(true, NULL);
    CHECK(!ocs_repair_is_apply_allowed(),
            "production_disabled=true without test_db blocks apply");

    ocs_repair_engine_term();
    ocs_repair_engine_init(true, "ocs_recon_harness_decoy");
    CHECK(!ocs_repair_is_apply_allowed(),
            "configured test_db that does not match the connected database blocks apply");

    if (uri) {
        const char *db = ogs_mongoc()->name;
        ocs_repair_engine_term();
        ocs_repair_engine_init(true, db);
        CHECK(ocs_repair_is_apply_allowed(),
                "test_db equal to the connected test database allows apply");
    }

    ocs_repair_engine_term();
}

/* ── history-db ──────────────────────────────────────────────────── */

static void scenario_history_db(void)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    const char *db = ogs_mongoc()->name;
    const char *imsi = "999000000000901";
    const char *anomaly_id = "ocs-recon-harness-anomaly";

    mongoc_collection_t *coll = mongoc_client_get_collection(client, db,
            "ocs_reconciliation_anomalies");
    mongoc_collection_drop(coll, NULL);

    bson_t doc;
    bson_init(&doc);
    BSON_APPEND_UTF8(&doc, "anomaly_id", anomaly_id);
    BSON_APPEND_INT32(&doc, "type", OCS_ANOMALY_BALANCE_AVAILABLE_MISMATCH);
    BSON_APPEND_INT32(&doc, "severity_base", OCS_RECON_ERROR);
    BSON_APPEND_INT32(&doc, "severity_effective", OCS_RECON_ERROR);
    BSON_APPEND_INT32(&doc, "stabilization_state", OCS_RECON_STAB_TRANSIENT);
    BSON_APPEND_UTF8(&doc, "imsi", imsi);
    BSON_APPEND_UTF8(&doc, "session_id", "");
    BSON_APPEND_UTF8(&doc, "reservation_id", "");
    BSON_APPEND_UTF8(&doc, "extra_key", "");
    BSON_APPEND_INT32(&doc, "status", OCS_RECON_ANOMALY_OPEN);
    BSON_APPEND_INT64(&doc, "age_seconds", 42);
    BSON_APPEND_UTF8(&doc, "first_seen_at", "2026-12-01T00:00:00Z");
    BSON_APPEND_UTF8(&doc, "last_seen_at", "2026-12-01T00:00:42Z");
    BSON_APPEND_INT32(&doc, "observation_count", 3);
    BSON_APPEND_INT32(&doc, "consecutive_scans", 3);
    BSON_APPEND_INT32(&doc, "resolution_missing_scans", 0);
    BSON_APPEND_UTF8(&doc, "resolved_at", "");
    BSON_APPEND_INT32(&doc, "reopened_count", 0);
    BSON_APPEND_UTF8(&doc, "first_scan_id", "scan-1");
    BSON_APPEND_UTF8(&doc, "last_scan_id", "scan-3");

    bson_error_t error;
    bool inserted = mongoc_collection_insert_one(coll, &doc, NULL, NULL, &error);
    bson_destroy(&doc);
    CHECK(inserted, "fixture anomaly inserted into %s", db);

    ocs_recon_anomaly_history_t h;
    int rc = ocs_recon_history_get_by_anomaly_id(anomaly_id, &h);
    CHECK(rc == OGS_OK, "production history lookup finds the anomaly");
    CHECK(strcmp(h.imsi, imsi) == 0 && h.observation_count == 3,
            "history lookup returns the stored fields");

    ocs_recon_anomaly_history_t list[8];
    size_t count = 0;
    rc = ocs_recon_history_list(imsi, list, 8, &count);
    CHECK(rc == OGS_OK && count == 1 && strcmp(list[0].anomaly_id, anomaly_id) == 0,
            "production history list returns the anomaly for the IMSI");

    ocs_recon_anomaly_history_t switched;
    rc = ocs_recon_history_get_by_anomaly_id_db(anomaly_id, &switched, db);
    CHECK(rc == OGS_OK, "explicit test_db equal to the connected database still finds it");

    rc = ocs_recon_history_get_by_anomaly_id_db(anomaly_id, &switched,
            "ocs_recon_harness_decoy");
    CHECK(rc != OGS_OK, "explicit test_db switches the lookup away (decoy database)");

    count = 99;
    rc = ocs_recon_history_list_db(imsi, list, 8, &count,
            "ocs_recon_harness_decoy");
    CHECK(rc != OGS_OK || count == 0,
            "test_db list against a decoy database returns nothing");

    ocs_repair_review_t review;
    rc = ocs_repair_review_generate(anomaly_id, &review);
    CHECK(rc == OGS_OK && strcmp(review.anomaly_id, anomaly_id) == 0,
            "review generation reads the anomaly from the configured database");

    mongoc_collection_drop(coll, NULL);
    mongoc_collection_destroy(coll);
}


/* ── repair-cas ──────────────────────────────────────────────────── */

static int64_t bal_sms_used(const char *db, const char *id)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(client, db,
            "ocs_balances");
    bson_t *q = BCON_NEW("_id", BCON_UTF8(id));
    mongoc_cursor_t *cur = mongoc_collection_find_with_opts(coll, q, NULL, NULL);
    const bson_t *doc = NULL;
    int64_t used = -1;
    if (mongoc_cursor_next(cur, &doc)) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, doc, "sms_used"))
            used = bson_iter_as_int64(&it);
    }
    mongoc_cursor_destroy(cur);
    bson_destroy(q);
    mongoc_collection_destroy(coll);
    return used;
}

static int64_t coll_count(const char *db, const char *name, bson_t *filter)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(client, db, name);
    bson_error_t error;
    int64_t n = mongoc_collection_count_documents(coll, filter, NULL, NULL,
            NULL, &error);
    mongoc_collection_destroy(coll);
    return n;
}

static void plan_init(ocs_repair_plan_t *plan, const char *op_id,
        const char *expected, const char *desired,
        ocs_repair_confidence_t conf, ocs_repair_exec_safety_t exec,
        ocs_repair_app_mode_t mode, bool auto_allowed)
{
    memset(plan, 0, sizeof(*plan));
    snprintf(plan->repair_operation_id, sizeof(plan->repair_operation_id),
            "%s", op_id);
    snprintf(plan->anomaly_id, sizeof(plan->anomaly_id), "anomaly-cas");
    snprintf(plan->imsi, sizeof(plan->imsi), "999000000000911");
    snprintf(plan->target.collection, sizeof(plan->target.collection),
            "ocs_balances");
    snprintf(plan->target.document_id, sizeof(plan->target.document_id),
            "repair-cas-target");
    plan->action_type = OCS_REPAIR_ACTION_BALANCE_DELTA;
    plan->app_mode = mode;
    plan->confidence = conf;
    plan->exec_safety = exec;
    plan->automatic_allowed = auto_allowed;
    plan->manual_allowed = true;
    snprintf(plan->expected_before, sizeof(plan->expected_before), "%s", expected);
    snprintf(plan->desired_after, sizeof(plan->desired_after), "%s", desired);
}

static void scenario_repair_cas(void)
{
    const char *db = ogs_mongoc()->name;
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;

    mongoc_collection_t *bal = mongoc_client_get_collection(client, db,
            "ocs_balances");
    mongoc_collection_t *ops = mongoc_client_get_collection(client, db,
            "ocs_repair_operations");
    mongoc_collection_t *ev = mongoc_client_get_collection(client, db,
            "ocs_events");
    mongoc_collection_drop(bal, NULL);
    mongoc_collection_drop(ops, NULL);
    mongoc_collection_drop(ev, NULL);

    bson_t *doc = BCON_NEW(
            "_id", BCON_UTF8("repair-cas-target"),
            "imsi", BCON_UTF8("999000000000911"),
            "sms_total", BCON_INT64(10),
            "sms_used", BCON_INT64(1),
            "sms_available", BCON_INT64(9));
    bson_error_t error;
    CHECK(mongoc_collection_insert_one(bal, doc, NULL, NULL, &error),
            "fixture balance document inserted");
    bson_destroy(doc);
    mongoc_collection_destroy(bal);
    mongoc_collection_destroy(ops);
    mongoc_collection_destroy(ev);

    const char *expected = "{\"_id\":\"repair-cas-target\",\"sms_used\":1}";
    const char *desired = "{\"sms_used\":2}";
    ocs_repair_apply_result_t res;
    ocs_repair_plan_t plan;

    /* 1. No engine initialisation: production guard blocks before any write. */
    ocs_repair_engine_term();
    plan_init(&plan, "op-cas-prod", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_PRODUCTION_BLOCKED,
            "uninitialised engine blocks apply (PRODUCTION_BLOCKED)");
    CHECK(bal_sms_used(db, "repair-cas-target") == 1,
            "blocked apply leaves the target unchanged");

    /* 2. Configured test_db that is not the connected database. */
    ocs_repair_engine_init(true, "ocs_recon_harness_other");
    res = OCS_REPAIR_APPLY_ERROR;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_PRODUCTION_BLOCKED,
            "mismatched test_db still blocks apply");
    CHECK(bal_sms_used(db, "repair-cas-target") == 1,
            "mismatched test_db leaves the target unchanged");
    ocs_repair_engine_term();

    /* 3. Verified disposable environment: CAS applies to the target only. */
    CHECK(ocs_repair_engine_init(true, db) == OGS_OK,
            "engine initialised with the verified test database");
    res = OCS_REPAIR_APPLY_ERROR;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_OK, "eligible CAS plan applies (APPLIED)");
    CHECK(bal_sms_used(db, "repair-cas-target") == 2,
            "target document carries the desired value after apply");
    {
        bson_t *f = BCON_NEW("_id", BCON_UTF8("repair-cas-target"));
        CHECK(coll_count(db, "ocs_balances", f) == 1, "no extra target document");
        bson_destroy(f);
    }
    {
        bson_t *f = BCON_NEW("repair_operation_id", BCON_UTF8("op-cas-prod"));
        CHECK(coll_count(db, "ocs_repair_operations", f) == 1,
                "operation record written once");
        bson_destroy(f);
    }
    {
        bson_t *f = BCON_NEW("event_type", BCON_UTF8("repair_apply"),
                             "repair_operation_id", BCON_UTF8("op-cas-prod"));
        CHECK(coll_count(db, "ocs_events", f) == 1, "audit event written");
        bson_destroy(f);
    }
    {
        ocs_repair_operation_t op;
        CHECK(ocs_repair_get_operation("op-cas-prod", &op) == OGS_OK &&
                op.state == OCS_REPAIR_OP_APPLIED,
                "operation state is APPLIED");
    }

    /* 4. Duplicate attempt: no second mutation. */
    res = OCS_REPAIR_APPLY_ERROR;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_ALREADY_APPLIED,
            "duplicate operation is reported ALREADY_APPLIED (got %d)", (int)res);
    CHECK(bal_sms_used(db, "repair-cas-target") == 2,
            "duplicate attempt does not apply twice");
    {
        bson_t *f = BCON_NEW("event_type", BCON_UTF8("repair_apply"));
        CHECK(coll_count(db, "ocs_events", f) == 1,
                "duplicate attempt writes no second audit event");
        bson_destroy(f);
    }

    /* 5. Changed precondition: no mutation. */
    plan_init(&plan, "op-cas-stale", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_ERROR;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_PRECONDITION_CHANGED,
            "changed precondition is rejected");
    CHECK(bal_sms_used(db, "repair-cas-target") == 2,
            "rejected CAS leaves the document untouched");

    /* 6-9. Eligibility rejections never reach the database. */
    plan_init(&plan, "op-cas-amb", expected, desired,
            OCS_REPAIR_CONFIDENCE_AMBIGUOUS, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_NOT_ALLOWED, "AMBIGUOUS plan is rejected");

    plan_init(&plan, "op-cas-notsafe", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_NOT_SAFE,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_NOT_ALLOWED, "NOT_SAFE plan is rejected");

    plan_init(&plan, "op-cas-mode", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_TRANSACTION, true);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_MODE_NOT_SUPPORTED,
            "unsupported application mode is rejected");

    plan_init(&plan, "op-cas-noauto", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, false);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_NOT_ALLOWED,
            "ineligible automatic repair is rejected");

    CHECK(bal_sms_used(db, "repair-cas-target") == 2,
            "rejected plans leave the document untouched");
    {
        bson_t *f = BCON_NEW("state", BCON_INT32(OCS_REPAIR_OP_APPLIED));
        int64_t applied = coll_count(db, "ocs_repair_operations", f);
        CHECK(applied == 1,
                "only the eligible operation reached APPLIED (got %lld)",
                (long long)applied);
        bson_destroy(f);
    }

    ocs_repair_engine_term();
}

/* ── isolation-probe ─────────────────────────────────────────────── */

static int scenario_isolation_probe(void)
{
    const char *db = ogs_mongoc()->name;
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;

    mongoc_collection_t *coll = mongoc_client_get_collection(client, db,
            "ocs_reconciliation_anomalies");
    bson_t *doc = BCON_NEW(
            "anomaly_id", BCON_UTF8("isolation-probe-anomaly"),
            "imsi", BCON_UTF8("999000000000912"),
            "type", BCON_INT32(1),
            "status", BCON_INT32(0));
    bson_error_t error;
    bool ok = mongoc_collection_insert_one(coll, doc, NULL, NULL, &error);
    bson_destroy(doc);
    mongoc_collection_destroy(coll);

    CHECK(ok, "verified environment accepts a fixture write");
    return ok ? 0 : 1;
}


/* ── repair-index ────────────────────────────────────────────────── */

static void scenario_repair_index(void)
{
    const char *db = ogs_mongoc()->name;
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *ops = mongoc_client_get_collection(client, db,
            "ocs_repair_operations");
    const char *expected = "{\"_id\":\"repair-index-target\",\"sms_used\":1}";
    const char *desired = "{\"sms_used\":2}";
    ocs_repair_apply_result_t res;
    ocs_repair_plan_t plan;

    mongoc_collection_drop(ops, NULL);

    /* Target fixture for the eligible apply in case C. */
    {
        mongoc_collection_t *bal = mongoc_client_get_collection(client, db,
                "ocs_balances");
        mongoc_collection_drop(bal, NULL);
        bson_t *doc = BCON_NEW(
                "_id", BCON_UTF8("repair-index-target"),
                "imsi", BCON_UTF8("999000000000913"),
                "sms_total", BCON_INT64(10),
                "sms_used", BCON_INT64(1),
                "sms_available", BCON_INT64(9));
        bson_error_t error;
        mongoc_collection_insert_one(bal, doc, NULL, NULL, &error);
        bson_destroy(doc);
        mongoc_collection_destroy(bal);
    }

    /* A. Duplicate historical documents make the unique index impossible. */
    {
        bson_t *d1 = BCON_NEW("repair_operation_id", BCON_UTF8("dup-op"),
                              "state", BCON_INT32(OCS_REPAIR_OP_APPLIED));
        bson_t *d2 = BCON_NEW("repair_operation_id", BCON_UTF8("dup-op"),
                              "state", BCON_INT32(OCS_REPAIR_OP_APPLIED));
        bson_error_t e1, e2;
        mongoc_collection_insert_one(ops, d1, NULL, NULL, &e1);
        mongoc_collection_insert_one(ops, d2, NULL, NULL, &e2);
        bson_destroy(d1);
        bson_destroy(d2);
    }
    ocs_repair_engine_term();
    CHECK(ocs_repair_engine_init(true, db) == OGS_ERROR,
            "init fails when duplicate operations block the unique index");
    plan_init(&plan, "op-index-dup", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_PRODUCTION_BLOCKED ||
          res == OCS_REPAIR_APPLY_NOT_ALLOWED,
            "apply is refused while init is failed (got %d)", (int)res);

    /* B. An existing non-unique index is not accepted. */
    mongoc_collection_drop(ops, NULL);
    {
        bson_t *keys = BCON_NEW("repair_operation_id", BCON_INT32(1));
        mongoc_index_model_t *model = mongoc_index_model_new(keys, NULL);
        bson_error_t error;
        mongoc_collection_create_indexes_with_opts(ops, &model, 1, NULL, NULL,
                &error);
        bson_destroy(keys);
        mongoc_index_model_destroy(model);
    }
    ocs_repair_engine_term();
    CHECK(ocs_repair_engine_init(true, db) == OGS_ERROR,
            "init rejects an existing non-unique operation index");
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res != OCS_REPAIR_APPLY_OK,
            "apply cannot run on a non-unique index contract");

    /* C. Correct index: init succeeds; losing the index later blocks apply. */
    mongoc_collection_drop(ops, NULL);
    ocs_repair_engine_term();
    CHECK(ocs_repair_engine_init(true, db) == OGS_OK,
            "init succeeds once the unique index can be created");

    plan_init(&plan, "op-index-ok", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_ERROR;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_OK,
            "eligible apply runs with the unique index present (got %d)",
            (int)res);

    {
        bson_t *cmd = BCON_NEW("dropIndexes",
                BCON_UTF8("ocs_repair_operations"),
                "index", BCON_UTF8("repair_operation_id_1"));
        bson_t reply;
        bson_error_t error;
        mongoc_collection_command_simple(ops, cmd, NULL, &reply, &error);
        bson_destroy(cmd);
        bson_destroy(&reply);
    }
    plan_init(&plan, "op-index-gone", expected, desired,
            OCS_REPAIR_CONFIDENCE_PROVEN, OCS_REPAIR_EXEC_SAFE_AUTO,
            OCS_REPAIR_APP_CAS_SINGLE, true);
    res = OCS_REPAIR_APPLY_OK;
    ocs_repair_apply(&plan, &res);
    CHECK(res == OCS_REPAIR_APPLY_NOT_ALLOWED,
            "apply refuses when the index disappears after init (got %d)",
            (int)res);

    ocs_repair_engine_term();
    mongoc_collection_drop(ops, NULL);
    mongoc_collection_destroy(ops);
}


/* ── cross-process stale-worker scenarios ────────────────────────── */

/*
 * Blocking hook: prints the synchronization point and waits for one byte on
 * stdin. The controlling test script starts the second process, lets it
 * finish, then releases this one — the exact window a stale worker occupies.
 */
static const char *blocking_point = NULL;

static void blocking_hook(const char *point)
{
    char c;

    if (blocking_point && strcmp(blocking_point, point) != 0)
        return;

    printf("HOOK %s\n", point);
    fflush(stdout);
    if (read(0, &c, 1) != 1) {
        /* stdin closed: continue rather than hang the process */
    }
}

static void sms_cross_init(ocs_sms_op_t *op)
{
    memset(op, 0, sizeof(*op));
    snprintf(op->imsi, sizeof(op->imsi), "999000000000921");
    snprintf(op->session_id, sizeof(op->session_id), "cross-process-sms;1");
    op->cc_request_type = 4;
    op->cc_request_number = 0;
    op->count = 1;
}

static int64_t sms_used_of(const char *db, const char *imsi)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(client, db,
            "ocs_balances");
    bson_t *q = BCON_NEW("imsi", BCON_UTF8(imsi));
    mongoc_cursor_t *cur = mongoc_collection_find_with_opts(coll, q, NULL, NULL);
    const bson_t *doc = NULL;
    int64_t used = -1;
    if (mongoc_cursor_next(cur, &doc)) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, doc, "sms_used"))
            used = bson_iter_as_int64(&it);
    }
    mongoc_cursor_destroy(cur);
    bson_destroy(q);
    mongoc_collection_destroy(coll);
    return used;
}

static void scenario_sms_cross_a(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_cross_init(&op);
    blocking_point = "after-claim";
    ocs_sms_op_set_test_hook(blocking_hook);

    rc = ocs_sms_op_begin(&op, &how);
    printf("begin rc=%d how=%d state=%d\n", rc, (int)how, (int)op.state);
    if (rc != OGS_OK || how == OCS_SMS_OP_BEGIN_BLOCKED) return;

    rc = ocs_sms_op_apply_debit(&op);
    printf("apply rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}

static void scenario_sms_cross_b(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_cross_init(&op);
    rc = ocs_sms_op_begin(&op, &how);
    printf("begin rc=%d how=%d state=%d\n", rc, (int)how, (int)op.state);
    if (rc != OGS_OK || how == OCS_SMS_OP_BEGIN_BLOCKED) return;

    rc = ocs_sms_op_apply_debit(&op);
    printf("apply rc=%d state=%d\n", rc, (int)op.state);
    if (rc != OGS_OK) return;

    rc = ocs_sms_op_complete_with_usage(&op, "sms_rg4001_si1", 4001, 1,
            "tel:18800000001", "tel:18800000002", 0, "calling",
            "calling-party-address");
    printf("complete rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}

static void settle_cross_run(void)
{
    int64_t avail = 0;
    int exhausted = 0;
    int rc = ocs_db_settle_active_reservation("999000000000922",
            "cross-process-gy;1", "cmnet", 100, &avail, &exhausted);
    printf("settle rc=%d available=%lld exhausted=%d\n",
            rc, (long long)avail, exhausted);
    fflush(stdout);
}

static void scenario_settle_cross_a(void)
{
    blocking_point = "after-settle-claim";
    ocs_db_set_test_hook(blocking_hook);
    settle_cross_run();
}

static void scenario_settle_cross_b(void)
{
    settle_cross_run();
}


static void release_cross_run(void)
{
    int rc = ocs_db_release_active_reservation("999000000000923",
            "cross-process-release;1", "cmnet");
    printf("release rc=%d\n", rc);
    fflush(stdout);
}

static void scenario_release_cross_a(void)
{
    blocking_point = "after-release-claim";
    ocs_db_set_test_hook(blocking_hook);
    release_cross_run();
}

static void scenario_release_cross_b(void)
{
    release_cross_run();
}


static void sms_reclaim_init(ocs_sms_op_t *op)
{
    memset(op, 0, sizeof(*op));
    snprintf(op->imsi, sizeof(op->imsi), "999000000000924");
    snprintf(op->session_id, sizeof(op->session_id),
            "cross-process-sms-reclaim;1");
    op->cc_request_type = 4;
    op->cc_request_number = 0;
    op->count = 1;
}

static void scenario_sms_reclaim_a(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_reclaim_init(&op);
    blocking_point = "before-claim";
    ocs_sms_op_set_test_hook(blocking_hook);
    rc = ocs_sms_op_begin(&op, &how);
    printf("begin rc=%d how=%d\n", rc, (int)how);
    if (rc != OGS_OK) return;
    rc = ocs_sms_op_apply_debit(&op);
    printf("apply rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}

static void scenario_sms_reclaim_b(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_reclaim_init(&op);
    rc = ocs_sms_op_begin(&op, &how);
    if (rc != OGS_OK) { printf("begin rc=%d\n", rc); return; }
    rc = ocs_sms_op_apply_debit(&op);
    if (rc != OGS_OK) { printf("apply rc=%d\n", rc); return; }
    rc = ocs_sms_op_complete_with_usage(&op, "sms_rg4001_si1", 4001, 1,
            "tel:18800000001", "tel:18800000002", 0, "calling",
            "calling-party-address");
    printf("complete rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}


static void sms_postreval_init(ocs_sms_op_t *op)
{
    memset(op, 0, sizeof(*op));
    snprintf(op->imsi, sizeof(op->imsi), "999000000000925");
    snprintf(op->session_id, sizeof(op->session_id),
            "cross-process-sms-reval;1");
    op->cc_request_type = 4;
    op->cc_request_number = 0;
    op->count = 1;
}

static void scenario_sms_postreval_a(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_postreval_init(&op);
    blocking_point = "after-revalidate";
    ocs_sms_op_set_test_hook(blocking_hook);
    rc = ocs_sms_op_begin(&op, &how);
    if (rc != OGS_OK) { printf("begin rc=%d\n", rc); return; }
    rc = ocs_sms_op_apply_debit(&op);
    printf("apply rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}

static void scenario_sms_postreval_b(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_postreval_init(&op);
    rc = ocs_sms_op_begin(&op, &how);
    if (rc != OGS_OK) { printf("begin rc=%d\n", rc); return; }
    rc = ocs_sms_op_apply_debit(&op);
    if (rc != OGS_OK) { printf("apply rc=%d\n", rc); return; }
    rc = ocs_sms_op_complete_with_usage(&op, "sms_rg4001_si1", 4001, 1,
            "tel:18800000001", "tel:18800000002", 0, "calling",
            "calling-party-address");
    printf("complete rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}

static void scenario_release_delta_a(void)
{
    blocking_point = "after-release-delta";
    ocs_db_set_test_hook(blocking_hook);
    printf("release rc=%d\n", ocs_db_release_active_reservation(
            "999000000000926", "cross-process-release-delta;1", "cmnet"));
    fflush(stdout);
}

static void scenario_release_delta_b(void)
{
    printf("release rc=%d\n", ocs_db_release_active_reservation(
            "999000000000926", "cross-process-release-delta;1", "cmnet"));
    fflush(stdout);
}


static void scenario_settle_vs_release(int settle_first)
{
    int rc;
    int64_t avail = 0;
    int ex = 0;

    if (settle_first) {
        rc = ocs_db_settle_active_reservation("999000000000927",
                "mutex-gy;1", "cmnet", 100, &avail, &ex);
        printf("settle rc=%d\n", rc);
    } else {
        rc = ocs_db_release_active_reservation("999000000000927",
                "mutex-gy;1", "cmnet");
        printf("release rc=%d\n", rc);
    }
    fflush(stdout);
}


/* ── three-worker SMS claim-resurrection scenario (R1) ─────────────── */

static void sms_three_init(ocs_sms_op_t *op)
{
    memset(op, 0, sizeof(*op));
    snprintf(op->imsi, sizeof(op->imsi), "999000000000928");
    snprintf(op->session_id, sizeof(op->session_id),
            "cross-process-sms-three;1");
    op->cc_request_type = 4;
    op->cc_request_number = 0;
    op->count = 1;
}

static void sms_three_run(const char *point, int complete)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    sms_three_init(&op);
    if (point) {
        blocking_point = point;
        ocs_sms_op_set_test_hook(blocking_hook);
    }

    rc = ocs_sms_op_begin(&op, &how);
    printf("begin rc=%d how=%d state=%d gen=%ld\n", rc, (int)how,
            (int)op.state, (long)op.attempts);
    if (rc != OGS_OK || how == OCS_SMS_OP_BEGIN_BLOCKED)
        return;

    rc = ocs_sms_op_apply_debit(&op);
    printf("apply rc=%d state=%d sms_used=%lld\n", rc, (int)op.state,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
    if (rc != OGS_OK || !complete)
        return;

    rc = ocs_sms_op_complete_with_usage(&op, "sms_rg4001_si1", 4001, 1,
            "tel:18800000001", "tel:18800000002", 0, "calling",
            "calling-party-address");
    printf("complete rc=%d state=%d\n", rc, (int)op.state);
    fflush(stdout);
}

static void scenario_sms_three_a(void)
{
    sms_three_run("after-revalidate", 0);
}

/* Blocks at both claim boundaries, so one process can pause before its
 * claim and again before its post-claim revalidation. */
static const char *blocking_points[4];
static int blocking_point_count;

static void blocking_hook_list(const char *point)
{
    char c;
    int i;

    for (i = 0; i < blocking_point_count; i++) {
        if (blocking_points[i] && !strcmp(blocking_points[i], point))
            break;
    }
    if (i == blocking_point_count)
        return;

    printf("HOOK %s\n", point);
    fflush(stdout);
    if (read(0, &c, 1) != 1) {
        /* stdin closed: continue rather than hang the process */
    }
}

static void scenario_sms_three_c(void)
{
    blocking_points[0] = "before-claim";
    blocking_points[1] = "after-claim";
    blocking_point_count = 2;
    ocs_sms_op_set_test_hook(blocking_hook_list);

    sms_three_run(NULL, 0);
}

static void scenario_sms_three_b(void)
{
    sms_three_run(NULL, 1);
}


/* ── accounting contract fixtures (R2/R3/R4/R5) ────────────────────── */

static void scenario_settle_contract(void)
{
    int64_t avail = 0;
    int exhausted = 0;
    int rc = ocs_db_settle_active_reservation("999000000000961",
            "contract-gy;1", "internet", 0, &avail, &exhausted);

    printf("settle rc=%d available=%lld exhausted=%d\n",
            rc, (long long)avail, exhausted);
    fflush(stdout);
}

static void scenario_release_contract(void)
{
    int rc = ocs_db_release_active_reservation("999000000000962",
            "contract-rel;1", "cmnet");

    printf("release rc=%d\n", rc);
    fflush(stdout);
}

static void scenario_reserve_contract(const char *session, int64_t grant)
{
    int64_t before = 0;
    int64_t after = 0;
    int64_t reserved = 0;
    int rc = ocs_db_reserve_quota(session, "999000000000964", "cmnet",
            "INITIAL", 0, grant, 2001, 300, 0, 0,
            &before, &after, 0, 0, "contract-rule", &reserved);

    printf("reserve rc=%d granted=%lld before=%lld after=%lld\n",
            rc, (long long)reserved, (long long)before, (long long)after);
    fflush(stdout);
}

static void scenario_sms_legacy_compensate(void)
{
    ocs_sms_op_t op;
    int rc1;
    int rc2;
    int64_t used;

    memset(&op, 0, sizeof(op));
    snprintf(op.imsi, sizeof(op.imsi), "999000000000963");
    snprintf(op.session_id, sizeof(op.session_id), "contract-sms;1");
    op.cc_request_type = 4;
    op.cc_request_number = 0;
    op.count = 1;
    ocs_sms_op_make_id(op.imsi, op.session_id, op.cc_request_type,
            op.cc_request_number, op.id);

    if (ocs_sms_op_begin(&op, NULL) != OGS_OK) {
        printf("begin failed\n");
        return;
    }
    op.state = OCS_SMS_OP_DEBITED;
    rc1 = ocs_sms_op_compensate(&op, "legacy_pending_marker");
    used = sms_used_of(ogs_mongoc()->name, op.imsi);
    rc2 = ocs_sms_op_compensate(&op, "legacy_pending_marker");
    printf("compensate rc1=%d rc2=%d used_after_first=%lld used_after_second=%lld\n",
            rc1, rc2, (long long)used,
            (long long)sms_used_of(ogs_mongoc()->name, op.imsi));
    fflush(stdout);
}


/* ── Gy deterministic-token resurrection scenarios ──────────────────── */

static void gy_resurrect_run(const char *p1, const char *p2)
{
    int64_t avail = 0;
    int exhausted = 0;
    int rc;

    if (p1) {
        blocking_points[0] = p1;
        blocking_points[1] = p2;
        blocking_point_count = p2 ? 2 : 1;
        ocs_db_set_test_hook(blocking_hook_list);
    }

    rc = ocs_db_settle_active_reservation("999000000000965",
            "resurrect-gy;1", "internet", 100, &avail, &exhausted);
    printf("settle rc=%d available=%lld\n", rc, (long long)avail);
    fflush(stdout);
}

static void scenario_gy_resurrect_delta(void)
{
    gy_resurrect_run("before-settle-delta", NULL);
}

static void scenario_gy_resurrect_installer(void)
{
    gy_resurrect_run("before-settle-claim", "before-settle-recheck");
}

static void scenario_gy_resurrect_competitor(void)
{
    gy_resurrect_run(NULL, NULL);
}

/* Generic interleaving driver: gy-settle <imsi> <session> <used> [p1] [p2] */
static void scenario_gy_settle(const char *imsi, const char *session,
        uint64_t used, const char *p1, const char *p2)
{
    int64_t avail = 0;
    int exhausted = 0;
    int rc;

    if (p1) {
        blocking_points[0] = p1;
        blocking_points[1] = p2;
        blocking_point_count = p2 ? 2 : 1;
        ocs_db_set_test_hook(blocking_hook_list);
    }

    rc = ocs_db_settle_active_reservation(imsi, session, "internet", used,
            &avail, &exhausted);
    printf("settle rc=%d available=%lld\n", rc, (long long)avail);
    fflush(stdout);
}

/* gy-release <imsi> <session> [p1] [p2] */
static void scenario_gy_release(const char *imsi, const char *session,
        const char *p1, const char *p2)
{
    int rc;

    if (p1) {
        blocking_points[0] = p1;
        blocking_points[1] = p2;
        blocking_point_count = p2 ? 2 : 1;
        ocs_db_set_test_hook(blocking_hook_list);
    }

    rc = ocs_db_release_active_reservation(imsi, session, "internet");
    printf("release rc=%d\n", rc);
    fflush(stdout);
}

/* ── tariff selection driver ───────────────────────────────────────── */

static void scenario_tariff_select(const char *plan, const char *apn,
        int rating_group, int service_identifier)
{
    ocs_db_tariff_rule_t rule;
    ocs_db_tariff_decision_t d;
    ocs_tariff_select_status_t st;

    st = ocs_db_select_tariff_rule(plan, apn, rating_group,
            service_identifier, &rule, &d);

    printf("DECISION status=%d rule=%s level=%d priority=%d "
           "reason=%s eligible=%d total=%d flags=%d conflict=%s "
           "charging_type=%s unit=%s quota=%lld\n",
            (int)st, d.rule_id[0] ? d.rule_id : "-", d.specificity,
            d.priority, d.reason, d.candidates_eligible,
            d.candidates_total, d.flags,
            d.conflict_rule_id[0] ? d.conflict_rule_id : "-",
            d.charging_type[0] ? d.charging_type : "-",
            d.unit[0] ? d.unit : "-",
            (long long)d.quota_per_grant);
    fflush(stdout);
}

/* ── Gy service identity / grant policy / persistence drivers ───────── */

static void scenario_service_identity(const char *apn, uint32_t rg,
        int rg_present, uint32_t si, int si_present,
        const char *apn2, uint32_t rg2, int rg2_present,
        uint32_t si2, int si2_present)
{
    ocs_gy_service_id_t a, b;
    char key[OCS_GY_SERVICE_KEY_LEN];

    ocs_gy_service_id_set(&a, apn, rg, rg_present ? true : false,
            si, si_present ? true : false);
    ocs_gy_service_id_set(&b, apn2, rg2, rg2_present ? true : false,
            si2, si2_present ? true : false);

    if (ocs_gy_service_id_key(&a, key, sizeof(key)) != 0) {
        printf("KEY=error\n");
        return;
    }
    printf("KEY=%s EQUAL=%d CMP=%d\n", key,
            ocs_gy_service_id_equal(&a, &b) ? 1 : 0,
            ocs_gy_service_id_cmp(&a, &b));
    fflush(stdout);
}

static void scenario_grant_policy(int64_t plan_quota, int64_t plan_validity,
        int64_t rule_quota, int rule_quota_present,
        int64_t rule_validity, int rule_validity_present)
{
    ocs_db_tariff_plan_t plan;
    ocs_db_tariff_rule_t rule;
    ocs_gy_grant_policy_t policy;

    memset(&plan, 0, sizeof(plan));
    memset(&rule, 0, sizeof(rule));
    plan.quota_per_grant = plan_quota;
    plan.validity_time = (int32_t)plan_validity;
    rule.quota_per_grant = rule_quota;
    rule.validity_time = rule_validity;

    policy = ocs_gy_resolve_grant(&plan, &rule,
            rule_quota_present ? true : false,
            rule_validity_present ? true : false);
    printf("GRANT valid=%d value=%lld validity=%u source=%d\n",
            policy.valid ? 1 : 0, (long long)policy.grant,
            policy.validity_time, (int)policy.source);
    fflush(stdout);
}

static void scenario_gy_sweep(const char *imsi, const char *session)
{
    int settled = 0, failed = 0;
    int rc = ocs_db_settle_all_session_reservations(imsi, session,
            &settled, &failed);

    printf("SWEEP rc=%d settled=%d failed=%d\n", rc, settled, failed);
    fflush(stdout);
}

static void scenario_gy_alloc(const char *imsi, const char *session,
        const char *apn, uint32_t rg, uint32_t si, int64_t grant,
        const char *hook)
{
    int64_t before = 0, after = 0, reserved = 0;
    int rc;

    if (hook && hook[0]) {
        blocking_point = hook;
        ocs_db_set_test_hook(blocking_hook);
    }
    rc = ocs_db_reserve_quota_service(session, imsi, apn,
            rg, rg > 0, si, si > 0, "INITIAL", 0,
            grant, 2001, 300, 0, 0, &before, &after,
            "alloc-rule", &reserved);
    printf("ALLOC rc=%d granted=%lld before=%lld after=%lld\n",
            rc, (long long)reserved, (long long)before, (long long)after);
    fflush(stdout);
}

static void scenario_gy_alloc_recover(const char *imsi)
{
    int n = ocs_db_gy_recover_allocations(
            imsi && imsi[0] ? imsi : NULL);

    printf("RECOVER driven=%d\n", n);
    fflush(stdout);
}

static void scenario_reserve_service(const char *imsi, const char *session,
        const char *apn, uint32_t rg, uint32_t si, int64_t grant)
{
    int64_t before = 0, after = 0, reserved = 0;
    int rc;

    rc = ocs_db_reserve_quota_service(session, imsi, apn,
            rg, rg > 0, si, si > 0, "INITIAL", 0,
            grant, 2001, 300, 0, 0, &before, &after,
            "svc-rule", &reserved);
    printf("RESERVE rc=%d granted=%lld before=%lld after=%lld\n",
            rc, (long long)reserved, (long long)before,
            (long long)after);
    fflush(stdout);
}

/* gy-exec-multi <imsi> <session> <apn> <spec> [pause-point]
 * spec = "rg:si:req:used,rg:si:req:used" ("x" for absent) */
static void scenario_gy_exec_multi(const char *imsi, const char *session,
        const char *apn, const char *spec, const char *pause)
{
    ocs_gy_request_t req;
    ocs_db_gy_outcome_t outcome;
    char copy[1024];
    char *tok = NULL;
    char *save = NULL;
    int idx = 0;
    int rc;

    memset(&req, 0, sizeof(req));
    memset(&outcome, 0, sizeof(outcome));
    snprintf(copy, sizeof(copy), "%s", spec ? spec : "");

    for (tok = strtok_r(copy, ",", &save); tok && idx < OCS_GY_MAX_SERVICE_GROUPS;
            tok = strtok_r(NULL, ",", &save)) {
        char *p1 = strchr(tok, ':');
        char *p2 = p1 ? strchr(p1 + 1, ':') : NULL;
        char *p3 = p2 ? strchr(p2 + 1, ':') : NULL;
        uint32_t rg = 0, si = 0;
        int rg_present = 0, si_present = 0;
        int i = idx;

        if (!p3) {
            printf("EXEC rc=-2 bad-spec\n");
            fflush(stdout);
            return;
        }
        *p1 = '\0'; *p2 = '\0'; *p3 = '\0';
        if (strcmp(tok, "x")) {
            rg = (uint32_t)strtoul(tok, NULL, 10);
            rg_present = 1;
        }
        if (strcmp(p1 + 1, "x")) {
            si = (uint32_t)strtoul(p1 + 1, NULL, 10);
            si_present = 1;
        }
        ocs_gy_service_id_set(&req.groups[i].service, apn, rg,
                rg_present ? true : false, si, si_present ? true : false);
        req.groups[i].order = i;
        req.groups[i].requested_octets =
                (uint64_t)strtoull(p2 + 1, NULL, 10);
        req.groups[i].requested_present = 1;
        req.groups[i].used_total = (uint64_t)strtoull(p3 + 1, NULL, 10);
        req.groups[i].used_total_present = 1;
        req.groups[i].status = OCS_GY_GROUP_OK;
        idx++;
    }
    req.count = idx;
    req.total = idx;

    if (pause)
        ocs_gy_exec_set_test_hook(blocking_hook_list);

    if (pause) {
        blocking_points[0] = pause;
        blocking_point_count = 1;
    }

    rc = ocs_gy_execute_multi(&req, imsi, session, apn,
            1, 0, &outcome);

    printf("EXEC rc=%d groups=%d result=%u state=%d\n", (int)rc,
            outcome.group_count, outcome.cca_result, outcome.state);
    for (idx = 0; idx < outcome.group_count; idx++) {
        printf("ROW idx=%d rg=%u si=%u granted=%lld result=%u state=%d\n",
                idx, outcome.groups[idx].rating_group,
                outcome.groups[idx].service_identifier,
                (long long)outcome.groups[idx].granted_octets,
                outcome.groups[idx].result_code,
                outcome.groups[idx].service_state);
    }
    fflush(stdout);
}

static void scenario_service_ids(const char *imsi, const char *session,
        const char *apn, uint32_t rg, uint32_t si,
        uint32_t cc_request_type, uint32_t cc_request_number)
{
    ocs_gy_service_id_t svc;
    char request_id[OCS_GY_SERVICE_ID_LEN];
    char grant_id[OCS_GY_SERVICE_ID_LEN];
    char mutation_id[OCS_GY_SERVICE_ID_LEN];
    char usage_id[OCS_GY_SERVICE_ID_LEN];

    ocs_gy_service_id_set(&svc, apn, rg, rg > 0, si, si > 0);
    ocs_gy_request_id(imsi, session, cc_request_type, cc_request_number,
            request_id);
    ocs_gy_grant_id(imsi, session, &svc, cc_request_type,
            cc_request_number, grant_id);
    ocs_gy_mutation_id(imsi, session, &svc, "settle", cc_request_type,
            cc_request_number, mutation_id);
    ocs_gy_usage_id(imsi, session, &svc, cc_request_type,
            cc_request_number, usage_id);

    printf("IDS request=%s grant=%s mutation=%s usage=%s\n",
            request_id, grant_id, mutation_id, usage_id);
    fflush(stdout);
}

static void scenario_find_service(const char *session, const char *apn,
        uint32_t rg, uint32_t si)
{
    int64_t reserved = 0, used = 0;
    int rc = ocs_db_find_active_reservation_by_service(session, apn,
            rg, rg > 0, si, si > 0, &reserved, &used);

    printf("FIND rc=%d reserved=%lld used=%lld\n", rc,
            (long long)reserved, (long long)used);
    fflush(stdout);
}


/* renew-replay-release <imsi> <session> <apn> <rg|0> <si|0> <used>
 * <operation_id> <usage_fingerprint>
 * Calls the production renewal path against shell-seeded durable records and
 * reports the returned result so DB-layer guard cases can assert token/side
 * effects without going through the wire. */
static void scenario_renew_replay_release(const char *imsi,
        const char *session, const char *apn, uint32_t rg, int rg_present,
        uint32_t si, int si_present, uint64_t used,
        const char *operation_id, const char *usage_fingerprint)
{
    ocs_db_renew_request_t req;
    ocs_db_renew_result_t res;
    int64_t available = 0;
    int exhausted = 0;
    int rc;

    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    req.desired_grant = 1000;
    req.grant_type = "UPDATE";
    req.grant_number = 1;
    req.rule_id = "r1";
    req.charging_type = "data_volume";
    req.unit = "octets";
    req.validity_time = 300;
    req.result_code = 2001;
    req.final_unit = 0;
    req.final_unit_action = 0;

    rc = ocs_db_renew_active_reservation_by_service_identified(
            imsi, session, apn, rg, rg_present, si, si_present,
            used, operation_id, usage_fingerprint, &req, 0,
            &available, &exhausted, &res);
    printf("REPLAY rc=%d granted=%lld carried=%lld reserved=%lld "
           "target=%s replayed=%d available=%lld exhausted=%d\n",
            rc, (long long)res.granted_octets,
            (long long)res.carried_octets,
            (long long)res.target_reserved_octets,
            res.target_reservation_id, res.replayed,
            (long long)available, exhausted);
    fflush(stdout);
}



/* completed-renew-recover <imsi> <session> <apn> [only_request_id]
 * Calls the production completed-renewal admission recovery helper against
 * shell-seeded durable records and reports its result code. */
static void scenario_completed_renew_recover(const char *imsi,
        const char *session, const char *apn, const char *only)
{
    int rc = ocs_db_recover_completed_renew_admissions(imsi, session, apn,
            only && only[0] ? only : NULL);

    printf("RECOVER rc=%d\n", rc);
    fflush(stdout);
}

/* renew-token <imsi> <session> <apn> <rg> <si> <type> <number> <used>
 * <requested_present> <requested>
 * Prints the canonical service key, mutation id and usage fingerprint used by
 * the production renewal admission identity. */
static void scenario_renew_token(const char *imsi, const char *session,
        const char *apn, uint32_t rg, uint32_t si,
        uint32_t type, uint32_t number, uint64_t used,
        int requested_present, uint64_t requested)
{
    ocs_gy_service_id_t svc;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    char mutation_id[OCS_GY_SERVICE_ID_LEN];
    char fp[OCS_GY_SERVICE_ID_LEN];

    ocs_gy_service_id_set(&svc, apn, rg, rg > 0, si, si > 0);
    if (ocs_gy_service_id_key(&svc, service_key, sizeof(service_key)) != 0)
        service_key[0] = '\0';
    ocs_gy_mutation_id(imsi, session, &svc,
            type == 3 ? "release" : "settle", type, number, mutation_id);
    (void)ocs_gy_usage_fingerprint(imsi, session, &svc, type, number,
            used, 1, requested, requested_present, fp);
    printf("TOKEN service_key=%s mutation=%s fp=%s\n",
            service_key, mutation_id, fp);
    fflush(stdout);
}

static void scenario_session_admit(const char *session, const char *admit)
{
    int rc = ocs_db_session_admit(session, admit);
    printf("ADMIT rc=%d session=%s admission=%s\n",
            rc, session ? session : "", admit ? admit : "");
    fflush(stdout);
}

/* ── main ────────────────────────────────────────────────────────── */

static int usage(void)
{
    fprintf(stderr,
            "usage: ocs-recon-harness "
            "<review-closure|scan-overlap|repair-guard|history-db|"
            "repair-cas|repair-index|isolation-probe>\n");
    return 2;
}


/* ── fence admission primitive (cross-process capacity qualification) ── */

static void scenario_fence_admit(const char *imsi, const char *token)
{
    int64_t fence = 0;
    int installed = 0;
    int rc;

    if (!imsi || !token) {
        fprintf(stderr, "harness: fence-admit requires <imsi> <token>\n");
        exit(2);
    }

    rc = ocs_db_gy_fence_admit(imsi, token, &fence, &installed);
    printf("ADMIT rc=%d fence=%lld installed=%d token=%s\n",
            rc, (long long)fence, installed, token);
    if (rc == OCS_DB_SETTLE_ALREADY_SETTLED) {
        printf("ADMIT state=already-applied\n");
        fflush(stdout);
        exit(0);
    }
    if (rc != OGS_OK) {
        printf("ADMIT state=refused\n");
        fflush(stdout);
        exit(3);
    }
    printf("ADMIT state=admitted\n");
    fflush(stdout);
    exit(0);
}

int main(int argc, char **argv)
{
    const char *scenario;
    const char *uri = getenv("OCS_TEST_MONGODB_URI");

    if (argc < 2)
        return usage();
    scenario = argv[1];

    ogs_core()->log.level = OGS_LOG_ERROR;
    ogs_core_initialize();
    ocs_context_init();

    if (!strcmp(scenario, "review-closure")) {
        scenario_review_closure();
    } else if (!strcmp(scenario, "scan-overlap")) {
        scenario_scan_overlap();
    } else if (!strcmp(scenario, "repair-guard")) {
        scenario_repair_guard(NULL);
    } else if (!strcmp(scenario, "history-db") ||
               !strcmp(scenario, "repair-cas") ||
               !strcmp(scenario, "isolation-probe") ||
               !strcmp(scenario, "repair-index") ||
               !strcmp(scenario, "sms-cross-a") ||
               !strcmp(scenario, "sms-cross-b") ||
               !strcmp(scenario, "settle-cross-a") ||
               !strcmp(scenario, "settle-cross-b") ||
               !strcmp(scenario, "release-cross-a") ||
               !strcmp(scenario, "release-cross-b") ||
               !strcmp(scenario, "sms-reclaim-a") ||
               !strcmp(scenario, "sms-reclaim-b") ||
               !strcmp(scenario, "sms-postreval-a") ||
               !strcmp(scenario, "sms-postreval-b") ||
               !strcmp(scenario, "sms-three-a") ||
               !strcmp(scenario, "sms-three-b") ||
               !strcmp(scenario, "sms-three-c") ||
               !strcmp(scenario, "settle-contract") ||
               !strcmp(scenario, "release-contract") ||
               !strcmp(scenario, "sms-legacy-compensate") ||
               !strcmp(scenario, "reserve-contract") ||
               !strcmp(scenario, "gy-resurrect-delta") ||
               !strcmp(scenario, "gy-resurrect-installer") ||
               !strcmp(scenario, "gy-resurrect-competitor") ||
               !strcmp(scenario, "gy-settle") ||
               !strcmp(scenario, "gy-release") ||
               !strcmp(scenario, "tariff-select") ||
               !strcmp(scenario, "service-identity") ||
               !strcmp(scenario, "grant-policy") ||
               !strcmp(scenario, "reserve-service") ||
               !strcmp(scenario, "gy-alloc") ||
               !strcmp(scenario, "gy-alloc-recover") ||
               !strcmp(scenario, "gy-sweep") ||
               !strcmp(scenario, "find-service") ||
               !strcmp(scenario, "service-ids") ||
               !strcmp(scenario, "gy-exec-multi") ||
               !strcmp(scenario, "release-delta-a") ||
               !strcmp(scenario, "release-delta-b") ||
               !strcmp(scenario, "settle-mutex") ||
               !strcmp(scenario, "fence-admit") ||
               !strcmp(scenario, "release-mutex") ||
               !strcmp(scenario, "renew-replay-release") ||
               !strcmp(scenario, "renew-token") ||
               !strcmp(scenario, "completed-renew-recover") ||
               !strcmp(scenario, "session-admit")) {
        if (!uri || !uri[0]) {
            fprintf(stderr, "harness: OCS_TEST_MONGODB_URI is required\n");
            return 2;
        }
        if (ogs_dbi_init(uri) != OGS_OK) {
            fprintf(stderr, "harness: cannot connect to the test database\n");
            return 2;
        }
        const char *iso_err = harness_iso_verify(
                (mongoc_client_t *)ogs_mongoc()->client);
        if (iso_err) {
            fprintf(stderr, "harness: isolation check failed: %s\n", iso_err);
            return 2;
        }

        if (ocs_db_init() != OGS_OK) {
            fprintf(stderr, "harness: ocs_db_init failed\n");
            return 2;
        }

        const char *db = ogs_mongoc()->name;
        printf("scenario=%s db=%s (isolation verified)\n", scenario, db);

        if (!strcmp(scenario, "fence-admit")) {
            scenario_fence_admit(argc > 2 ? argv[2] : NULL,
                    argc > 3 ? argv[3] : NULL);
        } else if (!strcmp(scenario, "renew-token")) {
            if (argc < 12) {
                fprintf(stderr, "harness: renew-token requires "
                        "<imsi> <session> <apn> <rg> <si> <type> <number> "
                        "<used> <req_present> <req>\n");
                return 2;
            }
            scenario_renew_token(argv[2], argv[3], argv[4],
                    (uint32_t)strtoul(argv[5], NULL, 10),
                    (uint32_t)strtoul(argv[6], NULL, 10),
                    (uint32_t)strtoul(argv[7], NULL, 10),
                    (uint32_t)strtoul(argv[8], NULL, 10),
                    (uint64_t)strtoull(argv[9], NULL, 10),
                    atoi(argv[10]),
                    (uint64_t)strtoull(argv[11], NULL, 10));
        } else if (!strcmp(scenario, "completed-renew-recover")) {
            if (argc < 5) {
                fprintf(stderr, "harness: completed-renew-recover requires "
                        "<imsi> <session> <apn> [only_request_id]\n");
                return 2;
            }
            scenario_completed_renew_recover(argv[2], argv[3], argv[4],
                    argc > 5 ? argv[5] : NULL);
        } else if (!strcmp(scenario, "session-admit")) {
            if (argc < 4) {
                fprintf(stderr, "harness: session-admit requires "
                        "<session> <admission_id>\n");
                return 2;
            }
            scenario_session_admit(argv[2], argv[3]);
        } else if (!strcmp(scenario, "renew-replay-release")) {
            if (argc < 10) {
                fprintf(stderr, "harness: renew-replay-release requires "
                        "<imsi> <session> <apn> <rg> <si> <used> <op> <fp>\n");
                return 2;
            }
            scenario_renew_replay_release(argv[2], argv[3], argv[4],
                    (uint32_t)strtoul(argv[5], NULL, 10), 1,
                    (uint32_t)strtoul(argv[6], NULL, 10), 1,
                    (uint64_t)strtoull(argv[7], NULL, 10), argv[8], argv[9]);
        } else if (!strcmp(scenario, "history-db")) {
            scenario_history_db();
        } else if (!strcmp(scenario, "repair-cas")) {
            scenario_repair_cas();
        } else if (!strcmp(scenario, "repair-index")) {
            scenario_repair_index();
        } else if (!strcmp(scenario, "sms-cross-a")) {
            scenario_sms_cross_a();
        } else if (!strcmp(scenario, "sms-cross-b")) {
            scenario_sms_cross_b();
        } else if (!strcmp(scenario, "settle-cross-a")) {
            scenario_settle_cross_a();
        } else if (!strcmp(scenario, "settle-cross-b")) {
            scenario_settle_cross_b();
        } else if (!strcmp(scenario, "release-cross-a")) {
            scenario_release_cross_a();
        } else if (!strcmp(scenario, "release-cross-b")) {
            scenario_release_cross_b();
        } else if (!strcmp(scenario, "sms-reclaim-a")) {
            scenario_sms_reclaim_a();
        } else if (!strcmp(scenario, "sms-reclaim-b")) {
            scenario_sms_reclaim_b();
        } else if (!strcmp(scenario, "sms-postreval-a")) {
            scenario_sms_postreval_a();
        } else if (!strcmp(scenario, "sms-postreval-b")) {
            scenario_sms_postreval_b();
        } else if (!strcmp(scenario, "sms-three-a")) {
            scenario_sms_three_a();
        } else if (!strcmp(scenario, "sms-three-b")) {
            scenario_sms_three_b();
        } else if (!strcmp(scenario, "sms-three-c")) {
            scenario_sms_three_c();
        } else if (!strcmp(scenario, "settle-contract")) {
            scenario_settle_contract();
        } else if (!strcmp(scenario, "release-contract")) {
            scenario_release_contract();
        } else if (!strcmp(scenario, "sms-legacy-compensate")) {
            scenario_sms_legacy_compensate();
        } else if (!strcmp(scenario, "gy-resurrect-delta")) {
            scenario_gy_resurrect_delta();
        } else if (!strcmp(scenario, "gy-resurrect-installer")) {
            scenario_gy_resurrect_installer();
        } else if (!strcmp(scenario, "gy-resurrect-competitor")) {
            scenario_gy_resurrect_competitor();
        } else if (!strcmp(scenario, "gy-settle")) {
            scenario_gy_settle(argc > 2 ? argv[2] : "999000000000966",
                    argc > 3 ? argv[3] : "fence-gy;1",
                    argc > 4 ? strtoull(argv[4], NULL, 10) : 100,
                    argc > 5 ? argv[5] : NULL,
                    argc > 6 ? argv[6] : NULL);
        } else if (!strcmp(scenario, "service-identity")) {
            scenario_service_identity(
                    argc > 2 ? argv[2] : "internet",
                    argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 10) : 0,
                    argc > 4 ? atoi(argv[4]) : 0,
                    argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 10) : 0,
                    argc > 6 ? atoi(argv[6]) : 0,
                    argc > 7 ? argv[7] : "internet",
                    argc > 8 ? (uint32_t)strtoul(argv[8], NULL, 10) : 0,
                    argc > 9 ? atoi(argv[9]) : 0,
                    argc > 10 ? (uint32_t)strtoul(argv[10], NULL, 10) : 0,
                    argc > 11 ? atoi(argv[11]) : 0);
        } else if (!strcmp(scenario, "grant-policy")) {
            scenario_grant_policy(
                    argc > 2 ? strtoll(argv[2], NULL, 10) : 0,
                    argc > 3 ? strtoll(argv[3], NULL, 10) : 0,
                    argc > 4 ? strtoll(argv[4], NULL, 10) : 0,
                    argc > 5 ? atoi(argv[5]) : 0,
                    argc > 6 ? strtoll(argv[6], NULL, 10) : 0,
                    argc > 7 ? atoi(argv[7]) : 0);
        } else if (!strcmp(scenario, "gy-alloc")) {
            scenario_gy_alloc(argc > 2 ? argv[2] : "999000000000991",
                    argc > 3 ? argv[3] : "alloc;1",
                    argc > 4 ? argv[4] : "internet",
                    argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 10) : 1001,
                    argc > 6 ? (uint32_t)strtoul(argv[6], NULL, 10) : 1,
                    argc > 7 ? strtoll(argv[7], NULL, 10) : 100,
                    argc > 8 ? argv[8] : NULL);
        } else if (!strcmp(scenario, "gy-sweep")) {
            scenario_gy_sweep(argc > 2 ? argv[2] : "999000000000992",
                    argc > 3 ? argv[3] : "sweep;1");
        } else if (!strcmp(scenario, "gy-alloc-recover")) {
            scenario_gy_alloc_recover(argc > 2 ? argv[2] : NULL);
        } else if (!strcmp(scenario, "reserve-service")) {
            scenario_reserve_service(argc > 2 ? argv[2] : "999000000000991",
                    argc > 3 ? argv[3] : "svc;1",
                    argc > 4 ? argv[4] : "internet",
                    argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 10) : 0,
                    argc > 6 ? (uint32_t)strtoul(argv[6], NULL, 10) : 0,
                    argc > 7 ? strtoll(argv[7], NULL, 10) : 100);
        } else if (!strcmp(scenario, "gy-exec-multi")) {
            scenario_gy_exec_multi(argc > 2 ? argv[2] : "999000000000993",
                    argc > 3 ? argv[3] : "exec;1",
                    argc > 4 ? argv[4] : "internet",
                    argc > 5 ? argv[5] : "1001:1:1000:100",
                    argc > 6 ? argv[6] : NULL);
        } else if (!strcmp(scenario, "service-ids")) {
            scenario_service_ids(argc > 2 ? argv[2] : "999000000000991",
                    argc > 3 ? argv[3] : "svc;1",
                    argc > 4 ? argv[4] : "internet",
                    argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 10) : 1001,
                    argc > 6 ? (uint32_t)strtoul(argv[6], NULL, 10) : 1,
                    argc > 7 ? (uint32_t)strtoul(argv[7], NULL, 10) : 2,
                    argc > 8 ? (uint32_t)strtoul(argv[8], NULL, 10) : 1);
        } else if (!strcmp(scenario, "find-service")) {
            scenario_find_service(argc > 2 ? argv[2] : "svc;1",
                    argc > 3 ? argv[3] : "internet",
                    argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 10) : 0,
                    argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 10) : 0);
        } else if (!strcmp(scenario, "tariff-select")) {
            scenario_tariff_select(argc > 2 ? argv[2] : "",
                    argc > 3 ? argv[3] : "",
                    argc > 4 ? atoi(argv[4]) : 0,
                    argc > 5 ? atoi(argv[5]) : 0);
        } else if (!strcmp(scenario, "gy-release")) {
            scenario_gy_release(argc > 2 ? argv[2] : "999000000000966",
                    argc > 3 ? argv[3] : "fence-gy;1",
                    argc > 4 ? argv[4] : NULL,
                    argc > 5 ? argv[5] : NULL);
        } else if (!strcmp(scenario, "reserve-contract")) {
            scenario_reserve_contract(argc > 2 ? argv[2] : "contract-res-a;1",
                    argc > 3 ? strtoll(argv[3], NULL, 10) : 600);
        } else if (!strcmp(scenario, "release-delta-a")) {
            scenario_release_delta_a();
        } else if (!strcmp(scenario, "release-delta-b")) {
            scenario_release_delta_b();
        } else if (!strcmp(scenario, "settle-mutex")) {
            scenario_settle_vs_release(1);
        } else if (!strcmp(scenario, "release-mutex")) {
            scenario_settle_vs_release(0);
        } else {
            int probe_rc = scenario_isolation_probe();
            printf("\nchecks: passed=%d failed=%d\n",
                    checks_done - checks_failed, checks_failed);
            return probe_rc == 0 && checks_failed == 0 ? 0 : 1;
        }
    } else {
        return usage();
    }

    printf("\nchecks: passed=%d failed=%d\n",
            checks_done - checks_failed, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}