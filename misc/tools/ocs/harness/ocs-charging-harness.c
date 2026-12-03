/*
 * ocs-charging-harness — real C path charging integrity harness.
 *
 * Links the production libocs static library and calls the actual charging
 * database helpers against an isolated MongoDB instance. This is not a
 * simulation: the code under test is the code that serves Diameter requests.
 *
 * Usage: ocs-charging-harness <scenario>
 *   MongoDB URI is taken from OCS_TEST_MONGODB_URI (required, no fallback).
 *
 * Exit status: 0 = all checks passed, 1 = at least one check failed,
 *              2 = harness/environment error.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>

#include "ogs-core.h"
#include "ogs-dbi.h"

#include "ocs-context.h"
#include "ocs-db.h"
#include "ocs-sms-op.h"
#include "ocs-harness-isolation.h"

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

static int checks_done;
static int checks_failed;
static const char *g_self = "ocs-charging-harness";   /* argv[0] for re-exec */

#define CHECK(cond, ...) \
    do { \
        checks_done++; \
        if (cond) { \
            printf("  [PASS] " __VA_ARGS__); printf("\n"); \
        } else { \
            checks_failed++; \
            printf("  [FAIL] " __VA_ARGS__); printf("\n"); \
        } \
        fflush(stdout); \
    } while (0)

/* ------------------------------------------------------------------ */
/* Fixtures                                                            */
/* ------------------------------------------------------------------ */

static mongoc_collection_t *coll(const char *name)
{
    return mongoc_client_get_collection(
            (mongoc_client_t *)ogs_mongoc()->client,
            ogs_mongoc()->name, name);
}

static void insert_or_die(mongoc_collection_t *c, bson_t *doc)
{
    bson_error_t error;
    if (!mongoc_collection_insert(c, MONGOC_INSERT_NONE, doc, NULL, &error)) {
        fprintf(stderr, "harness: insert failed: %s\n", error.message);
        exit(2);
    }
}

static void drop_collections(void)
{
    static const char *names[] = {
        "ocs_subscribers", "ocs_balances", "ocs_sessions",
        "ocs_reservations", "ocs_usage_records", "ocs_charging_operations",
    };
    bson_error_t error;
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        mongoc_collection_t *c = coll(names[i]);
        mongoc_collection_drop(c, &error);
        mongoc_collection_destroy(c);
    }
}

static void create_usage_unique_index(void)
{
    mongoc_collection_t *c = coll("ocs_usage_records");
    bson_t *keys = BCON_NEW(
            "session_id", BCON_INT32(1),
            "cc_request_type", BCON_INT32(1),
            "cc_request_number", BCON_INT32(1));
    bson_t *opts = BCON_NEW("unique", BCON_BOOL(true), "name",
            BCON_UTF8("uq_usage_idempotency"));
    mongoc_index_model_t *model = mongoc_index_model_new(keys, opts);
    bson_error_t error;
    bool ok;

    ok = mongoc_collection_create_indexes_with_opts(
            c, &model, 1, NULL, NULL, &error);
    if (!ok) {
        fprintf(stderr, "harness: index create failed: %s\n", error.message);
        exit(2);
    }
    mongoc_index_model_destroy(model);
    bson_destroy(keys);
    bson_destroy(opts);
}

static void put_subscriber(const char *imsi, const char *status)
{
    mongoc_collection_t *c = coll("ocs_subscribers");
    bson_t *doc = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "msisdn", BCON_UTF8("999000000000"),
            "status", BCON_UTF8(status),
            "plan_id", BCON_UTF8("default"),
            "created_at", BCON_UTF8("2026-01-01T00:00:00Z"),
            "updated_at", BCON_UTF8("2026-01-01T00:00:00Z"));
    insert_or_die(c, doc);
    bson_destroy(doc);
    mongoc_collection_destroy(c);
}

typedef struct {
    int64_t d_total, d_used, d_res, d_avail;
    int64_t v_total, v_used, v_res, v_avail;
    int64_t s_total, s_used, s_avail;
} balance_fixture_t;

static void put_balance(const char *imsi, const balance_fixture_t *f)
{
    mongoc_collection_t *c = coll("ocs_balances");
    bson_t *doc = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "data_total", BCON_INT64(f->d_total),
            "data_used", BCON_INT64(f->d_used),
            "data_reserved", BCON_INT64(f->d_res),
            "data_available", BCON_INT64(f->d_avail),
            "voice_total", BCON_INT64(f->v_total),
            "voice_used", BCON_INT64(f->v_used),
            "voice_reserved", BCON_INT64(f->v_res),
            "voice_available", BCON_INT64(f->v_avail),
            "sms_total", BCON_INT64(f->s_total),
            "sms_used", BCON_INT64(f->s_used),
            "sms_available", BCON_INT64(f->s_avail),
            "version", BCON_INT64(1),
            "created_at", BCON_UTF8("2026-01-01T00:00:00Z"),
            "updated_at", BCON_UTF8("2026-01-01T00:00:00Z"));
    insert_or_die(c, doc);
    bson_destroy(doc);
    mongoc_collection_destroy(c);
}

static void put_data_reservation(const char *imsi, const char *session_id,
        const char *apn, int64_t reserved)
{
    mongoc_collection_t *c = coll("ocs_reservations");
    bson_t *doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "state", BCON_UTF8("active"),
            "interface_type", BCON_UTF8("gy"),
            "reserved_octets", BCON_INT64(reserved),
            "used_octets", BCON_INT64(0),
            "created_at", BCON_UTF8("2026-01-01T00:00:00Z"),
            "updated_at", BCON_UTF8("2026-01-01T00:00:00Z"));
    insert_or_die(c, doc);
    bson_destroy(doc);
    mongoc_collection_destroy(c);
}

/* Insert an active reservation with a caller-chosen _id (settlement token). */
static void put_data_reservation_with_id(const char *imsi,
        const char *session_id, const char *apn, int64_t reserved,
        const char *oid_hex)
{
    mongoc_collection_t *c = coll("ocs_reservations");
    bson_oid_t oid;
    bson_t *doc;

    bson_oid_init_from_string(&oid, oid_hex);
    doc = BCON_NEW(
            "_id", BCON_OID(&oid),
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "state", BCON_UTF8("active"),
            "interface_type", BCON_UTF8("gy"),
            "reserved_octets", BCON_INT64(reserved),
            "used_octets", BCON_INT64(0),
            "created_at", BCON_UTF8("2026-01-01T00:00:00Z"),
            "updated_at", BCON_UTF8("2026-01-01T00:00:00Z"));
    insert_or_die(c, doc);
    bson_destroy(doc);
    mongoc_collection_destroy(c);
}

/*
 * Fixture: the balance delta was applied and the reservation still shows the
 * plan, but the balance token was already retired (crash before the terminal
 * update). Under the current contract the token exists only while the delta is
 * unapplied, so its absence plus a recorded plan means "delta already done".
 */
static void mark_settle_delta_applied(const char *imsi, const char *session_id,
        const char *oid_hex, bool apply_delta)
{
    mongoc_collection_t *bal = coll("ocs_balances");
    bson_t *query;
    bson_t *update;

    if (apply_delta) {
        bson_t *inc = BCON_NEW("$inc", "{",
                "data_used", BCON_INT64(150),
                "data_reserved", BCON_INT64(-200),
                "data_available", BCON_INT64(50), "}");
        bson_error_t derr;
        query = BCON_NEW("imsi", BCON_UTF8(imsi));
        if (!mongoc_collection_update(bal, MONGOC_UPDATE_NONE, query, inc,
                    NULL, &derr)) {
            fprintf(stderr, "harness: delta fixture failed: %s\n", derr.message);
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(inc);
    }

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    bson_error_t error;
    {
        char fence_path[128];
        char receipt_path[128];

        snprintf(fence_path, sizeof(fence_path), "gy_fence.%s", oid_hex);
        snprintf(receipt_path, sizeof(receipt_path), "gy_receipts.%s", oid_hex);
        update = BCON_NEW(
                "$pull", "{", "settle_tokens", BCON_UTF8(oid_hex), "}",
                "$set", "{",
                    fence_path, BCON_INT64(1),
                    receipt_path, "{",
                        "token", BCON_UTF8(oid_hex),
                        "protocol", BCON_INT32(3),
                        "fence", BCON_INT64(1),
                        "debit", BCON_INT64(150),
                        "reserved", BCON_INT64(200),
                        "released", BCON_INT64(50),
                        "used", BCON_INT64(150),
                    "}",
                "}",
                "$inc", "{", "mutation_seq", BCON_INT64(1), "}");

        if (!mongoc_collection_update(bal, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: receipt fixture failed: %s\n",
                    error.message);
            exit(2);
        }
        bson_destroy(update);
    }
    mongoc_collection_destroy(bal);

    mongoc_collection_t *res = coll("ocs_reservations");
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$set", "{",
                "settle_token", BCON_UTF8(oid_hex),
                "settle_state", BCON_UTF8("pending"),
                "settle_used", BCON_INT64(150),
                "settle_debit", BCON_INT64(150),
                "settle_reserved", BCON_INT64(200),
                "settle_released", BCON_INT64(50),
                "settle_overuse", BCON_INT64(0),
                "settle_protocol", BCON_INT32(3), "settle_fence", BCON_INT64(1),
            "}");
    if (!mongoc_collection_update(res, MONGOC_UPDATE_NONE, query, update,
                NULL, &error)) {
        fprintf(stderr, "harness: plan fixture failed: %s\n", error.message);
        exit(2);
    }
    bson_destroy(query);
    bson_destroy(update);
    mongoc_collection_destroy(res);
}

static char *reservation_state(const char *session_id, char *buf, size_t len)
{
    mongoc_collection_t *c = coll("ocs_reservations");
    bson_t *query = BCON_NEW("session_id", BCON_UTF8(session_id));
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            c, query, NULL, NULL);
    const bson_t *doc;
    bson_iter_t iter;

    buf[0] = '\0';
    if (mongoc_cursor_next(cursor, &doc) &&
        bson_iter_init_find(&iter, doc, "state") &&
        BSON_ITER_HOLDS_UTF8(&iter)) {
        snprintf(buf, len, "%s", bson_iter_utf8(&iter, NULL));
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    mongoc_collection_destroy(c);
    return buf;
}

static char *reservation_settle_state(const char *session_id,
        char *buf, size_t len)
{
    mongoc_collection_t *c = coll("ocs_reservations");
    bson_t *query = BCON_NEW("session_id", BCON_UTF8(session_id));
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            c, query, NULL, NULL);
    const bson_t *doc;
    bson_iter_t iter;

    buf[0] = '\0';
    if (mongoc_cursor_next(cursor, &doc) &&
        bson_iter_init_find(&iter, doc, "settle_state") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        snprintf(buf, len, "%s", bson_iter_utf8(&iter, NULL));

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    mongoc_collection_destroy(c);
    return buf;
}

/* ------------------------------------------------------------------ */
/* Scenarios                                                           */
/* ------------------------------------------------------------------ */

#define IMSI "999990000000001"

static void scenario_voice_ok(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 0, 10 };
    ocs_db_balance_t bal;
    int64_t granted = -1;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_reserve_voice_delta(IMSI, 60, &granted);
    CHECK(rc == OGS_OK, "reserve rc=OGS_OK (got %d)", rc);
    CHECK(granted == 60, "grant=60 (got %ld)", (long)granted);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.voice_reserved == 60, "voice_reserved=60 (got %ld)",
            (long)bal.voice_reserved);
    CHECK(bal.voice_available == 3540, "voice_available=3540 (got %ld)",
            (long)bal.voice_available);
    CHECK(bal.voice_used + bal.voice_reserved + bal.voice_available ==
            bal.voice_total, "invariant voice_total holds");
}

