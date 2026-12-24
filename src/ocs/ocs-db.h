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

#ifndef OCS_DB_H
#define OCS_DB_H

#include "ogs-app.h"
#include "ogs-dbi.h"   /* mongoc/bson types for the matched-count helper */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Extended return codes for DB operations.
 * Functions may return OGS_OK/OGS_ERROR (standard) or these.
 */
#define OCS_DB_SETTLE_OK              OGS_OK
#define OCS_DB_SETTLE_ALREADY_SETTLED 2   /* no active reservation found */
#define OCS_DB_SETTLE_ERROR           OGS_ERROR  /* real DB error */
#define OCS_DB_SETTLE_UNMATCHED_TAIL  8   /* positive usage without coverage */
#define OCS_DB_SETTLE_CONFLICT        9   /* same operation, different coverage */
#define OCS_DB_SETTLE_UNCOVERED_OVERUSE 10 /* strict tail exceeds available */
#define OCS_DB_SETTLE_NOT_ADMITTED     11 /* renewal admission refused: cleanup/termination owns session */
#define OCS_DB_SETTLE_RECOVERY_PENDING 12 /* durable effect done, recovery/cleanup must be re-entered */

#define OCS_DB_INSERT_OK              OGS_OK
#define OCS_DB_INSERT_DUPLICATE       3   /* exact duplicate (idempotent) */
#define OCS_DB_INSERT_ERROR           OGS_ERROR  /* real DB error */
#define OCS_DB_INSERT_NOT_ADMITTED    4   /* session admission refused */

#define OCS_DB_CLOSE_OK               OGS_OK
#define OCS_DB_CLOSE_ERROR            OGS_ERROR  /* real DB error */

/* Atomic conditional debit rejected: balance below the requested amount,
 * or the balance document no longer satisfies the debit predicate. */
#define OCS_DB_DEBIT_INSUFFICIENT     4
/* The charging operation is already complete: replay success, do not charge. */
#define OCS_DB_DEBIT_ALREADY_COMPLETE 5
/* Usage outcome undecided or owned by another worker: do NOT compensate. */
#define OCS_DB_COMPLETE_IN_PROGRESS   6
/* Another owner (newer generation) holds the balance claim for this operation. */
#define OCS_DB_DEBIT_OWNERSHIP_LOST   7

/*
 * Single-document update that reports how many documents matched.
 * Returns the matched count (0 or 1) or -1 on driver/server error.
 * Charging paths must never treat "matched nothing" as success.
 */
int ocs_db_update_one_count(mongoc_collection_t *collection,
        const bson_t *query, const bson_t *update, bson_error_t *error);

/* Subscriber info from ocs_subscribers */
typedef struct ocs_db_subscriber_s {
    char imsi[16];
    char msisdn[32];
    char status[16];
    char plan_id[64];
} ocs_db_subscriber_t;

/* Balance info from ocs_balances */
typedef struct ocs_db_balance_s {
    char imsi[16];
    int64_t data_total;
    int64_t data_used;
    int64_t data_reserved;
    int64_t data_available;
    int64_t voice_total;
    int64_t voice_used;
    int64_t voice_reserved;
    int64_t voice_available;
    int64_t sms_total;
    int64_t sms_used;
    int64_t sms_available;
} ocs_db_balance_t;

/* Session info from ocs_sessions */
typedef struct ocs_db_session_s {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char state[16];
    int cc_request_number;
    int64_t granted_total;
    int64_t used_total;
    int64_t rating_group;
    int64_t service_identifier;
    char tariff_rule_id[64];
    char started_at[32];
    char last_update_at[32];
    char closed_at[32];
    /* Ro fields */
    char interface_type[8];     /* "gy" or "ro" */
    char calling_party[256];
    char called_party[256];
    char service_context_id[128];
    int64_t granted_seconds;
    int64_t used_seconds;
    /*
     * current_reservation: the actual voice_reserved contribution of
     * this session to the subscriber-level voice_reserved aggregate.
     * Set at CCR-I (= initial grant), updated by CCR-U swap (= new grant).
     * Used by CCR-T to release exactly this session's share:
     *   remaining = current_reservation - used_seconds_at_term
     * This field is NOT cumulative; it always reflects the current
     * outstanding reservation for this single session.
     */
    int64_t current_reservation;
    char charging_type[32];
    /* Lifecycle recovery fields */
    char cleanup_stage[32];
    char cleanup_token[64];
    char cleanup_decision[64];
    char cleanup_trigger[32];
} ocs_db_session_t;

/* Reservation info from ocs_reservations */
typedef struct ocs_db_reservation_s {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char charging_type[32];
    char grant_cc_request_type[16];
    int grant_cc_request_number;
    int64_t reserved_octets;
    int64_t used_octets;
    int64_t released_octets;
    int64_t overuse_octets;
    int64_t granted_octets;
    int32_t validity_time;
    bool final_unit;
    int final_unit_action;
    char state[16];
    int64_t rating_group;
    int64_t service_identifier;
    char tariff_rule_id[64];
    char created_at[32];
    char settled_at[32];
    char closed_at[32];
} ocs_db_reservation_t;

/* Usage record info from ocs_usage_records */
typedef struct ocs_db_usage_record_s {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char cc_request_type[16];
    int cc_request_number;
    int64_t input_octets;
    int64_t output_octets;
    int64_t total_octets;
    char charging_type[32];
    bool charged;
    int result_code;
    int64_t granted_octets;
    int32_t validity_time;
    bool final_unit;
    int final_unit_action;
    int64_t rating_group;
    int64_t service_identifier;
    char tariff_rule_id[64];
    char created_at[32];
    /* Ro fields */
    char interface_type[8];     /* "gy" or "ro" */
    char service_context_id[128];
    int64_t granted_seconds;
    int64_t used_seconds;
    int64_t settled_reservation_seconds;
    int64_t released_seconds;
    int64_t overuse_seconds;
} ocs_db_usage_record_t;

/* Event info from ocs_events */
typedef struct ocs_db_event_s {
    char imsi[16];
    char event_type[32];
    char action[32];
    int64_t delta;
    char reason[128];
    char operator_name[64];
    char source[32];
    /* before/after balance snapshot (optional, 0 if absent) */
    int64_t before_data_total;
    int64_t before_data_used;
    int64_t before_data_reserved;
    int64_t before_data_available;
    int64_t after_data_total;
    int64_t after_data_used;
    int64_t after_data_reserved;
    int64_t after_data_available;
    /* cycle_reset specific fields */
    int64_t data_total;
    int64_t previous_used;
    int64_t previous_reserved;
    int closed_sessions;
    int closed_reservations;
    char created_at[48];
} ocs_db_event_t;

