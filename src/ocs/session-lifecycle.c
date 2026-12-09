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
 * Session Lifecycle Manager
 *
 * Scans active Gy sessions and classifies them by inactivity age.
 * For stale sessions, generates a safe cleanup plan that respects
 * balance invariants and reservation consistency.
 *
 * Default mode: dry_run=true, periodic_scan=false.
 * Only performs read-only scanning and logging.
 */

#include "session-lifecycle.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "metrics.h"

#include "ogs-dbi.h"
#include "ogs-crypt.h"

#include <mongoc/mongoc.h>
#include <bson/bson.h>

#include "sbi/openapi/external/cJSON.h"

/* Restore OCS log domain */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

/* Default thresholds (seconds) */
#define DEFAULT_INACTIVITY_TIMEOUT  3600
#define DEFAULT_VERY_STALE_TIMEOUT  86400
#define DEFAULT_MAX_LIFETIME        86400
#define DEFAULT_FUI_GRACE_TIMEOUT   300
#define DEFAULT_SCAN_INTERVAL       600
#define DEFAULT_INITIAL_PERIODIC_DELAY 300
#define OCS_LIFECYCLE_MIN_INACTIVITY_SECONDS 600
#define DEFAULT_MAX_CLEANUP_PER_SCAN 1
#define DEFAULT_CLEANUP_COOLDOWN    30
#define DEFAULT_BLOCKED_BACKOFF     3600
#define DEFAULT_CLOSING_RECOVERY_TIMEOUT 300
#define DEFAULT_CONSECUTIVE_STALE_SCANS_REQUIRED 2
#define MAX_CONSECUTIVE_STALE_TRACKED 256
#define DEFAULT_ACTIVATION_BUDGET_MODE 0        /* 0=limited */
#define DEFAULT_ACTIVATION_MAX_CLEANUP_ATTEMPTS 1

/* Max sessions to scan in one pass */
#define MAX_SCAN_SESSIONS 1024

static ocs_lifecycle_config_t lc_config = {
    .schema_version = 0,
    .config_source = "v1_legacy",
    .config_schema = "unified",
    .legacy_fields_mapped = 0,
    .enabled = true,
    .dry_run = true,
    .startup_scan = true,
    .periodic_scan = false,
    .allow_manual_cleanup = false,
    .auto_cleanup_enabled = false,
    .auto_cleanup_safe = true,
    .auto_cleanup_session_only = true,
    .session_only_enabled = true,
    .safe_enabled = true,
    .startup_cleanup = false,
    .initial_periodic_delay = DEFAULT_INITIAL_PERIODIC_DELAY,
    .inactivity_timeout = DEFAULT_INACTIVITY_TIMEOUT,
    .very_stale_timeout = DEFAULT_VERY_STALE_TIMEOUT,
    .max_lifetime = DEFAULT_MAX_LIFETIME,
    .fui_grace_timeout = DEFAULT_FUI_GRACE_TIMEOUT,
    .scan_interval = DEFAULT_SCAN_INTERVAL,
    .max_cleanup_per_scan = DEFAULT_MAX_CLEANUP_PER_SCAN,
    .cleanup_cooldown = DEFAULT_CLEANUP_COOLDOWN,
    .blocked_backoff = DEFAULT_BLOCKED_BACKOFF,
    .closing_recovery_timeout = DEFAULT_CLOSING_RECOVERY_TIMEOUT,
    .consecutive_stale_scans_required = DEFAULT_CONSECUTIVE_STALE_SCANS_REQUIRED,
    .cleanup_apn_allowlist = {"internet"},
    .cleanup_apn_allowlist_count = 1,
    /* Decision-level allowlists: not set by default (fallback to legacy) */
    .session_only_apn_allowlist_set = false,
    .safe_cleanup_apn_allowlist_set = false,
    .orphan_reconcile_apn_allowlist_set = false,
    .apn_policy_version = 1,
    .automatic_imsi_mode = 0,  /* deny_all */
    .automatic_imsi_mode_set = false,
    .automatic_imsi_allowlist_count = 0,
    .auto_cleanup_orphan = false,
    .activation_budget_mode = DEFAULT_ACTIVATION_BUDGET_MODE,
    .activation_max_cleanup_attempts = DEFAULT_ACTIVATION_MAX_CLEANUP_ATTEMPTS,
};

static ocs_lifecycle_summary_t lc_summary = {
    .enabled = true,
    .dry_run = true,
    .periodic_scan = false,
};

/* Startup time for grace period enforcement */
static time_t lc_startup_time = 0;

/* Last cleanup time for cooldown enforcement */
static time_t lc_last_cleanup_time = 0;

/* Activation budget state */
typedef struct {
    char activation_id[32];     /* UUID for current activation window */
    int attempted;              /* total attempts (pre-claim) */
    int claimed;                /* successfully claimed */
    int processed;              /* fully processed */
    int failed;                 /* claim failed */
    bool budget_exhausted;      /* true if budget consumed */
    bool active;                /* true if activation window is open */
    int last_config_hash;       /* hash of config that created this activation */
} activation_state_t;
static activation_state_t activation = {
    .activation_id = "",
    .attempted = 0,
    .claimed = 0,
    .processed = 0,
    .failed = 0,
    .budget_exhausted = false,
    .active = false,
    .last_config_hash = 0,
};

/* Periodic scan timer */
static ogs_timer_t *t_periodic_scan = NULL;

/* Last BLOCKED log time per session (for backoff) */
typedef struct {
    char session_id[256];
    time_t last_log_time;
} blocked_log_entry_t;
#define MAX_BLOCKED_LOG_ENTRIES 256
static blocked_log_entry_t blocked_log_cache[MAX_BLOCKED_LOG_ENTRIES];
static int blocked_log_count = 0;

/* In-memory consecutive stale scan tracking (process-lifetime only) */
typedef struct {
    char session_id[256];
    ocs_lifecycle_confirmation_domain_t domain;
    uint8_t fingerprint_sha256[OGS_SHA256_DIGEST_SIZE]; /* SHA-256 digest */
    int consecutive_count;
    time_t last_scan_at;
} confirmation_entry_t;
static confirmation_entry_t confirmation_map[MAX_CONSECUTIVE_STALE_TRACKED];
static int confirmation_count = 0;

/*
 * Parse ISO-8601 timestamp to time_t.
 * Returns 0 on failure.
 */
static time_t parse_iso8601(const char *ts)
{
    struct tm tm;
    if (!ts || !ts[0]) return 0;
    memset(&tm, 0, sizeof(tm));
    /* Try with milliseconds first: "2026-07-23T01:03:18.389Z" */
    if (strptime(ts, "%Y-%m-%dT%H:%M:%S", &tm) == NULL)
        return 0;
    return timegm(&tm);
}

/*
 * Get current time as ISO-8601 string.
 */
static void get_iso8601(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/*
 * Classify a session by its inactivity duration.
 */
static ocs_lifecycle_class_t classify_session(int64_t inactivity_seconds)
{
    if (inactivity_seconds <= OCS_LIFECYCLE_MIN_INACTIVITY_SECONDS)
        return OCS_LIFECYCLE_FRESH;
    if (inactivity_seconds <= lc_config.inactivity_timeout)
        return OCS_LIFECYCLE_SUSPECT;
    if (inactivity_seconds <= lc_config.very_stale_timeout)
        return OCS_LIFECYCLE_STALE;
    return OCS_LIFECYCLE_VERY_STALE;
}

static const char *classification_str(ocs_lifecycle_class_t cls)
{
    switch (cls) {
    case OCS_LIFECYCLE_FRESH:       return "FRESH";
    case OCS_LIFECYCLE_SUSPECT:     return "SUSPECT";
    case OCS_LIFECYCLE_STALE:       return "STALE";
    case OCS_LIFECYCLE_VERY_STALE:  return "VERY_STALE";
    default:                        return "UNKNOWN";
    }
}

/*
 * Severity weight for classification ordering.
 * Higher value = more urgent = processed first.
 */
static int classification_severity(ocs_lifecycle_class_t cls)
{
    switch (cls) {
    case OCS_LIFECYCLE_VERY_STALE:  return 3;
    case OCS_LIFECYCLE_STALE:       return 2;
    case OCS_LIFECYCLE_SUSPECT:     return 1;
    case OCS_LIFECYCLE_FRESH:       return 0;
    default:                        return -1;
    }
}

/*
 * Deterministic comparator for lifecycle candidates.
 *   Primary:   classification severity (VERY_STALE before STALE)
 *   Secondary: last_activity_at ASC (oldest first)
 *   Tertiary:  Session-Id ASC (deterministic tie-breaker)
 */
static int candidate_compare(const void *a, const void *b)
{
    const ocs_cleanup_plan_t *pa = (const ocs_cleanup_plan_t *)a;
    const ocs_cleanup_plan_t *pb = (const ocs_cleanup_plan_t *)b;

    int sa = classification_severity(pa->classification);
    int sb = classification_severity(pb->classification);
    if (sa != sb) return sb - sa;   /* higher severity first */

    /* Oldest last_activity first (ASC) */
    time_t ta = parse_iso8601(pa->last_activity_at);
    time_t tb = parse_iso8601(pb->last_activity_at);
    if (ta != tb) return (ta < tb) ? -1 : 1;

    /* Tie-breaker: Session-Id ASC */
    return strcmp(pa->session_id, pb->session_id);
}

static const char *decision_str(ocs_cleanup_decision_t d)
{
    switch (d) {
    case OCS_CLEANUP_SAFE:                  return "SAFE";
    case OCS_CLEANUP_SESSION_ONLY:          return "SESSION_ONLY";
    case OCS_CLEANUP_BLOCKED:               return "BLOCKED";
    case OCS_CLEANUP_ALREADY_CLOSED:        return "ALREADY_CLOSED";
    case OCS_CLEANUP_PENDING_CONFIRMATION:  return "PENDING_CONFIRMATION";
    case OCS_CLEANUP_ORPHAN_RECONCILE:      return "ORPHAN_RESERVATION_RECONCILE";
    default:                                return "UNKNOWN";
    }
}

/*
 * Check if IMSI is allowed by the automatic scope configuration.
 * deny_all (mode=0)  → false
 * allowlist (mode=1) → exact match in allowlist
 * all (mode=2)       → true
 */
static bool automatic_scope_allows(const char *imsi)
{
    if (!imsi) return false;

    switch (lc_config.automatic_imsi_mode) {
    case 0: /* deny_all */
        return false;
    case 1: /* allowlist */
        for (int i = 0; i < lc_config.automatic_imsi_allowlist_count; i++) {
            if (strcmp(imsi, lc_config.automatic_imsi_allowlist[i]) == 0)
                return true;
        }
        return false;
    case 2: /* all */
        return true;
    default:
        return false;
    }
}

static const char *blocked_reason_str(ocs_blocked_reason_t r)
{
    switch (r) {
    case OCS_BLOCKED_ACTIVE_RESERVATION_NOT_IN_BALANCE:
        return "ACTIVE_RESERVATION_NOT_IN_BALANCE";
    case OCS_BLOCKED_BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION:
        return "BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION";
    case OCS_BLOCKED_BALANCE_INVARIANT_MISMATCH:
        return "BALANCE_INVARIANT_MISMATCH";
    case OCS_BLOCKED_DUPLICATE_ACTIVE_RESERVATION:
        return "DUPLICATE_ACTIVE_RESERVATION";
    case OCS_BLOCKED_MISSING_ACTIVITY_TIMESTAMP:
        return "MISSING_ACTIVITY_TIMESTAMP";
    case OCS_BLOCKED_SUBSCRIBER_RESERVATION_PARTITION_MISMATCH:
        return "SUBSCRIBER_RESERVATION_PARTITION_MISMATCH";
    case OCS_BLOCKED_APN_NOT_ALLOWED_FOR_CLEANUP:
        return "APN_NOT_ALLOWED_FOR_CLEANUP";
    case OCS_BLOCKED_MISSING_SESSION_APN:
        return "MISSING_SESSION_APN";
    case OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SESSION_ONLY:
        return "APN_NOT_ALLOWED_FOR_SESSION_ONLY";
    case OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SAFE_CLEANUP:
        return "APN_NOT_ALLOWED_FOR_SAFE_CLEANUP";
    case OCS_BLOCKED_APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE:
        return "APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE";
    case OCS_BLOCKED_APN_POLICY_MARKER_MISSING:
        return "APN_POLICY_MARKER_MISSING";
    case OCS_BLOCKED_APN_POLICY_CHANGED:
        return "APN_POLICY_CHANGED";
    case OCS_BLOCKED_SESSION_APN_CHANGED:
        return "SESSION_APN_CHANGED";
    case OCS_BLOCKED_CLEANUP_DECISION_CHANGED:
        return "CLEANUP_DECISION_CHANGED";
    case OCS_BLOCKED_SESSION_STATE_STAGE_MISMATCH:
        return "SESSION_STATE_STAGE_MISMATCH";
    case OCS_BLOCKED_POLICY_DISABLED:
        return "POLICY_DISABLED";
    case OCS_BLOCKED_POLICY_AUTOMATIC_DISABLED:
        return "POLICY_AUTOMATIC_DISABLED";
    default:
        return "NONE";
    }
}

static const char *close_reason_str(ocs_close_reason_t r)
{
    switch (r) {
    case OCS_CLOSE_INACTIVITY_TIMEOUT:          return "INACTIVITY_TIMEOUT";
    case OCS_CLOSE_MAX_LIFETIME:                return "MAX_LIFETIME";
    case OCS_CLOSE_ORPHAN_RESERVATION_RECONCILE: return "ORPHAN_RESERVATION_RECONCILE";
    default:                                    return "UNKNOWN";
    }
}

/*
 * Normalize APN: trim whitespace, lowercase.
 * Output buffer must be at least 100 bytes.
 * Returns true on success, false if input is NULL/empty.
 */
static bool normalize_apn(const char *apn, char *out, size_t out_len)
{
    const char *start;
    const char *end;
    size_t len;
    size_t i;

    if (!apn || !apn[0]) return false;

    /* Trim leading whitespace */
    start = apn;
    while (*start == ' ' || *start == '\t') start++;

    /* Trim trailing whitespace */
    end = start + strlen(start) - 1;
    while (end > start && (*end == ' ' || *end == '\t')) end--;
    len = end - start + 1;

    if (len == 0 || len >= out_len) return false;

    /* Copy and lowercase */
    for (i = 0; i < len; i++) {
        char c = start[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
    }
    out[len] = '\0';
    return true;
}

/*
 * SHA-256 fingerprint helpers.
 * Uses the project's ogs_sha256 implementation from lib/crypt.
 */

/* Forward declaration: defined later, needed by query_target_reservation_details */
static int64_t lc_bson_get_int64(const bson_t *doc, const char *field);

/* Add a raw field to a SHA-256 context */
static void fp_sha256_add(ogs_sha256_ctx *ctx, const void *data, size_t len)
{
    ogs_sha256_update(ctx, (const uint8_t *)data, (uint32_t)len);
}

/* Add a NUL-terminated string (including NUL terminator) */
static void fp_sha256_add_str(ogs_sha256_ctx *ctx, const char *s)
{
    if (s) fp_sha256_add(ctx, s, strlen(s) + 1);
}

/* Add an int (raw bytes, platform-native) */
static void fp_sha256_add_int(ogs_sha256_ctx *ctx, int v)
{
    fp_sha256_add(ctx, &v, sizeof(v));
}

/* Add an int64_t (raw bytes) */
static void fp_sha256_add_i64(ogs_sha256_ctx *ctx, int64_t v)
{
    fp_sha256_add(ctx, &v, sizeof(v));
}

/* Add a bool as a single byte (0 or 1) */
static void fp_sha256_add_bool(ogs_sha256_ctx *ctx, bool v)
{
    uint8_t c = v ? 1 : 0;
    fp_sha256_add(ctx, &c, 1);
}

/* Add a field separator to prevent ambiguity between adjacent fields */
static void fp_sha256_add_sep(ogs_sha256_ctx *ctx)
{
    uint8_t sep = 0xFF;
    fp_sha256_add(ctx, &sep, 1);
}

/*
 * Query target reservation details for fingerprint computation.
 * Returns individual active reservations for a session.
 */
typedef struct {
    int count;
    int64_t sum_bytes;
    int64_t reservation_ids[16]; /* hash of session_id+reserved_octets per reservation */
    int64_t granted_bytes[16];
    int64_t used_bytes[16];
    int64_t reserved_bytes[16];
} target_reservation_details_t;

static void query_target_reservation_details(const char *session_id,
        target_reservation_details_t *details)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    mongoc_cursor_t *cursor;
    const bson_t *doc;
    int n = 0;
    int64_t sum = 0;

    memset(details, 0, sizeof(*details));
    if (!session_id) return;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(),
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc) && n < 16) {
        int64_t reserved = lc_bson_get_int64(doc, "reserved_octets");
        int64_t granted = lc_bson_get_int64(doc, "granted_octets");
        int64_t used = lc_bson_get_int64(doc, "used_octets");
        sum += reserved;

        /* Create a deterministic ID hash from session_id + index + reserved */
        char id_buf[512];
        snprintf(id_buf, sizeof(id_buf), "%s:%d:%lld",
                session_id, n, (long long)reserved);
        uint8_t id_hash[OGS_SHA256_DIGEST_SIZE];
        ogs_sha256((const uint8_t *)id_buf, strlen(id_buf), id_hash);
        memcpy(&details->reservation_ids[n], id_hash, sizeof(int64_t));

        details->granted_bytes[n] = granted;
        details->used_bytes[n] = used;
        details->reserved_bytes[n] = reserved;
        n++;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);

    details->count = n;
    details->sum_bytes = sum;

    /* Sort reservation IDs for stable ordering (insertion sort, small N) */
    for (int i = 1; i < n; i++) {
        int64_t key_id = details->reservation_ids[i];
        int64_t key_granted = details->granted_bytes[i];
        int64_t key_used = details->used_bytes[i];
        int64_t key_reserved = details->reserved_bytes[i];
        int j = i - 1;
        while (j >= 0 && details->reservation_ids[j] > key_id) {
            details->reservation_ids[j + 1] = details->reservation_ids[j];
            details->granted_bytes[j + 1] = details->granted_bytes[j];
            details->used_bytes[j + 1] = details->used_bytes[j];
            details->reserved_bytes[j + 1] = details->reserved_bytes[j];
            j--;
        }
        details->reservation_ids[j + 1] = key_id;
        details->granted_bytes[j + 1] = key_granted;
        details->used_bytes[j + 1] = key_used;
        details->reserved_bytes[j + 1] = key_reserved;
    }
}

/*
 * Get policy enabled/automatic flags for a given decision type.
 */
static void get_decision_policy_flags(ocs_cleanup_decision_t decision,
        bool *enabled_out, bool *automatic_out)
{
    switch (decision) {
    case OCS_CLEANUP_SESSION_ONLY:
        *enabled_out = lc_config.session_only_enabled;
        *automatic_out = lc_config.auto_cleanup_session_only;
        break;
    case OCS_CLEANUP_SAFE:
        *enabled_out = lc_config.safe_enabled;
        *automatic_out = lc_config.auto_cleanup_safe;
        break;
    case OCS_CLEANUP_ORPHAN_RECONCILE:
        *enabled_out = lc_config.allow_orphan_reconciliation;
        *automatic_out = lc_config.auto_cleanup_orphan;
        break;
    default:
        *enabled_out = true;
        *automatic_out = false;
        break;
    }
}

/*
 * Compute decision-specific SHA-256 fingerprint from a cleanup plan.
 * Must be called AFTER build_cleanup_plan but BEFORE confirmation override.
 *
 * Common fields (all decisions):
 *   session_id, imsi, normalized_apn, state, last_activity_at,
 *   classification, close_reason, raw decision, confirmation domain,
 *   inactivity_timeout, very_stale_timeout, max_lifetime,
 *   consecutive_stale_scans_required,
 *   decision policy enabled, decision policy automatic,
 *   APN policy name, APN policy version
 *
 * SESSION_ONLY specific:
 *   target active reservation count
 *
 * SAFE specific (all SESSION_ONLY fields plus):
 *   target reservation details (ID, granted, used, reserved),
 *   target active reserved sum, subscriber active reserved sum,
 *   balance.data_reserved, balance.data_available,
 *   balance_invariant_ok, reservation_sum_matches_balance
 *
 * ORPHAN specific (all SAFE fields plus):
 *   non-target active reservation count, non-target active reserved sum,
 *   reservation_partition_matches
 *
 * Output: 32-byte SHA-256 digest written to out_digest.
 */