static void scenario_voice_zero(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 3600, 0, 0, 10, 0, 10 };
    ocs_db_balance_t bal;
    int64_t granted = -1;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_reserve_voice_delta(IMSI, 60, &granted);
    CHECK(rc == OGS_OK, "zero-balance reserve rc=OGS_OK (got %d)", rc);
    CHECK(granted == 0, "zero-balance grant=0 (got %ld)", (long)granted);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.voice_reserved == 0, "voice_reserved untouched (got %ld)",
            (long)bal.voice_reserved);
    CHECK(bal.voice_available == 0, "voice_available untouched (got %ld)",
            (long)bal.voice_available);
}

static void scenario_voice_missing(void)
{
    int64_t granted = -1;
    int rc;

    rc = ocs_db_reserve_voice_delta(IMSI, 60, &granted);
    CHECK(rc != OGS_OK, "missing balance rc!=OGS_OK (got %d)", rc);
    CHECK(granted == 0, "missing balance grant=0 (got %ld)", (long)granted);
}

static void scenario_voice_capped(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 50, 0, 0, 50, 10, 0, 10 };
    ocs_db_balance_t bal;
    int64_t granted = -1;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_reserve_voice_delta(IMSI, 500, &granted);
    CHECK(rc == OGS_OK, "capped reserve rc=OGS_OK (got %d)", rc);
    CHECK(granted == 50, "capped grant=50 (got %ld)", (long)granted);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.voice_available == 0, "voice_available=0 (got %ld)",
            (long)bal.voice_available);

    granted = -1;
    rc = ocs_db_reserve_voice_delta(IMSI, 500, &granted);
    CHECK(rc == OGS_OK, "second reserve rc=OGS_OK (got %d)", rc);
    CHECK(granted == 0, "second grant=0, no overdraw (got %ld)",
            (long)granted);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.voice_available == 0, "voice_available never negative (got %ld)",
            (long)bal.voice_available);
    CHECK(bal.voice_used + bal.voice_reserved + bal.voice_available ==
            bal.voice_total, "invariant voice_total holds");
}

static void scenario_voice_db_outage(void)
{
    int64_t granted = -1;
    int rc;

    rc = ocs_db_reserve_voice_delta(IMSI, 60, &granted);
    CHECK(rc != OGS_OK, "db outage reserve rc!=OGS_OK (got %d)", rc);
    CHECK(granted == 0, "db outage grant=0 (got %ld)", (long)granted);
}

static void scenario_sms_ok(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 0, 10 };
    ocs_db_balance_t bal;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_debit_sms(IMSI, 1);
    CHECK(rc == OGS_OK, "sms debit rc=OGS_OK (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_available == 9, "sms_available=9 (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used == 1, "sms_used=1 (got %ld)", (long)bal.sms_used);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "invariant sms_total holds");
}

static void scenario_sms_insufficient(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 10, 0 };
    ocs_db_balance_t bal;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_debit_sms(IMSI, 1);
    CHECK(rc == OCS_DB_DEBIT_INSUFFICIENT,
            "zero balance debit=INSUFFICIENT (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_available == 0, "sms_available stays 0 (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used == 10, "sms_used stays 10 (got %ld)",
            (long)bal.sms_used);
}

static void *debit_thread(void *arg)
{
    (void)arg;
    return (void *)(intptr_t)ocs_db_debit_sms(IMSI, 1);
}

static void scenario_sms_concurrent_last(void)
{
    enum { THREADS = 8 };
    pthread_t t[THREADS];
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 1, 0, 1 };
    ocs_db_balance_t bal;
    int ok = 0, insuff = 0, other = 0;
    int i;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    for (i = 0; i < THREADS; i++)
        pthread_create(&t[i], NULL, debit_thread, NULL);
    for (i = 0; i < THREADS; i++) {
        void *ret = NULL;
        pthread_join(t[i], &ret);
        if ((intptr_t)ret == OGS_OK)
            ok++;
        else if ((intptr_t)ret == OCS_DB_DEBIT_INSUFFICIENT)
            insuff++;
        else
            other++;
    }

    CHECK(ok == 1, "exactly one successful debit (got %d)", ok);
    CHECK(insuff == THREADS - 1, "the rest are rejected (got %d)", insuff);
    CHECK(other == 0, "no unexpected errors (got %d)", other);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_available == 0, "sms_available=0 (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used == 1, "sms_used=1 (got %ld)", (long)bal.sms_used);
}

static void scenario_sms_rollback(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 0, 10 };
    ocs_db_balance_t bal;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_debit_sms(IMSI, 1);
    CHECK(rc == OGS_OK, "debit before rollback ok (got %d)", rc);

    rc = ocs_db_rollback_sms_debit(IMSI, 1);
    CHECK(rc == OGS_OK, "rollback rc=OGS_OK (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_available == 10, "sms_available restored (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used == 0, "sms_used restored (got %ld)",
            (long)bal.sms_used);
}

static void scenario_sms_rollback_guard(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 0, 10 };
    ocs_db_balance_t bal;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    /* Nothing was debited: the rollback must not mint quota. */
    rc = ocs_db_rollback_sms_debit(IMSI, 1);
    CHECK(rc != OGS_OK, "unmatched rollback is an error (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_available == 10, "sms_available unchanged (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used == 0, "sms_used stays 0 (got %ld)", (long)bal.sms_used);
}

static void scenario_sms_usage_idempotent(void)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600, 10, 0, 10 };
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_insert_sms_usage("sess-dup", IMSI, 4, 1, 1, 1,
            "sms_event", "rule-1", 3001, 1, "calling", "called", 0,
            "calling", "");
    CHECK(rc == OGS_OK, "first usage insert ok (got %d)", rc);

    rc = ocs_db_insert_sms_usage("sess-dup", IMSI, 4, 1, 1, 1,
            "sms_event", "rule-1", 3001, 1, "calling", "called", 0,
            "calling", "");
    CHECK(rc == OGS_DUPLICATE, "duplicate usage insert=DUPLICATE (got %d)", rc);

    CHECK(ocs_db_find_sms_usage_exists("sess-dup", "EVENT", 1),
            "usage existence check finds the record");
    CHECK(!ocs_db_find_sms_usage_exists("sess-dup", "EVENT", 2),
            "usage existence check is request-number specific");
}

static void settle_fixture(void)
{
    balance_fixture_t f = { 1000, 100, 200, 700, 3600, 0, 0, 3600, 10, 0, 10 };
    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    put_data_reservation(IMSI, "sess-gy-1", "internet", 200);
}

static void scenario_settle_ok(void)
{
    ocs_db_balance_t bal;
    int64_t new_available = -1;
    int exhausted = -1;
    char state[16];
    int rc;

    settle_fixture();
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);

    CHECK(rc == OGS_OK, "settle rc=OGS_OK (got %d)", rc);
    CHECK(new_available == 750, "new_available=750 (got %ld)",
            (long)new_available);
    CHECK(exhausted == 0, "exhausted=0 (got %d)", exhausted);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "data_used=250 (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_reserved == 0, "data_reserved=0 (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_available == 750, "data_available=750 (got %ld)",
            (long)bal.data_available);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation state=settled (got %s)", state);
}

