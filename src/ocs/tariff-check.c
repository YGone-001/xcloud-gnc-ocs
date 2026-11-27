/*
 * Copyright (C) 2026 by YGone
 *
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * Tariff-check JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/tariff-check
 * query: ?plan_id=plan_default_10gb  (optional, check single plan)
 *
 * curl -s "http://127.0.0.17:9090/tariff-check" | jq .
 * curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq .
 *
 * Read-only. Does NOT modify tariff plans or rules.
 *
 * Checks:
 *   1. plan_exists        — plan_id found
 *   2. rule_id_unique     — no duplicate rule_id in plan
 *   3. apn_exists         — apn not empty
 *   4. charging_type_valid — data_volume or free
 *   5. data_volume_fields — quota_per_grant>0, validity_time>0, volume_threshold>=0
 *   6. rating_group       — non-negative
 *   7. service_identifier — non-negative
 *   8. priority_numeric   — is a number
 *   9. default_internet   — active data_volume rule for APN=internet
 *  10. default_ims        — active free rule for APN=ims
 *  11. no_duplicate_match — no duplicate (apn+rg+si) among active rules
 *  12. disabled_rules     — warning for disabled rules
 */

#include <string.h>
#include <stdbool.h>
#include <time.h>

#include "ogs-core.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "tariff-check.h"

#include "sbi/openapi/external/cJSON.h"

#include <mongoc/mongoc.h>
#include <microhttpd.h>

/* Max error/warning items per check */
#define MAX_CHECK_ITEMS 20

/* Max rules per plan for in-memory duplicate scan */
#define MAX_RULES_PER_PLAN 256

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void get_iso_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---- check result tracking (same pattern as billing-check) ---- */

typedef struct {
    int errors;
    int warnings;
    cJSON *items;
} check_result_t;

static void check_init(check_result_t *r)
{
    r->errors = 0;
    r->warnings = 0;
    r->items = NULL;
}

static void check_add_error(check_result_t *r, cJSON *item)
{
    r->errors++;
    if (!r->items)
        r->items = cJSON_CreateArray();
    if (r->items && cJSON_GetArraySize(r->items) < MAX_CHECK_ITEMS)
        cJSON_AddItemToArray(r->items, item);
    else
        cJSON_Delete(item);
}

static void check_add_warning(check_result_t *r, cJSON *item)
{
    r->warnings++;
    if (!r->items)
        r->items = cJSON_CreateArray();
    if (r->items && cJSON_GetArraySize(r->items) < MAX_CHECK_ITEMS)
        cJSON_AddItemToArray(r->items, item);
    else
        cJSON_Delete(item);
}

/* ---- helpers for BSON iteration ---- */

static const char *bson_get_utf8(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter))
        return bson_iter_utf8(&iter, NULL);
    return "";
}


/*
 * Rule snapshot for in-memory checks.
 * Populated by iterating the embedded rules[] array from a plan document.
 */
typedef struct {
    char rule_id[64];
    char apn[100];
    int64_t rating_group;
    int64_t service_identifier;
    char charging_type[32];
    int64_t quota_per_grant;
    int64_t validity_time;
    int64_t volume_threshold;
    int priority;
    bool priority_valid;
    bool disabled;     /* true if status == "disabled" */
} rule_snapshot_t;

/*
 * Run all checks on a single tariff plan document.
 * The plan document contains the embedded rules[] array.
 */
