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
#include "reconciliation-history.h"
#include "reconciliation-scanner.h"
#include "repair-engine.h"
#include "repair-review.h"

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

/* ── main ────────────────────────────────────────────────────────── */

static int usage(void)
{
    fprintf(stderr,
            "usage: ocs-recon-harness "
            "<review-closure|scan-overlap|repair-guard|history-db>\n");
    return 2;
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
    } else if (!strcmp(scenario, "history-db")) {
        if (!uri || !uri[0]) {
            fprintf(stderr, "harness: OCS_TEST_MONGODB_URI is required\n");
            return 2;
        }
        if (ogs_dbi_init(uri) != OGS_OK) {
            fprintf(stderr, "harness: cannot connect to the test database\n");
            return 2;
        }
        if (ocs_db_init() != OGS_OK) {
            fprintf(stderr, "harness: ocs_db_init failed\n");
            return 2;
        }
        const char *db = ogs_mongoc()->name;
        if (!db || !strcmp(db, "xcloud") || !strncmp(db, "xcloud_", 7)) {
            fprintf(stderr, "harness: refusing production database '%s'\n",
                    db ? db : "(none)");
            return 2;
        }
        printf("scenario=%s db=%s\n", scenario, db);
        scenario_history_db();
    } else {
        return usage();
    }

    printf("\nchecks: passed=%d failed=%d\n",
            checks_done - checks_failed, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