static void scenario_settle_retry(void)
{
    ocs_db_balance_t before, after;
    int64_t new_available = -1;
    int exhausted = 0;
    int rc;

    settle_fixture();
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "first settle ok (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &before);

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ALREADY_SETTLED,
            "duplicate settle=ALREADY_SETTLED (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &after);
    CHECK(after.data_used == before.data_used,
            "duplicate settle does not double debit (%ld -> %ld)",
            (long)before.data_used, (long)after.data_used);
    CHECK(after.data_available == before.data_available,
            "duplicate settle does not change available (%ld -> %ld)",
            (long)before.data_available, (long)after.data_available);
}

static void scenario_settle_overuse(void)
{
    ocs_db_balance_t bal;
    int64_t new_available = -1;
    int exhausted = 0;
    int rc;

    settle_fixture();
    /* reserved 200, used 250 -> 50 overuse charged from available 700 */
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            250, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "overuse settle rc=OGS_OK (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 350, "data_used=350 (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_available == 650, "data_available=650 (got %ld)",
            (long)bal.data_available);
    CHECK(bal.data_reserved == 0, "data_reserved=0 (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/*
 * Crash between the balance write and the reservation finalisation: the
 * balance already carries the settlement token but the reservation is still
 * active. A retry must finalise without applying the delta twice.
 */
static void scenario_settle_crash_recovery(void)
{
    const char *oid_hex = "64b7f0c2a1d3e4f5a6b7c8d9";
    balance_fixture_t applied = {
        1000, 250, 0, 750, 3600, 0, 0, 3600, 10, 0, 10
    };
    ocs_db_balance_t bal;
    int64_t new_available = -1;
    int exhausted = 0;
    char state[16];
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &applied);
    put_data_reservation_with_id(IMSI, "sess-gy-1", "internet", 200, oid_hex);
    mark_settle_delta_applied(IMSI, "sess-gy-1", oid_hex, false);

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "resume settle rc=OGS_OK (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "no second debit (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_available == 750, "available unchanged (got %ld)",
            (long)bal.data_available);
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation finalised (got %s)", state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

static void scenario_settle_no_reservation(void)
{
    balance_fixture_t f = { 1000, 100, 0, 900, 3600, 0, 0, 3600, 10, 0, 10 };
    int64_t new_available = -1;
    int exhausted = 0;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);

    rc = ocs_db_settle_active_reservation(IMSI, "sess-none", "internet",
            100, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ALREADY_SETTLED,
            "no reservation=ALREADY_SETTLED (got %d)", rc);
}

static void scenario_settle_db_outage(void)
{
    int64_t new_available = -1;
    int exhausted = 0;
    int rc;

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ERROR, "db outage settle=SETTLE_ERROR (got %d)",
            rc);
}

static void scenario_eligibility(void)
{
    ocs_db_subscriber_t sub;

    put_subscriber(IMSI, "active");
    CHECK(ocs_db_find_subscriber_by_imsi(IMSI, &sub) == OGS_OK,
            "active subscriber found");
    CHECK(ocs_db_subscriber_is_active(&sub), "active subscriber eligible");

    memset(&sub, 0, sizeof(sub));
    snprintf(sub.status, sizeof(sub.status), "suspended");
    CHECK(!ocs_db_subscriber_is_active(&sub),
            "suspended subscriber not eligible");

    memset(&sub, 0, sizeof(sub));
    CHECK(!ocs_db_subscriber_is_active(&sub),
            "empty status not eligible");
    CHECK(!ocs_db_subscriber_is_active(NULL),
            "null subscriber not eligible");
}

/* ------------------------------------------------------------------ */
/* Fault injection helpers                                             */
/* ------------------------------------------------------------------ */

static void shutdown_isolated_server(void)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    bson_t *cmd = BCON_NEW("shutdown", BCON_INT32(1), "force", BCON_BOOL(true));
    bson_t reply;
    bson_error_t error;

    bson_init(&reply);
    mongoc_client_command_simple(client, "admin", cmd, NULL, &reply, &error);
    bson_destroy(&reply);
    bson_destroy(cmd);

    /* Give the server a moment to stop accepting connections. */
    ogs_msleep(500);
}


/* ------------------------------------------------------------------ */
/* SMS operation ledger scenarios                                      */
/* ------------------------------------------------------------------ */

static void sms_op_init(ocs_sms_op_t *op, const char *sid, int number)
{
    memset(op, 0, sizeof(*op));
    snprintf(op->imsi, sizeof(op->imsi), "%s", IMSI);
    snprintf(op->session_id, sizeof(op->session_id), "%s", sid);
    op->cc_request_type = 4;   /* EVENT_REQUEST */
    op->cc_request_number = number;
    op->count = 1;
    ocs_sms_op_make_id(op->imsi, op->session_id, op->cc_request_type,
            op->cc_request_number, op->id);
}

static void sms_fixture(int64_t total, int64_t used, int64_t avail)
{
    balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600,
                            total, used, avail };
    mongoc_collection_t *c;

    /* Start from a clean, production-shaped fixture: one balance document per
     * IMSI and the unique usage index the deployment installs. */
    c = coll("ocs_balances");
    mongoc_collection_drop(c, NULL);
    mongoc_collection_destroy(c);
    c = coll("ocs_subscribers");
    mongoc_collection_drop(c, NULL);
    mongoc_collection_destroy(c);
    c = coll("ocs_usage_records");
    mongoc_collection_drop(c, NULL);
    mongoc_collection_destroy(c);

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    create_usage_unique_index();
}

static int sms_charge(ocs_sms_op_t *op, ocs_sms_op_begin_t *how_out)
{
    ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
    int rc;

    rc = ocs_sms_op_begin(op, &how);
    if (how_out) *how_out = how;
    if (rc != OGS_OK) return OGS_ERROR;
    if (how == OCS_SMS_OP_BEGIN_CHARGED) return OGS_OK;
    if (how == OCS_SMS_OP_BEGIN_BLOCKED) return OGS_ERROR;

    rc = ocs_sms_op_apply_debit(op);
    if (rc == OCS_DB_DEBIT_INSUFFICIENT) {
        (void)ocs_sms_op_reject(op, "insufficient_quota");
        return rc;
    }
    if (rc != OGS_OK) return rc;

    if (ocs_sms_op_complete_with_usage(op, "rule-sms", 3001, 1,
                "calling", "called", 0, "calling", "") != OGS_OK)
        return OGS_ERROR;

    return OGS_OK;
}

static int64_t usage_count(void)
{
    mongoc_collection_t *c = coll("ocs_usage_records");
    int64_t n = mongoc_collection_count_documents(c, bson_new(), NULL,
            NULL, NULL, NULL);
    mongoc_collection_destroy(c);
    return n;
}

static char *op_state_of(const ocs_sms_op_t *op, char *buf, size_t len)
{
    mongoc_collection_t *c = coll("ocs_charging_operations");
    bson_t *query = BCON_NEW("_id", BCON_UTF8(op->id));
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            c, query, NULL, NULL);
    const bson_t *doc;
    bson_iter_t iter;

    buf[0] = '\0';
    if (mongoc_cursor_next(cursor, &doc) &&
        bson_iter_init_find(&iter, doc, "state") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        snprintf(buf, len, "%s", bson_iter_utf8(&iter, NULL));

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    mongoc_collection_destroy(c);
    return buf;
}

static void scenario_sms_op_charge(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    char state[32];
    ocs_sms_op_begin_t how;
    int rc;

    sms_fixture(10, 0, 10);
    sms_op_init(&op, "sess-sms-1", 1);

    rc = sms_charge(&op, &how);
    CHECK(rc == OGS_OK, "charge rc=OGS_OK (got %d)", rc);
    CHECK(how == OCS_SMS_OP_BEGIN_NEW, "first attempt is NEW (got %d)", how);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "sms_used=1 (got %ld)", (long)bal.sms_used);
    CHECK(bal.sms_available == 9, "sms_available=9 (got %ld)",
            (long)bal.sms_available);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
    CHECK(!strcmp(op_state_of(&op, state, sizeof(state)), "COMPLETE"),
            "operation COMPLETE (got %s)", state);
}

static void scenario_sms_op_replay(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    ocs_sms_op_begin_t how;
    int rc;

    sms_fixture(10, 0, 10);
    sms_op_init(&op, "sess-sms-1", 1);

    rc = sms_charge(&op, &how);
    CHECK(rc == OGS_OK, "first charge ok (got %d)", rc);

    rc = sms_charge(&op, &how);
    CHECK(rc == OGS_OK, "replay rc=OGS_OK (got %d)", rc);
    CHECK(how == OCS_SMS_OP_BEGIN_CHARGED,
            "replay recognised as CHARGED (got %d)", how);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "replay does not charge twice (got %ld)",
            (long)bal.sms_used);
    CHECK(usage_count() == 1, "replay does not duplicate usage (got %ld)",
            (long)usage_count());
}

/* A charged, B charged, compensate A twice: B must stay charged. */
static void scenario_sms_ab_compensate(void)
{
    ocs_sms_op_t a, b;
    ocs_db_balance_t bal;
    int rc;

    sms_fixture(10, 0, 10);

    /* A: debit applied, usage insert "failed" -> DEBITED, then B completes. */
    sms_op_init(&a, "sess-A", 1);
    rc = ocs_sms_op_begin(&a, NULL);
    CHECK(rc == OGS_OK, "A registered (got %d)", rc);
    rc = ocs_sms_op_apply_debit(&a);
    CHECK(rc == OGS_OK, "A debited (got %d)", rc);

    sms_op_init(&b, "sess-B", 1);
    CHECK(sms_charge(&b, NULL) == OGS_OK, "B charged");

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 2, "A+B charged (got %ld)", (long)bal.sms_used);

    rc = ocs_sms_op_compensate(&a, "usage_insert_failed");
    CHECK(rc == OGS_OK, "first compensation of A ok (got %d)", rc);
    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "A refunded, B intact (got %ld)",
            (long)bal.sms_used);

    rc = ocs_sms_op_compensate(&a, "duplicate_compensation");
    CHECK(rc == OGS_OK, "second compensation of A is a no-op (got %d)", rc);
    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "B still charged after second refund (got %ld)",
            (long)bal.sms_used);
    CHECK(bal.sms_available == 9, "quota not minted (got %ld)",
            (long)bal.sms_available);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "sms invariant holds");
}