static void compute_fingerprint_sha256(const ocs_cleanup_plan_t *plan,
        ocs_lifecycle_confirmation_domain_t domain,
        uint8_t out_digest[OGS_SHA256_DIGEST_SIZE])
{
    ogs_sha256_ctx ctx;
    ogs_sha256_init(&ctx);

    /* --- Common fields (all decisions) --- */
    fp_sha256_add_str(&ctx, plan->session_id);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_str(&ctx, plan->imsi);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_str(&ctx, plan->normalized_apn);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_str(&ctx, plan->state);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_str(&ctx, plan->last_activity_at);
    fp_sha256_add_sep(&ctx);

    fp_sha256_add_int(&ctx, (int)plan->classification);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, (int)plan->close_reason);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, (int)plan->decision);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, (int)domain);
    fp_sha256_add_sep(&ctx);

    /* Config thresholds */
    fp_sha256_add_int(&ctx, lc_config.inactivity_timeout);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, lc_config.very_stale_timeout);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, lc_config.max_lifetime);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, lc_config.consecutive_stale_scans_required);
    fp_sha256_add_sep(&ctx);

    /* Decision policy flags */
    {
        bool pol_enabled = false, pol_automatic = false;
        get_decision_policy_flags(plan->decision, &pol_enabled, &pol_automatic);
        fp_sha256_add_bool(&ctx, pol_enabled);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, pol_automatic);
        fp_sha256_add_sep(&ctx);
    }

    /* APN policy */
    fp_sha256_add_str(&ctx, plan->cleanup_apn_policy_name);
    fp_sha256_add_sep(&ctx);
    fp_sha256_add_int(&ctx, plan->cleanup_apn_policy_version);
    fp_sha256_add_sep(&ctx);

    /* --- Decision-specific fields --- */

    if (plan->decision == OCS_CLEANUP_SESSION_ONLY) {
        /* SESSION_ONLY: only target reservation count (normally 0) */
        fp_sha256_add_int(&ctx, plan->active_reservation_count);
        fp_sha256_add_sep(&ctx);

    } else if (plan->decision == OCS_CLEANUP_SAFE) {
        /* SAFE: target reservation details + balance state */
        target_reservation_details_t res_details;
        query_target_reservation_details(plan->session_id, &res_details);

        fp_sha256_add_int(&ctx, res_details.count);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, res_details.sum_bytes);
        fp_sha256_add_sep(&ctx);

        /* Individual reservation details (sorted by ID) */
        for (int i = 0; i < res_details.count; i++) {
            fp_sha256_add_i64(&ctx, res_details.reservation_ids[i]);
            fp_sha256_add_i64(&ctx, res_details.granted_bytes[i]);
            fp_sha256_add_i64(&ctx, res_details.used_bytes[i]);
            fp_sha256_add_i64(&ctx, res_details.reserved_bytes[i]);
        }
        fp_sha256_add_sep(&ctx);

        /* Subscriber-level reservation state */
        fp_sha256_add_i64(&ctx, plan->subscriber_active_reserved_sum);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, plan->balance_data_reserved);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, plan->balance_data_available);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, plan->balance_invariant_ok);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, plan->reservation_sum_matches_balance);
        fp_sha256_add_sep(&ctx);

    } else if (plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) {
        /* ORPHAN: target reservation + non-target partition + balance */
        target_reservation_details_t res_details;
        query_target_reservation_details(plan->session_id, &res_details);

        fp_sha256_add_int(&ctx, res_details.count);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, res_details.sum_bytes);
        fp_sha256_add_sep(&ctx);

        for (int i = 0; i < res_details.count; i++) {
            fp_sha256_add_i64(&ctx, res_details.reservation_ids[i]);
            fp_sha256_add_i64(&ctx, res_details.granted_bytes[i]);
            fp_sha256_add_i64(&ctx, res_details.used_bytes[i]);
            fp_sha256_add_i64(&ctx, res_details.reserved_bytes[i]);
        }
        fp_sha256_add_sep(&ctx);

        /* Non-target partition */
        fp_sha256_add_int(&ctx, plan->non_target_active_reservation_count);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, plan->non_target_active_reserved_sum);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, plan->subscriber_active_reserved_sum);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_i64(&ctx, plan->balance_data_reserved);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, plan->reservation_partition_matches);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, plan->balance_invariant_ok);
        fp_sha256_add_sep(&ctx);
        fp_sha256_add_bool(&ctx, plan->reservation_sum_matches_balance);
        fp_sha256_add_sep(&ctx);
    }

    ogs_sha256_final(&ctx, out_digest);
}

static const char *domain_str(ocs_lifecycle_confirmation_domain_t d)
{
    switch (d) {
    case OCS_LIFECYCLE_CONFIRMATION_NONE:    return "NONE";
    case OCS_LIFECYCLE_CONFIRMATION_OBSERVE: return "OBSERVE";
    case OCS_LIFECYCLE_CONFIRMATION_EXECUTE: return "EXECUTE";
    default:                                 return "UNKNOWN";
    }
}

/*
 * Clear all confirmation entries for a session (all domains).
 * Logs CONFIRMATION_CLEARED for each removed entry.
 */
static void clear_session_confirmations(const char *session_id,
        const char *reason)
{
    int i;
    for (i = confirmation_count - 1; i >= 0; i--) {
        if (strcmp(confirmation_map[i].session_id, session_id) == 0) {
            ogs_info("[ocs] CONFIRMATION_CLEARED session=%s domain=%s "
                     "reason=%s prev_count=%d",
                    session_id,
                    domain_str(confirmation_map[i].domain),
                    reason,
                    confirmation_map[i].consecutive_count);
            /* Compact by replacing with last entry */
            if (i < confirmation_count - 1) {
                memcpy(&confirmation_map[i],
                       &confirmation_map[confirmation_count - 1],
                       sizeof(confirmation_entry_t));
            }
            confirmation_count--;
        }
    }
}

/*
 * Clear all EXECUTE domain confirmation entries.
 * Called when activation resets to force re-confirmation.
 */
static void clear_all_execute_confirmations(void)
{
    int i;
    for (i = confirmation_count - 1; i >= 0; i--) {
        if (confirmation_map[i].domain == OCS_LIFECYCLE_CONFIRMATION_EXECUTE) {
            ogs_info("[ocs] CONFIRMATION_CLEARED session=%s domain=EXECUTE "
                     "reason=ACTIVATION_RESET prev_count=%d",
                    confirmation_map[i].session_id,
                    confirmation_map[i].consecutive_count);
            if (i < confirmation_count - 1) {
                memcpy(&confirmation_map[i],
                       &confirmation_map[confirmation_count - 1],
                       sizeof(confirmation_entry_t));
            }
            confirmation_count--;
        }
    }
}

/*
 * Format first 16 hex chars of a SHA-256 digest for logging.
 * Output buffer must be at least 17 bytes.
 */
static void format_fp_short(const uint8_t digest[OGS_SHA256_DIGEST_SIZE],
        char *buf, size_t buflen)
{
    if (buflen < 17) { if (buflen > 0) buf[0] = '\0'; return; }
    snprintf(buf, buflen, "%02x%02x%02x%02x%02x%02x%02x%02x",
            digest[0], digest[1], digest[2], digest[3],
            digest[4], digest[5], digest[6], digest[7]);
}

/*
 * Advance confirmation for a session in a given domain.
 * Returns the current consecutive count after advancement.
 * If fingerprint changed, resets to 1 and logs CONFIRMATION_RESET.
 */
static int advance_confirmation(const char *session_id,
        ocs_lifecycle_confirmation_domain_t domain,
        const uint8_t fingerprint_sha256[OGS_SHA256_DIGEST_SIZE],
        int required)
{
    int i;
    time_t now;
    time(&now);

    if (domain == OCS_LIFECYCLE_CONFIRMATION_NONE)
        return 0;

    for (i = 0; i < confirmation_count; i++) {
        if (strcmp(confirmation_map[i].session_id, session_id) == 0 &&
            confirmation_map[i].domain == domain) {
            if (memcmp(confirmation_map[i].fingerprint_sha256,
                       fingerprint_sha256,
                       OGS_SHA256_DIGEST_SIZE) != 0) {
                char old_fp[17], new_fp[17];
                format_fp_short(confirmation_map[i].fingerprint_sha256,
                        old_fp, sizeof(old_fp));
                format_fp_short(fingerprint_sha256, new_fp, sizeof(new_fp));
                ogs_info("[ocs] CONFIRMATION_RESET session=%s domain=%s "
                         "reason=CANDIDATE_FINGERPRINT_CHANGED "
                         "old_fp=%s new_fp=%s",
                        session_id, domain_str(domain), old_fp, new_fp);
                memcpy(confirmation_map[i].fingerprint_sha256,
                       fingerprint_sha256, OGS_SHA256_DIGEST_SIZE);
                confirmation_map[i].consecutive_count = 1;
            } else {
                /* Saturate at required to avoid unbounded growth */
                if (confirmation_map[i].consecutive_count < required)
                    confirmation_map[i].consecutive_count++;
            }
            confirmation_map[i].last_scan_at = now;
            return confirmation_map[i].consecutive_count;
        }
    }

    /* New entry */
    if (confirmation_count < MAX_CONSECUTIVE_STALE_TRACKED) {
        ogs_cpystrn(confirmation_map[confirmation_count].session_id,
                session_id, sizeof(confirmation_map[0].session_id));
        confirmation_map[confirmation_count].domain = domain;
        memcpy(confirmation_map[confirmation_count].fingerprint_sha256,
               fingerprint_sha256, OGS_SHA256_DIGEST_SIZE);
        confirmation_map[confirmation_count].consecutive_count = 1;
        confirmation_map[confirmation_count].last_scan_at = now;
        confirmation_count++;
        return 1;
    }

    ogs_warn("[ocs] lifecycle: confirmation tracking capacity exhausted (%d), "
             "cannot track session=%s domain=%s",
            MAX_CONSECUTIVE_STALE_TRACKED, session_id, domain_str(domain));
    return 0;
}

/*
 * Check if a normalized APN is in the cleanup allowlist.
 * Returns true if allowed, false if denied.
 */
static bool is_apn_cleanup_allowed(const char *normalized_apn)
{
    int i;
    if (!normalized_apn || !normalized_apn[0]) return false;
    for (i = 0; i < lc_config.cleanup_apn_allowlist_count; i++) {
        if (strcmp(normalized_apn, lc_config.cleanup_apn_allowlist[i]) == 0)
            return true;
    }
    return false;
}

/*
 * Check if a normalized APN is allowed for a specific cleanup decision.
 *
 * Fallback rules (v2 policy):
 *   1. If decision-specific allowlist is set → use it
 *   2. If decision-specific allowlist is NOT set → fall back to legacy cleanup_apn_allowlist
 *   3. If explicit empty list → deny all (empty list means deny-all)
 *   4. If both missing → default to ["internet"]
 *
 * Returns: the policy name that was used, and sets *allowed accordingly.
 */
static bool is_apn_allowed_for_decision(const char *normalized_apn,
        ocs_cleanup_decision_t decision,
        const char **policy_name_out, int *policy_version_out)
{
    const char *policy_name = "legacy_cleanup_apn_allowlist";
    int policy_version = 1;
    bool allowed = false;
    int i;

    if (!normalized_apn || !normalized_apn[0]) {
        if (policy_name_out) *policy_name_out = "none";
        if (policy_version_out) *policy_version_out = 2;
        return false;
    }

    switch (decision) {
    case OCS_CLEANUP_SESSION_ONLY:
        if (!lc_config.session_only_enabled) {
            policy_name = "session_only_disabled";
            policy_version = 2;
            allowed = true;
            break;
        }
        if (lc_config.session_only_apn_allowlist_set) {
            policy_name = "session_only_apn_allowlist";
            policy_version = 2;
            for (i = 0; i < lc_config.session_only_apn_allowlist_count; i++) {
                if (strcmp(normalized_apn, lc_config.session_only_apn_allowlist[i]) == 0) {
                    allowed = true;
                    break;
                }
            }
        } else {
            /* Fallback to legacy */
            allowed = is_apn_cleanup_allowed(normalized_apn);
        }
        break;

    case OCS_CLEANUP_SAFE:
        if (!lc_config.safe_enabled) {
            policy_name = "safe_disabled";
            policy_version = 2;
            allowed = true;
            break;
        }
        if (lc_config.safe_cleanup_apn_allowlist_set) {
            policy_name = "safe_cleanup_apn_allowlist";
            policy_version = 2;
            for (i = 0; i < lc_config.safe_cleanup_apn_allowlist_count; i++) {
                if (strcmp(normalized_apn, lc_config.safe_cleanup_apn_allowlist[i]) == 0) {
                    allowed = true;
                    break;
                }
            }
        } else {
            /* Fallback to legacy */
            allowed = is_apn_cleanup_allowed(normalized_apn);
        }
        break;

    case OCS_CLEANUP_ORPHAN_RECONCILE:
        if (!lc_config.allow_orphan_reconciliation) {
            policy_name = "orphan_disabled";
            policy_version = 2;
            allowed = true;
            break;
        }
        if (lc_config.orphan_reconcile_apn_allowlist_set) {
            policy_name = "orphan_reconcile_apn_allowlist";
            policy_version = 2;
            for (i = 0; i < lc_config.orphan_reconcile_apn_allowlist_count; i++) {
                if (strcmp(normalized_apn, lc_config.orphan_reconcile_apn_allowlist[i]) == 0) {
                    allowed = true;
                    break;
                }
            }
        } else {
            /* Fallback to legacy */
            allowed = is_apn_cleanup_allowed(normalized_apn);
        }
        break;

    default:
        /* BLOCKED, ALREADY_CLOSED, PENDING — no APN check needed */
        allowed = false;
        break;
    }

    if (policy_name_out) *policy_name_out = policy_name;
    if (policy_version_out) *policy_version_out = policy_version;
    return allowed;
}

/*
 * Get the blocked reason for a denied APN based on the decision type.
 */
static ocs_blocked_reason_t get_apn_denied_reason(ocs_cleanup_decision_t decision)
{
    switch (decision) {
    case OCS_CLEANUP_SESSION_ONLY:
        return OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SESSION_ONLY;
    case OCS_CLEANUP_SAFE:
        return OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SAFE_CLEANUP;
    case OCS_CLEANUP_ORPHAN_RECONCILE:
        return OCS_BLOCKED_APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE;
    default:
        return OCS_BLOCKED_APN_NOT_ALLOWED_FOR_CLEANUP;
    }
}

/*
 * Read int64 field from bson document. Returns 0 if not found.
 */
static int64_t lc_bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_INT64(&iter))
        return bson_iter_int64(&iter);
    return 0;
}

/*
 * Count active reservations for a session.
 * Also sums reserved_octets and checks for duplicates.
 * Returns count via *count, sum via *sum_bytes.
 */
static int count_active_reservations_for_session(
        const char *session_id, int *count, int64_t *sum_bytes)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    mongoc_cursor_t *cursor;
    const bson_t *doc;
    int n = 0;
    int64_t sum = 0;

    if (!session_id || !count || !sum_bytes) return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(),
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        sum += lc_bson_get_int64(doc, "reserved_octets");
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *count = n;
    *sum_bytes = sum;
    return OGS_OK;
}

/*
 * Count and sum all active reservation reserved_octets for an IMSI.
 * Returns count via *count, sum via *sum.
 */
static void count_sum_active_reservations_for_imsi(
        const char *imsi, int *count, int64_t *sum)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    mongoc_cursor_t *cursor;
    const bson_t *doc;
    int n = 0;
    int64_t s = 0;

    if (!imsi || !count || !sum) {
        if (count) *count = 0;
        if (sum) *sum = 0;
        return;
    }

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(),
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        s += lc_bson_get_int64(doc, "reserved_octets");
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    *count = n;
    *sum = s;
}

/*
 * Generate a cleanup token: "lc-<hex_timestamp>-<hex_random>"
 */
static void generate_cleanup_token(char *buf, size_t len)
{
    time_t now;
    uint32_t rand_val;
    time(&now);
    rand_val = (uint32_t)rand();
    snprintf(buf, len, "lc-%lx-%04x",
            (unsigned long)now, rand_val & 0xFFFF);
}

/*
 * Check if a BLOCKED session should be logged (respects backoff).
 * Returns true if this session should be logged now.
 */
static bool should_log_blocked(const char *session_id)
{
    time_t now;
    int i;
    time(&now);

    for (i = 0; i < blocked_log_count; i++) {
        if (strcmp(blocked_log_cache[i].session_id, session_id) == 0) {
            if (difftime(now, blocked_log_cache[i].last_log_time) < lc_config.blocked_backoff)
                return false;
            blocked_log_cache[i].last_log_time = now;
            return true;
        }
    }

    /* New entry */
    if (blocked_log_count < MAX_BLOCKED_LOG_ENTRIES) {
        ogs_cpystrn(blocked_log_cache[blocked_log_count].session_id,
                session_id, sizeof(blocked_log_cache[0].session_id));
        blocked_log_cache[blocked_log_count].last_log_time = now;
        blocked_log_count++;
    }
    return true;
}

/*
 * Reset (remove) consecutive stale entry for a session.
 */
/*
 * Build a cleanup plan for a single active session.
 * Does NOT write to the database.
 */