static void run_plan_checks(const bson_t *plan_doc,
                            const char *plan_id,
                            cJSON *checks_array,
                            int *out_errors,
                            int *out_warnings)
{
    int total_errors = 0;
    int total_warnings = 0;

    /* ---- Check 1: plan_exists ---- */
    {
        check_result_t cr;
        check_init(&cr);

        if (!plan_id || !*plan_id) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "message", "plan_id is empty");
            check_add_error(&cr, item);
        } else {
            cJSON *item = cJSON_CreateObject();
            char detail[128];
            snprintf(detail, sizeof(detail), "%s found", plan_id);
            cJSON_AddStringToObject(item, "detail", detail);
            /* informational, no error */
            cJSON_Delete(item);
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "plan_exists");
        cJSON_AddStringToObject(entry, "status", cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Extract rules[] into snapshot array ---- */
    rule_snapshot_t rules[MAX_RULES_PER_PLAN];
    int rule_count = 0;

    bson_iter_t top_iter;
    if (bson_iter_init_find(&top_iter, plan_doc, "rules") &&
        BSON_ITER_HOLDS_ARRAY(&top_iter) &&
        bson_iter_recurse(&top_iter, &top_iter)) {

        while (bson_iter_next(&top_iter) &&
               rule_count < MAX_RULES_PER_PLAN) {
            if (!BSON_ITER_HOLDS_DOCUMENT(&top_iter))
                continue;

            bson_iter_t r_iter;
            if (!bson_iter_recurse(&top_iter, &r_iter))
                continue;

            rule_snapshot_t *r = &rules[rule_count];
            memset(r, 0, sizeof(*r));

            /* Extract fields from the sub-document by iterating */
            while (bson_iter_next(&r_iter)) {
                const char *key = bson_iter_key(&r_iter);

                if (strcmp(key, "rule_id") == 0 &&
                    BSON_ITER_HOLDS_UTF8(&r_iter)) {
                    snprintf(r->rule_id, sizeof(r->rule_id),
                             "%s", bson_iter_utf8(&r_iter, NULL));
                } else if (strcmp(key, "apn") == 0 &&
                           BSON_ITER_HOLDS_UTF8(&r_iter)) {
                    snprintf(r->apn, sizeof(r->apn),
                             "%s", bson_iter_utf8(&r_iter, NULL));
                } else if (strcmp(key, "rating_group") == 0) {
                    if (BSON_ITER_HOLDS_INT64(&r_iter))
                        r->rating_group = bson_iter_int64(&r_iter);
                    else if (BSON_ITER_HOLDS_INT32(&r_iter))
                        r->rating_group = bson_iter_int32(&r_iter);
                } else if (strcmp(key, "service_identifier") == 0) {
                    if (BSON_ITER_HOLDS_INT64(&r_iter))
                        r->service_identifier = bson_iter_int64(&r_iter);
                    else if (BSON_ITER_HOLDS_INT32(&r_iter))
                        r->service_identifier = bson_iter_int32(&r_iter);
                } else if (strcmp(key, "charging_type") == 0 &&
                           BSON_ITER_HOLDS_UTF8(&r_iter)) {
                    snprintf(r->charging_type, sizeof(r->charging_type),
                             "%s", bson_iter_utf8(&r_iter, NULL));
                } else if (strcmp(key, "quota_per_grant") == 0) {
                    if (BSON_ITER_HOLDS_INT64(&r_iter))
                        r->quota_per_grant = bson_iter_int64(&r_iter);
                    else if (BSON_ITER_HOLDS_INT32(&r_iter))
                        r->quota_per_grant = bson_iter_int32(&r_iter);
                } else if (strcmp(key, "validity_time") == 0) {
                    if (BSON_ITER_HOLDS_INT64(&r_iter))
                        r->validity_time = bson_iter_int64(&r_iter);
                    else if (BSON_ITER_HOLDS_INT32(&r_iter))
                        r->validity_time = bson_iter_int32(&r_iter);
                } else if (strcmp(key, "volume_threshold") == 0) {
                    if (BSON_ITER_HOLDS_INT64(&r_iter))
                        r->volume_threshold = bson_iter_int64(&r_iter);
                    else if (BSON_ITER_HOLDS_INT32(&r_iter))
                        r->volume_threshold = bson_iter_int32(&r_iter);
                } else if (strcmp(key, "priority") == 0) {
                    if (BSON_ITER_HOLDS_INT32(&r_iter)) {
                        r->priority = bson_iter_int32(&r_iter);
                        r->priority_valid = true;
                    } else if (BSON_ITER_HOLDS_INT64(&r_iter)) {
                        r->priority = (int)bson_iter_int64(&r_iter);
                        r->priority_valid = true;
                    }
                } else if (strcmp(key, "status") == 0 &&
                           BSON_ITER_HOLDS_UTF8(&r_iter)) {
                    r->disabled =
                        (strcmp(bson_iter_utf8(&r_iter, NULL),
                               "disabled") == 0);
                }
            }

            rule_count++;
        }
    }

    /* ---- Check 2: rule_id_unique ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            for (int j = i + 1; j < rule_count; j++) {
                if (strcmp(rules[i].rule_id, rules[j].rule_id) == 0) {
                    cJSON *item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                    cJSON_AddStringToObject(item, "message",
                                            "duplicate rule_id");
                    check_add_error(&cr, item);
                }
            }
        }

        if (cr.errors == 0) {
            char detail[64];
            snprintf(detail, sizeof(detail),
                     "%d rules checked", rule_count);
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "detail", detail);
            cJSON_Delete(item);
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "rule_id_unique");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 3: apn_exists ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (!rules[i].apn[0]) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddStringToObject(item, "message", "apn is empty");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "apn_exists");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 4: charging_type_valid ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (strcmp(rules[i].charging_type, "data_volume") != 0 &&
                strcmp(rules[i].charging_type, "free") != 0 &&
                strcmp(rules[i].charging_type, "voice_time") != 0 &&
                strcmp(rules[i].charging_type, "sms_event") != 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddStringToObject(item, "charging_type",
                                        rules[i].charging_type);
                cJSON_AddStringToObject(item, "message",
                                        "invalid charging_type, expected data_volume, free, voice_time, or sms_event");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "charging_type_valid");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 5: data_volume quota fields ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (strcmp(rules[i].charging_type, "data_volume") != 0)
                continue;

            if (rules[i].quota_per_grant <= 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "quota_per_grant",
                                        (double)rules[i].quota_per_grant);
                cJSON_AddStringToObject(item, "message",
                                        "quota_per_grant must be > 0 for data_volume");
                check_add_error(&cr, item);
            }
            if (rules[i].validity_time <= 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "validity_time",
                                        (double)rules[i].validity_time);
                cJSON_AddStringToObject(item, "message",
                                        "validity_time must be > 0 for data_volume");
                check_add_error(&cr, item);
            }
            if (rules[i].volume_threshold < 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "volume_threshold",
                                        (double)rules[i].volume_threshold);
                cJSON_AddStringToObject(item, "message",
                                        "volume_threshold must be >= 0");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "data_volume_fields");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 5b: voice_time quota fields ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (strcmp(rules[i].charging_type, "voice_time") != 0)
                continue;

            if (rules[i].quota_per_grant <= 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "quota_per_grant",
                                        (double)rules[i].quota_per_grant);
                cJSON_AddStringToObject(item, "message",
                                        "quota_per_grant must be > 0 for voice_time");
                check_add_error(&cr, item);
            }
            if (rules[i].validity_time <= 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "validity_time",
                                        (double)rules[i].validity_time);
                cJSON_AddStringToObject(item, "message",
                                        "validity_time must be > 0 for voice_time");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "voice_time_fields");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 5c: sms_event quota fields ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (strcmp(rules[i].charging_type, "sms_event") != 0)
                continue;

            if (rules[i].quota_per_grant <= 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "quota_per_grant",
                                        (double)rules[i].quota_per_grant);
                cJSON_AddStringToObject(item, "message",
                                        "quota_per_grant must be > 0 for sms_event");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "sms_event_fields");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 6: rating_group non-negative ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (rules[i].rating_group < 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "rating_group",
                                        (double)rules[i].rating_group);
                cJSON_AddStringToObject(item, "message",
                                        "rating_group must be >= 0");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "rating_group");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 7: service_identifier non-negative ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (rules[i].service_identifier < 0) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddNumberToObject(item, "service_identifier",
                                        (double)rules[i].service_identifier);
                cJSON_AddStringToObject(item, "message",
                                        "service_identifier must be >= 0");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "service_identifier");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 8: priority_numeric ---- */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (!rules[i].priority_valid) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                cJSON_AddStringToObject(item, "message",
                                        "priority missing or not a number");
                check_add_error(&cr, item);
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "priority_numeric");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 9: default_internet_rule ---- */
    {
        check_result_t cr;
        check_init(&cr);

        bool found = false;
        for (int i = 0; i < rule_count; i++) {
            if (!rules[i].disabled &&
                strcmp(rules[i].apn, "internet") == 0 &&
                strcmp(rules[i].charging_type, "data_volume") == 0) {
                found = true;
                break;
            }
        }

        if (!found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "plan_id", plan_id);
            cJSON_AddStringToObject(item, "message",
                                    "No active data_volume rule for APN=internet");
            check_add_error(&cr, item);
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "default_internet_rule");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 10: default_ims_rule ---- */
    {
        check_result_t cr;
        check_init(&cr);

        bool found = false;
        for (int i = 0; i < rule_count; i++) {
            if (!rules[i].disabled &&
                strcmp(rules[i].apn, "ims") == 0 &&
                strcmp(rules[i].charging_type, "free") == 0) {
                found = true;
                break;
            }
        }

        if (!found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "plan_id", plan_id);
            cJSON_AddStringToObject(item, "message",
                                    "No active free rule for APN=ims");
            check_add_error(&cr, item);
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "default_ims_rule");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 11: no_duplicate_match ---- */
    /* Duplicate = two active rules with same (apn, rating_group, service_identifier) */
    {
        check_result_t cr;
        check_init(&cr);

        for (int i = 0; i < rule_count; i++) {
            if (rules[i].disabled) continue;
            for (int j = i + 1; j < rule_count; j++) {
                if (rules[j].disabled) continue;
                if (strcmp(rules[i].apn, rules[j].apn) == 0 &&
                    rules[i].rating_group == rules[j].rating_group &&
                    rules[i].service_identifier == rules[j].service_identifier) {
                    cJSON *item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "apn", rules[i].apn);
                    cJSON_AddNumberToObject(item, "rating_group",
                                            (double)rules[i].rating_group);
                    cJSON_AddNumberToObject(item, "service_identifier",
                                            (double)rules[i].service_identifier);
                    cJSON_AddStringToObject(item, "rule_id_1", rules[i].rule_id);
                    cJSON_AddStringToObject(item, "rule_id_2", rules[j].rule_id);
                    cJSON_AddStringToObject(item, "message",
                                            "duplicate match key (apn+rg+si)");
                    check_add_error(&cr, item);
                }
            }
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "no_duplicate_match");
        cJSON_AddStringToObject(entry, "status",
                                cr.errors > 0 ? "error" : "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    /* ---- Check 12: disabled_rules (warning only) ---- */
    {
        check_result_t cr;
        check_init(&cr);

        int disabled_count = 0;
        for (int i = 0; i < rule_count; i++) {
            if (rules[i].disabled) {
                disabled_count++;
                if (disabled_count <= MAX_CHECK_ITEMS) {
                    cJSON *item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "rule_id", rules[i].rule_id);
                    cJSON_AddStringToObject(item, "apn", rules[i].apn);
                    cJSON_AddStringToObject(item, "status", "disabled");
                    check_add_warning(&cr, item);
                }
            }
        }

        if (cr.warnings == 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "detail",
                                    "0 disabled rules");
            cJSON_Delete(item);
        }

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", "disabled_rules");
        cJSON_AddStringToObject(entry, "status", "ok");
        cJSON_AddNumberToObject(entry, "errors", (double)cr.errors);
        cJSON_AddNumberToObject(entry, "warnings", (double)cr.warnings);
        if (cr.items && cJSON_GetArraySize(cr.items) > 0)
            cJSON_AddItemToObjectCS(entry, "items", cr.items);
        else if (cr.items)
            cJSON_Delete(cr.items);
        cJSON_AddItemToArray(checks_array, entry);
    }

    *out_errors = total_errors;
    *out_warnings = total_warnings;
}