/* Tariff plan info from ocs_tariff_plans */
typedef struct ocs_db_tariff_plan_s {
    char plan_id[64];
    int64_t quota_per_grant;
    int32_t validity_time;
    int64_t volume_threshold;
} ocs_db_tariff_plan_t;

/* Single APN tariff rule from ocs_tariff_plans.rules[] */
typedef struct ocs_db_tariff_rule_s {
    char rule_id[64];
    char apn[100];
    int64_t rating_group;
    int64_t service_identifier;
    char unit[16];
    int64_t quota_per_grant;
    int64_t validity_time;
    int64_t volume_threshold;
    char charging_type[32];
    int priority;
} ocs_db_tariff_rule_t;

/* Flattened tariff rule with plan-level fields for /tariff-info endpoint */
typedef struct ocs_db_tariff_rule_full_s {
    char plan_id[64];
    char plan_status[32];
    char rule_id[64];
    char apn[100];
    int64_t rating_group;
    int64_t service_identifier;
    char charging_type[32];
    char unit[16];
    int64_t quota_per_grant;
    int64_t validity_time;
    int64_t volume_threshold;
    int priority;
    char rule_status[32];
    char created_at[64];
    char updated_at[64];
} ocs_db_tariff_rule_full_t;

int ocs_db_init(void);
void ocs_db_final(void);

int ocs_db_find_subscriber_by_imsi(const char *imsi,
        ocs_db_subscriber_t *sub);

/*
 * Authoritative eligibility policy for NEW charging authorization
 * (Gy CCR-I, Ro CCR-I, Ro CCR-E): only subscribers with status "active"
 * may start a chargeable session or event. Ongoing sessions are not gated
 * by this helper so that they can always be settled or terminated.
 */
bool ocs_db_subscriber_is_active(const ocs_db_subscriber_t *sub);
int ocs_db_find_subscriber_by_msisdn(const char *msisdn,
        ocs_db_subscriber_t *sub);
int ocs_db_find_balance_by_imsi(const char *imsi,
        ocs_db_balance_t *bal);

/*
 * List subscribers with pagination.
 * If imsi != NULL, filter by that IMSI (returns 0 or 1 result).
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_subscribers(const char *imsi,
        ocs_db_subscriber_t *out, size_t max_out, size_t *total_count);

/*
 * List balances with pagination.
 * If imsi != NULL, filter by that IMSI (returns 0 or 1 result).
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_balances(const char *imsi,
        ocs_db_balance_t *out, size_t max_out, size_t *total_count);
int ocs_db_find_tariff_plan(const char *plan_id,
        ocs_db_tariff_plan_t *plan);

int ocs_db_find_tariff_rule_by_apn(const char *plan_id, const char *apn,
        ocs_db_tariff_rule_t *rule);

/*
 * Durable whole-request Gy outcome.
 *
 * One document per Diameter request identity holds the complete per-service
 * result. It is written before financial work starts (state in_progress) and
 * completed only after every service reached a terminal outcome, so a replay
 * reconstructs the answer without touching balances and a crash is always
 * recoverable from durable progress.
 */
#define OCS_GY_OUTCOME_MAX_GROUPS  8
#define OCS_GY_OUTCOME_KEY_LEN     160
#define OCS_GY_OUTCOME_ID_LEN      65

typedef struct ocs_db_gy_group_s {
    char service_key[OCS_GY_OUTCOME_KEY_LEN];
    uint32_t rating_group;
    uint32_t service_identifier;
    int rating_group_present;
    int service_identifier_present;

    char rule_id[64];
    char charging_type[32];
    char unit[16];
    char mutation_id[OCS_GY_OUTCOME_ID_LEN];
    char usage_id[OCS_GY_OUTCOME_ID_LEN];
    char usage_fingerprint[OCS_GY_OUTCOME_ID_LEN];
    char outcome_note[64];

    int64_t requested_octets;
    int requested_present;
    int64_t used_octets;
    int used_present;
    int64_t granted_octets;
    uint32_t validity_time;
    int final_unit;
    int final_unit_action;
    uint32_t result_code;

    int64_t settled_used;
    int64_t settled_debit;
    int64_t held_octets;
    char hold_target_reservation_id[25];
    int64_t settled_overuse;
    int service_state;   /* 0 pending, 1 settled, 2 authorized, 3 failed */
} ocs_db_gy_group_t;

typedef struct ocs_db_gy_outcome_s {
    char request_id[OCS_GY_OUTCOME_ID_LEN];
    char fingerprint[OCS_GY_OUTCOME_ID_LEN];
    char session_id[256];
    char imsi[32];
    char apn[100];
    uint32_t cc_request_type;
    uint32_t cc_request_number;
    uint32_t cca_result;
    int group_count;
    int state;           /* 0 in_progress, 1 completed, 2 recovery_required */
    ocs_db_gy_group_t groups[OCS_GY_OUTCOME_MAX_GROUPS];
} ocs_db_gy_outcome_t;

typedef enum {
    OCS_DB_OUTCOME_OK = 0,
    OCS_DB_OUTCOME_EXISTS,      /* same request id already durable */
    OCS_DB_OUTCOME_CONFLICT,    /* same id, different payload */
    OCS_DB_OUTCOME_ERROR,
} ocs_db_outcome_rc_t;

ocs_db_outcome_rc_t ocs_db_gy_outcome_begin(const ocs_db_gy_outcome_t *o);
ocs_db_outcome_rc_t ocs_db_gy_outcome_load(const char *request_id,
        ocs_db_gy_outcome_t *o);
int ocs_db_gy_outcome_store_group(const char *request_id, int index,
        const ocs_db_gy_group_t *group);
int ocs_db_gy_outcome_finish(const char *request_id, uint32_t cca_result,
        int state);

/* Highest recorded invocation sequence for a charging session. */
int ocs_db_gy_outcome_max_number(const char *session_id,
        uint32_t *max_number);

/* Tariff rule selection status. NO_MATCH and AMBIGUOUS are not errors in the
 * database sense; callers must distinguish them from a failed lookup. */