static void build_cleanup_plan(
        const ocs_db_session_t *session,
        ocs_cleanup_plan_t *plan)
{
    time_t now, last_activity, created;
    int64_t inactivity_s, lifetime_s;
    int res_count = 0;
    int64_t res_bytes = 0;
    ocs_db_balance_t bal;

    memset(plan, 0, sizeof(*plan));

    ogs_cpystrn(plan->session_id, session->session_id, sizeof(plan->session_id));
    ogs_cpystrn(plan->imsi, session->imsi, sizeof(plan->imsi));
    ogs_cpystrn(plan->apn, session->apn, sizeof(plan->apn));
    ogs_cpystrn(plan->state, session->state, sizeof(plan->state));
    ogs_cpystrn(plan->created_at, session->started_at, sizeof(plan->created_at));

    /* Determine last activity time: prefer last_update_at, then started_at */
    if (session->last_update_at[0]) {
        ogs_cpystrn(plan->last_activity_at, session->last_update_at,
                sizeof(plan->last_activity_at));
    } else {
        ogs_cpystrn(plan->last_activity_at, session->started_at,
                sizeof(plan->last_activity_at));
    }

    /* Calculate ages */
    time(&now);
    last_activity = parse_iso8601(plan->last_activity_at);
    created = parse_iso8601(plan->created_at);

    if (last_activity == 0 || created == 0) {
        plan->decision = OCS_CLEANUP_BLOCKED;
        plan->blocked_reason = OCS_BLOCKED_MISSING_ACTIVITY_TIMESTAMP;
        plan->classification = OCS_LIFECYCLE_STALE;
        plan->close_reason = OCS_CLOSE_INACTIVITY_TIMEOUT;
        return;
    }

    inactivity_s = (int64_t)difftime(now, last_activity);
    lifetime_s = (int64_t)difftime(now, created);
    plan->age_seconds = inactivity_s;
    plan->lifetime_seconds = lifetime_s;

    /* Classify */
    plan->classification = classify_session(inactivity_s);

    /* Determine close reason */
    if (lifetime_s > lc_config.max_lifetime)
        plan->close_reason = OCS_CLOSE_MAX_LIFETIME;
    else
        plan->close_reason = OCS_CLOSE_INACTIVITY_TIMEOUT;

    /* Already closed? */
    if (strcmp(session->state, "active") != 0) {
        plan->decision = OCS_CLEANUP_ALREADY_CLOSED;
        return;
    }

    /* Diagnostic: active session with SESSION_CLOSED stage = corruption */
    if (session->cleanup_stage[0] &&
        strcmp(session->cleanup_stage, "SESSION_CLOSED") == 0) {
        plan->decision = OCS_CLEANUP_BLOCKED;
        plan->blocked_reason = OCS_BLOCKED_SESSION_STATE_STAGE_MISMATCH;
        plan->classification = OCS_LIFECYCLE_STALE;
        plan->close_reason = OCS_CLOSE_INACTIVITY_TIMEOUT;
        return;
    }

    /* Only stale/very_stale sessions are candidates */
    if (plan->classification != OCS_LIFECYCLE_STALE &&
        plan->classification != OCS_LIFECYCLE_VERY_STALE) {
        plan->decision = OCS_CLEANUP_SAFE; /* won't be acted on since not a candidate */
        return;
    }

    /* APN gate: normalize and check allowlist */
    {
        bool apn_ok = normalize_apn(session->apn,
                plan->normalized_apn, sizeof(plan->normalized_apn));
        if (!apn_ok || !plan->normalized_apn[0]) {
            plan->decision = OCS_CLEANUP_BLOCKED;
            plan->blocked_reason = OCS_BLOCKED_MISSING_SESSION_APN;
            plan->cleanup_apn_allowed = false;
            return;
        }
        /* APN check is deferred until after decision is known.
         * We need the decision to select the correct allowlist.
         * For now, mark as pending — will check after decision matrix. */
    }

    /* Count active reservations for this session */
    count_active_reservations_for_session(
            session->session_id, &res_count, &res_bytes);
    plan->active_reservation_count = res_count;
    plan->active_reservation_bytes = res_bytes;

    /* Read balance */
    if (ocs_db_find_balance_by_imsi(session->imsi, &bal) != OGS_OK) {
        plan->decision = OCS_CLEANUP_BLOCKED;
        plan->blocked_reason = OCS_BLOCKED_BALANCE_INVARIANT_MISMATCH;
        return;
    }

    plan->balance_data_reserved = bal.data_reserved;
    plan->balance_data_available = bal.data_available;

    /* Check balance invariant: data_total == data_used + data_reserved + data_available */
    {
        int64_t calc = bal.data_used + bal.data_reserved + bal.data_available;
        plan->balance_invariant_ok = (calc == bal.data_total);
    }

    /* Compute subscriber-level reservation partition */
    {
        int sub_count = 0;
        int64_t sub_sum = 0;
        count_sum_active_reservations_for_imsi(session->imsi, &sub_count, &sub_sum);
        plan->subscriber_active_reservation_count = sub_count;
        plan->subscriber_active_reserved_sum = sub_sum;
        plan->non_target_active_reservation_count = sub_count - res_count;
        plan->non_target_active_reserved_sum = sub_sum - res_bytes;
        plan->reservation_sum_matches_balance = (sub_sum == bal.data_reserved);
        plan->reservation_partition_matches =
                (plan->non_target_active_reserved_sum == bal.data_reserved);
    }

    /* Decision matrix */
    if (!plan->balance_invariant_ok) {
        plan->decision = OCS_CLEANUP_BLOCKED;
        plan->blocked_reason = OCS_BLOCKED_BALANCE_INVARIANT_MISMATCH;
        goto check_apn;
    }

    if (res_count > 1) {
        /*
         * Multi-service sessions used to be blocked because the old execution
         * path could release only one row. The execution path now settles every
         * reservation of the session by its own _id before closing, so a
         * multi-service session is a normal SAFE candidate. The balance
         * invariant was already verified above; the per-session sum is not
         * required to equal data_reserved because other sessions may hold
         * reservations too.
         */
        plan->decision = OCS_CLEANUP_SAFE;
        plan->planned_released_bytes = res_bytes;
        goto check_apn;
    }

    if (res_count == 1 && !plan->reservation_sum_matches_balance) {
        /*
         * ORPHAN_RESERVATION_RECONCILE: exactly 1 active reservation
         * for this session, not reflected in balance.data_reserved.
         *
         * Partition validation:
         *   non_target_active_reserved_sum must equal balance.data_reserved
         * This proves that all OTHER active reservations are properly
         * recorded in balance, and only THIS session's reservation is orphaned.
         *
         * When balance.data_reserved == 0 and no other reservations exist,
         * the partition trivially matches (0 == 0).
         *
         * When balance.data_reserved > 0, other sessions must have their
         * reservations fully accounted for in balance.
         *
         * Close as metadata-only (no balance adjustment).
         */
        if (plan->balance_invariant_ok &&
            lc_config.allow_orphan_reconciliation &&
            plan->reservation_partition_matches) {
            plan->decision = OCS_CLEANUP_ORPHAN_RECONCILE;
            plan->close_reason = OCS_CLOSE_ORPHAN_RESERVATION_RECONCILE;
            plan->planned_released_bytes = 0;  /* NO balance credit */
            goto check_apn;
        }
        if (plan->balance_invariant_ok &&
            lc_config.allow_orphan_reconciliation &&
            !plan->reservation_partition_matches) {
            plan->decision = OCS_CLEANUP_BLOCKED;
            plan->blocked_reason =
                    OCS_BLOCKED_SUBSCRIBER_RESERVATION_PARTITION_MISMATCH;
            goto check_apn;
        }
        plan->decision = OCS_CLEANUP_BLOCKED;
        plan->blocked_reason = OCS_BLOCKED_ACTIVE_RESERVATION_NOT_IN_BALANCE;
        goto check_apn;
    }

    if (res_count == 0) {
        /* No active reservation for this session — SESSION_ONLY is safe.
         * Balance reserved from OTHER sessions/APNs is irrelevant. */
        plan->decision = OCS_CLEANUP_SESSION_ONLY;
        plan->planned_released_bytes = 0;
        goto check_apn;
    }

    /* res_count == 1, invariant ok, reservation matches balance */
    plan->decision = OCS_CLEANUP_SAFE;
    plan->planned_released_bytes = res_bytes;

check_apn:
    /*
     * APN policy gate: check if the session's APN is allowed for this decision.
     * This is done AFTER the decision is determined so we can select the
     * correct decision-specific allowlist (v2 policy).
     *
     * BLOCKED decisions from non-APN reasons are not re-blocked here.
     * Only SESSION_ONLY, SAFE, and ORPHAN decisions are checked.
     */
    if (plan->decision == OCS_CLEANUP_SESSION_ONLY ||
        plan->decision == OCS_CLEANUP_SAFE ||
        plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) {
        const char *policy_name = "legacy_cleanup_apn_allowlist";
        int policy_version = 1;
        bool apn_allowed = is_apn_allowed_for_decision(
                plan->normalized_apn, plan->decision,
                &policy_name, &policy_version);

        plan->cleanup_apn_allowed = apn_allowed;
        ogs_cpystrn(plan->cleanup_apn_policy_name, policy_name,
                sizeof(plan->cleanup_apn_policy_name));
        plan->cleanup_apn_policy_version = policy_version;

        if (!apn_allowed) {
            plan->blocked_reason = get_apn_denied_reason(plan->decision);
            plan->decision = OCS_CLEANUP_BLOCKED;
        }
    }
}

/*
 * Execute a cleanup plan with atomic claim, cleanup_token, and stage tracking.
 * If dry_run is true, only logs the plan without writing.
 * Returns true on success.
 */
static bool execute_cleanup_plan(const ocs_cleanup_plan_t *plan, bool dry_run,
        const char *trigger)
{
    char token[64];
    char pre_state[16] = "";
    int res_count = 0;
    int64_t res_bytes = 0;
    ocs_db_balance_t bal;
    int64_t return_amount = 0;
    bool success = false;

    if (!plan) return false;

    if (plan->decision == OCS_CLEANUP_ALREADY_CLOSED)
        return true;

    if (plan->decision == OCS_CLEANUP_BLOCKED) {
        if (should_log_blocked(plan->session_id)) {
            ogs_warn("[ocs] lifecycle BLOCKED: session=%s imsi=%s reason=%s",
                    plan->session_id, plan->imsi,
                    blocked_reason_str(plan->blocked_reason));
        }
        return true;
    }

    if (dry_run) {
        ogs_info("[ocs] lifecycle DRY-RUN: session=%s imsi=%s "
                 "decision=%s released_bytes=%ld reason=%s trigger=%s",
                plan->session_id, plan->imsi,
                decision_str(plan->decision),
                (long)plan->planned_released_bytes,
                close_reason_str(plan->close_reason),
                trigger ? trigger : "scan");
        return true;
    }

    /* Generate cleanup token */
    generate_cleanup_token(token, sizeof(token));

    /* Step 1: Atomic claim (active → closing) */
    if (ocs_db_claim_session_cleanup(plan->session_id, token,
            trigger ? trigger : "unknown",
            pre_state, sizeof(pre_state)) != OGS_OK) {
        ogs_warn("[ocs] lifecycle claim failed: session=%s pre_state=%s",
                plan->session_id, pre_state);
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_FAILED);
        return false;
    }

    /* Step 1b: Write frozen decision fields for recovery */
    ocs_db_write_claim_frozen_fields(plan->session_id, token,
            trigger ? trigger : "unknown",
            decision_str(plan->decision),
            plan->normalized_apn,
            plan->cleanup_apn_policy_name,
            plan->cleanup_apn_policy_version,
            plan->cleanup_apn_allowed,
            plan->active_reservation_count,
            plan->active_reservation_bytes,
            0 /* balance_version: not tracked in plan */);

    /* Step 2: Re-verify APN hasn't changed after claim */
    {
        /* Read current session APN from MongoDB to verify it hasn't changed */
        bson_t *query = BCON_NEW("session_id", BCON_UTF8(plan->session_id));
        bson_t *opts = BCON_NEW("projection", "{", "apn", BCON_INT32(1), "}");
        mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)ocs_db_get_session_coll(),
                query, opts, NULL);
        const bson_t *doc;
        char verify_apn[100] = "";
        if (mongoc_cursor_next(cursor, &doc)) {
            bson_iter_t iter;
            if (bson_iter_init_find(&iter, doc, "apn") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(verify_apn, bson_iter_utf8(&iter, NULL),
                        sizeof(verify_apn));
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);

        if (verify_apn[0]) {
            char normalized_verify[100] = "";
            if (!normalize_apn(verify_apn, normalized_verify, sizeof(normalized_verify)) ||
                strcmp(normalized_verify, plan->normalized_apn) != 0) {
                ogs_warn("[ocs] lifecycle: APN changed after claim: "
                         "was=%s now=%s session=%s — aborting",
                         plan->normalized_apn, normalized_verify, plan->session_id);
                ocs_db_update_cleanup_stage(plan->session_id, token, "RECOVERY_BLOCKED");
                return false;
            }
        }
    }

    /* Step 3: Re-verify reservation still exists */
    ocs_db_count_active_reservations_for_session(
            plan->session_id, &res_count, &res_bytes);

    if (plan->decision == OCS_CLEANUP_SAFE) {
        if (res_count == 0) {
            /* Reservation disappeared between plan and execute.
             * Downgrade to SESSION_ONLY — skip reservation release. */
            ogs_warn("[ocs] lifecycle: reservation disappeared for session=%s, "
                     "downgrading to SESSION_ONLY", plan->session_id);
        } else {
            /*
             * Settle every reservation of the session before closing it.
             * Releasing only the newest row stranded the quota of every
             * other service; the sweep addresses each row by its own _id.
             */
            int settled = 0;
            int sweep_failed = 0;

            if (ocs_db_settle_all_session_reservations(plan->imsi,
                        plan->session_id, &settled, &sweep_failed) != OGS_OK) {
                ogs_error("[ocs] lifecycle: settlement sweep failed: "
                          "imsi=%s session=%s settled=%d failed=%d",
                        plan->imsi, plan->session_id, settled, sweep_failed);
                ocs_db_update_cleanup_stage(plan->session_id, token,
                        "RECOVERY_BLOCKED");
                return false;
            }
            /*
             * A grant authorized concurrently with the cleanup would be
             * active again; closing it now would strand its quota. Refuse
             * the close and let a later scan retry.
             */
            {
                int still_active = 0;
                int64_t still_bytes = 0;

                ocs_db_count_active_reservations_for_session(
                        plan->session_id, &still_active, &still_bytes);
                if (still_active > 0) {
                    ogs_warn("[ocs] lifecycle: %d reservation(s) reappeared "
                             "during cleanup session=%s, deferring close",
                            still_active, plan->session_id);
                    ocs_db_update_cleanup_stage(plan->session_id, token,
                            "RECOVERY_BLOCKED");
                    return false;
                }
            }
            ocs_db_close_reservations_by_session(plan->session_id);
            ocs_db_update_cleanup_stage(plan->session_id, token,
                    "RESERVATION_CLOSED");

            if (ocs_db_find_balance_by_imsi(plan->imsi, &bal) == OGS_OK) {
                return_amount = res_bytes;
                (void)return_amount;
            }
            ocs_db_update_cleanup_stage(plan->session_id, token,
                    "BALANCE_UPDATED");

            ocs_metrics_inst_global_add(
                    OCS_METR_GLOB_CTR_LIFECYCLE_RELEASED_BYTES,
                    (int)res_bytes);
        }
    }

    if (plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) {
        /* Re-verify partition after claim to ensure no concurrent changes */
        bool partition_still_valid = true;
        {
            int sub_count = 0;
            int64_t sub_sum = 0;
            int64_t non_target_sum = 0;
            count_sum_active_reservations_for_imsi(
                    plan->imsi, &sub_count, &sub_sum);
            non_target_sum = sub_sum - res_bytes;

            /* Re-read balance */
            ocs_db_balance_t cur_bal;
            if (ocs_db_find_balance_by_imsi(plan->imsi, &cur_bal) == OGS_OK) {
                if (non_target_sum != cur_bal.data_reserved) {
                    ogs_warn("[ocs] lifecycle ORPHAN: partition changed after "
                             "claim: non_target_sum=%ld balance_reserved=%ld "
                             "session=%s — aborting",
                             (long)non_target_sum,
                             (long)cur_bal.data_reserved,
                             plan->session_id);
                    partition_still_valid = false;
                }
                if (res_bytes != plan->active_reservation_bytes) {
                    ogs_warn("[ocs] lifecycle ORPHAN: target reservation bytes "
                             "changed: was=%ld now=%ld session=%s — aborting",
                             (long)plan->active_reservation_bytes,
                             (long)res_bytes, plan->session_id);
                    partition_still_valid = false;
                }
            } else {
                ogs_warn("[ocs] lifecycle ORPHAN: balance read failed after "
                         "claim for session=%s — aborting", plan->session_id);
                partition_still_valid = false;
            }
        }

        if (res_count != 1 || !partition_still_valid) {
            /* Precondition changed: reservation disappeared, multiplied,
             * or partition changed due to concurrent activity */
            ogs_warn("[ocs] lifecycle ORPHAN: precondition changed res_count=%d "
                     "partition_valid=%d for session=%s — aborting",
                     res_count, partition_still_valid, plan->session_id);
            ocs_metrics_inst_global_inc(
                    OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE_FAILED);
            /* Still close the session since we already claimed it */
        } else {
            /* Get the reservation_id for the orphan reservation */
            ocs_db_reservation_t res_list[4];
            size_t res_total = 0;
            char orphan_reservation_id[128] = "";

            if (ocs_db_list_reservations(NULL, "active", NULL,
                    plan->session_id, NULL,
                    res_list, 1, &res_total) == OGS_OK && res_total > 0) {
                ogs_cpystrn(orphan_reservation_id,
                        res_list[0].apn, sizeof(orphan_reservation_id));
                /* Actually we need reservation_id, not apn.
                 * Use the session_id as reservation_id key since
                 * ocs_db_invalidate_orphan_reservation matches on
                 * session_id + imsi + state + reserved_octets */
            }

            /* Invalidate orphan reservation (metadata only, no balance change) */
            if (ocs_db_invalidate_orphan_reservation(
                    plan->session_id, plan->imsi,
                    res_bytes, token) != OGS_OK) {
                ogs_warn("[ocs] lifecycle ORPHAN: failed to invalidate "
                         "reservation for session=%s", plan->session_id);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE_FAILED);
            } else {
                ogs_info("[ocs] lifecycle ORPHAN: reservation invalidated "
                         "session=%s imsi=%s bytes=%ld",
                        plan->session_id, plan->imsi, (long)res_bytes);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE);
                ocs_metrics_inst_global_add(
                        OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RESERVED_BYTES,
                        (int)res_bytes);
            }
            ocs_db_update_cleanup_stage(plan->session_id, token,
                    "ORPHAN_RESERVATION_INVALIDATED");
            /* NO balance update — balance was never wrong */
            /* NO released_bytes metric — nothing was released to balance */
        }
    }

    /* Test-only window: between the final recount and the close. */
    ocs_db_test_point("before-session-close");

    /* Step 3: Close session (both SAFE and SESSION_ONLY) */
    ocs_db_close_session(plan->session_id, 0);
    ocs_db_update_cleanup_stage(plan->session_id, token, "SESSION_CLOSED");

    /* Step 4: Write lifecycle event */
    {
        bool session_updated = true;
        bool reservation_updated = false;
        bool balance_update_performed = false;
        bool usage_created = false;
        int64_t balance_adjustment = 0;

        if (plan->decision == OCS_CLEANUP_SAFE) {
            reservation_updated = true;
            balance_update_performed = (return_amount > 0);
        }
        if (plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) {
            reservation_updated = true;
        }

        ocs_db_write_lifecycle_event_v2(plan->imsi, plan->session_id, token,
                "session_lifecycle_close", trigger ? trigger : "periodic",
                decision_str(plan->decision),
                close_reason_str(plan->close_reason),
                plan->planned_released_bytes, "success", NULL,
                plan->apn,
                plan->cleanup_apn_allowed,
                plan->cleanup_apn_policy_name,
                plan->cleanup_apn_policy_version,
                session_updated,
                reservation_updated,
                balance_update_performed,
                usage_created,
                balance_adjustment,
                classification_str(plan->classification),
                plan->last_activity_at,
                plan->age_seconds);
    }
    ocs_db_update_cleanup_stage(plan->session_id, token, "EVENT_WRITTEN");

    /* Step 5: Verify balance invariant */
    if (ocs_db_find_balance_by_imsi(plan->imsi, &bal) == OGS_OK) {
        int64_t calc = bal.data_used + bal.data_reserved + bal.data_available;
        if (calc != bal.data_total) {
            ogs_error("[ocs] lifecycle INVARIANT VIOLATION after cleanup: "
                      "session=%s imsi=%s calc=%ld total=%ld",
                    plan->session_id, plan->imsi,
                    (long)calc, (long)bal.data_total);
        }
    }

    ogs_info("[ocs] lifecycle CLOSED: session=%s imsi=%s "
             "decision=%s released_bytes=%ld reason=%s trigger=%s token=%s",
            plan->session_id, plan->imsi,
            decision_str(plan->decision),
            (long)plan->planned_released_bytes,
            close_reason_str(plan->close_reason),
            trigger ? trigger : "periodic", token);

    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_TOTAL);
    success = true;

    return success;
}

/* Forward declaration */
static int compute_normalized_config_hash(void);

/*
 * Compute activation-relevant config hash.
 * Uses normalized hash for field-order independence.
 * Legacy and canonical representations of the same config
 * produce the same hash.
 */
static int compute_activation_config_hash(void)
{
    return compute_normalized_config_hash();
}

/*
 * Generate a simple activation ID from timestamp.
 * Format: "act-YYYYMMDDHHMMSS"
 */
static void generate_activation_id(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "act-%Y%m%d%H%M%S", &tm);
}

/*
 * Start a new activation window.
 * Called when automatic EXECUTE mode begins with a new config.
 */
static void activation_start(void)
{
    generate_activation_id(activation.activation_id,
            sizeof(activation.activation_id));
    activation.attempted = 0;
    activation.claimed = 0;
    activation.processed = 0;
    activation.failed = 0;
    activation.budget_exhausted = false;
    activation.active = true;
    activation.last_config_hash = compute_activation_config_hash();

    ogs_info("[ocs] activation started: id=%s max_attempts=%d mode=%s",
            activation.activation_id,
            lc_config.activation_max_cleanup_attempts,
            lc_config.activation_budget_mode == 0 ? "limited" : "unlimited");
}

/*
 * End the current activation window.
 * Called when automatic mode is disabled or config changes.
 */
static void activation_end(const char *reason)
{
    if (!activation.active) return;

    ogs_info("[ocs] activation ended: id=%s reason=%s "
             "attempted=%d claimed=%d processed=%d failed=%d",
            activation.activation_id,
            reason ? reason : "unknown",
            activation.attempted, activation.claimed,
            activation.processed, activation.failed);

    activation.active = false;
    activation.budget_exhausted = false;
}

/*
 * Ensure activation window is open for EXECUTE domain scans.
 * Returns true if activation allows proceeding.
 */
static bool activation_ensure_active(void)
{
    int current_hash = compute_activation_config_hash();

    /* If not active, start new activation */
    if (!activation.active) {
        activation_start();
        return true;
    }

    /* If config changed, reset activation */
    if (activation.last_config_hash != current_hash) {
        ogs_info("[ocs] activation config changed, resetting: "
                 "old_hash=0x%x new_hash=0x%x",
                activation.last_config_hash, current_hash);
        activation_end("CONFIG_CHANGED");
        activation_start();
        /* Clear EXECUTE confirmations on activation reset */
        clear_all_execute_confirmations();
        return true;
    }

    return true;
}

/*
 * Check if activation budget allows another cleanup attempt.
 */
bool ocs_session_lifecycle_activation_budget_allows(void)
{
    /* Unlimited mode always allows */
    if (lc_config.activation_budget_mode == 1)
        return true;

    /* Check budget */
    return activation.attempted < lc_config.activation_max_cleanup_attempts;
}

/*
 * Consume one activation budget slot (pre-claim).
 */
