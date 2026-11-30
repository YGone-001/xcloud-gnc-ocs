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

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

static int checks_done;
static int checks_failed;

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
        "ocs_reservations", "ocs_usage_records",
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

static void mark_settle_token_applied(const char *imsi, const char *oid_hex)
{
    mongoc_collection_t *c = coll("ocs_balances");
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    bson_t *update = BCON_NEW(
            "$push", "{",
                "settle_tokens", "{",
                    "$each", "[", BCON_UTF8(oid_hex), "]",
                "}",
            "}");
    bson_error_t error;

    if (!mongoc_collection_update(c, MONGOC_UPDATE_NONE, query, update,
                NULL, &error)) {
        fprintf(stderr, "harness: token fixture failed: %s\n", error.message);
        exit(2);
    }
    bson_destroy(query);
    bson_destroy(update);
    mongoc_collection_destroy(c);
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
    mark_settle_token_applied(IMSI, oid_hex);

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
    } else {
        fprintf(stderr, "harness: unknown scenario '%s'\n", scenario);
        usage();
        return 2;
    }

    printf("scenario=%s checks=%d failed=%d\n",
            scenario, checks_done, checks_failed);

    return checks_failed ? 1 : 0;
}