typedef enum {
    OCS_TARIFF_SELECT_OK = 0,
    OCS_TARIFF_SELECT_NO_MATCH,
    OCS_TARIFF_SELECT_AMBIGUOUS,
    OCS_TARIFF_SELECT_ERROR,
} ocs_tariff_select_status_t;

#define OCS_TARIFF_REASON_LEN 48

/* Decision flags reported alongside a selection. */
#define OCS_TARIFF_FLAG_MISSING_RULE_ID        0x01
#define OCS_TARIFF_FLAG_DUPLICATE_RULE_ID      0x02
#define OCS_TARIFF_FLAG_INVALID_PRIORITY       0x04
#define OCS_TARIFF_FLAG_INVALID_FIELD_TYPE     0x08
#define OCS_TARIFF_FLAG_EQUIVALENT_DUPLICATES  0x10

/* Bounded explanation of one rating decision. */
typedef struct ocs_db_tariff_decision_s {
    char reason[OCS_TARIFF_REASON_LEN];
    char plan_id[64];
    char apn[100];
    int64_t rating_group;      /* meaningful only when rg_present */
    int64_t service_identifier;
    int rg_present;
    int si_present;
    char rule_id[64];
    int specificity;           /* 0..3: (rg exact)*2 + (si exact) */
    int priority;
    char charging_type[32];
    char unit[16];
    int64_t quota_per_grant;
    int candidates_total;
    int candidates_eligible;
    int flags;
    int rule_quota_present;      /* the rule configured quota_per_grant */
    int rule_validity_present;   /* the rule configured validity_time */
    char conflict_rule_id[64];
} ocs_db_tariff_decision_t;

/*
 * Deterministic tariff rule selection.
 *
 * Eligibility (every candidate must satisfy it):
 *   - rule APN equals the request APN exactly;
 *   - the rule Rating-Group equals the requested one, or is generic (0) when
 *     the request carries a non-zero Rating-Group. A rule with a different
 *     explicit Rating-Group never matches, including when the request omits it;
 *   - the rule Service-Identifier equals the requested one, or is generic (0)
 *     when the request carries a non-zero Service-Identifier. A rule with a
 *     different explicit Service-Identifier never matches.
 *
 * Ranking: higher specificity wins, then higher priority (missing = 0). Equal
 * specificity and priority with equivalent charging behaviour resolve to the
 * lexicographically smallest rule id; with different behaviour they are
 * ambiguous and no rule is returned.
 *
 * A zero Rating-Group or Service-Identifier is treated as absent: both are
 * 1..N identifiers in the charging protocols implemented here.
 */
ocs_tariff_select_status_t ocs_db_select_tariff_rule(
        const char *plan_id, const char *apn,
        int rating_group, int service_identifier,
        ocs_db_tariff_rule_t *rule,
        ocs_db_tariff_decision_t *decision);

/*
 * Presence-aware variant for Diameter identifiers (Unsigned32).
 *
 * An absent identifier and an explicitly encoded zero are distinct: a present
 * zero matches only a rule whose identifier is exactly zero and is ranked as an
 * exact match, while an absent identifier only accepts a generic rule at the
 * lowest specificity. Neither is silently mapped to the other.
 */
ocs_tariff_select_status_t ocs_db_select_tariff_rule_u32(
        const char *plan_id, const char *apn,
        uint32_t rating_group, bool rating_group_present,
        uint32_t service_identifier, bool service_identifier_present,
        ocs_db_tariff_rule_t *rule,
        ocs_db_tariff_decision_t *decision);

/*
 * Compatibility wrapper around ocs_db_select_tariff_rule().
 * Returns OGS_OK only when a unique rule was selected; NO_MATCH and AMBIGUOUS
 * both map to OGS_ERROR (callers that need the distinction use the typed API).
 */
int ocs_db_find_tariff_rule(const char *plan_id, const char *apn,
        int rating_group, int service_identifier,
        ocs_db_tariff_rule_t *rule);

/*
 * List flattened tariff rules (plan + rule fields) with optional filters.
 * Queries ocs_tariff_plans and expands embedded rules[] array.
 * Filters: plan_id at query level; rule_id/apn/charging_type/rating_group/
 * service_identifier at rule iteration level. NULL = no filter.
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching rules (for pager).
 */
int ocs_db_list_tariff_rules(const char *plan_id, const char *rule_id,
        const char *apn, const char *charging_type,
        const int64_t *rating_group, const int64_t *service_identifier,
        ocs_db_tariff_rule_full_t *out, size_t max_out, size_t *total_count);

/*
 * Rating-Group and Service-Identifier are Unsigned32 on the wire. They are
 * passed with explicit presence flags and stored as int64 (lossless for the
 * full unsigned range) plus the presence flags, so an absent identifier is
 * never confused with an explicitly encoded zero and no value is narrowed
 * through a signed int.
 */
int ocs_db_insert_session(const char *session_id, const char *imsi,
        const char *apn, int cc_request_number, uint64_t granted_octets,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *tariff_rule_id);

int ocs_db_update_session(const char *session_id, int cc_request_number,
        uint64_t used_octets);

int ocs_db_close_session(const char *session_id, uint64_t final_octets);

/*
 * Get current state of a session by session_id.
 * Fills state_buf with "active", "closing", "closed", etc.
 * Returns OGS_OK if found, OGS_ERROR if not found or error.
 */
/* Return 1 when session_id is already owned by a different IMSI. */
int ocs_db_session_owner_conflict(const char *session_id, const char *imsi);

int ocs_db_get_session_state(const char *session_id,
        char *state_buf, size_t state_buf_len);

/*
 * Durable session admission for a new Gy grant.
 *
 * Admission is a CAS on the live session document: it succeeds only while the
 * session is "active" and installs a per-allocation token. Cleanup and
 * termination may only claim the session when no token remains, so a grant
 * that was admitted cannot be separated from its reservation by a concurrent
 * close. The token is keyed by the deterministic allocation id and is removed
 * after the allocation commits, is abandoned, or is recovered at startup.
 */
int ocs_db_session_admit(const char *session_id, const char *admission_id);
/*
 * Same admission CAS, optionally recording an immutable owner locator on the
 * token.  The locator is additive metadata for exact recovery discovery; older
 * readers ignore it and a NULL/empty owner keeps the legacy token shape.
 */