void ocs_session_lifecycle_activation_budget_consume(void)
{
    activation.attempted++;
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_ATTEMPTED);

    /* Check if budget is now exhausted */
    if (lc_config.activation_budget_mode == 0 &&
        activation.attempted >= lc_config.activation_max_cleanup_attempts) {
        activation.budget_exhausted = true;
    }
}

/*
 * Record activation budget claim result.
 */
void ocs_session_lifecycle_activation_budget_record(bool claimed)
{
    if (claimed) {
        activation.claimed++;
        activation.processed++;
        ocs_metrics_inst_global_inc(
                OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_PROCESSED);
    } else {
        activation.failed++;
        ocs_metrics_inst_global_inc(
                OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_FAILED);
    }
}

/*
 * Get current activation state as JSON string.
 * Caller must free with cJSON_free().
 */
char *ocs_session_lifecycle_get_activation_json(void)
{
    cJSON *act = cJSON_CreateObject();
    if (!act) return NULL;

    const char *mode_str = "limited";
    if (lc_config.activation_budget_mode == 1) mode_str = "unlimited";

    cJSON_AddStringToObject(act, "activation_budget_mode", mode_str);
    cJSON_AddNumberToObject(act, "max_cleanup_attempts",
            lc_config.activation_max_cleanup_attempts);

    if (activation.active) {
        cJSON_AddStringToObject(act, "activation_id", activation.activation_id);
        cJSON_AddNumberToObject(act, "activation_attempted", activation.attempted);
        cJSON_AddNumberToObject(act, "activation_claimed", activation.claimed);
        cJSON_AddNumberToObject(act, "activation_processed", activation.processed);
        cJSON_AddNumberToObject(act, "activation_failed", activation.failed);

        int remaining = 0;
        if (lc_config.activation_budget_mode == 0) {
            remaining = lc_config.activation_max_cleanup_attempts - activation.attempted;
            if (remaining < 0) remaining = 0;
        }
        cJSON_AddNumberToObject(act, "activation_remaining", remaining);
        cJSON_AddBoolToObject(act, "activation_budget_exhausted",
                activation.budget_exhausted);
    } else {
        cJSON_AddNullToObject(act, "activation_id");
        cJSON_AddNumberToObject(act, "activation_attempted", 0);
        cJSON_AddNumberToObject(act, "activation_claimed", 0);
        cJSON_AddNumberToObject(act, "activation_processed", 0);
        cJSON_AddNumberToObject(act, "activation_failed", 0);
        cJSON_AddNumberToObject(act, "activation_remaining",
                lc_config.activation_budget_mode == 0 ?
                lc_config.activation_max_cleanup_attempts : -1);
        cJSON_AddBoolToObject(act, "activation_budget_exhausted", false);
    }

    char *json = cJSON_PrintUnformatted(act);
    cJSON_Delete(act);
    return json;
}

/*
 * Main scan function: iterate all active Gy sessions, build plans,
 * log results, and optionally execute.
 *
 * domain controls confirmation behavior:
 *   NONE (startup):  no confirmation tracking, no execution
 *   OBSERVE (dry-run periodic): tracks confirmation, no execution
 *   EXECUTE (write periodic): tracks confirmation, executes when confirmed
 */
bool ocs_session_lifecycle_scan(bool dry_run,
        ocs_lifecycle_confirmation_domain_t domain)
{
    ocs_db_session_t sessions[MAX_SCAN_SESSIONS];
    ocs_cleanup_plan_t plans[MAX_SCAN_SESSIONS];
    size_t plan_count = 0;
    size_t total_count = 0;
    size_t i;
    int safe_count = 0, session_only_count = 0;
    int blocked_count = 0, already_closed_count = 0;
    int fresh_count = 0, suspect_count = 0;
    int stale_count = 0, very_stale_count = 0;
    int pending_count = 0, confirmed_count = 0;
    int orphan_reconcile_count = 0;
    int64_t planned_release = 0;
    int required = lc_config.consecutive_stale_scans_required;

    /* Execution budget: hard limit on Claim/Write per scan */
    int max_per_scan = lc_config.max_cleanup_per_scan;
    int cleanup_attempted = 0;
    int cleanup_claimed = 0;
    int cleanup_processed = 0;
    int cleanup_failed = 0;
    int cleanup_deferred = 0;

    get_iso8601(lc_summary.last_scan_at, sizeof(lc_summary.last_scan_at));

    ogs_info("[ocs] lifecycle scan started: dry_run=%s domain=%s "
             "consecutive_required=%d tracked_sessions=%d",
            dry_run ? "true" : "false",
            domain_str(domain),
            required, confirmation_count);

    /* Ensure activation window is open for EXECUTE domain */
    if (domain == OCS_LIFECYCLE_CONFIRMATION_EXECUTE) {
        activation_ensure_active();
    }

    /* List all active sessions (Gy: no interface_type or "gy") */
    if (ocs_db_list_sessions(NULL, "active", NULL, NULL,
            sessions, MAX_SCAN_SESSIONS, &total_count) != OGS_OK) {
        ogs_error("[ocs] lifecycle scan: failed to list active sessions");
        return false;
    }

    ogs_info("[ocs] lifecycle scan: found %zu active sessions", total_count);

    /*
     * Pass 1: Build all cleanup plans, classify, advance confirmations.
     * Sorting is deferred to ensure deterministic ordering before
     * max_per_scan and activation budget are applied.
     */
    for (i = 0; i < total_count && plan_count < MAX_SCAN_SESSIONS; i++) {
        ocs_cleanup_plan_t *plan = &plans[plan_count];
        build_cleanup_plan(&sessions[i], plan);
        plan->confirmation_domain = domain;

        switch (plan->classification) {
        case OCS_LIFECYCLE_FRESH:       fresh_count++; break;
        case OCS_LIFECYCLE_SUSPECT:     suspect_count++; break;
        case OCS_LIFECYCLE_STALE:       stale_count++; break;
        case OCS_LIFECYCLE_VERY_STALE:  very_stale_count++; break;
        }

        /*
         * Clear confirmation entries for non-candidate states.
         * FRESH/SUSPECT: session recovered, clear old entries.
         * BLOCKED: not eligible, clear old entries.
         */
        if (plan->classification == OCS_LIFECYCLE_FRESH ||
            plan->classification == OCS_LIFECYCLE_SUSPECT) {
            clear_session_confirmations(plan->session_id,
                    classification_str(plan->classification));
            plan->consecutive_stale_count = 0;
        }
        if (plan->decision == OCS_CLEANUP_BLOCKED) {
            clear_session_confirmations(plan->session_id, "BLOCKED");
        }

        /*
         * Policy gate: check if the decision's policy is enabled.
         * If the policy is disabled, downgrade to BLOCKED and
         * clear confirmation entries.
         * POLICY_DISABLED applies regardless of domain.
         */
        if ((plan->decision == OCS_CLEANUP_SESSION_ONLY ||
             plan->decision == OCS_CLEANUP_SAFE ||
             plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) &&
            domain != OCS_LIFECYCLE_CONFIRMATION_NONE) {
            bool pol_enabled = false, pol_automatic = false;
            get_decision_policy_flags(plan->decision,
                    &pol_enabled, &pol_automatic);
            if (!pol_enabled) {
                plan->decision = OCS_CLEANUP_BLOCKED;
                plan->blocked_reason = OCS_BLOCKED_POLICY_DISABLED;
                clear_session_confirmations(plan->session_id,
                        "POLICY_DISABLED");
            }
            /*
             * POLICY_AUTOMATIC_DISABLED: only for EXECUTE domain.
             * OBSERVE domain can still track confirmation even if
             * automatic=false (dry-run doesn't need automatic).
             */
            if (domain == OCS_LIFECYCLE_CONFIRMATION_EXECUTE &&
                pol_enabled && !pol_automatic) {
                plan->decision = OCS_CLEANUP_BLOCKED;
                plan->blocked_reason = OCS_BLOCKED_POLICY_AUTOMATIC_DISABLED;
                clear_session_confirmations(plan->session_id,
                        "POLICY_AUTOMATIC_DISABLED");
            }
        }

        /*
         * Compute decision-specific SHA-256 fingerprint for non-startup scans.
         * Startup scans (domain=NONE) don't track confirmation.
         */
        if (domain != OCS_LIFECYCLE_CONFIRMATION_NONE &&
            (plan->classification == OCS_LIFECYCLE_STALE ||
             plan->classification == OCS_LIFECYCLE_VERY_STALE) &&
            plan->decision != OCS_CLEANUP_BLOCKED &&
            plan->decision != OCS_CLEANUP_ALREADY_CLOSED) {
            compute_fingerprint_sha256(plan, domain,
                    plan->fingerprint_sha256);
        } else if (domain == OCS_LIFECYCLE_CONFIRMATION_NONE) {
            memset(plan->fingerprint_sha256, 0, OGS_SHA256_DIGEST_SIZE);
        }

        /*
         * Advance confirmation for eligible candidates.
         * Only for non-startup scans with STALE/VERY_STALE classification.
         */
        if (domain != OCS_LIFECYCLE_CONFIRMATION_NONE &&
            (plan->classification == OCS_LIFECYCLE_STALE ||
             plan->classification == OCS_LIFECYCLE_VERY_STALE) &&
            plan->decision != OCS_CLEANUP_BLOCKED &&
            plan->decision != OCS_CLEANUP_ALREADY_CLOSED) {
            plan->consecutive_stale_count = advance_confirmation(
                    plan->session_id, domain, plan->fingerprint_sha256,
                    required);
        }

        /* Log each candidate */
        ogs_info("[ocs] lifecycle candidate: session=%s imsi=%s apn=%s "
                 "class=%s age=%lds lifetime=%lds consecutive=%d domain=%s",
                plan->session_id, plan->imsi, plan->apn,
                classification_str(plan->classification),
                (long)plan->age_seconds, (long)plan->lifetime_seconds,
                plan->consecutive_stale_count,
                domain_str(domain));

        /* Log the plan decision */
        if (plan->decision == OCS_CLEANUP_BLOCKED) {
            if (should_log_blocked(plan->session_id)) {
                ogs_warn("[ocs] lifecycle plan: session=%s decision=BLOCKED "
                         "reason=%s",
                        plan->session_id,
                        blocked_reason_str(plan->blocked_reason));
            }
            blocked_count++;
            ocs_metrics_inst_global_inc(
                    OCS_METR_GLOB_CTR_LIFECYCLE_BLOCKED);
        } else if (plan->decision == OCS_CLEANUP_ALREADY_CLOSED) {
            already_closed_count++;
        } else if (plan->classification == OCS_LIFECYCLE_STALE ||
                   plan->classification == OCS_LIFECYCLE_VERY_STALE) {

            /*
             * Apply consecutive stale threshold.
             * Only for non-startup scans (domain != NONE).
             * If consecutive count < required, downgrade to PENDING_CONFIRMATION.
             */
            if (domain != OCS_LIFECYCLE_CONFIRMATION_NONE &&
                (plan->decision == OCS_CLEANUP_SAFE ||
                 plan->decision == OCS_CLEANUP_SESSION_ONLY ||
                 plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE)) {
                if (plan->consecutive_stale_count < required) {
                    plan->decision = OCS_CLEANUP_PENDING_CONFIRMATION;
                    pending_count++;
                    ogs_info("[ocs] lifecycle plan: session=%s "
                             "decision=PENDING_CONFIRMATION "
                             "consecutive=%d required=%d domain=%s",
                            plan->session_id,
                            plan->consecutive_stale_count, required,
                            domain_str(domain));
                } else {
                    confirmed_count++;
                    if (plan->decision == OCS_CLEANUP_SAFE) {
                        safe_count++;
                        planned_release += plan->planned_released_bytes;
                        ocs_metrics_inst_global_inc(
                                OCS_METR_GLOB_CTR_LIFECYCLE_SAFE);
                    } else if (plan->decision == OCS_CLEANUP_SESSION_ONLY) {
                        session_only_count++;
                        ocs_metrics_inst_global_inc(
                                OCS_METR_GLOB_CTR_LIFECYCLE_SESSION_ONLY);
                    } else if (plan->decision == OCS_CLEANUP_ORPHAN_RECONCILE) {
                        orphan_reconcile_count++;
                        ocs_metrics_inst_global_inc(
                                OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE);
                    }
                }
            }

            ogs_info("[ocs] lifecycle plan: session=%s decision=%s "
                     "released_bytes=%ld reservation_count=%d "
                     "consecutive=%d domain=%s",
                    plan->session_id, decision_str(plan->decision),
                    (long)plan->planned_released_bytes,
                    plan->active_reservation_count,
                    plan->consecutive_stale_count,
                    domain_str(domain));
        }

        plan_count++;
    }

    /*
     * Sort candidates deterministically BEFORE execution.
     *   Primary:   classification severity (VERY_STALE before STALE)
     *   Secondary: last_activity_at ASC (oldest first)
     *   Tertiary:  Session-Id ASC (deterministic tie-breaker)
     */
    qsort(plans, plan_count, sizeof(ocs_cleanup_plan_t), candidate_compare);

    /*
     * Pass 2: Execute cleanup in sorted order.
     * max_per_scan and activation budget are applied here,
     * after sorting — so the most urgent candidates are processed first.
     */
    for (i = 0; i < plan_count; i++) {
        ocs_cleanup_plan_t *plan = &plans[i];

        /* Skip non-candidates */
        if (plan->classification != OCS_LIFECYCLE_STALE &&
            plan->classification != OCS_LIFECYCLE_VERY_STALE)
            continue;
        if (plan->decision == OCS_CLEANUP_BLOCKED ||
            plan->decision == OCS_CLEANUP_ALREADY_CLOSED)
            continue;

        /*
         * IMSI scope gate for EXECUTE domain.
         * Clears confirmation entries if IMSI not allowed.
         */
        if (domain == OCS_LIFECYCLE_CONFIRMATION_EXECUTE &&
            !automatic_scope_allows(plan->imsi)) {
            ogs_info("[ocs] periodic scan: session=%s imsi=%s "
                     "reason=AUTOMATIC_IMSI_NOT_ALLOWED domain=%s",
                    plan->session_id, plan->imsi, domain_str(domain));
            clear_session_confirmations(plan->session_id,
                    "AUTOMATIC_IMSI_NOT_ALLOWED");
            continue;
        }

        /*
         * Execute only if:
         *   - domain is EXECUTE (not OBSERVE or NONE)
         *   - decision is confirmed (not PENDING_CONFIRMATION)
         *   - dry_run is false
         *   - execution budget allows (max_per_scan)
         *   - activation budget allows (max_per_activation)
         */
        if (domain == OCS_LIFECYCLE_CONFIRMATION_EXECUTE &&
            plan->decision != OCS_CLEANUP_PENDING_CONFIRMATION &&
            !dry_run) {
            /* Check activation budget first */
            if (!ocs_session_lifecycle_activation_budget_allows()) {
                char fp_short[17];
                format_fp_short(plan->fingerprint_sha256,
                        fp_short, sizeof(fp_short));
                ogs_info("[ocs] DEFERRED_ACTIVATION_BUDGET_EXHAUSTED "
                         "session=%s imsi=%s decision=%s "
                         "fingerprint=%s domain=%s "
                         "activation_id=%s activation_attempted=%d",
                        plan->session_id, plan->imsi,
                        decision_str(plan->decision),
                        fp_short, domain_str(domain),
                        activation.activation_id,
                        activation.attempted);
                cleanup_deferred++;
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_BUDGET_EXHAUSTED);
            } else if (cleanup_attempted < max_per_scan) {
                /* Pre-claim budget: even if claim fails,
                 * this slot is consumed for this scan */
                cleanup_attempted++;
                ocs_session_lifecycle_activation_budget_consume();
                bool claimed = execute_cleanup_plan(
                        plan, false, "periodic");
                if (claimed) {
                    cleanup_claimed++;
                    cleanup_processed++;
                } else {
                    cleanup_failed++;
                }
                ocs_session_lifecycle_activation_budget_record(claimed);
            } else {
                /* Scan budget exhausted: defer this confirmed candidate */
                char fp_short[17];
                format_fp_short(plan->fingerprint_sha256,
                        fp_short, sizeof(fp_short));
                ogs_info("[ocs] DEFERRED_MAX_PER_SCAN "
                         "session=%s imsi=%s decision=%s "
                         "fingerprint=%s domain=%s",
                        plan->session_id, plan->imsi,
                        decision_str(plan->decision),
                        fp_short, domain_str(domain));
                cleanup_deferred++;
            }
        } else if (domain == OCS_LIFECYCLE_CONFIRMATION_OBSERVE &&
                   plan->decision != OCS_CLEANUP_PENDING_CONFIRMATION) {
            ogs_info("[ocs] DRY_RUN_CONFIRMED: session=%s decision=%s "
                     "consecutive=%d domain=%s",
                    plan->session_id, decision_str(plan->decision),
                    plan->consecutive_stale_count,
                    domain_str(domain));
        }
    }

    /*
     * Cleanup confirmation map: remove entries for sessions
     * that no longer exist in the active session list.
     */
    {
        int j;
        for (j = confirmation_count - 1; j >= 0; j--) {
            bool found = false;
            size_t k;
            for (k = 0; k < total_count; k++) {
                if (strcmp(confirmation_map[j].session_id,
                           sessions[k].session_id) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                clear_session_confirmations(
                        confirmation_map[j].session_id,
                        "SESSION_NOT_ACTIVE");
            }
        }
    }

    /* Update summary */
    lc_summary.scanned = (int)total_count;
    lc_summary.fresh = fresh_count;
    lc_summary.suspect = suspect_count;
    lc_summary.stale = stale_count;
    lc_summary.very_stale = very_stale_count;
    lc_summary.safe = safe_count;
    lc_summary.session_only = session_only_count;
    lc_summary.blocked = blocked_count;
    lc_summary.already_closed = already_closed_count;
    lc_summary.pending_confirmation = pending_count;
    lc_summary.confirmed_candidates = confirmed_count;
    lc_summary.orphan_reconcile = orphan_reconcile_count;
    lc_summary.planned_release_bytes = planned_release;
    lc_summary.dry_run = dry_run;
    lc_summary.cleanup_attempted = cleanup_attempted;
    lc_summary.cleanup_claimed = cleanup_claimed;
    lc_summary.cleanup_processed = cleanup_processed;
    lc_summary.cleanup_failed = cleanup_failed;
    lc_summary.cleanup_deferred = cleanup_deferred;

    /* Update activation budget summary */
    lc_summary.activation_budget_mode = lc_config.activation_budget_mode;
    lc_summary.activation_max_cleanup_attempts =
            lc_config.activation_max_cleanup_attempts;
    lc_summary.activation_attempted = activation.attempted;
    lc_summary.activation_claimed = activation.claimed;
    lc_summary.activation_processed = activation.processed;
    lc_summary.activation_failed = activation.failed;
    lc_summary.activation_budget_exhausted = activation.budget_exhausted;
    if (activation.active) {
        ogs_cpystrn(lc_summary.activation_id, activation.activation_id,
                sizeof(lc_summary.activation_id));
        if (lc_config.activation_budget_mode == 0) {
            int rem = lc_config.activation_max_cleanup_attempts - activation.attempted;
            lc_summary.activation_remaining = rem > 0 ? rem : 0;
        } else {
            lc_summary.activation_remaining = -1; /* unlimited */
        }
    } else {
        lc_summary.activation_id[0] = '\0';
        lc_summary.activation_remaining = 0;
    }

    /* Update gauges */
    ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_LIFECYCLE_CANDIDATES,
            stale_count + very_stale_count);
    ocs_metrics_inst_global_set(
            OCS_METR_GLOB_GAUGE_LIFECYCLE_PENDING_CONFIRMATION,
            pending_count);
    ocs_metrics_inst_global_set(
            OCS_METR_GLOB_GAUGE_LIFECYCLE_CONFIRMED_CANDIDATES,
            confirmed_count);

    ogs_info("[ocs] lifecycle scan complete: scanned=%d "
             "fresh=%d suspect=%d stale=%d very_stale=%d "
             "safe=%d session_only=%d orphan=%d blocked=%d already_closed=%d "
             "pending=%d confirmed=%d tracked=%d "
             "planned_release_bytes=%ld "
             "attempted=%d claimed=%d processed=%d failed=%d deferred=%d "
             "max_per_scan=%d "
             "activation_id=%s activation_attempted=%d activation_remaining=%d "
             "activation_budget_exhausted=%s",
            (int)total_count,
            fresh_count, suspect_count, stale_count, very_stale_count,
            safe_count, session_only_count, orphan_reconcile_count,
            blocked_count, already_closed_count,
            pending_count, confirmed_count, confirmation_count,
            (long)planned_release,
            cleanup_attempted, cleanup_claimed, cleanup_processed,
            cleanup_failed, cleanup_deferred, max_per_scan,
            activation.activation_id,
            activation.attempted,
            lc_summary.activation_remaining,
            activation.budget_exhausted ? "true" : "false");

    return true;
}