/*
 * Main tariff-check endpoint
 */
size_t ocs_dump_tariff_check(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Read optional plan_id filter */
    const char *plan_id = NULL;
    if (connection)
        plan_id = get_query_param(connection, "plan_id");
    if (plan_id && !*plan_id) plan_id = NULL;

    /* Build JSON response */
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *tc_obj = cJSON_CreateObject();
    if (!tc_obj) {
        cJSON_Delete(root);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    /* Scope */
    cJSON *scope = cJSON_CreateObject();
    if (scope) {
        if (plan_id)
            cJSON_AddStringToObject(scope, "plan_id", plan_id);
        else
            cJSON_AddStringToObject(scope, "plan_id", "all");
        cJSON_AddItemToObjectCS(tc_obj, "scope", scope);
    }

    cJSON *checks = cJSON_CreateArray();
    if (!checks) {
        cJSON_Delete(tc_obj);
        cJSON_Delete(root);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    int total_errors = 0;
    int total_warnings = 0;

    /* Query tariff plans from MongoDB */
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;

    if (plan_id)
        query = BCON_NEW("plan_id", BCON_UTF8(plan_id));
    else
        query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_tariff_plan_coll(),
            query, NULL, NULL);

    int plans_checked = 0;

    while (mongoc_cursor_next(cursor, &doc)) {
        plans_checked++;
        const char *doc_plan_id = bson_get_utf8(doc, "plan_id");

        int plan_errors = 0;
        int plan_warnings = 0;

        run_plan_checks(doc, doc_plan_id ? doc_plan_id : plan_id,
                        checks, &plan_errors, &plan_warnings);

        total_errors += plan_errors;
        total_warnings += plan_warnings;
    }

    mongoc_cursor_destroy(cursor);

    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);

    /* If no plans found and plan_id was specified, report error */
    if (plans_checked == 0 && plan_id) {
        cJSON *err_check = cJSON_CreateObject();
        cJSON *err_items = cJSON_CreateArray();
        cJSON *err_item = cJSON_CreateObject();
        cJSON_AddStringToObject(err_item, "plan_id", plan_id);
        cJSON_AddStringToObject(err_item, "message", "tariff plan not found");
        cJSON_AddItemToArray(err_items, err_item);

        cJSON_AddStringToObject(err_check, "name", "plan_exists");
        cJSON_AddStringToObject(err_check, "status", "error");
        cJSON_AddNumberToObject(err_check, "errors", 1);
        cJSON_AddNumberToObject(err_check, "warnings", 0);
        cJSON_AddItemToObjectCS(err_check, "items", err_items);
        cJSON_AddItemToArray(checks, err_check);

        total_errors++;
    } else if (plans_checked == 0 && !plan_id) {
        /* No plans at all — not necessarily an error, but worth noting */
        cJSON *warn_check = cJSON_CreateObject();
        cJSON *warn_items = cJSON_CreateArray();
        cJSON *warn_item = cJSON_CreateObject();
        cJSON_AddStringToObject(warn_item, "message",
                                "no tariff plans found in database");
        cJSON_AddItemToArray(warn_items, warn_item);

        cJSON_AddStringToObject(warn_check, "name", "plan_exists");
        cJSON_AddStringToObject(warn_check, "status", "ok");
        cJSON_AddNumberToObject(warn_check, "errors", 0);
        cJSON_AddNumberToObject(warn_check, "warnings", 1);
        cJSON_AddItemToObjectCS(warn_check, "items", warn_items);
        cJSON_AddItemToArray(checks, warn_check);

        total_warnings++;
    }

    /* Finalize */
    char now[32];
    get_iso_now(now, sizeof(now));

    cJSON_AddBoolToObject(tc_obj, "ok", total_errors == 0);
    cJSON_AddNumberToObject(tc_obj, "errors", (double)total_errors);
    cJSON_AddNumberToObject(tc_obj, "warnings", (double)total_warnings);
    cJSON_AddItemToObjectCS(tc_obj, "checks", checks);
    cJSON_AddStringToObject(tc_obj, "generated_at", now);

    cJSON_AddItemToObjectCS(root, "tariff_check", tc_obj);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t len = strlen(json_str);
    if (len >= buflen) {
        len = buflen - 1;
        memcpy(buf, json_str, len);
        buf[len] = '\0';
    } else {
        memcpy(buf, json_str, len + 1);
    }
    ogs_free(json_str);

    return len;
}