int ocs_db_session_admit_owned(const char *session_id,
        const char *admission_id, const char *owner_request_id);
int ocs_db_session_release_admission(const char *session_id,
        const char *admission_id);

/*
 * Recover residual renewal admission tokens whose owning protocol-5 UPDATE
 * already has a durable successful COMPLETE outcome (for example after an
 * older daemon replayed the update without retiring the token).
 *
 * Without only_request_id this is the Release-first recovery entry: it looks
 * only at completed UPDATE outcomes of this session, verifies the exact
 * settled source, renewal target, single Usage row, receipt/archive/fence and
 * ledger invariants, retires only the matching canonical admission token, and
 * returns OGS_OK only when no admission token remains on the session.
 *
 * With only_request_id (a completed Update replay) it considers only that
 * exact request identity. It never rewrites a completed outcome, never
 * changes funds or Usage, and leaves unmatched or unproven tokens untouched.
 */
int ocs_db_recover_completed_renew_admissions(const char *imsi,
        const char *session_id, const char *apn,
        const char *only_request_id);

/*
 * Usage identity schema: 0 no verified unique index, 1 verified legacy
 * request-level unique index, 2 verified service-aware index, 3 both verified,
 * 4 an unrecognized/partial/sparse/collated/non-ready unique index exists.
 * Only state 2 admits new multi-service financial operations; every other
 * state refuses them before any financial effect.
 */
int ocs_db_usage_schema_state(void);
int ocs_db_usage_multi_ready(void);
/* Re-read the indexes after an authorized migration. */
void ocs_db_refresh_usage_schema(void);

int ocs_db_insert_usage(const char *session_id, const char *imsi,
        const char *apn, int cc_request_type, int cc_request_number,
        uint64_t input_octets, uint64_t output_octets, uint64_t total_octets,
        const char *charging_type);

/*
 * Check if a usage record already exists for the given idempotency key.
 * Key: session_id + cc_request_type + cc_request_number
 * Returns OGS_OK if exists (duplicate), OGS_ERROR if not found.
 */
int ocs_db_usage_exists(const char *session_id, int cc_request_type,
        int cc_request_number);

/* Cached CCA result from a previous usage record */
typedef struct ocs_db_cached_cca_s {
    int result_code;
    uint64_t granted_octets;
    uint32_t validity_time;
    char charging_type[32];
    int charged;
    int final_unit;
    int final_unit_action;
} ocs_db_cached_cca_t;

/*
 * Load cached CCA result from an existing usage record.
 * Key: session_id + cc_request_type + cc_request_number
 * Returns OGS_OK if found, OGS_ERROR if not found or missing fields.
 */
int ocs_db_find_cached_cca(const char *session_id, int cc_request_type,
        int cc_request_number, ocs_db_cached_cca_t *cached);

/*
 * Insert usage record with CCA result fields for replay.
 * Saves result_code, granted_octets, validity_time alongside usage data.
 */
int ocs_db_insert_usage_with_cca(const char *session_id, const char *imsi,
        const char *apn, int cc_request_type, int cc_request_number,
        uint64_t input_octets, uint64_t output_octets, uint64_t total_octets,
        const char *charging_type,
        int result_code, uint64_t granted_octets, uint32_t validity_time,
        int final_unit, int final_unit_action,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *tariff_rule_id);

/*
 * Deduct used_octets from balance for the given IMSI.
 * - If used_octets <= data_available: deduct normally.
 * - If used_octets > data_available: cap at data_available.
 * Returns new data_available via *new_available.
 * Returns *exhausted = 1 if balance is now 0.
 */
int ocs_db_debit_balance_by_imsi(const char *imsi, uint64_t used_octets,
        int64_t *new_available, int *exhausted);

/*
 * Reservation management functions for Phase 13.
 *
 * Balance invariant: data_total = data_used + data_reserved + data_available
 *
 * Lifecycle:
 *   CCR-I → ocs_db_reserve_quota()      (reserve, create active reservation)
 *   CCR-U → ocs_db_settle_active()      (settle previous reservation)
 *         → ocs_db_reserve_quota()      (reserve next grant)
 *   CCR-T → ocs_db_settle_active()      (settle final reservation)
 *         → ocs_db_close_reservations() (close any remaining)
 */

/*
 * Find an existing reservation for the given grant request.
 * Used for CCR-I idempotency: session_id + apn + grant_cc_request_type
 * + grant_cc_request_number.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_db_find_reservation_by_grant_request(
        const char *session_id, const char *apn,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t *granted_octets, int *final_unit, int *final_unit_action,
        uint32_t *validity_time);

/*
 * Find Ro voice reservation by session_id + cc_request_type + cc_request_number.
 * Used for Ro CCR-I idempotency: session_id + interface_type="ro"
 * + cc_request_type="INITIAL" + cc_request_number.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
/*
 * Find Ro session by session_id.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_db_find_ro_session(const char *session_id,
        ocs_db_session_t *out);

int ocs_db_find_ro_reservation(const char *session_id,
        const char *cc_request_type, int cc_request_number,
        int64_t *granted_seconds, int *final_unit, int *final_unit_action,
        uint32_t *validity_time);

/*
 * Reserve quota: move grant_octets from data_available to data_reserved.
 * Creates a new ocs_reservations document with state=active.
 * Only for charging_type=data_volume. If grant_octets == 0, no-op.
 *
 * db_lock held across balance update + reservation insert (atomic).
 * On reservation insert failure:
 *   - Balance reservation is automatically rolled back.
 *   - E11000 duplicate key: returns OCS_DB_INSERT_DUPLICATE.
 *   - Real DB error: returns OCS_DB_INSERT_ERROR.
 * On success: returns OCS_DB_INSERT_OK.
 */
int ocs_db_reserve_quota(const char *session_id, const char *imsi,
        const char *apn, const char *grant_cc_request_type,
        int grant_cc_request_number,
        int64_t grant_octets, int result_code, int32_t validity_time,
        int final_unit, int final_unit_action,
        int64_t *before_available, int64_t *after_available,
        int rating_group, int service_identifier, const char *tariff_rule_id,
        int64_t *reserved_out);