const ocs_lifecycle_summary_t *ocs_session_lifecycle_get_summary(void)
{
    return &lc_summary;
}

const ocs_lifecycle_config_t *ocs_session_lifecycle_get_config(void)
{
    return &lc_config;
}

/*
 * Recover interrupted cleanups: find sessions in "closing" state
 * with cleanup_updated_at exceeding closing_recovery_timeout.
 * Resume from the last cleanup_stage.
 */
static void recover_closing_sessions(void)
{
    ocs_db_session_t sessions[64];
    size_t count = 0;
    size_t i;
    time_t now;

    if (ocs_db_find_closing_sessions(sessions, 64, &count) != OGS_OK)
        return;

    if (count == 0) return;

    time(&now);

    ogs_info("[ocs] lifecycle recovery: found %zu closing sessions", count);

    for (i = 0; i < count; i++) {
        ocs_db_session_t *s = &sessions[i];
        char cleanup_stage[32] = "";
        char cleanup_token[64] = "";
        char recovery_trigger[32] = "";
        time_t updated_at;

        /* Read cleanup_stage, cleanup_token, and cleanup_trigger from session */
        updated_at = parse_iso8601(s->last_update_at);
        if (updated_at == 0) continue;

        if (difftime(now, updated_at) < lc_config.closing_recovery_timeout)
            continue;

        /* This session needs recovery */
        ogs_warn("[ocs] lifecycle recovery: session=%s imsi=%s "
                 "stale closing, attempting resume",
                s->session_id, s->imsi);

        /* Read the full session to get cleanup_token, cleanup_stage, cleanup_trigger */
        {
            ocs_context_t *ctx = ocs_self();
            bson_t *query = BCON_NEW("session_id", BCON_UTF8(s->session_id));
            bson_t *opts = BCON_NEW("limit", BCON_INT64(1));
            mongoc_cursor_t *cursor;
            const bson_t *doc = NULL;
            bson_iter_t iter;

            ogs_thread_mutex_lock(&ctx->db_lock);
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)ocs_db_get_session_coll(),
                    query, opts, NULL);
            if (mongoc_cursor_next(cursor, &doc)) {
                if (bson_iter_init_find(&iter, doc, "cleanup_token") &&
                    BSON_ITER_HOLDS_UTF8(&iter))
                    ogs_cpystrn(cleanup_token, bson_iter_utf8(&iter, NULL),
                            sizeof(cleanup_token));
                if (bson_iter_init_find(&iter, doc, "cleanup_stage") &&
                    BSON_ITER_HOLDS_UTF8(&iter))
                    ogs_cpystrn(cleanup_stage, bson_iter_utf8(&iter, NULL),
                            sizeof(cleanup_stage));
                if (bson_iter_init_find(&iter, doc, "cleanup_trigger") &&
                    BSON_ITER_HOLDS_UTF8(&iter))
                    ogs_cpystrn(recovery_trigger, bson_iter_utf8(&iter, NULL),
                            sizeof(recovery_trigger));
            }
            mongoc_cursor_destroy(cursor);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(query);
            bson_destroy(opts);
        }

        if (!cleanup_token[0]) {
            ogs_error("[ocs] lifecycle recovery: session=%s has no cleanup_token, "
                      "setting RECOVERY_BLOCKED", s->session_id);
            ocs_db_update_cleanup_stage(s->session_id, "",
                    "RECOVERY_BLOCKED");
            continue;
        }

        /* Re-verify APN is still allowed for recovery.
         * For claimed sessions (v2 policy), use the frozen policy evidence.
         * For legacy sessions, use current config. */
        {
            char normalized[100] = "";
            bool apn_allowed = false;
            int frozen_policy_version = 0;

            if (normalize_apn(s->apn, normalized, sizeof(normalized))) {
                /* Check if this is a v2 claimed session with frozen policy */
                {
                    ocs_context_t *ctx = ocs_self();
                    bson_t *query = BCON_NEW("session_id", BCON_UTF8(s->session_id));
                    bson_t *opts = BCON_NEW("limit", BCON_INT64(1));
                    mongoc_cursor_t *cursor;
                    const bson_t *doc = NULL;
                    bson_iter_t iter;

                    ogs_thread_mutex_lock(&ctx->db_lock);
                    cursor = mongoc_collection_find_with_opts(
                            (mongoc_collection_t *)ocs_db_get_session_coll(),
                            query, opts, NULL);
                    if (mongoc_cursor_next(cursor, &doc)) {
                        if (bson_iter_init_find(&iter, doc, "cleanup_apn_policy_version") &&
                            BSON_ITER_HOLDS_INT32(&iter))
                            frozen_policy_version = bson_iter_int32(&iter);
                        if (bson_iter_init_find(&iter, doc, "cleanup_apn_allowed") &&
                            BSON_ITER_HOLDS_BOOL(&iter))
                            apn_allowed = bson_iter_bool(&iter);
                    }
                    mongoc_cursor_destroy(cursor);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    bson_destroy(query);
                    bson_destroy(opts);
                }

                /* For v2 policy, use frozen evidence; for v1, re-check current config */
                if (frozen_policy_version >= 2) {
                    /* Use frozen policy evidence from claim */
                    ogs_info("[ocs] lifecycle recovery: using frozen policy v%d "
                             "for session=%s apn_allowed=%d",
                            frozen_policy_version, s->session_id, apn_allowed);
                } else {
                    /* Legacy: re-check against current config */
                    apn_allowed = is_apn_cleanup_allowed(normalized);
                }
            }

            if (!apn_allowed && normalized[0]) {
                ogs_warn("[ocs] lifecycle recovery: APN not allowed: "
                         "session=%s apn=%s normalized=%s — RECOVERY_BLOCKED",
                         s->session_id, s->apn, normalized);
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "RECOVERY_BLOCKED");
                continue;
            }
        }

        /* Read frozen decision fields for recovery */
        {
            char frozen_decision[32] = "";
            char current_state[16] = "";
            int session_already_closed;
            bool event_already_written = false;

            {
                ocs_context_t *ctx = ocs_self();
                bson_t *query = BCON_NEW("session_id", BCON_UTF8(s->session_id));
                bson_t *opts = BCON_NEW("limit", BCON_INT64(1));
                mongoc_cursor_t *cursor;
                const bson_t *doc = NULL;
                bson_iter_t iter;

                ogs_thread_mutex_lock(&ctx->db_lock);
                cursor = mongoc_collection_find_with_opts(
                        (mongoc_collection_t *)ocs_db_get_session_coll(),
                        query, opts, NULL);
                if (mongoc_cursor_next(cursor, &doc)) {
                    if (bson_iter_init_find(&iter, doc, "cleanup_decision") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(frozen_decision, bson_iter_utf8(&iter, NULL),
                                sizeof(frozen_decision));
                }
                mongoc_cursor_destroy(cursor);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                bson_destroy(query);
                bson_destroy(opts);
            }

            /* Use frozen decision if available, fallback to SAFE */
            const char *recovery_decision = frozen_decision[0] ? frozen_decision : "SAFE";

            ocs_db_get_session_state(s->session_id,
                    current_state, sizeof(current_state));
            session_already_closed =
                    (strcmp(current_state, "closed") == 0) ? 1 : 0;

            /* Check if event already exists (idempotency) */
            {
                ocs_context_t *ctx = ocs_self();
                bson_t *query = BCON_NEW(
                        "session_id", BCON_UTF8(s->session_id),
                        "cleanup_token", BCON_UTF8(cleanup_token),
                        "event_type", BCON_UTF8("session_lifecycle_close"));
                mongoc_cursor_t *cursor;
                const bson_t *doc = NULL;

                ogs_thread_mutex_lock(&ctx->db_lock);
                cursor = mongoc_collection_find_with_opts(
                        (mongoc_collection_t *)ocs_db_get_event_coll(),
                        query, NULL, NULL);
                if (mongoc_cursor_next(cursor, &doc))
                    event_already_written = true;
                mongoc_cursor_destroy(cursor);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                bson_destroy(query);
            }

            /* Decision re-validation for CLAIMED stage:
             * Re-check current reservation conditions against frozen decision.
             * Only for sessions still in "closing" state (not already closed). */
            if (strcmp(cleanup_stage, "CLAIMED") == 0 && !session_already_closed) {
                int cur_res_count = 0;
                int64_t cur_res_bytes = 0;

                ocs_db_count_active_reservations_for_session(
                        s->session_id, &cur_res_count, &cur_res_bytes);

                if (strcmp(recovery_decision, "SESSION_ONLY") == 0 &&
                    cur_res_count > 0) {
                    /* Frozen SESSION_ONLY but reservation appeared */
                    ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                             "session=%s frozen_decision=SESSION_ONLY "
                             "current_reservations=%d "
                             "reason=CLEANUP_DECISION_CHANGED",
                            s->session_id, cur_res_count);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RECOVERY_BLOCKED");
                    continue;
                }
                if (strcmp(recovery_decision, "SAFE") == 0 &&
                    cur_res_count == 0) {
                    /* Frozen SAFE but reservation disappeared — decision changed */
                    ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                             "session=%s frozen_decision=SAFE "
                             "current_reservations=%d "
                             "reason=CLEANUP_DECISION_CHANGED",
                            s->session_id, cur_res_count);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RECOVERY_BLOCKED");
                    continue;
                }
                if (strcmp(recovery_decision, "ORPHAN_RESERVATION_RECONCILE") == 0) {
                    /* Re-check orphan condition: non-target sum must == balance reserved */
                    int64_t total_res = ocs_db_sum_active_reservations_for_imsi(
                            s->imsi);
                    int64_t non_target = total_res - cur_res_bytes;
                    ocs_db_balance_t bal;
                    if (ocs_db_find_balance_by_imsi(s->imsi, &bal) == OGS_OK &&
                        non_target != bal.data_reserved) {
                        ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                 "session=%s frozen_decision=ORPHAN "
                                 "non_target=%ld balance_reserved=%ld "
                                 "reason=CLEANUP_DECISION_CHANGED",
                                s->session_id, (long)non_target,
                                (long)bal.data_reserved);
                        ocs_db_update_cleanup_stage(s->session_id,
                                cleanup_token, "RECOVERY_BLOCKED");
                        continue;
                    }
                }
            }

            /* Resume based on cleanup_stage */
            if (strcmp(cleanup_stage, "CLAIMED") == 0) {
                /* Reservation not yet released */
                int res_count = 0;
                int64_t res_bytes = 0;

                ocs_db_count_active_reservations_for_session(
                        s->session_id, &res_count, &res_bytes);

                if (session_already_closed && res_count > 0) {
                    ogs_error("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                              "session=%s state=closed stage=CLAIMED "
                              "active_reservations=%d "
                              "reason=SESSION_CLOSED_BEFORE_RESERVATION_RELEASE",
                            s->session_id, res_count);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RECOVERY_BLOCKED");
                    ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                            cleanup_token,
                            "session_lifecycle_cleanup_failed",
                            recovery_trigger[0] ? recovery_trigger : "recovery",
                            "BLOCKED", "INACTIVITY_TIMEOUT",
                            0, "failed",
                            "SESSION_CLOSED_BEFORE_RESERVATION_RELEASE");
                } else if (strcmp(recovery_decision, "ORPHAN_RESERVATION_RECONCILE") == 0) {
                    /* ORPHAN path: precondition → invalidate → postcondition */
                    /* Precondition: target reservation must exist */
                    if (res_count == 0) {
                        ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                 "session=%s decision=ORPHAN "
                                 "reason=TARGET_RESERVATION_MISSING",
                                s->session_id);
                        ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                                "RECOVERY_BLOCKED");
                        continue;
                    }
                    /* Precondition: non-target sum == balance.data_reserved */
                    {
                        int64_t total_res = ocs_db_sum_active_reservations_for_imsi(
                                s->imsi);
                        int64_t non_target = total_res - res_bytes;
                        ocs_db_balance_t bal;
                        if (ocs_db_find_balance_by_imsi(s->imsi, &bal) == OGS_OK &&
                            non_target != bal.data_reserved) {
                            ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                     "session=%s decision=ORPHAN "
                                     "non_target=%ld balance_reserved=%ld "
                                     "reason=ORPHAN_PRECONDITION_MISMATCH",
                                    s->session_id, (long)non_target,
                                    (long)bal.data_reserved);
                            ocs_db_update_cleanup_stage(s->session_id,
                                    cleanup_token, "RECOVERY_BLOCKED");
                            continue;
                        }
                    }
                    /* Invalidate target reservation (mark as orphaned) */
                    ocs_db_invalidate_reservation_by_session(
                            s->session_id, cleanup_token);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "ORPHAN_RESERVATION_INVALIDATED");

                    /* Postcondition: verify reservation was invalidated */
                    {
                        int post_res_count = 0;
                        int64_t post_res_bytes = 0;
                        ocs_db_count_active_reservations_for_session(
                                s->session_id, &post_res_count, &post_res_bytes);

                        if (post_res_count > 0) {
                            ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                     "session=%s decision=ORPHAN "
                                     "active_reservations=%d "
                                     "reason=ORPHAN_POSTCONDITION_MISMATCH",
                                    s->session_id, post_res_count);
                            ocs_db_update_cleanup_stage(s->session_id,
                                    cleanup_token, "RECOVERY_BLOCKED");
                            continue;
                        }
                    }
                    /* Postcondition: balance must be unchanged */
                    {
                        ocs_db_balance_t bal;
                        if (ocs_db_find_balance_by_imsi(s->imsi, &bal) == OGS_OK) {
                            int64_t total_res = ocs_db_sum_active_reservations_for_imsi(
                                    s->imsi);
                            if (total_res != bal.data_reserved) {
                                ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                         "session=%s decision=ORPHAN "
                                         "total_res=%ld balance_reserved=%ld "
                                         "reason=ORPHAN_POSTCONDITION_MISMATCH",
                                        s->session_id, (long)total_res,
                                        (long)bal.data_reserved);
                                ocs_db_update_cleanup_stage(s->session_id,
                                        cleanup_token, "RECOVERY_BLOCKED");
                                continue;
                            }
                        }
                    }
                    /* Postcondition passed: close session and write event */
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "SESSION_CLOSED");
                    if (!session_already_closed) {
                        ocs_db_close_session(s->session_id, 0);
                    }
                    if (!event_already_written) {
                        ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                                cleanup_token,
                                "session_lifecycle_close",
                                recovery_trigger[0] ? recovery_trigger : "recovery",
                                recovery_decision, "INACTIVITY_TIMEOUT",
                                0, "success", NULL);
                    }
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "EVENT_WRITTEN");
                    ocs_metrics_inst_global_inc(
                            OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                    ogs_info("[ocs] lifecycle recovery: session=%s "
                             "ORPHAN recovery completed",
                            s->session_id);
                } else {
                    /* SESSION_ONLY / SAFE path */
                    if (res_count > 0 &&
                        strcmp(recovery_decision, "SESSION_ONLY") != 0) {
                        int settled = 0;
                        int sweep_failed = 0;

                        if (ocs_db_settle_all_session_reservations(s->imsi,
                                    s->session_id, &settled,
                                    &sweep_failed) != OGS_OK) {
                            ogs_error("[ocs] lifecycle recovery: settlement "
                                      "sweep failed session=%s settled=%d "
                                      "failed=%d", s->session_id, settled,
                                    sweep_failed);
                            ocs_db_update_cleanup_stage(s->session_id,
                                    cleanup_token, "RECOVERY_BLOCKED");
                            continue;
                        }
                        {
                            int still_active = 0;
                            int64_t still_bytes = 0;

                            ocs_db_count_active_reservations_for_session(
                                    s->session_id, &still_active,
                                    &still_bytes);
                            if (still_active > 0) {
                                ogs_warn("[ocs] lifecycle recovery: %d "
                                         "reservation(s) reappeared "
                                         "session=%s, deferring close",
                                        still_active, s->session_id);
                                ocs_db_update_cleanup_stage(s->session_id,
                                        cleanup_token, "RECOVERY_BLOCKED");
                                continue;
                            }
                        }
                        ocs_db_close_reservations_by_session(s->session_id);
                    }
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RESERVATION_CLOSED");
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "BALANCE_UPDATED");

                    if (!session_already_closed) {
                        ocs_db_close_session(s->session_id, 0);
                    }
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "SESSION_CLOSED");

                    if (!event_already_written) {
                        ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                                cleanup_token,
                                "session_lifecycle_close",
                                recovery_trigger[0] ? recovery_trigger : "recovery",
                                recovery_decision, "INACTIVITY_TIMEOUT",
                                res_bytes, "success", NULL);
                    }
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "EVENT_WRITTEN");

                    ocs_metrics_inst_global_inc(
                            OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                    ogs_info("[ocs] lifecycle recovery: session=%s "
                             "resumed from CLAIMED decision=%s trigger=%s",
                            s->session_id, recovery_decision,
                            recovery_trigger[0] ? recovery_trigger : "recovery");
                }

            } else if (strcmp(cleanup_stage, "ORPHAN_RESERVATION_INVALIDATED") == 0) {
                /* ORPHAN postcondition: verify reservation was invalidated */
                int post_res_count = 0;
                int64_t post_res_bytes = 0;
                ocs_db_count_active_reservations_for_session(
                        s->session_id, &post_res_count, &post_res_bytes);

                if (post_res_count > 0) {
                    ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                             "session=%s stage=ORPHAN_RESERVATION_INVALIDATED "
                             "active_reservations=%d "
                             "reason=ORPHAN_POSTCONDITION_MISMATCH",
                            s->session_id, post_res_count);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RECOVERY_BLOCKED");
                    continue;
                }
                /* Postcondition: balance must be unchanged */
                {
                    ocs_db_balance_t bal;
                    if (ocs_db_find_balance_by_imsi(s->imsi, &bal) == OGS_OK) {
                        int64_t total_res = ocs_db_sum_active_reservations_for_imsi(
                                s->imsi);
                        if (total_res != bal.data_reserved) {
                            ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                                     "session=%s stage=ORPHAN_RESERVATION_INVALIDATED "
                                     "total_res=%ld balance_reserved=%ld "
                                     "reason=ORPHAN_POSTCONDITION_MISMATCH",
                                    s->session_id, (long)total_res,
                                    (long)bal.data_reserved);
                            ocs_db_update_cleanup_stage(s->session_id,
                                    cleanup_token, "RECOVERY_BLOCKED");
                            continue;
                        }
                    }
                }
                /* Postcondition passed: close session and write event */
                if (!session_already_closed) {
                    ocs_db_close_session(s->session_id, 0);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "SESSION_CLOSED");
                if (!event_already_written) {
                    ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                            cleanup_token,
                            "session_lifecycle_close",
                            recovery_trigger[0] ? recovery_trigger : "recovery",
                            recovery_decision, "INACTIVITY_TIMEOUT",
                            0, "success", NULL);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "EVENT_WRITTEN");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                ogs_info("[ocs] lifecycle recovery: session=%s "
                         "resumed from ORPHAN_RESERVATION_INVALIDATED",
                        s->session_id);

            } else if (strcmp(cleanup_stage, "RESERVATION_CLOSED") == 0) {
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "BALANCE_UPDATED");
                if (!session_already_closed) {
                    ocs_db_close_session(s->session_id, 0);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "SESSION_CLOSED");
                if (!event_already_written) {
                    ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                            cleanup_token,
                            "session_lifecycle_close",
                            recovery_trigger[0] ? recovery_trigger : "recovery",
                            recovery_decision, "INACTIVITY_TIMEOUT",
                            0, "success", NULL);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "EVENT_WRITTEN");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                ogs_info("[ocs] lifecycle recovery: session=%s "
                         "resumed from RESERVATION_CLOSED decision=%s trigger=%s",
                        s->session_id, recovery_decision,
                        recovery_trigger[0] ? recovery_trigger : "recovery");

            } else if (strcmp(cleanup_stage, "BALANCE_UPDATED") == 0) {
                if (!session_already_closed) {
                    ocs_db_close_session(s->session_id, 0);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "SESSION_CLOSED");
                if (!event_already_written) {
                    ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                            cleanup_token,
                            "session_lifecycle_close",
                            recovery_trigger[0] ? recovery_trigger : "recovery",
                            recovery_decision, "INACTIVITY_TIMEOUT",
                            0, "success", NULL);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "EVENT_WRITTEN");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                ogs_info("[ocs] lifecycle recovery: session=%s "
                         "resumed from BALANCE_UPDATED decision=%s trigger=%s",
                        s->session_id, recovery_decision,
                        recovery_trigger[0] ? recovery_trigger : "recovery");

            } else if (strcmp(cleanup_stage, "SESSION_CLOSED") == 0) {
                /* Verify session state is consistent with stage */
                if (!session_already_closed) {
                    /* Active or closing with SESSION_CLOSED = corruption */
                    ogs_warn("[ocs] lifecycle recovery RECOVERY_BLOCKED: "
                             "session=%s state=%s stage=SESSION_CLOSED "
                             "reason=SESSION_STATE_STAGE_MISMATCH",
                            s->session_id, current_state);
                    ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                            "RECOVERY_BLOCKED");
                    continue;
                }
                /* SESSION_CLOSED but event not written — idempotent event write */
                if (!event_already_written) {
                    ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                            cleanup_token,
                            "session_lifecycle_close", "recovery",
                            recovery_decision, "INACTIVITY_TIMEOUT",
                            0, "success", NULL);
                }
                /* Ensure session is actually closed (may be stuck in "closing") */
                if (!session_already_closed) {
                    ocs_db_close_session(s->session_id, 0);
                }
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "EVENT_WRITTEN");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
                ogs_info("[ocs] lifecycle recovery: session=%s "
                         "resumed from SESSION_CLOSED decision=%s",
                        s->session_id, recovery_decision);

            } else if (strcmp(cleanup_stage, "EVENT_WRITTEN") == 0) {
                if (!session_already_closed) {
                    ocs_db_close_session(s->session_id, 0);
                }
                ogs_info("[ocs] lifecycle recovery: session=%s "
                         "already EVENT_WRITTEN", s->session_id);

            } else {
                ogs_error("[ocs] lifecycle recovery: session=%s "
                          "unknown stage=%s, setting RECOVERY_BLOCKED",
                        s->session_id, cleanup_stage);
                ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                        "RECOVERY_BLOCKED");
            }
        }
    }
}