/* Compensating a COMPLETE operation must be refused. */
static void scenario_sms_compensate_complete(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    int rc;

    sms_fixture(10, 0, 10);
    sms_op_init(&op, "sess-sms-c", 1);
    CHECK(sms_charge(&op, NULL) == OGS_OK, "charge ok");

    rc = ocs_sms_op_compensate(&op, "should_be_refused");
    CHECK(rc != OGS_OK, "compensation of a COMPLETE op refused (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "no refund applied (got %ld)",
            (long)bal.sms_used);
}

/* Refusal is terminal but retryable once quota exists. */
static void scenario_sms_reject_retry(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    char state[32];
    int rc;

    sms_fixture(10, 10, 0);
    sms_op_init(&op, "sess-sms-r", 1);

    rc = sms_charge(&op, NULL);
    CHECK(rc == OCS_DB_DEBIT_INSUFFICIENT,
            "no quota -> INSUFFICIENT (got %d)", rc);
    CHECK(!strcmp(op_state_of(&op, state, sizeof(state)), "REJECTED"),
            "operation REJECTED (got %s)", state);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 10, "no charge on refusal (got %ld)",
            (long)bal.sms_used);

    /* Subscriber tops up; the same event is retried. */
    {
        balance_fixture_t f = { 1000, 0, 0, 1000, 3600, 0, 0, 3600,
                                20, 10, 10 };
        mongoc_collection_t *c = coll("ocs_balances");
        mongoc_collection_drop(c, NULL);
        mongoc_collection_destroy(c);
        put_balance(IMSI, &f);
    }

    rc = sms_charge(&op, NULL);
    CHECK(rc == OGS_OK, "retry after top-up charges (got %d)", rc);
    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 11, "exactly one charge (got %ld)",
            (long)bal.sms_used);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
}

/* N threads, N distinct events, one SMS left: exactly one charge. */
typedef struct {
    const char *sid;
    int number;
    int rc;
} sms_thread_arg_t;

static void *sms_thread_fn(void *p)
{
    sms_thread_arg_t *arg = p;
    ocs_sms_op_t op;

    memset(&op, 0, sizeof(op));
    snprintf(op.imsi, sizeof(op.imsi), "%s", IMSI);
    snprintf(op.session_id, sizeof(op.session_id), "%s", arg->sid);
    op.cc_request_type = 4;
    op.cc_request_number = arg->number;
    op.count = 1;

    arg->rc = sms_charge(&op, NULL);
    return NULL;
}

static void scenario_sms_op_concurrent(void)
{
    enum { N = 8 };
    pthread_t t[N];
    sms_thread_arg_t args[N];
    ocs_db_balance_t bal;
    int ok = 0, i;

    sms_fixture(1, 0, 1);

    for (i = 0; i < N; i++) {
        char sid[32];
        snprintf(sid, sizeof(sid), "sess-multi-%d", i);
        args[i].sid = strdup(sid);
        args[i].number = 1;
        args[i].rc = -999;
    }
    for (i = 0; i < N; i++)
        pthread_create(&t[i], NULL, sms_thread_fn, &args[i]);
    for (i = 0; i < N; i++)
        pthread_join(t[i], NULL);

    for (i = 0; i < N; i++) {
        if (args[i].rc == OGS_OK) ok++;
    }

    CHECK(ok == 1, "exactly one of %d distinct events charged (got %d)",
            N, ok);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "sms_used=1 (got %ld)", (long)bal.sms_used);
    CHECK(bal.sms_available == 0, "sms_available=0 (got %ld)",
            (long)bal.sms_available);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
}

/* Phase commands: perform a prefix of the real flow, then exit. */
static void scenario_sms_phase_debit_ambig(void)
{
    ocs_sms_op_t op;

    sms_op_init(&op, "sess-ambig", 1);
    if (ocs_sms_op_begin(&op, NULL) != OGS_OK) exit(2);
    if (ocs_sms_op_apply_debit(&op) != OGS_OK) exit(2);
    printf("phase=debit-ambig op=%s\n", op.id);
}

static void scenario_sms_phase_debit(void)
{
    ocs_sms_op_t op;

    sms_op_init(&op, "sess-phase", 1);
    if (ocs_sms_op_begin(&op, NULL) != OGS_OK) exit(2);
    if (ocs_sms_op_apply_debit(&op) != OGS_OK) exit(2);
    printf("phase=debit op=%s\n", op.id);
}

static void scenario_sms_phase_debit_usage(void)
{
    ocs_sms_op_t op;

    sms_op_init(&op, "sess-phase", 1);
    if (ocs_sms_op_begin(&op, NULL) != OGS_OK) exit(2);
    if (ocs_sms_op_apply_debit(&op) != OGS_OK) exit(2);
    if (ocs_sms_op_complete_with_usage(&op, "rule-sms", 3001, 1,
                "calling", "called", 0, "calling", "") != OGS_OK) exit(2);
    printf("phase=debit+usage op=%s\n", op.id);
}

static void scenario_sms_phase_compensated(void)
{
    ocs_sms_op_t op;

    sms_op_init(&op, "sess-phase", 1);
    if (ocs_sms_op_begin(&op, NULL) != OGS_OK) exit(2);
    if (ocs_sms_op_apply_debit(&op) != OGS_OK) exit(2);
    if (ocs_sms_op_compensate(&op, "phase_emulation") != OGS_OK) exit(2);
    printf("phase=compensated op=%s\n", op.id);
}

/* Resume the operation started by a crashed process and verify the outcome. */
static void scenario_sms_resume(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    char state[32];
    ocs_sms_op_begin_t how;
    int rc;

    sms_op_init(&op, "sess-phase", 1);
    rc = sms_charge(&op, &how);
    CHECK(rc == OGS_OK, "resume completes the charge (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "charged exactly once (got %ld)",
            (long)bal.sms_used);
    CHECK(bal.sms_available == 9, "available=9 (got %ld)",
            (long)bal.sms_available);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
    CHECK(!strcmp(op_state_of(&op, state, sizeof(state)), "COMPLETE"),
            "operation COMPLETE (got %s)", state);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "sms invariant holds");
}

/* Same request charged by two independent processes. */
static void scenario_sms_cross_process_charge(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    int rc;

    sms_op_init(&op, "sess-xproc", 1);
    rc = sms_charge(&op, NULL);
    printf("process charge rc=%d\n", rc);
    if (rc != OGS_OK && rc != OCS_DB_DEBIT_INSUFFICIENT)
        exit(2);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    printf("balance sms_used=%ld sms_available=%ld\n",
            (long)bal.sms_used, (long)bal.sms_available);
}

static void scenario_fixture_sms(void)
{
    create_usage_unique_index();
    sms_fixture(10, 0, 10);
    printf("fixture=sms imsi=%s total=10 used=0 available=10\n", IMSI);
}

static void scenario_fixture_gy(void)
{
    settle_fixture();
    printf("fixture=gy imsi=%s\n", IMSI);
}

static void scenario_sms_verify_charged_once(void)
{
    ocs_db_balance_t bal;
    char state[32];
    ocs_sms_op_t op;

    sms_op_init(&op, "sess-xproc", 1);
    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "cross-process charge counted once (got %ld)",
            (long)bal.sms_used);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
    CHECK(!strcmp(op_state_of(&op, state, sizeof(state)), "COMPLETE"),
            "operation COMPLETE (got %s)", state);
}

/* ------------------------------------------------------------------ */
/* Gy settlement lifecycle scenarios                                   */
/* ------------------------------------------------------------------ */

/*
 * More than 64 later settlements of the same IMSI must not remove the
 * protection of an older in-flight settlement.
 */
static void shift_reserved(const char *imsi, int64_t delta)
{
    mongoc_collection_t *c = coll("ocs_balances");
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    bson_t *update = BCON_NEW(
            "$inc", "{",
                "data_reserved", BCON_INT64(delta),
                "data_available", BCON_INT64(-delta),
            "}");
    bson_error_t error;

    if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                NULL, &error)) {
        fprintf(stderr, "harness: reserved shift failed: %s\n", error.message);
        exit(2);
    }
    bson_destroy(query);
    bson_destroy(update);
    mongoc_collection_destroy(c);
}