/*
 * Service-aware reservation creation.
 *
 * The reservation stores a canonical service key derived from the APN and the
 * presence/value of Rating-Group and Service-Identifier, so several active
 * reservations can coexist in one Diameter session. Grant and balance handling
 * is shared with ocs_db_reserve_quota(): this is the same accounting engine,
 * addressed by service instead of session+APN.
 */
int ocs_db_reserve_quota_service(const char *session_id, const char *imsi,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t grant_octets, int result_code, int32_t validity_time,
        int final_unit, int final_unit_action,
        int64_t *before_available, int64_t *after_available,
        const char *tariff_rule_id, int64_t *reserved_out);

/*
 * Service-scoped settlement: settle the active reservation of exactly one
 * service (session + APN + RG/SI identity). The historical tariff and grant
 * snapshot stay on the reservation; nothing is re-selected here.
 */
int ocs_db_settle_active_reservation_by_service(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        int64_t *new_available, int *exhausted);

/*
 * Identity-aware settlement for the Nchf/Gy Update and Release path.
 *
 * operation_id and usage_fingerprint prove which request is being settled.
 * With hold_mode set (termination Update), the reported usage is debited and
 * any unspent entitlement is transferred to a linked HOLD reservation instead
 * of being returned to available; the final Release then settles that hold.
 * Positive usage with no matching active reservation or matching stored
 * receipt returns OCS_DB_SETTLE_UNMATCHED_TAIL and never fabricates a debit.
 */
int ocs_db_settle_active_reservation_by_service_identified(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        int hold_mode,
        int64_t *new_available, int *exhausted,
        int64_t *held_octets, char *hold_target_id, size_t hold_target_len);

/*
 * Identity-aware renewal (CCR-U / Nchf Update) with remaining-entitlement
 * carry.
 *
 * The old reservation is debited by the reported usage, but its unspent
 * remainder is not returned to global availability: it is carried into the
 * new active grant reservation together with any additional credit actually
 * allocated.  This keeps old-grant bytes still in flight covered while a
 * positive renewal or partial re-grant is acknowledged.
 */
typedef struct ocs_db_renew_request_s {
    int64_t desired_grant;
    const char *grant_type;
    int grant_number;
    const char *rule_id;
    const char *charging_type;
    const char *unit;
    int32_t validity_time;
    int result_code;
    int final_unit;
    int final_unit_action;
} ocs_db_renew_request_t;

typedef struct ocs_db_renew_result_s {
    int64_t granted_octets;
    int64_t carried_octets;
    int64_t target_reserved_octets;
    char target_reservation_id[25];
    int replayed;
} ocs_db_renew_result_t;

int ocs_db_gy_renew_operation_present(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *operation_id, const char *usage_fingerprint);
int ocs_db_renew_active_reservation_by_service_identified(
        const char *imsi, const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        const ocs_db_renew_request_t *request, int strict_identity,
        int64_t *new_available, int *exhausted,
        ocs_db_renew_result_t *result);


/*
 * Read the service-scoped active reservation (session + APN + service
 * identity). Returns OGS_OK when found, OGS_ERROR otherwise.
 */
int ocs_db_find_active_reservation_by_service(const char *session_id,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        int64_t *reserved_octets, int64_t *used_octets);

/*
 * Describe the newest active reservation of one service and report whether it
 * was granted by the given request identity. A worker resuming a request must
 * adopt only its own committed grant; a reservation left active by an earlier
 * request is the one it still has to settle.
 */
int ocs_db_active_reservation_granted_by(const char *session_id,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t *reserved_octets, int *is_this_grant);

/*
 * Describe the active reservations of one session.
 *
 * Session-level (No-MSCC) requests cannot name a service. When the session
 * holds exactly one active reservation its recorded identity is the only
 * unambiguous attribution; *count reports how many were found (bounded by
 * OCS_GY_SESSION_ATTRIBUTION_MAX) and, for count == 1, *service receives the
 * identity recorded on that reservation together with its APN.
 *
 * Historical documents written before presence flags existed are read with
 * "non-zero means present"; a stored zero therefore reports an absent
 * identifier, which is the documented compatibility boundary.
 *
 * Returns OGS_OK on a successful read, OGS_ERROR otherwise.
 */
/*
 * Durable allocation recovery.
 *
 * Drives every allocation intent that has not reached a terminal state for
 * one subscriber (all subscribers when imsi is NULL): an intent with a balance
 * marker is completed forward (the delta is authoritative, the reservation is
 * recreated if missing); an intent without a marker is applied once or
 * abandoned when no quota is available. Returns the number of intents driven,
 * or -1 on a read error.
 */
int ocs_db_gy_recover_allocations(const char *imsi);
int ocs_db_gy_release_stale_admissions(void);

/*
 * Durable fence admission primitive (same path as settlement and release).
 * Returns OGS_OK with the assigned or adopted fence, OCS_DB_SETTLE_ALREADY_SETTLED
 * when an applied receipt exists, OGS_ERROR when admission is refused.
 */
int ocs_db_gy_fence_admit(const char *imsi, const char *token,
        int64_t *fence, int *installed);

/*
 * Legacy replay guard.
 *
 * A request committed by the pre-unified execution path left a usage record
 * but no whole-request outcome, so its answer cannot be reconstructed. Returns
 * 1 when such a record exists for the request identity, 0 when it does not and
 * -1 on a read error. Callers refuse the request instead of re-executing an
 * operation that was already committed.
 */
int ocs_db_gy_request_usage_exists(const char *session_id,
        uint32_t cc_request_type, uint32_t cc_request_number);

#define OCS_GY_SESSION_ATTRIBUTION_MAX 8
int ocs_db_session_active_reservation_identity(const char *session_id,
        int *count, uint32_t *rating_group, int *rating_group_present,
        uint32_t *service_identifier, int *service_identifier_present,
        char *apn, size_t apn_len);

/*
 * Get the active reservation for a session + apn.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_db_get_active_reservation(const char *session_id, const char *apn,
        int64_t *reserved_octets, int64_t *used_octets);

/*
 * Settle the active reservation for a session + apn.
 * Calculates actual debit and overuse, updates balance.
 * Reservation state → settled.
 * Returns new data_available and exhausted flag.
 */
int ocs_db_settle_active_reservation(const char *imsi,
        const char *session_id, const char *apn,
        uint64_t used_octets,
        int64_t *new_available, int *exhausted);

/*
 * Test-only synchronization hook (harness only; ocsd never installs one).
 * Called after a settlement plan has been claimed or adopted and immediately
 * before the balance delta is applied.
 */