/*
 * Recover closed sessions with SESSION_CLOSED stage but no lifecycle event.
 * Idempotent: writes event if missing, updates stage to EVENT_WRITTEN.
 * Does NOT modify balance or reservations.
 */
static void recover_closed_sessions_pending_event(void)
{
    ocs_db_session_t sessions[64];
    size_t count = 0;
    size_t i;

    if (ocs_db_find_sessions_pending_lifecycle_event(sessions, 64, &count) != OGS_OK)
        return;

    if (count == 0) return;

    ogs_info("[ocs] lifecycle recovery: found %zu closed sessions pending event",
            count);

    for (i = 0; i < count; i++) {
        ocs_db_session_t *s = &sessions[i];
        const char *cleanup_token = s->cleanup_token;
        const char *recovery_decision = s->cleanup_decision;
        const char *recovery_trigger = s->cleanup_trigger;

        if (!cleanup_token[0] || !recovery_decision[0]) {
            ogs_warn("[ocs] lifecycle recovery: session=%s "
                     "missing frozen fields, skipping",
                    s->session_id);
            continue;
        }

        /* Check if event already exists (idempotency) */
        bool event_already_written = false;
        {
            ocs_context_t *ctx = ocs_self();
            bson_t *query = BCON_NEW(
                    "session_id", BCON_UTF8(s->session_id),
                    "cleanup_token", BCON_UTF8(cleanup_token),
                    "event_type", BCON_UTF8("session_lifecycle_close"));
            mongoc_cursor_t *cursor;
            const bson_t *doc = NULL;

            ogs_thread_mutex_lock(&ctx->db_lock);
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)ocs_db_get_event_coll(),
                    query, NULL, NULL);
            if (mongoc_cursor_next(cursor, &doc))
                event_already_written = true;
            mongoc_cursor_destroy(cursor);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(query);
        }

        if (event_already_written) {
            /* Event exists, just update stage */
            ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                    "EVENT_WRITTEN");
            ogs_info("[ocs] lifecycle recovery: session=%s "
                     "event already exists, stage updated to EVENT_WRITTEN",
                    s->session_id);
            continue;
        }

        /* Write event using frozen fields */
        ocs_db_write_lifecycle_event(s->imsi, s->session_id,
                cleanup_token,
                "session_lifecycle_close",
                recovery_trigger[0] ? recovery_trigger : "recovery",
                recovery_decision, "INACTIVITY_TIMEOUT",
                0, "success", NULL);
        ocs_db_update_cleanup_stage(s->session_id, cleanup_token,
                "EVENT_WRITTEN");

        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED);
        ogs_info("[ocs] lifecycle recovery: session=%s "
                 "event written for closed+SESSION_CLOSED decision=%s",
                s->session_id, recovery_decision);
    }
}

/*
 * Periodic lifecycle scan with auto-cleanup.
 * Respects all safety gates.
 */
void ocs_session_lifecycle_periodic_scan(void)
{
    time_t now;
    time(&now);

    /* Update summary from config */
    lc_summary.dry_run = lc_config.dry_run;
    lc_summary.periodic_scan = lc_config.periodic_scan;

    /* Gate 1: enabled */
    if (!lc_config.enabled) return;

    /* Gate 2: periodic_scan */
    if (!lc_config.periodic_scan) return;

    /* Gate 3: startup grace period */
    if (lc_startup_time > 0 &&
        difftime(now, lc_startup_time) < lc_config.initial_periodic_delay) {
        return;
    }

    /* Gate 4: cleanup cooldown */
    if (lc_last_cleanup_time > 0 &&
        difftime(now, lc_last_cleanup_time) < lc_config.cleanup_cooldown) {
        return;
    }

    /* Gate 5: auto_cleanup_enabled — if not enabled, just scan (dry-run OBSERVE) */
    if (!lc_config.auto_cleanup_enabled) {
        /* End activation if it was active */
        activation_end("AUTOMATIC_DISABLED");
        ocs_session_lifecycle_scan(true, OCS_LIFECYCLE_CONFIRMATION_OBSERVE);
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_SCAN_TOTAL);
        return;
    }

    /* Gate 6: dry_run must be false for actual execution */
    if (lc_config.dry_run) {
        /* End activation if it was active */
        activation_end("DRY_RUN_ENABLED");
        ocs_session_lifecycle_scan(true, OCS_LIFECYCLE_CONFIRMATION_OBSERVE);
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_SCAN_TOTAL);
        return;
    }

    /* All gates passed — do real cleanup */
    lc_last_cleanup_time = now;

    ogs_info("[ocs] periodic lifecycle scan: auto_cleanup=true");

    /*
     * Reclaim admissions whose allocation already committed or never became
     * durable. A live admission is left intact and blocks the claim below.
     */
    (void)ocs_db_gy_release_stale_admissions();

    /* Step 1: Recover interrupted cleanups */
    recover_closing_sessions();

    /* Step 1b: Recover closed sessions pending lifecycle event */
    recover_closed_sessions_pending_event();

    /* Step 2: Scan for candidates using unified scan path */
    {
        /*
         * Use the unified scan function with domain=EXECUTE.
         * This ensures the same evaluation, fingerprint, and
         * confirmation logic as the dry-run path.
         */
        ocs_session_lifecycle_scan(false, OCS_LIFECYCLE_CONFIRMATION_EXECUTE);
    }
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_LIFECYCLE_SCAN_TOTAL);
}

/*
 * Periodic scan timer callback.
 */
static void periodic_scan_timer_cb(void *data)
{
    ocs_session_lifecycle_periodic_scan();
    ogs_timer_start(t_periodic_scan,
            ogs_time_from_sec(lc_config.scan_interval));
}

void ocs_session_lifecycle_init(void)
{
    /* Config is parsed separately in ocs_context_parse_config */
    memset(&lc_summary, 0, sizeof(lc_summary));
    lc_summary.enabled = lc_config.enabled;
    lc_summary.dry_run = lc_config.dry_run;
    lc_summary.periodic_scan = lc_config.periodic_scan;

    /* Clear BLOCKED log cache */
    blocked_log_count = 0;

    /* Write config marker to MongoDB so CLI tools can read it */
    if (lc_config.apn_policy_version >= 2) {
        ocs_db_write_lifecycle_config_v2(lc_config.enabled,
                lc_config.dry_run, lc_config.periodic_scan,
                lc_config.allow_manual_cleanup,
                lc_config.allow_orphan_reconciliation,
                lc_config.cleanup_apn_allowlist,
                lc_config.cleanup_apn_allowlist_count,
                lc_config.session_only_apn_allowlist,
                lc_config.session_only_apn_allowlist_count,
                lc_config.session_only_apn_allowlist_set,
                lc_config.safe_cleanup_apn_allowlist,
                lc_config.safe_cleanup_apn_allowlist_count,
                lc_config.safe_cleanup_apn_allowlist_set,
                lc_config.orphan_reconcile_apn_allowlist,
                lc_config.orphan_reconcile_apn_allowlist_count,
                lc_config.orphan_reconcile_apn_allowlist_set,
                lc_config.apn_policy_version,
                lc_config.scan_interval,
                lc_config.schema_version,
                lc_config.config_source,
                lc_config.config_schema,
                lc_config.legacy_fields_mapped);
    } else {
        ocs_db_write_lifecycle_config_with_apn(lc_config.enabled,
                lc_config.dry_run, lc_config.periodic_scan,
                lc_config.allow_manual_cleanup,
                lc_config.allow_orphan_reconciliation,
                lc_config.cleanup_apn_allowlist,
                lc_config.cleanup_apn_allowlist_count);
    }

    /* Write IMSI scope mode to marker */
    {
        const char *mode_str = "deny_all";
        if (lc_config.automatic_imsi_mode == 1) mode_str = "allowlist";
        else if (lc_config.automatic_imsi_mode == 2) mode_str = "all";
        ocs_db_update_lifecycle_marker_imsi_scope(
                mode_str, lc_config.automatic_imsi_allowlist,
                lc_config.automatic_imsi_allowlist_count);
    }

    /* Write activation budget config to marker */
    ocs_db_update_lifecycle_marker_activation_budget(
            lc_config.activation_budget_mode,
            lc_config.activation_max_cleanup_attempts);

    /* Start periodic scan timer if configured */
    if (lc_config.periodic_scan) {
        t_periodic_scan = ogs_timer_add(
                ogs_app()->timer_mgr, periodic_scan_timer_cb, NULL);
        ogs_timer_start(t_periodic_scan,
                ogs_time_from_sec(lc_config.scan_interval));
        ogs_info("[ocs] lifecycle: periodic scan timer started, interval=%ds",
                lc_config.scan_interval);
    }
}

void ocs_session_lifecycle_final(void)
{
    if (t_periodic_scan) {
        ogs_timer_stop(t_periodic_scan);
        ogs_timer_delete(t_periodic_scan);
        t_periodic_scan = NULL;
    }

    /* Free in-memory confirmation tracking */
    confirmation_count = 0;
    memset(confirmation_map, 0, sizeof(confirmation_map));
}

void ocs_session_lifecycle_set_startup_time(void)
{
    lc_startup_time = time(NULL);
    ogs_info("[ocs] lifecycle: startup time recorded, grace_period=%ds",
            lc_config.initial_periodic_delay);
}

void ocs_session_lifecycle_startup_scan(void)
{
    if (!lc_config.enabled) {
        ogs_info("[ocs] lifecycle: disabled, skipping startup scan");
        return;
    }

    if (!lc_config.startup_scan) {
        ogs_info("[ocs] lifecycle: startup_scan=false, skipping");
        return;
    }

    /*
     * Startup scan: domain=NONE, no confirmation tracking.
     * Reports candidate state but never advances counters or executes.
     */
    ocs_session_lifecycle_scan(true, OCS_LIFECYCLE_CONFIRMATION_NONE);
}

/*
 * Helper: parse a YAML sequence of APN strings into a 2D char array.
 * Returns the number of APNs parsed. Sets *apn_set_flag if non-NULL.
 */
/*
 * Parse IMSI allowlist from YAML sequence.
 * Validates: digits only, 5-16 chars, no wildcards.
 * Returns count of valid entries.
 */
static int parse_imsi_list(ogs_yaml_iter_t *parent_iter,
        char imsi_list[][16], int max_count)
{
    ogs_yaml_iter_t imsi_iter;
    int count = 0;

    ogs_yaml_iter_recurse(parent_iter, &imsi_iter);
    while (ogs_yaml_iter_next(&imsi_iter)) {
        const char *val = ogs_yaml_iter_value(&imsi_iter);
        if (!val) continue;

        /* Trim whitespace */
        while (*val == ' ' || *val == '\t') val++;
        if (*val == '\0') continue;

        /* Validate: digits only, 5-16 chars */
        int len = strlen(val);
        if (len < 5 || len > 16) {
            ogs_error("[ocs] lifecycle: IMSI must be 5-16 digits: '%s'", val);
            return -1;
        }
        for (int i = 0; i < len; i++) {
            if (val[i] < '0' || val[i] > '9') {
                ogs_error("[ocs] lifecycle: IMSI must be digits only: '%s'", val);
                return -1;
            }
        }

        /* Reject wildcards */
        if (strchr(val, '*') || strchr(val, '?')) {
            ogs_error("[ocs] lifecycle: IMSI wildcards not allowed: '%s'", val);
            return -1;
        }

        if (count >= max_count) {
            ogs_error("[ocs] lifecycle: too many IMSIs (max %d)", max_count);
            return -1;
        }

        ogs_cpystrn(imsi_list[count], val, 16);
        count++;
    }

    /* Dedup and stable sort (simple insertion sort) */
    for (int i = 1; i < count; i++) {
        char key[16];
        ogs_cpystrn(key, imsi_list[i], 16);
        int j = i - 1;
        while (j >= 0 && strcmp(imsi_list[j], key) > 0) {
            ogs_cpystrn(imsi_list[j + 1], imsi_list[j], 16);
            j--;
        }
        ogs_cpystrn(imsi_list[j + 1], key, 16);
    }

    /* Remove duplicates */
    int unique = 0;
    for (int i = 0; i < count; i++) {
        if (i == 0 || strcmp(imsi_list[i], imsi_list[i - 1]) != 0) {
            if (unique != i)
                ogs_cpystrn(imsi_list[unique], imsi_list[i], 16);
            unique++;
        }
    }

    return unique;
}

static int parse_apn_sequence(ogs_yaml_iter_t *parent_iter,
        char apn_list[][100], int max_count, bool *apn_set_flag)
{
    ogs_yaml_iter_t apn_iter;
    int count = 0;

    ogs_yaml_iter_recurse(parent_iter, &apn_iter);
    while (ogs_yaml_iter_next(&apn_iter)) {
        const char *apn_val = ogs_yaml_iter_value(&apn_iter);
        if (apn_val && count < max_count) {
            char normalized[100];
            if (normalize_apn(apn_val, normalized, sizeof(normalized))) {
                if (strlen(normalized) > 100) {
                    ogs_error("[ocs] lifecycle: APN too long (max 100): %s",
                            apn_val);
                    continue;
                }
                ogs_cpystrn(apn_list[count], normalized, 100);
                count++;
            }
        }
    }
    if (count > 16) {
        ogs_error("[ocs] lifecycle: too many APNs (max 16)");
        count = 16;
    }
    if (apn_set_flag) *apn_set_flag = (count > 0 || true);
    return count;
}

/*
 * Legacy alias field tracking bitmask.
 * Used for semantic conflict detection between legacy and canonical fields.
 */
#define LEGACY_BIT_DRY_RUN                  (1 << 0)
#define LEGACY_BIT_STARTUP_SCAN             (1 << 1)
#define LEGACY_BIT_PERIODIC_SCAN            (1 << 2)
#define LEGACY_BIT_ALLOW_MANUAL             (1 << 3)
#define LEGACY_BIT_AUTO_CLEANUP_ENABLED     (1 << 4)
#define LEGACY_BIT_AUTO_CLEANUP_SAFE        (1 << 5)
#define LEGACY_BIT_AUTO_CLEANUP_SESSION     (1 << 6)
#define LEGACY_BIT_INACTIVITY_TIMEOUT       (1 << 7)
#define LEGACY_BIT_VERY_STALE_TIMEOUT       (1 << 8)
#define LEGACY_BIT_MAX_LIFETIME             (1 << 9)
#define LEGACY_BIT_MAX_CLEANUP_PER_SCAN     (1 << 10)
#define LEGACY_BIT_CLOSING_RECOVERY         (1 << 11)
#define LEGACY_BIT_CONSECUTIVE_STALE        (1 << 12)
#define LEGACY_BIT_ORPHAN_RECONCILE         (1 << 13)
#define LEGACY_BIT_SCAN_INTERVAL            (1 << 14)

static uint32_t legacy_fields_seen = 0;

/*
 * Handle a single legacy alias key.
 * Returns true if the key was recognized as a legacy alias, false otherwise.
 * Sets the corresponding canonical field in lc_config and tracks the alias.
 */
static bool handle_legacy_alias(const char *key, const char *value,
                                ogs_yaml_iter_t *iter)
{
    if (!strcmp(key, "dry_run")) {
        lc_config.dry_run = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_DRY_RUN;
    } else if (!strcmp(key, "startup_scan")) {
        lc_config.startup_scan = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_STARTUP_SCAN;
    } else if (!strcmp(key, "periodic_scan")) {
        lc_config.periodic_scan = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_PERIODIC_SCAN;
    } else if (!strcmp(key, "allow_manual_cleanup")) {
        lc_config.allow_manual_cleanup = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_ALLOW_MANUAL;
    } else if (!strcmp(key, "auto_cleanup_enabled")) {
        lc_config.auto_cleanup_enabled = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_AUTO_CLEANUP_ENABLED;
    } else if (!strcmp(key, "auto_cleanup_safe")) {
        lc_config.auto_cleanup_safe = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_AUTO_CLEANUP_SAFE;
    } else if (!strcmp(key, "auto_cleanup_session_only")) {
        lc_config.auto_cleanup_session_only = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_AUTO_CLEANUP_SESSION;
    } else if (!strcmp(key, "startup_cleanup")) {
        lc_config.startup_cleanup = ogs_yaml_iter_bool(iter);
        if (lc_config.startup_cleanup) {
            ogs_error("[ocs] lifecycle: startup_cleanup=true is no longer "
                      "supported; startup scan is permanently read-only");
            lc_config.enabled = false;
        }
    } else if (!strcmp(key, "initial_periodic_delay")) {
        if (value) lc_config.initial_periodic_delay = atoi(value);
        ogs_warn("[ocs] lifecycle: initial_periodic_delay is deprecated");
    } else if (!strcmp(key, "inactivity_timeout")) {
        if (value) lc_config.inactivity_timeout = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_INACTIVITY_TIMEOUT;
    } else if (!strcmp(key, "very_stale_timeout")) {
        if (value) lc_config.very_stale_timeout = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_VERY_STALE_TIMEOUT;
    } else if (!strcmp(key, "max_lifetime")) {
        if (value) lc_config.max_lifetime = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_MAX_LIFETIME;
    } else if (!strcmp(key, "fui_grace_timeout")) {
        if (value) lc_config.fui_grace_timeout = atoi(value);
    } else if (!strcmp(key, "scan_interval")) {
        if (value) lc_config.scan_interval = atoi(value);
        lc_config.periodic_scan = (lc_config.scan_interval > 0);
        legacy_fields_seen |= LEGACY_BIT_SCAN_INTERVAL;
    } else if (!strcmp(key, "max_cleanup_per_scan")) {
        if (value) lc_config.max_cleanup_per_scan = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_MAX_CLEANUP_PER_SCAN;
    } else if (!strcmp(key, "cleanup_cooldown")) {
        if (value) lc_config.cleanup_cooldown = atoi(value);
    } else if (!strcmp(key, "blocked_backoff")) {
        if (value) lc_config.blocked_backoff = atoi(value);
    } else if (!strcmp(key, "closing_recovery_timeout")) {
        if (value) lc_config.closing_recovery_timeout = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_CLOSING_RECOVERY;
    } else if (!strcmp(key, "consecutive_stale_scans_required")) {
        if (value) lc_config.consecutive_stale_scans_required = atoi(value);
        legacy_fields_seen |= LEGACY_BIT_CONSECUTIVE_STALE;
    } else if (!strcmp(key, "allow_orphan_reconciliation")) {
        lc_config.allow_orphan_reconciliation = ogs_yaml_iter_bool(iter);
        legacy_fields_seen |= LEGACY_BIT_ORPHAN_RECONCILE;
    } else if (!strcmp(key, "auto_cleanup_test_prefix")) {
        if (value)
            ogs_cpystrn(lc_config.auto_cleanup_test_prefix, value,
                    sizeof(lc_config.auto_cleanup_test_prefix));
    } else if (!strcmp(key, "cleanup_apn_allowlist")) {
        lc_config.cleanup_apn_allowlist_count = parse_apn_sequence(
                iter, lc_config.cleanup_apn_allowlist, 16, NULL);
    } else if (!strcmp(key, "session_only_apn_allowlist")) {
        lc_config.session_only_apn_allowlist_count = parse_apn_sequence(
                iter, lc_config.session_only_apn_allowlist, 16,
                &lc_config.session_only_apn_allowlist_set);
        lc_config.apn_policy_version = 2;
    } else if (!strcmp(key, "safe_cleanup_apn_allowlist")) {
        lc_config.safe_cleanup_apn_allowlist_count = parse_apn_sequence(
                iter, lc_config.safe_cleanup_apn_allowlist, 16,
                &lc_config.safe_cleanup_apn_allowlist_set);
        lc_config.apn_policy_version = 2;
    } else if (!strcmp(key, "orphan_reconcile_apn_allowlist")) {
        lc_config.orphan_reconcile_apn_allowlist_count = parse_apn_sequence(
                iter, lc_config.orphan_reconcile_apn_allowlist, 16,
                &lc_config.orphan_reconcile_apn_allowlist_set);
        lc_config.apn_policy_version = 2;
    } else {
        return false;  /* Not a legacy alias */
    }
    return true;
}