static void scenario_settle_eviction(void)
{
    balance_fixture_t f = { 100000, 100, 200, 99700, 3600, 0, 0, 3600,
                            10, 0, 10 };
    ocs_db_balance_t bal;
    int64_t new_available = 0;
    int64_t used_after_a;
    int exhausted = 0;
    int rc, i;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    put_data_reservation(IMSI, "sess-gy-1", "internet", 200);

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "A settled (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "A debited once (got %ld)",
            (long)bal.data_used);
    used_after_a = bal.data_used;

    /* 100 later settlements of the same subscriber (other sessions). */
    for (i = 0; i < 100; i++) {
        char sid[32];
        snprintf(sid, sizeof(sid), "sess-gy-bulk-%d", i);
        put_data_reservation(IMSI, sid, "internet", 10);
        shift_reserved(IMSI, 10);
        rc = ocs_db_settle_active_reservation(IMSI, sid, "internet",
                10, &new_available, &exhausted);
        if (rc != OGS_OK) {
            CHECK(0, "bulk settlement %d failed rc=%d", i, rc);
            return;
        }
    }

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == used_after_a + 1000,
            "100 later settlements charged normally (got %ld)",
            (long)bal.data_used);

    /* Retry A: recognised as settled, never re-debited. */
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ALREADY_SETTLED,
            "retry of A after 100 settlements = ALREADY_SETTLED (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == used_after_a + 1000,
            "A not re-debited (used=%ld)", (long)bal.data_used);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/*
 * Crash after the claim (plan recorded, balance not written): the retry must
 * apply the *recorded* deltas exactly once.
 */
static void scenario_settle_resume_plan(void)
{
    ocs_db_balance_t bal;
    char state[16];
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    settle_fixture();

    /*
     * Emulate a crashed attempt: plan recorded and the balance claim already
     * pushed (the contract writes the plan only after the claim), delta not
     * yet applied.
     */
    {
        mongoc_collection_t *c = coll("ocs_reservations");
        bson_t *query = BCON_NEW("session_id", BCON_UTF8("sess-gy-1"));
        bson_t *update = BCON_NEW(
                "$set", "{",
                    "settle_token", BCON_UTF8("aaaaaaaaaaaaaaaaaaaaaaaa"),
                    "settle_state", BCON_UTF8("pending"),
                    "settle_used", BCON_INT64(150),
                    "settle_debit", BCON_INT64(150),
                    "settle_reserved", BCON_INT64(200),
                    "settle_released", BCON_INT64(50),
                    "settle_overuse", BCON_INT64(0),
                    "settle_protocol", BCON_INT32(3), "settle_fence", BCON_INT64(1),
                "}");
        bson_error_t error;
        if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: claim fixture failed: %s\n",
                    error.message);
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(update);
        mongoc_collection_destroy(c);
    }

    {
        mongoc_collection_t *c = coll("ocs_balances");
        bson_t *query = BCON_NEW("imsi", BCON_UTF8(IMSI));
        bson_t *update = BCON_NEW("$push", "{", "settle_tokens",
                BCON_UTF8("aaaaaaaaaaaaaaaaaaaaaaaa"), "}",
                "$set", "{", "gy_fence.aaaaaaaaaaaaaaaaaaaaaaaa",
                    BCON_INT64(1), "}");
        bson_error_t error;
        if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: token fixture failed: %s\n",
                    error.message);
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(update);
        mongoc_collection_destroy(c);
    }

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "resume settles (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "recorded debit applied once (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_reserved == 0, "reserved released (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_available == 750, "available=750 (got %ld)",
            (long)bal.data_available);
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation settled (got %s)", state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* A missing settlement plan must not be invented on a retry. */
static void scenario_settle_no_plan_double(void)
{
    ocs_db_balance_t bal;
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    settle_fixture();
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "first settle ok (got %d)", rc);

    /* Force the reservation back to active while the balance keeps the debit:
     * the retry must not settle it a second time. */
    {
        mongoc_collection_t *c = coll("ocs_reservations");
        bson_t *query = BCON_NEW("session_id", BCON_UTF8("sess-gy-1"));
        bson_t *update = BCON_NEW("$set", "{",
                "state", BCON_UTF8("active"),
                "settle_state", BCON_UTF8("applied"), "}");
        bson_error_t error;
        if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: revert fixture failed\n");
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(update);
        mongoc_collection_destroy(c);
    }

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ERROR,
            "contradictory plan fails closed (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "no second debit (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* One settlement attempt from an independent process. */
static void scenario_settle_xproc(void)
{
    int64_t new_available = 0;
    int exhausted = 0;
    int rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);

    printf("settle rc=%d new_available=%ld\n", rc, (long)new_available);
    fflush(stdout);
}

/* Verify the reservation was settled exactly once by the racing processes. */
static void scenario_settle_verify_once(void)
{
    ocs_db_balance_t bal;
    char state[16];

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "settled exactly once (used=%ld)",
            (long)bal.data_used);
    CHECK(bal.data_reserved == 0, "reserved released (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_available == 750, "available=750 (got %ld)",
            (long)bal.data_available);
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation settled (got %s)", state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* ------------------------------------------------------------------ */
/* Deterministic concurrency scenarios                                  */
/* ------------------------------------------------------------------ */

/*
 * Stale-worker reproducer (marker cleanup race).
 *
 * Worker B snapshots the operation while it is REGISTERED, worker A then
 * debits, writes usage and completes (which retires the balance marker).
 * Worker B finally applies its stale debit: the ownership fence must stop it.
 */
static void scenario_sms_stale_worker(void)
{
    ocs_sms_op_t a, b;
    ocs_db_balance_t bal;
    ocs_sms_op_begin_t how_a, how_b;
    char state[32];
    int rc;

    sms_fixture(10, 0, 10);

    sms_op_init(&a, "sess-stale", 1);
    rc = ocs_sms_op_begin(&a, &how_a);
    CHECK(rc == OGS_OK && how_a == OCS_SMS_OP_BEGIN_NEW,
            "A registers the operation (rc=%d how=%d)", rc, how_a);

    /* B loads the same operation: RESUME with a REGISTERED snapshot. */
    sms_op_init(&b, "sess-stale", 1);
    rc = ocs_sms_op_begin(&b, &how_b);
    CHECK(rc == OGS_OK && how_b == OCS_SMS_OP_BEGIN_RESUME,
            "B resumes and snapshots REGISTERED (rc=%d how=%d)", rc, how_b);
    CHECK(b.state == OCS_SMS_OP_REGISTERED && b.attempts == 1,
            "B snapshot state=%s gen=%ld",
            ocs_sms_op_state_name(b.state), (long)b.attempts);

    /* A completes the whole charge and retires the marker. */
    rc = ocs_sms_op_apply_debit(&a);
    CHECK(rc == OGS_OK, "A debits (got %d)", rc);
    rc = ocs_sms_op_complete_with_usage(&a, "rule-sms", 3001, 1,
            "calling", "called", 0, "calling", "");
    CHECK(rc == OGS_OK, "A completes (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "A charged exactly once (got %ld)",
            (long)bal.sms_used);

    /* The marker is gone now; only the ownership fence protects the balance. */
    rc = ocs_sms_op_apply_debit(&b);
    CHECK(rc != OGS_OK, "stale debit refused (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "no second debit (got %ld)", (long)bal.sms_used);
    CHECK(bal.sms_available == 9, "available unchanged (got %ld)",
            (long)bal.sms_available);
    CHECK(usage_count() == 1, "one usage record (got %ld)",
            (long)usage_count());
    CHECK(!strcmp(op_state_of(&a, state, sizeof(state)), "COMPLETE"),
            "operation stays COMPLETE (got %s)", state);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "sms invariant holds");
}

/*
 * Generation (ABA) regression: a stale attempt must not debit or refund the
 * new attempt's charge.
 */
static void scenario_sms_generation_aba(void)
{
    ocs_sms_op_t gen1, stale, gen2;
    ocs_db_balance_t bal;
    ocs_sms_op_begin_t how;
    char state[32];
    int rc;

    sms_fixture(10, 0, 10);

    /* Attempt 1: debit, then compensate (usage insert failure path). */
    sms_op_init(&gen1, "sess-aba", 1);
    CHECK(ocs_sms_op_begin(&gen1, &how) == OGS_OK &&
            how == OCS_SMS_OP_BEGIN_NEW, "attempt 1 registered");
    CHECK(ocs_sms_op_apply_debit(&gen1) == OGS_OK, "attempt 1 debited");

    stale = gen1;   /* a worker that will not learn about later transitions */

    CHECK(ocs_sms_op_compensate(&gen1, "usage_failed") == OGS_OK,
            "attempt 1 refunded");
    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 0, "attempt 1 refunded on the balance (got %ld)",
            (long)bal.sms_used);

    /* Same event retried: generation 2. */
    sms_op_init(&gen2, "sess-aba", 1);
    CHECK(ocs_sms_op_begin(&gen2, &how) == OGS_OK &&
            how == OCS_SMS_OP_BEGIN_RETRY, "attempt 2 registered (how=%d)", how);
    CHECK(gen2.attempts == 2, "generation advanced to 2 (got %ld)",
            (long)gen2.attempts);
    CHECK(ocs_sms_op_apply_debit(&gen2) == OGS_OK, "attempt 2 debited");

    /* Stale attempt-1 debit must be refused. */
    rc = ocs_sms_op_apply_debit(&stale);
    CHECK(rc != OGS_OK, "stale generation debit refused (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "only attempt 2 is charged (got %ld)",
            (long)bal.sms_used);

    /* Stale attempt-1 refund must be refused and must not touch attempt 2. */
    rc = ocs_sms_op_compensate(&stale, "stale_refund");
    CHECK(rc != OGS_OK, "stale generation refund refused (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "attempt 2 charge survives the stale refund "
            "(got %ld)", (long)bal.sms_used);
    CHECK(bal.sms_available == 9, "no quota minted (got %ld)",
            (long)bal.sms_available);

    CHECK(ocs_sms_op_complete_with_usage(&gen2, "rule-sms", 3001, 1,
                "calling", "called", 0, "calling", "") == OGS_OK,
            "attempt 2 completes");
    CHECK(!strcmp(op_state_of(&gen2, state, sizeof(state)), "COMPLETE"),
            "operation COMPLETE (got %s)", state);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "sms invariant holds");
}