typedef void (*ocs_db_test_hook_t)(const char *point);
void ocs_db_set_test_hook(ocs_db_test_hook_t hook);

/* Fire a test point from a component outside ocs-db (no-op when unarmed). */
void ocs_db_test_point(const char *point);

/*
 * Release an active reservation without settlement.
 * Returns reserved - used back to data_available.
 * Reservation state → released.
 */
int ocs_db_release_active_reservation(const char *imsi,
        const char *session_id, const char *apn);

/*
 * Settle every remaining active reservation of a session with zero usage.
 *
 * Used by CCR-T after the services named in the request were settled: a
 * reservation the peer never mentions must still return its reserved quota,
 * otherwise data_reserved keeps quota that no session can ever consume. The
 * settlement keeps the durable fence/receipt protocol, so a partially
 * released set is always recoverable and a failure is reported instead of
 * being hidden.
 *
 * Returns OGS_OK when no active reservation remains, OGS_ERROR otherwise.
 */
/*
 * Settle every active reservation of a session with zero usage.
 *
 * Abnormal cleanup must not close a reservation that still holds quota: doing
 * so strands data_reserved forever. The sweep addresses every row by its own
 * _id, so multi-service and multi-APN sessions are covered, and any settlement
 * failure is returned rather than hidden.
 */
int ocs_db_settle_all_session_reservations(const char *imsi,
        const char *session_id, int *settled, int *failed);

int ocs_db_settle_remaining_session_reservations(const char *imsi,
        const char *session_id);

/*
 * Close all active reservations for a session.
 * Used during CCR-T to clean up. Does not modify balance
 * (settlement must have been done first; see
 * ocs_db_settle_remaining_session_reservations).
 */
int ocs_db_close_reservations_by_session(const char *session_id);

/*
 * Invalidate reservation by session (mark as orphaned, not released to balance).
 * Used by ORPHAN recovery to mark target reservation without affecting balance.
 * Sets reservation state to "orphaned" and records cleanup_token.
 */
int ocs_db_invalidate_reservation_by_session(const char *session_id,
        const char *cleanup_token);

/*
 * List sessions with optional filters.
 * Filters are applied when the corresponding parameter is non-NULL/non-empty.
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_sessions(const char *imsi, const char *state, const char *apn,
        const char *interface_type,
        ocs_db_session_t *out, size_t max_out, size_t *total_count);

/*
 * List reservations with optional filters.
 * Filters are applied when the corresponding parameter is non-NULL/non-empty.
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_reservations(const char *imsi, const char *state,
        const char *apn, const char *session_id,
        const char *interface_type,
        ocs_db_reservation_t *out, size_t max_out, size_t *total_count);

/*
 * List usage records with optional filters.
 * Filters are applied when the corresponding parameter is non-NULL/non-empty.
 * For charged filter: pass charged_filter >= 0 to enable (0=false, 1=true).
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_usage_records(const char *imsi, const char *apn,
        const char *session_id, const char *cc_request_type,
        int charged_filter, const char *interface_type,
        const char *charging_type,
        ocs_db_usage_record_t *out, size_t max_out, size_t *total_count);

/*
 * List events with optional filters.
 * Filters are applied when the corresponding parameter is non-NULL/non-empty.
 * out[] is filled up to max_out entries.
 * *total_count receives the total matching documents (for pager).
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_db_list_events(const char *imsi, const char *event_type,
        const char *action, const char *operator_name,
        ocs_db_event_t *out, size_t max_out, size_t *total_count);

/*
 * Collection handle accessors for billing-check.
 * Returns opaque pointer (mongoc_collection_t*) for direct MongoDB queries.
 * Caller must hold ctx->db_lock when using these handles.
 */
void *ocs_db_get_session_coll(void);
void *ocs_db_get_usage_coll(void);
void *ocs_db_get_subscriber_coll(void);
void *ocs_db_get_balance_coll(void);
void *ocs_db_get_reservation_coll(void);
void *ocs_db_get_event_coll(void);
void *ocs_db_get_tariff_plan_coll(void);
void *ocs_db_get_recon_anomaly_coll(void);

/*
 * Count active documents for gauge metrics.
 * Returns OGS_OK on success, *count receives the result.
 * Returns OGS_ERROR on failure (count unchanged).
 */
int ocs_db_count_active_sessions(int64_t *count);

/*
 * Atomic claim: transition session from "active" to "closing" with cleanup_token.
 * Only succeeds if session is currently in "active" state.
 * Sets cleanup_token, cleanup_stage="CLAIMED", cleanup_updated_at.
 * Returns OGS_OK on success, OGS_ERROR if session not in "active" state.
 * Caller must provide pre_state buffer to receive the pre-update state.
 */
int ocs_db_claim_session_cleanup(const char *session_id,
        const char *cleanup_token, const char *cleanup_trigger,
        char *pre_state, size_t pre_state_len);

/*
 * Atomic claim: transition session from "active" to "closing" for CCR-T.
 * Lightweight version — does NOT set cleanup_token/cleanup_trigger,
 * so Lifecycle can still claim the session later if needed.
 * Returns OGS_OK if session was "active" and transitioned to "closing".
 * Returns OGS_ERROR if session is not "active" or DB error.
 */
int ocs_db_claim_session_termination(const char *session_id);

/*
 * Check if session is in "closing" state owned by Gy (no cleanup_token).
 * Returns OGS_OK if session is Gy-closing, OGS_ERROR otherwise.
 */
int ocs_db_is_gy_closing(const char *session_id);

/*
 * Update cleanup_stage on a session.
 * Filters by session_id and cleanup_token for concurrency safety.
 * Returns OGS_OK on success.
 */
int ocs_db_update_cleanup_stage(const char *session_id,
        const char *cleanup_token, const char *stage);

/*
 * Write frozen decision fields on a claimed session.
 * Called after claim to persist decision evidence for recovery.
 * Filters by session_id and cleanup_token for concurrency safety.
 */
int ocs_db_write_claim_frozen_fields(const char *session_id,
        const char *cleanup_token,
        const char *cleanup_trigger,
        const char *cleanup_decision,
        const char *cleanup_apn,
        const char *cleanup_apn_policy_name,
        int cleanup_apn_policy_version,
        bool cleanup_apn_allowed,
        int expected_reservation_count,
        int64_t expected_reserved_octets,
        int64_t expected_balance_version);