/*
 * Helper: parse a policy block under policies:
 * Handles: enabled, automatic, apns
 */
static void parse_policy_block(ogs_yaml_iter_t *policy_iter,
        const char *policy_name,
        bool *enabled, bool *automatic,
        char apn_list[][100], int *apn_count, bool *apn_set)
{
    /* Defaults */
    *enabled = true;
    *automatic = false;
    *apn_count = 0;
    *apn_set = false;

    while (ogs_yaml_iter_next(policy_iter)) {
        const char *key = ogs_yaml_iter_key(policy_iter);
        ogs_assert(key);

        if (!strcmp(key, "enabled")) {
            *enabled = ogs_yaml_iter_bool(policy_iter);
        } else if (!strcmp(key, "automatic")) {
            *automatic = ogs_yaml_iter_bool(policy_iter);
        } else if (!strcmp(key, "apns")) {
            *apn_count = parse_apn_sequence(policy_iter, apn_list, 16, apn_set);
        } else {
            ogs_error("[ocs] lifecycle: unknown policy key '%s.%s'",
                    policy_name, key);
            lc_config.enabled = false; return;
        }
    }
}

/*
 * Unified lifecycle config parser.
 * Handles both canonical nested blocks and legacy flat key aliases
 * in a single pass. No version dispatch needed.
 *
 * Canonical blocks: scan, execution, thresholds, recovery, policies, advanced, scope
 * Legacy aliases: dry_run, startup_scan, inactivity_timeout, etc.
 *
 * schema_version is treated as deprecated compatibility metadata.
 */