/* Completion and compensation racing on the same debit. */
static int g_race_rc_complete;
static int g_race_rc_compensate;

static void *race_complete_fn(void *arg)
{
    ocs_sms_op_t *op = arg;
    g_race_rc_complete = ocs_sms_op_complete_with_usage(op,
            "rule-sms", 3001, 1, "calling", "called", 0, "calling", "");
    return NULL;
}

static void *race_compensate_fn(void *arg)
{
    ocs_sms_op_t *op = arg;
    g_race_rc_compensate = ocs_sms_op_compensate(op, "race");
    return NULL;
}

static void scenario_sms_complete_vs_compensate(void)
{
    ocs_sms_op_t op, op2;
    ocs_db_balance_t bal;
    char state[32];
    pthread_t tc, tk;
    int i, aborted = 0, completed = 0;

    for (i = 0; i < 20 && !aborted; i++) {
        ocs_sms_op_begin_t how;
        char sid[32];

        sms_fixture(10, 0, 10);
        ocs_db_find_balance_by_imsi(IMSI, &bal);

        snprintf(sid, sizeof(sid), "sess-race-%d", i);
        sms_op_init(&op, sid, 1);
        if (ocs_sms_op_begin(&op, &how) != OGS_OK ||
            ocs_sms_op_apply_debit(&op) != OGS_OK) {
            CHECK(0, "race setup failed at iteration %d", i);
            return;
        }

        op2 = op;   /* second worker with the same snapshot */
        g_race_rc_complete = -999;
        g_race_rc_compensate = -999;

        pthread_create(&tc, NULL, race_complete_fn, &op);
        pthread_create(&tk, NULL, race_compensate_fn, &op2);
        pthread_join(tc, NULL);
        pthread_join(tk, NULL);

        ocs_db_find_balance_by_imsi(IMSI, &bal);
        op_state_of(&op, state, sizeof(state));

        if (!strcmp(state, "COMPLETE")) {
            completed++;
            if (bal.sms_used != 1 || usage_count() != 1) {
                CHECK(0, "COMPLETE with inconsistent balance used=%ld usage=%ld",
                        (long)bal.sms_used, (long)usage_count());
                aborted = 1;
            }
        } else if (!strcmp(state, "COMPENSATED")) {
            if (bal.sms_used != 0) {
                CHECK(0, "COMPENSATED with used=%ld", (long)bal.sms_used);
                aborted = 1;
            }
        } else {
            CHECK(0, "unexpected final state %s", state);
            aborted = 1;
        }
    }

    if (!aborted) {
        CHECK(1, "20 completion/compensation races stayed consistent "
                "(completed=%d)", completed);
        ocs_db_find_balance_by_imsi(IMSI, &bal);
        CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
                "sms invariant holds");
    }
}

/* Pre-seeded conflicting usage identity must block, never replay success. */
static void scenario_sms_conflict_duplicate(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how;
    ocs_db_balance_t bal;
    int rc;

    sms_fixture(10, 0, 10);
    CHECK(ocs_db_insert_sms_usage("sess-conflict", "999990000000099", 4, 1,
                1, 1, "sms_event", "rule-sms", 3001, 1,
                "calling", "called", 0, "calling", "") == OGS_OK,
            "conflicting usage record seeded");

    sms_op_init(&op, "sess-conflict", 1);
    rc = ocs_sms_op_begin(&op, &how);
    CHECK(rc == OGS_OK && how == OCS_SMS_OP_BEGIN_BLOCKED,
            "conflicting identity blocks the operation (rc=%d how=%d)",
            rc, how);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 0, "nothing charged (got %ld)", (long)bal.sms_used);
}

/* Unknown persisted state must not be treated as REGISTERED. */
static void scenario_sms_unknown_state(void)
{
    ocs_sms_op_t op;
    ocs_sms_op_begin_t how;
    mongoc_collection_t *c;
    bson_t *doc;
    ocs_db_balance_t bal;
    char id[OCS_SMS_OP_ID_LEN];
    int rc;

    sms_fixture(10, 0, 10);

    ocs_sms_op_make_id(IMSI, "sess-unknown", 4, 1, id);
    c = coll("ocs_charging_operations");
    doc = BCON_NEW(
            "_id", BCON_UTF8(id),
            "op_type", BCON_UTF8("sms_event"),
            "imsi", BCON_UTF8(IMSI),
            "session_id", BCON_UTF8("sess-unknown"),
            "cc_request_type", BCON_UTF8("EVENT"),
            "cc_request_number", BCON_INT32(1),
            "count", BCON_INT64(1),
            "state", BCON_UTF8("BOGUS_STATE"),
            "attempts", BCON_INT64(1));
    insert_or_die(c, doc);
    bson_destroy(doc);
    mongoc_collection_destroy(c);

    sms_op_init(&op, "sess-unknown", 1);
    rc = ocs_sms_op_begin(&op, &how);
    CHECK(rc == OGS_OK && how == OCS_SMS_OP_BEGIN_BLOCKED,
            "unknown state blocks (rc=%d how=%d)", rc, how);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 0, "nothing charged (got %ld)", (long)bal.sms_used);
}

/* ------------------------------------------------------------------ */
/* Ambiguous usage commit: real commit, lost reply                     */
/* ------------------------------------------------------------------ */

/*
 * Configure a MongoDB failCommand fail point on the disposable test server.
 * The harness only ever runs against an isolated instance started with
 * enableTestCommands=1.
 */
static int configure_failpoint(const char *command, const char *collection,
        int times, int error_code)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    bson_t cmd;
    bson_t reply;
    bson_error_t error;
    char ns[256];
    bool ok;

    snprintf(ns, sizeof(ns), "%s.%s", ogs_mongoc()->name, collection);

    bson_init(&cmd);
    BSON_APPEND_UTF8(&cmd, "configureFailPoint", "failCommand");
    {
        bson_t mode;
        bson_init(&mode);
        BSON_APPEND_INT32(&mode, "times", times > 0 ? times : 1);
        BSON_APPEND_DOCUMENT(&cmd, "mode", &mode);
        bson_destroy(&mode);
    }
    {
        bson_t data;
        bson_t cmds;

        bson_init(&data);
        bson_init(&cmds);
        BSON_APPEND_UTF8(&cmds, "0", command);
        BSON_APPEND_ARRAY(&data, "failCommands", &cmds);
        bson_destroy(&cmds);
        BSON_APPEND_UTF8(&data, "namespace", ns);
        BSON_APPEND_INT32(&data, "errorCode", error_code);
        BSON_APPEND_DOCUMENT(&cmd, "data", &data);
        bson_destroy(&data);
    }

    bson_init(&reply);
    ok = mongoc_client_command_simple(client, "admin", &cmd, NULL,
            &reply, &error);
    if (!ok)
        fprintf(stderr, "harness: failpoint %s on %s failed: %s\n",
                command, ns, error.message);
    bson_destroy(&reply);
    bson_destroy(&cmd);

    return ok ? 0 : -1;
}

/* Another process persists the usage record: the server-side commit whose
 * reply the first worker never sees. */
static void scenario_sms_usage_seed(void)
{
    int rc = ocs_db_insert_sms_usage("sess-ambig", IMSI, 4, 1, 1, 1,
            "sms_event", "rule-sms", 3001, 1,
            "calling", "called", 0, "calling", "");

    printf("seed rc=%d\n", rc);
    fflush(stdout);
    if (rc != OGS_OK) exit(2);
}

/*
 * The insert is executed by the server but its reply is delayed beyond the
 * client socket timeout, so the client sees an error for a committed write.
 * The ledger must confirm the durable record and complete instead of
 * compensating.
 */
static void scenario_sms_ambiguous_commit(void)
{
    ocs_sms_op_t op;
    ocs_db_balance_t bal;
    ocs_sms_op_begin_t how;
    char state[32];
    int rc;

    /*
     * Preconditions prepared by the runner in separate processes:
     *   - the operation is DEBITED (the debit is durable);
     *   - the usage record was written by another process (the commit whose
     *     reply the original worker never received).
     * The insert below is then failed by a real server-side fail point, so the
     * code sees "driver error + durable record": the ambiguous outcome.
     */
    sms_op_init(&op, "sess-ambig", 1);
    rc = ocs_sms_op_begin(&op, &how);
    CHECK(rc == OGS_OK && how == OCS_SMS_OP_BEGIN_RESUME,
            "operation resumes as DEBITED (rc=%d how=%d)", rc, how);
    CHECK(op.state == OCS_SMS_OP_DEBITED, "snapshot state=%s",
            ocs_sms_op_state_name(op.state));

    /*
     * Another process performs the server-side commit now, after this worker
     * snapshotted the operation: the durable record exists while this worker
     * still believes its own insert has not happened.
     */
    {
        char cmd[1024];

        snprintf(cmd, sizeof(cmd), "'%s' sms-usage-seed >/dev/null 2>&1",
                g_self);
        if (system(cmd) != 0) {
            CHECK(0, "seed process failed");
            return;
        }
    }

    if (configure_failpoint("insert", "ocs_usage_records", 1, 11602) != 0) {
        CHECK(0, "cannot configure the fail point");
        return;
    }

    rc = ocs_sms_op_complete_with_usage(&op, "rule-sms", 3001, 1,
            "calling", "called", 0, "calling", "");
    CHECK(rc == OGS_OK, "ambiguous commit resolved as success (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.sms_used == 1, "charged once (got %ld)", (long)bal.sms_used);
    CHECK(usage_count() == 1, "one authoritative usage record (got %ld)",
            (long)usage_count());
    CHECK(!strcmp(op_state_of(&op, state, sizeof(state)), "COMPLETE"),
            "operation COMPLETE (got %s)", state);
    CHECK(bal.sms_used + bal.sms_available == bal.sms_total,
            "sms invariant holds");
}

/* ------------------------------------------------------------------ */
/* Gy terminal guards and long-term recovery                            */
/* ------------------------------------------------------------------ */

/* A settled reservation must never be re-settled or downgraded. */
static void scenario_settle_terminal_guard(void)
{
    ocs_db_balance_t bal;
    char state[16];
    char settle_state[32];
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    settle_fixture();
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "settled once (got %d)", rc);

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ALREADY_SETTLED,
            "second settlement refused (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "no second debit (got %ld)",
            (long)bal.data_used);
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation state settled (got %s)", state);
    CHECK(!strcmp(reservation_settle_state("sess-gy-1", settle_state,
                    sizeof(settle_state)), "settled"),
            "settle_state stays settled (got %s)", settle_state);
}