/*
 * Find sessions in "closing" state (for recovery of interrupted cleanups).
 * Returns sessions that have cleanup_token set and state="closing".
 */
int ocs_db_find_closing_sessions(ocs_db_session_t *out,
        size_t max_out, size_t *total_count);

/*
 * Find closed sessions with SESSION_CLOSED stage but no lifecycle event.
 * Used for idempotent event recovery after process restart.
 *
 * Query: state="closed", cleanup_stage="SESSION_CLOSED",
 *        cleanup_token exists, cleanup_decision exists, cleanup_trigger exists.
 * Returns sessions in `out` (up to max_out). total_count = actual DB count.
 */
int ocs_db_find_sessions_pending_lifecycle_event(ocs_db_session_t *out,
        size_t max_out, size_t *total_count);

/*
 * Write a lifecycle event to ocs_events.
 * event_type: "session_lifecycle_close" or "session_lifecycle_cleanup_failed"
 * trigger: "periodic" or "manual"
 * decision: "SAFE", "SESSION_ONLY", etc.
 * close_reason: "INACTIVITY_TIMEOUT", "MAX_LIFETIME", etc.
 * result: "success" or "failed"
 * error: error description (NULL if success)
 */
int ocs_db_write_lifecycle_event(const char *imsi,
        const char *session_id, const char *cleanup_token,
        const char *event_type, const char *trigger,
        const char *decision, const char *close_reason,
        int64_t released_bytes, const char *result,
        const char *error);

/*
 * Write lifecycle event with APN policy fields (v2).
 */
int ocs_db_write_lifecycle_event_v2(const char *imsi,
        const char *session_id, const char *cleanup_token,
        const char *event_type, const char *trigger,
        const char *decision, const char *close_reason,
        int64_t released_bytes, const char *result,
        const char *error,
        const char *session_apn,
        bool cleanup_apn_allowed,
        const char *cleanup_apn_policy_name,
        int cleanup_apn_policy_version,
        bool session_updated,
        bool reservation_updated,
        bool balance_update_performed,
        bool usage_created,
        int64_t balance_adjustment,
        const char *classification,
        const char *last_activity_at,
        int64_t stale_age_seconds);

/*
 * Find auto-cleanup candidates: active Gy sessions with inactivity > threshold.
 * Only returns sessions that are old enough to be candidates.
 * Sorted by last_update_at ascending (oldest first).
 */
int ocs_db_find_auto_cleanup_candidates(
        int64_t inactivity_seconds,
        ocs_db_session_t *out, size_t max_out, size_t *total_count);

/*
 * Write lifecycle config marker to MongoDB.
 * Called on OCS startup so CLI tools can read the running config.
 * Upserts a single document in ocs_config with key "session_lifecycle".
 */
int ocs_db_write_lifecycle_config(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation);
int ocs_db_write_lifecycle_config_with_apn(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation,
        const char apn_allowlist[][100], int apn_count);

/*
 * Write lifecycle config marker with decision-level APN allowlists (v2).
 */
int ocs_db_write_lifecycle_config_v2(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation,
        const char legacy_apn_allowlist[][100], int legacy_count,
        const char session_only_apn[][100], int session_only_count,
        bool session_only_set,
        const char safe_apn[][100], int safe_count, bool safe_set,
        const char orphan_apn[][100], int orphan_count, bool orphan_set,
        int apn_policy_version, int scan_interval,
        int schema_version, const char *config_source,
        const char *config_schema, int legacy_fields_mapped);

/*
 * Update lifecycle marker with IMSI scope mode and allowlist.
 * Called after the main marker write to add IMSI scope fields.
 */
int ocs_db_update_lifecycle_marker_imsi_scope(const char *mode,
        const char allowlist[][16], int allowlist_count);

/*
 * Update lifecycle marker with activation budget config.
 * mode: 0=limited, 1=unlimited
 */
int ocs_db_update_lifecycle_marker_activation_budget(int mode,
        int max_cleanup_attempts);

/*
 * Ro-specific DB functions (Phase 27.1).
 * These create sessions and usage records with interface_type="ro"
 * and Ro-specific fields (calling_party, called_party, service_context_id,
 * granted_seconds, used_seconds).
 */

int ocs_db_insert_ro_session(const char *session_id, const char *imsi,
        const char *calling_party, const char *called_party,
        const char *service_context_id,
        int cc_request_number, uint64_t granted_seconds,
        int rating_group, int service_identifier,
        int role_of_node, const char *charging_party,
        const char *imsi_source);

int ocs_db_close_ro_session(const char *session_id, uint64_t used_seconds);

int ocs_db_update_ro_session_used(const char *session_id,
        uint64_t add_used_seconds);

int ocs_db_update_ro_session_granted(const char *session_id,
        int64_t granted_seconds);

bool ocs_db_find_ro_usage_exists(const char *session_id,
        const char *cc_request_type, int cc_request_number);

/*
 * Ro usage evidence contract:
 *   granted_seconds              new CC-Time granted by this request (0 for T)
 *   used_seconds                 usage reported by this request
 *   settled_reservation_seconds  quota available before this request's usage
 *   released_seconds             unused quota returned by a TERMINATION (0 for U)
 *   overuse_seconds              usage above settled_reservation_seconds
 *   charged                      true only when this request debited voice balance
 */
int ocs_db_insert_ro_usage(const char *session_id, const char *imsi,
        const char *calling_party, const char *called_party,
        const char *service_context_id,
        int cc_request_type, int cc_request_number,
        uint64_t used_seconds, uint64_t granted_seconds,
        uint64_t settled_reservation_seconds, uint64_t released_seconds,
        int charged, const char *charging_type,
        int rating_group, int service_identifier,
        int role_of_node, const char *charging_party,
        const char *imsi_source);

/*
 * Durable Ro voice operation markers (per Session-Id + request identity).
 * They make the debit, reservation swap and terminal release at-most-once
 * across a daemon crash, so a retry can finish the missing Usage row without
 * repeating a financial mutation.
 */
int ocs_db_voice_op_begin(const char *imsi, const char *op_id,
        int64_t old_reservation, int64_t used,
        int64_t *stored_old_reservation, int64_t *stored_used);