static void parse_lifecycle_unified(ogs_yaml_iter_t *lc_iter)
{
    ogs_yaml_iter_t scan_iter, exec_iter, thresh_iter;
    ogs_yaml_iter_t recovery_iter, policies_iter, advanced_iter;

    /* Set canonical defaults; config_source updated by normalize */
    ogs_cpystrn(lc_config.config_source, "canonical",
            sizeof(lc_config.config_source));
    lc_config.apn_policy_version = 2;

    /* Top-level: enabled + nested blocks */
    while (ogs_yaml_iter_next(lc_iter)) {
        const char *key = ogs_yaml_iter_key(lc_iter);
        ogs_assert(key);

        if (!strcmp(key, "schema_version")) {
            /* Already handled */
            continue;
        }

        if (!strcmp(key, "enabled")) {
            lc_config.enabled = ogs_yaml_iter_bool(lc_iter);
            continue;
        }

        /* --- scan --- */
        if (!strcmp(key, "scan")) {
            ogs_yaml_iter_recurse(lc_iter, &scan_iter);
            while (ogs_yaml_iter_next(&scan_iter)) {
                const char *sk = ogs_yaml_iter_key(&scan_iter);
                ogs_assert(sk);
                const char *sv = NULL;
                if (scan_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            scan_iter.document, scan_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        sv = ogs_yaml_iter_value(&scan_iter);
                }

                if (!strcmp(sk, "startup")) {
                    lc_config.startup_scan = ogs_yaml_iter_bool(&scan_iter);
                } else if (!strcmp(sk, "interval")) {
                    if (sv) lc_config.scan_interval = atoi(sv);
                    if (lc_config.scan_interval < 0) {
                        ogs_error("[ocs] lifecycle: scan.interval must be >= 0");
                        lc_config.enabled = false; return;
                    }
                    lc_config.periodic_scan = (lc_config.scan_interval > 0);
                } else {
                    ogs_error("[ocs] lifecycle: unknown scan key '%s'", sk);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- execution --- */
        if (!strcmp(key, "execution")) {
            ogs_yaml_iter_recurse(lc_iter, &exec_iter);
            while (ogs_yaml_iter_next(&exec_iter)) {
                const char *ek = ogs_yaml_iter_key(&exec_iter);
                ogs_assert(ek);
                const char *ev = NULL;
                if (exec_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            exec_iter.document, exec_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        ev = ogs_yaml_iter_value(&exec_iter);
                }

                if (!strcmp(ek, "dry_run")) {
                    lc_config.dry_run = ogs_yaml_iter_bool(&exec_iter);
                } else if (!strcmp(ek, "manual_enabled")) {
                    lc_config.allow_manual_cleanup =
                            ogs_yaml_iter_bool(&exec_iter);
                } else if (!strcmp(ek, "automatic_enabled")) {
                    lc_config.auto_cleanup_enabled =
                            ogs_yaml_iter_bool(&exec_iter);
                } else if (!strcmp(ek, "max_per_scan")) {
                    if (ev) lc_config.max_cleanup_per_scan = atoi(ev);
                    if (lc_config.max_cleanup_per_scan < 1) {
                        ogs_error("[ocs] lifecycle: execution.max_per_scan must be >= 1");
                        lc_config.enabled = false; return;
                    }
                } else if (!strcmp(ek, "activation_budget")) {
                    /* Nested block: activation_budget */
                    ogs_yaml_iter_t ab_iter;
                    ogs_yaml_iter_recurse(&exec_iter, &ab_iter);
                    while (ogs_yaml_iter_next(&ab_iter)) {
                        const char *abk = ogs_yaml_iter_key(&ab_iter);
                        ogs_assert(abk);
                        const char *abv = NULL;
                        if (ab_iter.pair) {
                            yaml_node_t *vn = yaml_document_get_node(
                                    ab_iter.document, ab_iter.pair->value);
                            if (vn && vn->type == YAML_SCALAR_NODE)
                                abv = ogs_yaml_iter_value(&ab_iter);
                        }

                        if (!strcmp(abk, "mode")) {
                            if (abv) {
                                if (!strcmp(abv, "limited")) {
                                    lc_config.activation_budget_mode = 0;
                                } else if (!strcmp(abv, "unlimited")) {
                                    lc_config.activation_budget_mode = 1;
                                } else {
                                    ogs_error("[ocs] lifecycle: invalid "
                                              "activation_budget.mode: '%s'", abv);
                                    lc_config.enabled = false; return;
                                }
                            }
                        } else if (!strcmp(abk, "max_cleanup_attempts")) {
                            if (abv) {
                                lc_config.activation_max_cleanup_attempts = atoi(abv);
                                if (lc_config.activation_max_cleanup_attempts < 1) {
                                    ogs_error("[ocs] lifecycle: "
                                              "activation_budget.max_cleanup_attempts "
                                              "must be >= 1");
                                    lc_config.enabled = false; return;
                                }
                            }
                        } else {
                            ogs_error("[ocs] lifecycle: unknown "
                                      "activation_budget key '%s'", abk);
                            lc_config.enabled = false; return;
                        }
                    }
                    /* Validate: limited mode requires max_cleanup_attempts */
                    if (lc_config.activation_budget_mode == 0 &&
                        lc_config.activation_max_cleanup_attempts < 1) {
                        ogs_error("[ocs] lifecycle: activation_budget "
                                  "limited mode requires max_cleanup_attempts >= 1");
                        lc_config.enabled = false; return;
                    }
                } else {
                    ogs_error("[ocs] lifecycle: unknown execution key '%s'", ek);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- thresholds --- */
        if (!strcmp(key, "thresholds")) {
            ogs_yaml_iter_recurse(lc_iter, &thresh_iter);
            while (ogs_yaml_iter_next(&thresh_iter)) {
                const char *tk = ogs_yaml_iter_key(&thresh_iter);
                ogs_assert(tk);
                const char *tv = NULL;
                if (thresh_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            thresh_iter.document, thresh_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        tv = ogs_yaml_iter_value(&thresh_iter);
                }

                if (!strcmp(tk, "inactivity")) {
                    if (tv) lc_config.inactivity_timeout = atoi(tv);
                } else if (!strcmp(tk, "very_stale")) {
                    if (tv) lc_config.very_stale_timeout = atoi(tv);
                } else if (!strcmp(tk, "max_lifetime")) {
                    if (tv) lc_config.max_lifetime = atoi(tv);
                } else if (!strcmp(tk, "confirmation_scans")) {
                    if (tv) lc_config.consecutive_stale_scans_required = atoi(tv);
                } else {
                    ogs_error("[ocs] lifecycle: unknown thresholds key '%s'", tk);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- recovery --- */
        if (!strcmp(key, "recovery")) {
            ogs_yaml_iter_recurse(lc_iter, &recovery_iter);
            while (ogs_yaml_iter_next(&recovery_iter)) {
                const char *rk = ogs_yaml_iter_key(&recovery_iter);
                ogs_assert(rk);
                const char *rv = NULL;
                if (recovery_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            recovery_iter.document, recovery_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        rv = ogs_yaml_iter_value(&recovery_iter);
                }

                if (!strcmp(rk, "closing_timeout")) {
                    if (rv) lc_config.closing_recovery_timeout = atoi(rv);
                } else {
                    ogs_error("[ocs] lifecycle: unknown recovery key '%s'", rk);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- policies --- */
        if (!strcmp(key, "policies")) {
            ogs_yaml_iter_recurse(lc_iter, &policies_iter);
            while (ogs_yaml_iter_next(&policies_iter)) {
                const char *pk = ogs_yaml_iter_key(&policies_iter);
                ogs_assert(pk);

                if (!strcmp(pk, "session_only")) {
                    ogs_yaml_iter_t pol_iter;
                    ogs_yaml_iter_recurse(&policies_iter, &pol_iter);
                    /* session_only defaults: enabled=true, automatic=false */
                    lc_config.session_only_enabled = true;
                    lc_config.auto_cleanup_session_only = false;
                    parse_policy_block(&pol_iter, "session_only",
                            &lc_config.session_only_enabled,
                            &lc_config.auto_cleanup_session_only,
                            lc_config.session_only_apn_allowlist,
                            &lc_config.session_only_apn_allowlist_count,
                            &lc_config.session_only_apn_allowlist_set);
                } else if (!strcmp(pk, "safe")) {
                    ogs_yaml_iter_t pol_iter;
                    ogs_yaml_iter_recurse(&policies_iter, &pol_iter);
                    lc_config.safe_enabled = true;
                    lc_config.auto_cleanup_safe = false;
                    parse_policy_block(&pol_iter, "safe",
                            &lc_config.safe_enabled,
                            &lc_config.auto_cleanup_safe,
                            lc_config.safe_cleanup_apn_allowlist,
                            &lc_config.safe_cleanup_apn_allowlist_count,
                            &lc_config.safe_cleanup_apn_allowlist_set);
                } else if (!strcmp(pk, "orphan_reconcile")) {
                    bool orphan_enabled = false;
                    ogs_yaml_iter_t pol_iter;
                    ogs_yaml_iter_recurse(&policies_iter, &pol_iter);
                    parse_policy_block(&pol_iter, "orphan_reconcile",
                            &orphan_enabled,
                            &lc_config.auto_cleanup_orphan,
                            lc_config.orphan_reconcile_apn_allowlist,
                            &lc_config.orphan_reconcile_apn_allowlist_count,
                            &lc_config.orphan_reconcile_apn_allowlist_set);
                    /* enabled controls whether ORPHAN decisions are identified */
                    lc_config.allow_orphan_reconciliation = orphan_enabled;
                    if (!orphan_enabled)
                        lc_config.auto_cleanup_orphan = false;
                } else {
                    ogs_error("[ocs] lifecycle: unknown policy '%s'", pk);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- advanced (optional) --- */
        if (!strcmp(key, "advanced")) {
            ogs_yaml_iter_recurse(lc_iter, &advanced_iter);
            while (ogs_yaml_iter_next(&advanced_iter)) {
                const char *ak = ogs_yaml_iter_key(&advanced_iter);
                ogs_assert(ak);
                const char *av = NULL;
                if (advanced_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            advanced_iter.document, advanced_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        av = ogs_yaml_iter_value(&advanced_iter);
                }

                if (!strcmp(ak, "fui_grace_timeout")) {
                    if (av) lc_config.fui_grace_timeout = atoi(av);
                } else if (!strcmp(ak, "cleanup_cooldown")) {
                    if (av) lc_config.cleanup_cooldown = atoi(av);
                } else if (!strcmp(ak, "blocked_backoff")) {
                    if (av) lc_config.blocked_backoff = atoi(av);
                } else if (!strcmp(ak, "initial_periodic_delay")) {
                    if (av) lc_config.initial_periodic_delay = atoi(av);
                } else {
                    ogs_error("[ocs] lifecycle: unknown advanced key '%s'", ak);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* --- scope (optional) --- */
        if (!strcmp(key, "scope")) {
            ogs_yaml_iter_t scope_iter;
            ogs_yaml_iter_recurse(lc_iter, &scope_iter);
            while (ogs_yaml_iter_next(&scope_iter)) {
                const char *sk = ogs_yaml_iter_key(&scope_iter);
                ogs_assert(sk);
                const char *sv = NULL;
                if (scope_iter.pair) {
                    yaml_node_t *vn = yaml_document_get_node(
                            scope_iter.document, scope_iter.pair->value);
                    if (vn && vn->type == YAML_SCALAR_NODE)
                        sv = ogs_yaml_iter_value(&scope_iter);
                }

                if (!strcmp(sk, "automatic_imsi_mode")) {
                    if (sv) {
                        if (!strcmp(sv, "deny_all")) {
                            lc_config.automatic_imsi_mode = 0;
                        } else if (!strcmp(sv, "allowlist")) {
                            lc_config.automatic_imsi_mode = 1;
                        } else if (!strcmp(sv, "all")) {
                            lc_config.automatic_imsi_mode = 2;
                        } else {
                            ogs_error("[ocs] lifecycle: invalid "
                                      "automatic_imsi_mode: '%s'", sv);
                            lc_config.enabled = false; return;
                        }
                        lc_config.automatic_imsi_mode_set = true;
                    }
                } else if (!strcmp(sk, "automatic_imsi_allowlist")) {
                    int ret = parse_imsi_list(
                            &scope_iter,
                            lc_config.automatic_imsi_allowlist, 64);
                    if (ret < 0) {
                        ogs_error("[ocs] lifecycle: invalid IMSI in allowlist");
                        lc_config.enabled = false; return;
                    }
                    lc_config.automatic_imsi_allowlist_count = ret;
                } else {
                    ogs_error("[ocs] lifecycle: unknown scope key '%s'", sk);
                    lc_config.enabled = false; return;
                }
            }
            continue;
        }

        /* schema_version: deprecated compatibility metadata */
        if (!strcmp(key, "schema_version")) {
            /* Handled in pre-scan; record as deprecated */
            continue;
        }

        /* Try legacy alias */
        {
            const char *value = NULL;
            if (lc_iter->pair) {
                yaml_node_t *val_node = yaml_document_get_node(
                        lc_iter->document, lc_iter->pair->value);
                if (val_node && val_node->type == YAML_SCALAR_NODE)
                    value = ogs_yaml_iter_value(lc_iter);
            }
            if (handle_legacy_alias(key, value, lc_iter)) {
                continue;  /* Recognized as legacy alias */
            }
        }

        /* Truly unknown key */
        ogs_error("[ocs] lifecycle: unknown key '%s'", key);
        lc_config.enabled = false; return;
    }
}

/*
 * Normalize parsed config to canonical form.
 * Called after unified parser completes.
 *
 * - Sets config_schema = "unified"
 * - Counts deprecated legacy alias fields
 * - Emits structured deprecation warning if legacy fields detected
 * - Detects semantic conflicts between legacy and canonical fields
 */
static void normalize_lifecycle_config(void)
{
    int legacy_count = 0;

    /* All configs use unified schema after normalization */
    ogs_cpystrn(lc_config.config_schema, "unified",
            sizeof(lc_config.config_schema));

    /* Count legacy alias fields from bitmask */
    for (int i = 0; i < 32; i++) {
        if (legacy_fields_seen & (1u << i))
            legacy_count++;
    }

    /* Set config_source based on legacy presence */
    if (legacy_count > 0) {
        ogs_cpystrn(lc_config.config_source, "legacy",
                sizeof(lc_config.config_source));
    } else {
        ogs_cpystrn(lc_config.config_source, "canonical",
                sizeof(lc_config.config_source));
    }

    /* Emit deprecation warning for legacy fields */
    if (legacy_count > 0) {
        ogs_warn("[ocs] lifecycle: deprecated legacy configuration fields "
                 "detected; migrate to canonical lifecycle configuration "
                 "schema; legacy fields mapped=%d",
                 legacy_count);
    }

    /* Derive periodic_scan from scan_interval if not explicitly set */
    if (!lc_config.periodic_scan)
        lc_config.scan_interval = 0;

    lc_config.legacy_fields_mapped = legacy_count;
}

/*
 * Compute string hash for config normalization.
 * Simple FNV-1a variant for consistent hashing.
 */
static uint32_t fnv1a_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

/*
 * Compare strings for qsort.
 */
static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/*
 * Compute normalized config hash (field-order independent).
 *
 * Includes all activation-relevant fields. Allowlists are sorted
 * before hashing so that different orderings of the same entries
 * produce the same hash.
 */
static int compute_normalized_config_hash(void)
{
    int hash = 0;

    /* Scalar fields */
    hash ^= (int)(lc_config.auto_cleanup_enabled) * 31;
    hash ^= (int)(lc_config.dry_run) * 37;
    hash ^= lc_config.automatic_imsi_mode * 41;
    hash ^= lc_config.automatic_imsi_allowlist_count * 43;
    hash ^= lc_config.max_cleanup_per_scan * 47;
    hash ^= lc_config.activation_budget_mode * 53;
    hash ^= lc_config.activation_max_cleanup_attempts * 59;
    hash ^= (int)(lc_config.auto_cleanup_safe) * 61;
    hash ^= (int)(lc_config.auto_cleanup_session_only) * 67;
    hash ^= (int)(lc_config.session_only_enabled) * 71;
    hash ^= (int)(lc_config.safe_enabled) * 73;
    hash ^= (int)(lc_config.allow_orphan_reconciliation) * 83;
    hash ^= (int)(lc_config.auto_cleanup_orphan) * 89;
    hash ^= lc_config.inactivity_timeout * 97;
    hash ^= lc_config.very_stale_timeout * 101;
    hash ^= lc_config.max_lifetime * 103;
    hash ^= lc_config.max_cleanup_per_scan * 107;

    /* IMSI allowlist: sorted hash for order-independence */
    if (lc_config.automatic_imsi_allowlist_count > 0) {
        char sorted[64][16];
        memcpy(sorted, lc_config.automatic_imsi_allowlist,
               lc_config.automatic_imsi_allowlist_count * 16);
        qsort(sorted, lc_config.automatic_imsi_allowlist_count, 16, cmp_str);
        for (int i = 0; i < lc_config.automatic_imsi_allowlist_count; i++) {
            hash ^= (int)(fnv1a_hash(sorted[i]) * (i + 1) * 109);
        }
    }

    /* Per-policy APN allowlists: sorted hash for order-independence */
    if (lc_config.session_only_apn_allowlist_set &&
        lc_config.session_only_apn_allowlist_count > 0) {
        char sorted[16][100];
        memcpy(sorted, lc_config.session_only_apn_allowlist,
               lc_config.session_only_apn_allowlist_count * 100);
        qsort(sorted, lc_config.session_only_apn_allowlist_count, 100, cmp_str);
        for (int i = 0; i < lc_config.session_only_apn_allowlist_count; i++) {
            hash ^= (int)(fnv1a_hash(sorted[i]) * (i + 1) * 113);
        }
    }
    if (lc_config.safe_cleanup_apn_allowlist_set &&
        lc_config.safe_cleanup_apn_allowlist_count > 0) {
        char sorted[16][100];
        memcpy(sorted, lc_config.safe_cleanup_apn_allowlist,
               lc_config.safe_cleanup_apn_allowlist_count * 100);
        qsort(sorted, lc_config.safe_cleanup_apn_allowlist_count, 100, cmp_str);
        for (int i = 0; i < lc_config.safe_cleanup_apn_allowlist_count; i++) {
            hash ^= (int)(fnv1a_hash(sorted[i]) * (i + 1) * 127);
        }
    }
    if (lc_config.orphan_reconcile_apn_allowlist_set &&
        lc_config.orphan_reconcile_apn_allowlist_count > 0) {
        char sorted[16][100];
        memcpy(sorted, lc_config.orphan_reconcile_apn_allowlist,
               lc_config.orphan_reconcile_apn_allowlist_count * 100);
        qsort(sorted, lc_config.orphan_reconcile_apn_allowlist_count, 100, cmp_str);
        for (int i = 0; i < lc_config.orphan_reconcile_apn_allowlist_count; i++) {
            hash ^= (int)(fnv1a_hash(sorted[i]) * (i + 1) * 131);
        }
    }

    /* Legacy global APN allowlist */
    if (lc_config.cleanup_apn_allowlist_count > 0 &&
        !lc_config.session_only_apn_allowlist_set) {
        char sorted[16][100];
        memcpy(sorted, lc_config.cleanup_apn_allowlist,
               lc_config.cleanup_apn_allowlist_count * 100);
        qsort(sorted, lc_config.cleanup_apn_allowlist_count, 100, cmp_str);
        for (int i = 0; i < lc_config.cleanup_apn_allowlist_count; i++) {
            hash ^= (int)(fnv1a_hash(sorted[i]) * (i + 1) * 137);
        }
    }

    return hash;
}

/*
 * Parse session_lifecycle config block from YAML.
 * Called from ocs_context_parse_config.
 *
 * Uses a single unified parser that handles both canonical nested
 * blocks and legacy flat key aliases. No version dispatch.
 *
 * schema_version is deprecated compatibility metadata.
 */
int ocs_session_lifecycle_parse_config(void *iter)
{
    ogs_yaml_iter_t *lc_iter = (ogs_yaml_iter_t *)iter;
    int detected_schema_version = 0;

    /*
     * Pre-scan: validate schema_version (deprecated compatibility metadata).
     */
    {
        ogs_yaml_iter_t pre_iter = *lc_iter;
        while (ogs_yaml_iter_next(&pre_iter)) {
            const char *key = ogs_yaml_iter_key(&pre_iter);
            ogs_assert(key);

            if (!strcmp(key, "schema_version")) {
                const char *val = ogs_yaml_iter_value(&pre_iter);
                if (val) detected_schema_version = atoi(val);
            }
        }
    }

    /* Validate deprecated schema_version */
    if (detected_schema_version != 0 && detected_schema_version != 1 &&
        detected_schema_version != 2) {
        ogs_error("[ocs] lifecycle: unsupported deprecated schema_version: %d",
                detected_schema_version);
        return OGS_ERROR;
    }

    /* Reset legacy tracking */
    legacy_fields_seen = 0;

    /* Parse using unified parser */
    parse_lifecycle_unified(lc_iter);

    /*
     * Post-parse validation (applies to both v1 and v2).
     */

    /* Threshold range validation */
    if (lc_config.inactivity_timeout < OCS_LIFECYCLE_MIN_INACTIVITY_SECONDS) {
        ogs_error("[ocs] lifecycle: inactivity_timeout (%d) must be >= %d seconds",
                lc_config.inactivity_timeout,
                OCS_LIFECYCLE_MIN_INACTIVITY_SECONDS);
        return OGS_ERROR;
    }
    if (lc_config.very_stale_timeout < lc_config.inactivity_timeout) {
        ogs_error("[ocs] lifecycle: very_stale_timeout (%d) must be >= "
                  "inactivity_timeout (%d)",
                lc_config.very_stale_timeout, lc_config.inactivity_timeout);
        return OGS_ERROR;
    }
    if (lc_config.max_lifetime != 0 &&
        lc_config.max_lifetime < lc_config.inactivity_timeout) {
        ogs_error("[ocs] lifecycle: max_lifetime (%d) must be 0 or >= "
                  "inactivity_timeout (%d)",
                lc_config.max_lifetime, lc_config.inactivity_timeout);
        return OGS_ERROR;
    }
    if (lc_config.consecutive_stale_scans_required < 1) {
        ogs_error("[ocs] lifecycle: confirmation_scans must be >= 1");
        return OGS_ERROR;
    }
    if (lc_config.closing_recovery_timeout <= 0) {
        ogs_error("[ocs] lifecycle: closing_timeout must be > 0");
        return OGS_ERROR;
    }
    if (lc_config.max_cleanup_per_scan < 1) {
        lc_config.max_cleanup_per_scan = 1;
    }
    if (lc_config.fui_grace_timeout < 0) {
        lc_config.fui_grace_timeout = DEFAULT_FUI_GRACE_TIMEOUT;
    }
    if (lc_config.cleanup_cooldown < 0) {
        lc_config.cleanup_cooldown = DEFAULT_CLEANUP_COOLDOWN;
    }
    if (lc_config.blocked_backoff < 0) {
        lc_config.blocked_backoff = DEFAULT_BLOCKED_BACKOFF;
    }

    /* IMSI scope mode validation */
    {
        /* Compat: infer mode from allowlist if not explicitly set */
        if (!lc_config.automatic_imsi_mode_set) {
            if (lc_config.automatic_imsi_allowlist_count > 0) {
                lc_config.automatic_imsi_mode = 1; /* allowlist */
            } else {
                lc_config.automatic_imsi_mode = 0; /* deny_all */
            }
            ogs_warn("[ocs] lifecycle: automatic_imsi_mode is not set; "
                     "legacy scope semantics were inferred (mode=%s)",
                    lc_config.automatic_imsi_mode == 1 ? "allowlist" : "deny_all");
        }

        /* Validate mode/list consistency */
        if (lc_config.automatic_imsi_mode == 0 /* deny_all */ &&
            lc_config.automatic_imsi_allowlist_count > 0) {
            ogs_error("[ocs] lifecycle: deny_all mode cannot have "
                      "non-empty automatic_imsi_allowlist");
            return OGS_ERROR;
        }
        if (lc_config.automatic_imsi_mode == 2 /* all */ &&
            lc_config.automatic_imsi_allowlist_count > 0) {
            ogs_error("[ocs] lifecycle: all mode cannot have "
                      "non-empty automatic_imsi_allowlist");
            return OGS_ERROR;
        }
        if (lc_config.automatic_imsi_mode == 1 /* allowlist */ &&
            lc_config.automatic_imsi_allowlist_count == 0) {
            ogs_error("[ocs] lifecycle: allowlist mode requires "
                      "at least one IMSI in automatic_imsi_allowlist");
            return OGS_ERROR;
        }
        if (lc_config.automatic_imsi_mode < 0 || lc_config.automatic_imsi_mode > 2) {
            ogs_error("[ocs] lifecycle: invalid automatic_imsi_mode: %d",
                    lc_config.automatic_imsi_mode);
            return OGS_ERROR;
        }
    }

    /* ORPHAN automatic cleanup is not implemented — fail closed */
    if (lc_config.auto_cleanup_orphan) {
        ogs_error("[ocs] lifecycle: orphan_reconcile automatic=true "
                  "is not supported — use automatic=false");
        return OGS_ERROR;
    }

    /* Automatic cleanup requires explicit IMSI scope */
    if (lc_config.auto_cleanup_enabled &&
        !lc_config.dry_run && lc_config.periodic_scan &&
        !lc_config.automatic_imsi_mode_set) {
        ogs_error("[ocs] lifecycle: automatic lifecycle cleanup requires "
                  "explicit IMSI scope (automatic_imsi_mode)");
        return OGS_ERROR;
    }

    /*
     * Safety: auto_cleanup requires all four gates.
     * If auto_cleanup_enabled is true but dry_run or periodic_scan is false,
     * warn but don't force — the periodic scan function checks all gates.
     */
    if (lc_config.auto_cleanup_enabled &&
        (lc_config.dry_run || !lc_config.periodic_scan)) {
        ogs_warn("[ocs] lifecycle: auto_cleanup_enabled=true but "
                 "dry_run=%s periodic_scan=%s — auto-cleanup will not execute",
                lc_config.dry_run ? "true" : "false",
                lc_config.periodic_scan ? "true" : "false");
    }

    /* Security warning: automatic database writes enabled */
    if (lc_config.auto_cleanup_enabled &&
        !lc_config.dry_run && lc_config.periodic_scan) {
        ogs_warn("[ocs] lifecycle: WARNING: automatic database writes are "
                 "enabled — scan_interval=%d max_per_scan=%d",
                lc_config.scan_interval, lc_config.max_cleanup_per_scan);
    }

    lc_summary.enabled = lc_config.enabled;
    lc_summary.dry_run = lc_config.dry_run;
    lc_summary.periodic_scan = lc_config.periodic_scan;

    if (!lc_config.enabled) {
        ogs_error("[ocs] lifecycle: configuration validation failed");
        return OGS_ERROR;
    }

    /* Normalize config to canonical form */
    normalize_lifecycle_config();

    return OGS_OK;
}

/*
 * JSON endpoint: /session-lifecycle-info
 */
size_t ocs_dump_session_lifecycle_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    cJSON *root = NULL;
    char *json = NULL;
    size_t len = 0;
    const ocs_lifecycle_summary_t *s = &lc_summary;

    (void)connection;
    (void)page;
    (void)page_size;

    root = cJSON_CreateObject();
    if (!root) goto end;

    /* Schema version, source, and unified schema marker */
    cJSON_AddNumberToObject(root, "schema_version", lc_config.schema_version);
    cJSON_AddStringToObject(root, "config_source", lc_config.config_source);
    cJSON_AddStringToObject(root, "config_schema", lc_config.config_schema);
    cJSON_AddNumberToObject(root, "legacy_fields_mapped",
            lc_config.legacy_fields_mapped);

    /* Computed effective fields */
    cJSON_AddBoolToObject(root, "scan_enabled", lc_config.periodic_scan);
    {
        bool manual_effective = lc_config.enabled &&
                lc_config.allow_manual_cleanup;
        bool automatic_effective = lc_config.enabled &&
                lc_config.periodic_scan &&
                !lc_config.dry_run &&
                lc_config.auto_cleanup_enabled;
        cJSON_AddBoolToObject(root, "manual_cleanup_effective",
                manual_effective);
        cJSON_AddBoolToObject(root, "automatic_cleanup_effective",
                automatic_effective);

        /* Per-policy automatic effective (global gate AND policy gate) */
        cJSON_AddBoolToObject(root, "session_only_automatic_effective",
                automatic_effective &&
                lc_config.session_only_enabled &&
                lc_config.auto_cleanup_session_only);
        cJSON_AddBoolToObject(root, "safe_automatic_effective",
                automatic_effective &&
                lc_config.safe_enabled &&
                lc_config.auto_cleanup_safe);
        cJSON_AddBoolToObject(root, "orphan_automatic_effective",
                automatic_effective &&
                lc_config.allow_orphan_reconciliation);
    }

    cJSON_AddBoolToObject(root, "enabled", s->enabled);
    cJSON_AddBoolToObject(root, "dry_run", s->dry_run);
    cJSON_AddBoolToObject(root, "periodic_scan", s->periodic_scan);
    cJSON_AddBoolToObject(root, "allow_manual_cleanup",
            lc_config.allow_manual_cleanup);
    cJSON_AddBoolToObject(root, "auto_cleanup_enabled",
            lc_config.auto_cleanup_enabled);
    cJSON_AddBoolToObject(root, "startup_cleanup",
            lc_config.startup_cleanup);

    if (s->last_scan_at[0])
        cJSON_AddStringToObject(root, "last_scan_at", s->last_scan_at);
    else
        cJSON_AddNullToObject(root, "last_scan_at");

    cJSON_AddNumberToObject(root, "scanned", s->scanned);
    cJSON_AddNumberToObject(root, "fresh", s->fresh);
    cJSON_AddNumberToObject(root, "suspect", s->suspect);
    cJSON_AddNumberToObject(root, "stale", s->stale);
    cJSON_AddNumberToObject(root, "very_stale", s->very_stale);
    cJSON_AddNumberToObject(root, "safe", s->safe);
    cJSON_AddNumberToObject(root, "session_only", s->session_only);
    cJSON_AddNumberToObject(root, "blocked", s->blocked);
    cJSON_AddNumberToObject(root, "already_closed", s->already_closed);
    cJSON_AddNumberToObject(root, "planned_release_bytes",
            (double)s->planned_release_bytes);
    cJSON_AddNumberToObject(root, "pending_confirmation",
            s->pending_confirmation);
    cJSON_AddNumberToObject(root, "confirmed_candidates",
            s->confirmed_candidates);
    cJSON_AddNumberToObject(root, "orphan_reconcile",
            s->orphan_reconcile);
    cJSON_AddNumberToObject(root, "tracked_sessions",
            confirmation_count);

    /* Config details */
    {
        cJSON *conf = cJSON_CreateObject();
        if (conf) {
            cJSON_AddNumberToObject(conf, "inactivity_timeout",
                    lc_config.inactivity_timeout);
            cJSON_AddNumberToObject(conf, "very_stale_timeout",
                    lc_config.very_stale_timeout);
            cJSON_AddNumberToObject(conf, "max_lifetime",
                    lc_config.max_lifetime);
            cJSON_AddNumberToObject(conf, "fui_grace_timeout",
                    lc_config.fui_grace_timeout);
            cJSON_AddNumberToObject(conf, "scan_interval",
                    lc_config.scan_interval);
            cJSON_AddNumberToObject(conf, "initial_periodic_delay",
                    lc_config.initial_periodic_delay);
            cJSON_AddNumberToObject(conf, "max_cleanup_per_scan",
                    lc_config.max_cleanup_per_scan);
            cJSON_AddNumberToObject(conf, "cleanup_cooldown",
                    lc_config.cleanup_cooldown);
            cJSON_AddNumberToObject(conf, "blocked_backoff",
                    lc_config.blocked_backoff);
            cJSON_AddNumberToObject(conf, "closing_recovery_timeout",
                    lc_config.closing_recovery_timeout);
            cJSON_AddNumberToObject(conf, "consecutive_stale_scans_required",
                    lc_config.consecutive_stale_scans_required);
            cJSON_AddBoolToObject(conf, "auto_cleanup_safe",
                    lc_config.auto_cleanup_safe);
            cJSON_AddBoolToObject(conf, "auto_cleanup_session_only",
                    lc_config.auto_cleanup_session_only);
            cJSON_AddBoolToObject(conf, "allow_orphan_reconciliation",
                    lc_config.allow_orphan_reconciliation);
            if (lc_config.auto_cleanup_test_prefix[0])
                cJSON_AddStringToObject(conf, "auto_cleanup_test_prefix",
                        lc_config.auto_cleanup_test_prefix);
            cJSON_AddItemToObject(root, "config", conf);
        }
    }

    /* APN allowlist at top level */
    {
        cJSON *apn_arr = cJSON_CreateArray();
        if (apn_arr) {
            int i;
            for (i = 0; i < lc_config.cleanup_apn_allowlist_count; i++) {
                cJSON_AddItemToArray(apn_arr,
                    cJSON_CreateString(lc_config.cleanup_apn_allowlist[i]));
            }
            cJSON_AddItemToObject(root, "cleanup_apn_allowlist", apn_arr);
        }
    }

    /* Decision-level APN allowlists (v2) */
    cJSON_AddNumberToObject(root, "apn_policy_version",
            lc_config.apn_policy_version);
    {
        cJSON *so_arr = cJSON_CreateArray();
        if (so_arr) {
            int i;
            for (i = 0; i < lc_config.session_only_apn_allowlist_count; i++) {
                cJSON_AddItemToArray(so_arr,
                    cJSON_CreateString(lc_config.session_only_apn_allowlist[i]));
            }
            cJSON_AddItemToObject(root, "session_only_apn_allowlist", so_arr);
        }
    }
    cJSON_AddBoolToObject(root, "session_only_apn_allowlist_set",
            lc_config.session_only_apn_allowlist_set);
    {
        cJSON *sf_arr = cJSON_CreateArray();
        if (sf_arr) {
            int i;
            for (i = 0; i < lc_config.safe_cleanup_apn_allowlist_count; i++) {
                cJSON_AddItemToArray(sf_arr,
                    cJSON_CreateString(lc_config.safe_cleanup_apn_allowlist[i]));
            }
            cJSON_AddItemToObject(root, "safe_cleanup_apn_allowlist", sf_arr);
        }
    }
    cJSON_AddBoolToObject(root, "safe_cleanup_apn_allowlist_set",
            lc_config.safe_cleanup_apn_allowlist_set);
    {
        cJSON *or_arr = cJSON_CreateArray();
        if (or_arr) {
            int i;
            for (i = 0; i < lc_config.orphan_reconcile_apn_allowlist_count; i++) {
                cJSON_AddItemToArray(or_arr,
                    cJSON_CreateString(lc_config.orphan_reconcile_apn_allowlist[i]));
            }
            cJSON_AddItemToObject(root, "orphan_reconcile_apn_allowlist", or_arr);
        }
    }
    cJSON_AddBoolToObject(root, "orphan_reconcile_apn_allowlist_set",
            lc_config.orphan_reconcile_apn_allowlist_set);

    /* ORPHAN automatic not supported — always false */
    cJSON_AddBoolToObject(root, "orphan_automatic_supported", false);

    /* Minimum inactivity seconds */
    cJSON_AddNumberToObject(root, "minimum_inactivity_seconds",
            OCS_LIFECYCLE_MIN_INACTIVITY_SECONDS);

    /* Automatic IMSI scope */
    const char *mode_str = "deny_all";
    if (lc_config.automatic_imsi_mode == 1) mode_str = "allowlist";
    else if (lc_config.automatic_imsi_mode == 2) mode_str = "all";
    cJSON_AddStringToObject(root, "automatic_imsi_mode", mode_str);
    cJSON_AddNumberToObject(root, "automatic_imsi_scope_count",
            lc_config.automatic_imsi_allowlist_count);
    {
        cJSON *imsi_arr = cJSON_CreateArray();
        if (imsi_arr) {
            int i;
            for (i = 0; i < lc_config.automatic_imsi_allowlist_count; i++) {
                cJSON_AddItemToArray(imsi_arr,
                    cJSON_CreateString(lc_config.automatic_imsi_allowlist[i]));
            }
            cJSON_AddItemToObject(root, "automatic_imsi_allowlist", imsi_arr);
        }
    }
    /* Scope effective: true if mode allows any IMSI */
    bool scope_effective = (lc_config.automatic_imsi_mode == 2) ||
                           (lc_config.automatic_imsi_mode == 1 &&
                            lc_config.automatic_imsi_allowlist_count > 0);
    cJSON_AddBoolToObject(root, "automatic_scope_effective", scope_effective);

    /* Activation budget */
    {
        const char *ab_mode = "limited";
        if (lc_config.activation_budget_mode == 1) ab_mode = "unlimited";
        cJSON_AddStringToObject(root, "activation_budget_mode", ab_mode);
        cJSON_AddNumberToObject(root, "activation_max_cleanup_attempts",
                lc_config.activation_max_cleanup_attempts);

        cJSON *act = cJSON_CreateObject();
        if (act) {
            if (activation.active) {
                cJSON_AddStringToObject(act, "id", activation.activation_id);
                cJSON_AddNumberToObject(act, "attempted", activation.attempted);
                cJSON_AddNumberToObject(act, "claimed", activation.claimed);
                cJSON_AddNumberToObject(act, "processed", activation.processed);
                cJSON_AddNumberToObject(act, "failed", activation.failed);
                int rem = 0;
                if (lc_config.activation_budget_mode == 0) {
                    rem = lc_config.activation_max_cleanup_attempts - activation.attempted;
                    if (rem < 0) rem = 0;
                } else {
                    rem = -1;
                }
                cJSON_AddNumberToObject(act, "remaining", rem);
                cJSON_AddBoolToObject(act, "budget_exhausted",
                        activation.budget_exhausted);
            } else {
                cJSON_AddNullToObject(act, "id");
                cJSON_AddNumberToObject(act, "attempted", 0);
                cJSON_AddNumberToObject(act, "claimed", 0);
                cJSON_AddNumberToObject(act, "processed", 0);
                cJSON_AddNumberToObject(act, "failed", 0);
                cJSON_AddNumberToObject(act, "remaining",
                        lc_config.activation_budget_mode == 0 ?
                        lc_config.activation_max_cleanup_attempts : -1);
                cJSON_AddBoolToObject(act, "budget_exhausted", false);
            }
            cJSON_AddItemToObject(root, "activation", act);
        }
    }

    json = cJSON_PrintUnformatted(root);
    if (!json) goto end;

    len = strlen(json);
    if (len >= buflen) len = buflen - 1;
    memcpy(buf, json, len);
    buf[len] = '\0';

end:
    if (json) cJSON_free(json);
    if (root) cJSON_Delete(root);
    return len;
}