/*
 * Unfinished settlement that survives 100 later settlements of the same IMSI.
 * The balance delta of A is applied but A is not finalised; after 100 other
 * settlements, recovering A must finalise it without another debit.
 */
static void scenario_settle_unresolved_100(void)
{
    balance_fixture_t f = { 100000, 100, 200, 99700, 3600, 0, 0, 3600,
                            10, 0, 10 };
    ocs_db_balance_t bal;
    char state[16];
    int64_t new_available = 0;
    int exhausted = 0;
    int64_t used_after_a;
    int rc, i;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    put_data_reservation_with_id(IMSI, "sess-gy-A", "internet", 200,
            "64b7f0c2a1d3e4f5a6b7c8d9");

    /*
     * A: plan recorded, delta applied, terminal update missing. The balance
     * token is already retired, exactly as the current contract leaves it.
     */
    mark_settle_delta_applied(IMSI, "sess-gy-A", "64b7f0c2a1d3e4f5a6b7c8d9", true);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "A's delta applied once (got %ld)",
            (long)bal.data_used);
    used_after_a = bal.data_used;

    for (i = 0; i < 100; i++) {
        char sid[32];
        snprintf(sid, sizeof(sid), "sess-gy-x-%d", i);
        put_data_reservation(IMSI, sid, "internet", 10);
        shift_reserved(IMSI, 10);
        rc = ocs_db_settle_active_reservation(IMSI, sid, "internet",
                10, &new_available, &exhausted);
        if (rc != OGS_OK) {
            CHECK(0, "later settlement %d failed rc=%d", i, rc);
            return;
        }
    }

    /* Recover the unfinished settlement of A. */
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-A", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "A finalised after 100 settlements (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == used_after_a + 1000,
            "A not debited again (used=%ld)", (long)bal.data_used);
    CHECK(!strcmp(reservation_state("sess-gy-A", state, sizeof(state)),
            "settled"), "A is settled (got %s)", state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* 64-bit volume accounting across the 2^32 boundary. */
static void scenario_settle_64bit(void)
{
    balance_fixture_t f = { 17179869184LL, 0, 4294968296LL, 12884900888LL,
                            3600, 0, 0, 3600, 10, 0, 10 };
    ocs_db_balance_t bal;
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    put_data_reservation(IMSI, "sess-gy-64", "internet", 4294968296LL);

    /* used == reserved == 2^32 + 1000 */
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-64", "internet",
            4294968296LL, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "64-bit settlement ok (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 4294968296LL, "data_used == 2^32+1000 (got %ld)",
            (long)bal.data_used);
    CHECK(bal.data_reserved == 0, "reserved released (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_available == 12884900888LL,
            "available unchanged (got %ld)", (long)bal.data_available);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant holds above 2^32");
}

/* Read-only index contract report. */
static void scenario_index_report(void)
{
    static const char *names[] = {
        "ocs_balances", "ocs_usage_records", "ocs_reservations",
        "ocs_charging_operations",
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        mongoc_collection_t *c = coll(names[i]);
        mongoc_cursor_t *cursor;
        const bson_t *doc;
        bson_iter_t iter;
        bson_error_t error;
        int count = 0;

        cursor = mongoc_collection_find_indexes_with_opts(c, NULL);
        while (mongoc_cursor_next(cursor, &doc)) {
            const char *name = "-";
            const char *key = "-";
            bool unique = false;
            char *key_json = NULL;

            if (bson_iter_init_find(&iter, doc, "name") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                name = bson_iter_utf8(&iter, NULL);
            if (bson_iter_init_find(&iter, doc, "unique") &&
                BSON_ITER_HOLDS_BOOL(&iter))
                unique = bson_iter_bool(&iter);
            if (bson_iter_init_find(&iter, doc, "key") &&
                BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *buf = NULL;
                uint32_t len = 0;
                bson_t key_doc;

                bson_iter_document(&iter, &len, &buf);
                bson_init_static(&key_doc, buf, len);
                key_json = bson_as_json(&key_doc, NULL);
                bson_destroy(&key_doc);
            }

            printf("index[%s] name=%s unique=%s key=%s\n",
                    names[i], name, unique ? "true" : "false",
                    key_json ? key_json : key);
            if (key_json) bson_free(key_json);
            count++;
        }
        if (mongoc_cursor_error(cursor, &error))
            printf("index[%s] ERROR:%s\n", names[i], error.message);
        mongoc_cursor_destroy(cursor);
        mongoc_collection_destroy(c);

        if (count == 0)
            printf("index[%s] WARNING: no index information returned\n",
                    names[i]);
    }
}

/*
 * Stale settlement worker: the reservation is already settled (the balance
 * token may even still be present, as after a crash between finalisation and
 * marker retirement). A late worker must not apply the delta again.
 */
static void scenario_settle_stale_worker(void)
{
    ocs_db_balance_t bal;
    char state[16];
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    settle_fixture();
    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OGS_OK, "first worker settles (got %d)", rc);

    /* Put the token back: the state a crash between step 5 and step 6 leaves. */
    {
        mongoc_collection_t *c = coll("ocs_balances");
        bson_t *query = BCON_NEW("imsi", BCON_UTF8(IMSI));
        bson_t *update = BCON_NEW("$push", "{", "settle_tokens",
                BCON_UTF8("stale-worker-token"), "}");
        bson_error_t error;

        if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: token re-insert failed: %s\n",
                    error.message);
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(update);
        mongoc_collection_destroy(c);
    }

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ALREADY_SETTLED,
            "late worker sees ALREADY_SETTLED (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 250, "no second debit (got %ld)",
            (long)bal.data_used);
    CHECK(!strcmp(reservation_state("sess-gy-1", state, sizeof(state)),
            "settled"), "reservation stays settled (got %s)", state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* A settlement token without a plan must be rejected, not guessed. */
static void scenario_settle_token_no_plan(void)
{
    ocs_db_balance_t bal;
    char settle_state[32];
    int64_t new_available = 0;
    int exhausted = 0;
    int rc;

    settle_fixture();
    {
        mongoc_collection_t *c = coll("ocs_reservations");
        bson_t *query = BCON_NEW("session_id", BCON_UTF8("sess-gy-1"));
        bson_t *update = BCON_NEW("$set", "{",
                "settle_token", BCON_UTF8("aaaaaaaaaaaaaaaaaaaaaaaa"), "}");
        bson_error_t error;

        if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                    NULL, &error)) {
            fprintf(stderr, "harness: token-only fixture failed: %s\n",
                    error.message);
            exit(2);
        }
        bson_destroy(query);
        bson_destroy(update);
        mongoc_collection_destroy(c);
    }

    rc = ocs_db_settle_active_reservation(IMSI, "sess-gy-1", "internet",
            150, &new_available, &exhausted);
    CHECK(rc == OCS_DB_SETTLE_ERROR,
            "token without plan fails closed (got %d)", rc);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 100, "no debit applied (got %ld)",
            (long)bal.data_used);
    CHECK(!strcmp(reservation_settle_state("sess-gy-1", settle_state,
                    sizeof(settle_state)), "recovery_required"),
            "settle_state=recovery_required (got %s)", settle_state);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* Concurrent settlement of distinct reservations of one subscriber. */
#define SETTLE_THREADS 8

static void *settle_thread_fn(void *arg)
{
    char *sid = arg;
    int64_t na = 0;
    int ex = 0;

    return (void *)(intptr_t)ocs_db_settle_active_reservation(IMSI, sid,
            "internet", 100, &na, &ex);
}