int ocs_db_voice_debit_op(const char *imsi, const char *op_id,
        int64_t used, int64_t *used_after);
int ocs_db_voice_op_debit_done(const char *imsi, const char *op_id);
int ocs_db_voice_swap_op(const char *imsi, const char *op_id,
        int64_t old_remaining, int64_t new_grant, int64_t *actual_grant);
int ocs_db_voice_release_op(const char *imsi, const char *op_id,
        int64_t remaining);
/* Move a completed operation's hot markers into the lossless archive. */
int ocs_db_ro_voice_retire_op(const char *imsi, const char *op_id);
/* Read used/granted seconds of one durable Ro Usage row. */
int ocs_db_ro_usage_units(const char *session_id, const char *cc_request_type,
        int cc_request_number, int64_t *used_seconds,
        int64_t *granted_seconds, int *found);
int ocs_db_set_ro_session_used(const char *session_id, int64_t absolute_used);

/* Voice balance operations for Ro charging (Phase 27.3) */
int ocs_db_reserve_voice(const char *session_id, const char *imsi,
        const char *cc_request_type, int cc_request_number,
        int64_t grant_seconds, int32_t result_code,
        int32_t validity_time,
        int64_t *before_available, int64_t *after_available);
int ocs_db_reserve_voice_no_record(const char *imsi,
        int64_t grant_seconds);
int ocs_db_debit_voice(const char *imsi, int64_t add_used_seconds);
int ocs_db_release_voice_reservation(const char *imsi,
        int64_t release_seconds);
int ocs_db_close_voice_reservation(const char *session_id);

/*
 * Atomically release old reservation and reserve new quota.
 * Reads voice_reserved and voice_available, computes new_grant
 * (capped to voice_available + old_reserved), and does a single $inc.
 * Returns the actual granted seconds in *out_granted.
 */
int ocs_db_swap_voice_reservation(const char *imsi,
        int64_t new_grant_seconds, int64_t *out_granted);
int ocs_db_reserve_voice_delta(const char *imsi,
        int64_t requested_seconds, int64_t *out_granted);
int ocs_db_reserve_voice_swap_session(const char *imsi,
        int64_t old_remaining, int64_t new_grant_seconds,
        int64_t *out_granted);

/*
 * CCR-U compensation helpers.
 * Reverse the exact delta from a successful forward step.
 * Safe for multi-session: use $inc with negated delta, not absolute overwrite.
 */
int ocs_db_rollback_ro_session_used(const char *session_id,
        uint64_t add_used_seconds);
int ocs_db_rollback_voice_debit(const char *imsi, int64_t used_seconds);
int ocs_db_rollback_voice_reservation_delta_imsi(const char *imsi,
        int64_t delta);
int ocs_db_restore_ro_session_granted(const char *session_id,
        int64_t old_granted);

/*
 * CCR-T compensation helpers.
 * Reverse the exact delta from a successful forward step.
 * Safe for multi-session: use $inc with negated delta, not absolute overwrite.
 */
int ocs_db_rollback_voice_debit_ct(const char *imsi, int64_t used_seconds);
int ocs_db_rollback_voice_release(const char *imsi, int64_t released_seconds);
int ocs_db_reopen_voice_reservation(const char *session_id);

/*
 * CCR-I crash durability helpers.
 * ocs_db_sum_active_session_reservations: SUM current_reservation of active sessions
 * ocs_db_find_reservation_for_resume: find INITIAL reservation for session reconstruction
 */
int ocs_db_sum_active_session_reservations(const char *imsi, int64_t *out_sum);
int ocs_db_find_reservation_for_resume(
        const char *session_id, int cc_request_number,
        int64_t *out_granted, char *out_imsi, size_t imsi_buf_size);

int ocs_db_count_active_reservations(int64_t *count);
int ocs_db_count_active_subscribers(int64_t *count);

/*
 * Ro-specific gauge queries for Prometheus metrics.
 * ocs_db_count_active_ro_sessions: count sessions with interface_type="ro", state="active"
 * ocs_db_count_active_ro_reservations: count reservations with interface_type="ro", state="active"
 * ocs_db_get_voice_balance_summary: sum voice_available and voice_reserved across all subscribers
 */
int ocs_db_count_active_ro_sessions(int64_t *count);
int ocs_db_count_active_ro_reservations(int64_t *count);
int ocs_db_get_voice_balance_summary(int64_t *voice_available, int64_t *voice_reserved);
int ocs_db_get_sms_balance_summary(int64_t *sms_available, int64_t *sms_used);

/* SMS event charging (Phase 30.1) */
int ocs_db_debit_sms(const char *imsi, int64_t count);
int ocs_db_rollback_sms_debit(const char *imsi, int64_t count);
int ocs_db_insert_sms_usage(const char *session_id, const char *imsi,
        int cc_request_type, int cc_request_number,
        int64_t used_events, int64_t granted_events,
        const char *charging_type, const char *tariff_rule_id,
        int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source);
bool ocs_db_find_sms_usage_exists(const char *session_id,
        const char *cc_request_type, int cc_request_number);

/*
 * Verify the authoritative SMS usage record for one charging identity.
 * Returns 1 = present and matching, 0 = absent, -2 = present but conflicting
 * (different IMSI / event count / charging type), -1 = unreadable.
 */
int ocs_db_check_sms_usage(const char *session_id, const char *imsi,
        int cc_request_type, int cc_request_number, int64_t used_events);

/*
 * Count active reservations for a specific session.
 * Also sums reserved_octets across those reservations.
 * Used by session-lifecycle for cleanup plan building.
 */
int ocs_db_count_active_reservations_for_session(
        const char *session_id, int *count, int64_t *sum_bytes);

/*
 * Sum all active reservation reserved_octets for an IMSI.
 * Used by session-lifecycle for balance invariant checking.
 */
int64_t ocs_db_sum_active_reservations_for_imsi(const char *imsi);

/*
 * Invalidate an orphan reservation (metadata only, no balance change).
 * Changes reservation state from "active" to "orphaned".
 * Does NOT modify balance — the reservation was never reflected in balance.
 * Preserves original reserved_octets for audit.
 */
int ocs_db_invalidate_orphan_reservation(
        const char *session_id, const char *imsi,
        int64_t expected_reserved_octets, const char *cleanup_token);

#ifdef __cplusplus
}
#endif

#endif /* OCS_DB_H */