static void scenario_settle_concurrent_distinct(void)
{
    balance_fixture_t f = { 100000, 0, 800, 99200, 3600, 0, 0, 3600,
                            10, 0, 10 };
    pthread_t t[SETTLE_THREADS];
    char sids[SETTLE_THREADS][32];
    ocs_db_balance_t bal;
    int ok = 0, i;

    put_subscriber(IMSI, "active");
    put_balance(IMSI, &f);
    for (i = 0; i < SETTLE_THREADS; i++) {
        snprintf(sids[i], sizeof(sids[i]), "sess-multi-gy-%d", i);
        put_data_reservation(IMSI, sids[i], "internet", 100);
    }

    for (i = 0; i < SETTLE_THREADS; i++)
        pthread_create(&t[i], NULL, settle_thread_fn, sids[i]);
    for (i = 0; i < SETTLE_THREADS; i++) {
        void *ret = NULL;
        pthread_join(t[i], &ret);
        if ((intptr_t)ret == OGS_OK) ok++;
    }

    CHECK(ok == SETTLE_THREADS, "all %d settlements succeeded (got %d)",
            SETTLE_THREADS, ok);

    ocs_db_find_balance_by_imsi(IMSI, &bal);
    CHECK(bal.data_used == 800, "used=800 (got %ld)", (long)bal.data_used);
    CHECK(bal.data_reserved == 0, "reserved=0 (got %ld)",
            (long)bal.data_reserved);
    CHECK(bal.data_available == 99200, "available=99200 (got %ld)",
            (long)bal.data_available);
    CHECK(bal.data_used + bal.data_reserved + bal.data_available ==
            bal.data_total, "invariant data_total holds");
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
        "usage: ocs-charging-harness <scenario>\n"
        "scenarios: voice-ok voice-zero voice-missing voice-capped\n"
        "           voice-db-outage\n"
        "           sms-ok sms-insufficient sms-concurrent-last sms-rollback\n"
        "           sms-rollback-guard sms-usage-idempotent sms-db-outage\n"
        "           settle-ok settle-retry settle-overuse\n"
        "           settle-crash-recovery settle-no-reservation\n"
        "           settle-db-outage eligibility\n");
}

int main(int argc, char **argv)
{
    const char *scenario;
    const char *uri;
    int rc;

    if (argc < 2) {
        usage();
        return 2;
    }
    scenario = argv[1];
    if (argv[0] && argv[0][0]) g_self = argv[0];

    uri = getenv("OCS_TEST_MONGODB_URI");
    if (!uri || !uri[0]) {
        fprintf(stderr, "harness: OCS_TEST_MONGODB_URI is required\n");
        return 2;
    }

    ogs_core()->log.level = OGS_LOG_ERROR;
    ogs_core_initialize();

    ocs_context_init();

    rc = ogs_dbi_init(uri);
    if (rc != OGS_OK) {
        fprintf(stderr, "harness: cannot connect to %s\n", uri);
        return 2;
    }

    /* Identity first: ocs_db_init() opens collection handles and every later
     * step may write, so nothing may run before the environment is verified. */
    const char *iso_err = harness_iso_verify(
            (mongoc_client_t *)ogs_mongoc()->client);
    if (iso_err) {
        fprintf(stderr, "harness: isolation check failed: %s\n", iso_err);
        return 2;
    }

    rc = ocs_db_init();
    if (rc != OGS_OK) {
        fprintf(stderr, "harness: ocs_db_init failed\n");
        return 2;
    }

    printf("scenario=%s\n", scenario);

    if (!strcmp(scenario, "voice-ok")) {
        drop_collections();
        scenario_voice_ok();
    } else if (!strcmp(scenario, "voice-zero")) {
        drop_collections();
        scenario_voice_zero();
    } else if (!strcmp(scenario, "voice-missing")) {
        drop_collections();
        scenario_voice_missing();
    } else if (!strcmp(scenario, "voice-capped")) {
        drop_collections();
        scenario_voice_capped();
    } else if (!strcmp(scenario, "voice-db-outage")) {
        shutdown_isolated_server();
        scenario_voice_db_outage();
    } else if (!strcmp(scenario, "sms-ok")) {
        drop_collections();
        scenario_sms_ok();
    } else if (!strcmp(scenario, "sms-insufficient")) {
        drop_collections();
        scenario_sms_insufficient();
    } else if (!strcmp(scenario, "sms-concurrent-last")) {
        drop_collections();
        scenario_sms_concurrent_last();
    } else if (!strcmp(scenario, "sms-rollback")) {
        drop_collections();
        scenario_sms_rollback();
    } else if (!strcmp(scenario, "sms-rollback-guard")) {
        drop_collections();
        scenario_sms_rollback_guard();
    } else if (!strcmp(scenario, "sms-usage-idempotent")) {
        drop_collections();
        create_usage_unique_index();
        scenario_sms_usage_idempotent();
    } else if (!strcmp(scenario, "sms-db-outage")) {
        shutdown_isolated_server();
        {
            int debit_rc = ocs_db_debit_sms(IMSI, 1);
            CHECK(debit_rc != OGS_OK, "sms debit under outage fails (got %d)",
                    debit_rc);
        }
    } else if (!strcmp(scenario, "settle-ok")) {
        drop_collections();
        scenario_settle_ok();
    } else if (!strcmp(scenario, "settle-retry")) {
        drop_collections();
        scenario_settle_retry();
    } else if (!strcmp(scenario, "settle-overuse")) {
        drop_collections();
        scenario_settle_overuse();
    } else if (!strcmp(scenario, "settle-crash-recovery")) {
        drop_collections();
        scenario_settle_crash_recovery();
    } else if (!strcmp(scenario, "settle-no-reservation")) {
        drop_collections();
        scenario_settle_no_reservation();
    } else if (!strcmp(scenario, "settle-db-outage")) {
        drop_collections();
        settle_fixture();
        shutdown_isolated_server();
        scenario_settle_db_outage();
    } else if (!strcmp(scenario, "eligibility")) {
        drop_collections();
        scenario_eligibility();
    } else if (!strcmp(scenario, "sms-op-charge")) {
        drop_collections();
        scenario_sms_op_charge();
    } else if (!strcmp(scenario, "sms-op-replay")) {
        drop_collections();
        scenario_sms_op_replay();
    } else if (!strcmp(scenario, "sms-ab-compensate")) {
        drop_collections();
        scenario_sms_ab_compensate();
    } else if (!strcmp(scenario, "sms-compensate-complete")) {
        drop_collections();
        scenario_sms_compensate_complete();
    } else if (!strcmp(scenario, "sms-reject-retry")) {
        drop_collections();
        scenario_sms_reject_retry();
    } else if (!strcmp(scenario, "sms-op-concurrent")) {
        drop_collections();
        scenario_sms_op_concurrent();
    } else if (!strcmp(scenario, "sms-phase-debit")) {
        scenario_sms_phase_debit();
    } else if (!strcmp(scenario, "sms-phase-debit-ambig")) {
        scenario_sms_phase_debit_ambig();
    } else if (!strcmp(scenario, "sms-phase-debit-usage")) {
        scenario_sms_phase_debit_usage();
    } else if (!strcmp(scenario, "sms-phase-compensated")) {
        scenario_sms_phase_compensated();
    } else if (!strcmp(scenario, "sms-resume")) {
        scenario_sms_resume();
    } else if (!strcmp(scenario, "sms-xproc-charge")) {
        scenario_sms_cross_process_charge();
    } else if (!strcmp(scenario, "sms-verify-charged-once")) {
        scenario_sms_verify_charged_once();
    } else if (!strcmp(scenario, "fixture-sms")) {
        drop_collections();
        scenario_fixture_sms();
    } else if (!strcmp(scenario, "fixture-gy")) {
        drop_collections();
        scenario_fixture_gy();
    } else if (!strcmp(scenario, "settle-eviction")) {
        drop_collections();
        scenario_settle_eviction();
    } else if (!strcmp(scenario, "settle-resume-plan")) {
        drop_collections();
        scenario_settle_resume_plan();
    } else if (!strcmp(scenario, "settle-no-plan-double")) {
        drop_collections();
        scenario_settle_no_plan_double();
    } else if (!strcmp(scenario, "settle-xproc")) {
        scenario_settle_xproc();
    } else if (!strcmp(scenario, "settle-verify-once")) {
        scenario_settle_verify_once();
    } else if (!strcmp(scenario, "sms-stale-worker")) {
        drop_collections();
        scenario_sms_stale_worker();
    } else if (!strcmp(scenario, "sms-generation-aba")) {
        drop_collections();
        scenario_sms_generation_aba();
    } else if (!strcmp(scenario, "sms-complete-vs-compensate")) {
        drop_collections();
        scenario_sms_complete_vs_compensate();
    } else if (!strcmp(scenario, "sms-conflict-duplicate")) {
        drop_collections();
        scenario_sms_conflict_duplicate();
    } else if (!strcmp(scenario, "sms-unknown-state")) {
        drop_collections();
        scenario_sms_unknown_state();
    } else if (!strcmp(scenario, "sms-usage-seed")) {
        scenario_sms_usage_seed();
    } else if (!strcmp(scenario, "sms-ambiguous-commit")) {
        scenario_sms_ambiguous_commit();
    } else if (!strcmp(scenario, "settle-terminal-guard")) {
        drop_collections();
        scenario_settle_terminal_guard();
    } else if (!strcmp(scenario, "settle-unresolved-100")) {
        drop_collections();
        scenario_settle_unresolved_100();
    } else if (!strcmp(scenario, "settle-stale-worker")) {
        drop_collections();
        scenario_settle_stale_worker();
    } else if (!strcmp(scenario, "settle-token-no-plan")) {
        drop_collections();
        scenario_settle_token_no_plan();
    } else if (!strcmp(scenario, "settle-concurrent-distinct")) {
        drop_collections();
        scenario_settle_concurrent_distinct();
    } else if (!strcmp(scenario, "settle-64bit")) {
        drop_collections();
        scenario_settle_64bit();
    } else if (!strcmp(scenario, "index-report")) {
        scenario_index_report();
    } else {
        fprintf(stderr, "harness: unknown scenario '%s'\n", scenario);
        usage();
        return 2;
    }

    printf("scenario=%s checks=%d failed=%d\n",
            scenario, checks_done, checks_failed);

    return checks_failed ? 1 : 0;
}
