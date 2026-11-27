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

#ifndef OCS_SESSION_LIFECYCLE_H
#define OCS_SESSION_LIFECYCLE_H

#include "ogs-core.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Session age classification based on inactivity duration.
 *   FRESH:       inactivity <= MIN_INACTIVITY_SECONDS (600s)
 *   SUSPECT:     MIN_INACTIVITY_SECONDS < inactivity <= inactivity_timeout
 *   STALE:       inactivity_timeout < inactivity <= very_stale_timeout
 *   VERY_STALE:  inactivity > very_stale_timeout
 */
typedef enum ocs_lifecycle_class_e {
    OCS_LIFECYCLE_FRESH = 0,
    OCS_LIFECYCLE_SUSPECT,
    OCS_LIFECYCLE_STALE,
    OCS_LIFECYCLE_VERY_STALE,
} ocs_lifecycle_class_t;

/*
 * Cleanup decision for a candidate session.
 */
typedef enum ocs_cleanup_decision_e {
    OCS_CLEANUP_SAFE = 0,          /* Reservation + session can be safely closed */
    OCS_CLEANUP_SESSION_ONLY,      /* No active reservation, close session only */
    OCS_CLEANUP_BLOCKED,           /* Account anomaly prevents auto-close */
    OCS_CLEANUP_ALREADY_CLOSED,    /* Session already closed */
    OCS_CLEANUP_PENDING_CONFIRMATION, /* Stale but consecutive count not reached */
    OCS_CLEANUP_ORPHAN_RECONCILE,  /* Orphan reservation not in balance, metadata-only fix */
} ocs_cleanup_decision_t;

/*
 * Reason for BLOCKED decision.
 */
typedef enum ocs_blocked_reason_e {
    OCS_BLOCKED_NONE = 0,
    OCS_BLOCKED_ACTIVE_RESERVATION_NOT_IN_BALANCE,
    OCS_BLOCKED_BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION,
    OCS_BLOCKED_BALANCE_INVARIANT_MISMATCH,
    OCS_BLOCKED_DUPLICATE_ACTIVE_RESERVATION,
    OCS_BLOCKED_MISSING_ACTIVITY_TIMESTAMP,
    OCS_BLOCKED_SUBSCRIBER_RESERVATION_PARTITION_MISMATCH,
    OCS_BLOCKED_APN_NOT_ALLOWED_FOR_CLEANUP,               /* legacy v1 */
    OCS_BLOCKED_MISSING_SESSION_APN,
    OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SESSION_ONLY,           /* v2 */
    OCS_BLOCKED_APN_NOT_ALLOWED_FOR_SAFE_CLEANUP,           /* v2 */
    OCS_BLOCKED_APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE,       /* v2 */
    OCS_BLOCKED_APN_POLICY_MARKER_MISSING,
    OCS_BLOCKED_APN_POLICY_CHANGED,
    OCS_BLOCKED_SESSION_APN_CHANGED,
    OCS_BLOCKED_CLEANUP_DECISION_CHANGED,
    OCS_BLOCKED_SESSION_STATE_STAGE_MISMATCH,
    OCS_BLOCKED_POLICY_DISABLED,
    OCS_BLOCKED_POLICY_AUTOMATIC_DISABLED,
} ocs_blocked_reason_t;

/*
 * Close reason for lifecycle events.
 */
typedef enum ocs_close_reason_e {
    OCS_CLOSE_INACTIVITY_TIMEOUT = 0,
    OCS_CLOSE_MAX_LIFETIME,
    OCS_CLOSE_FUI_GRACE_TIMEOUT,
    OCS_CLOSE_ORPHAN_RESERVATION_RECONCILE,
} ocs_close_reason_t;

/*
 * Cleanup execution stage for crash recovery.
 * Tracks progress through the cleanup pipeline so interrupted
 * cleanups can be resumed from the last successful step.
 */
typedef enum ocs_cleanup_stage_e {
    OCS_CLEANUP_STAGE_NONE = 0,
    OCS_CLEANUP_STAGE_CLAIMED,
    OCS_CLEANUP_STAGE_RESERVATION_CLOSED,
    OCS_CLEANUP_STAGE_ORPHAN_RESERVATION_INVALIDATED,
    OCS_CLEANUP_STAGE_BALANCE_UPDATED,
    OCS_CLEANUP_STAGE_SESSION_CLOSED,
    OCS_CLEANUP_STAGE_EVENT_WRITTEN,
} ocs_cleanup_stage_t;

/*
 * Confirmation domain: separates dry-run observation from real execution.
 * OBSERVE counters cannot authorize EXECUTE actions.
 */
typedef enum ocs_lifecycle_confirmation_domain_e {
    OCS_LIFECYCLE_CONFIRMATION_NONE = 0,    /* startup scan — no counting */
    OCS_LIFECYCLE_CONFIRMATION_OBSERVE,     /* periodic dry-run */
    OCS_LIFECYCLE_CONFIRMATION_EXECUTE,     /* periodic write */
} ocs_lifecycle_confirmation_domain_t;

/*
 * Cleanup plan for a single session.
 */
typedef struct ocs_cleanup_plan_s {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char state[16];
    char created_at[32];
    char last_activity_at[32];

    int64_t age_seconds;            /* now - last_activity_at */
    int64_t lifetime_seconds;       /* now - created_at */

    ocs_lifecycle_class_t classification;
    ocs_close_reason_t close_reason;
    ocs_cleanup_decision_t decision;
    ocs_blocked_reason_t blocked_reason;

    int active_reservation_count;       /* target session only */
    int64_t active_reservation_bytes;   /* target session only */

    /* Subscriber-level reservation partition (all active reservations for IMSI) */
    int subscriber_active_reservation_count;
    int64_t subscriber_active_reserved_sum;
    int non_target_active_reservation_count;
    int64_t non_target_active_reserved_sum;

    int64_t balance_data_reserved;
    int64_t balance_data_available;
    bool balance_invariant_ok;
    bool reservation_sum_matches_balance;       /* subscriber sum == balance */
    bool reservation_partition_matches;          /* non_target_sum == balance */

    int64_t planned_released_bytes;
    int consecutive_stale_count;    /* in-memory consecutive stale scan count */

    /* Confirmation domain and fingerprint (SHA-256) */
    ocs_lifecycle_confirmation_domain_t confirmation_domain;
    uint8_t fingerprint_sha256[32]; /* SHA-256 digest of candidate state */

    /* APN gate fields */
    char normalized_apn[100];       /* lowercase, trimmed APN */
    bool cleanup_apn_allowed;       /* true if APN is in allowlist */
    char cleanup_apn_policy_name[64]; /* which allowlist was used */
    int cleanup_apn_policy_version;   /* 1=legacy, 2=decision-level */
} ocs_cleanup_plan_t;

/*
 * Scan summary from the last lifecycle scan.
 */
typedef struct ocs_lifecycle_summary_s {
    bool enabled;
    bool dry_run;
    bool periodic_scan;
    char last_scan_at[32];

    int scanned;
    int fresh;
    int suspect;
    int stale;
    int very_stale;
    int safe;
    int session_only;
    int blocked;
    int already_closed;
    int pending_confirmation;
    int confirmed_candidates;
    int orphan_reconcile;
    int64_t planned_release_bytes;

    /* Execution budget tracking */
    int cleanup_attempted;
    int cleanup_claimed;
    int cleanup_processed;
    int cleanup_failed;
    int cleanup_deferred;

    /* Activation budget tracking */
    int activation_budget_mode;         /* 0=limited, 1=unlimited */
    int activation_max_cleanup_attempts;
    int activation_attempted;
    int activation_claimed;
    int activation_processed;
    int activation_failed;
    int activation_remaining;
    bool activation_budget_exhausted;
    char activation_id[32];             /* current activation UUID */
} ocs_lifecycle_summary_t;

/*
 * Lifecycle configuration.
 */
typedef struct ocs_lifecycle_config_s {
    int schema_version;             /* 0=unspecified(v1), 2=v2 */
    char config_source[16];         /* "v1_legacy" or "v2" */
    char config_schema[16];         /* "unified" for canonical config */
    int legacy_fields_mapped;       /* count of deprecated v1 fields mapped */
    bool enabled;
    bool dry_run;
    bool startup_scan;
    bool periodic_scan;
    bool allow_manual_cleanup;  /* default false; enables single-session cleanup CLI */
    bool auto_cleanup_enabled;  /* default false; enables periodic auto-cleanup */
    bool auto_cleanup_safe;     /* default true; allow SAFE auto-cleanup */
    bool auto_cleanup_session_only; /* default true; allow SESSION_ONLY auto-cleanup */
    bool startup_cleanup;       /* default false; allow cleanup on startup */
    int initial_periodic_delay; /* seconds, default 300; delay first periodic scan after startup */
    int inactivity_timeout;     /* seconds, default 3600 */
    int very_stale_timeout;     /* seconds, default 86400 */
    int max_lifetime;           /* seconds, default 86400 */
    int fui_grace_timeout;      /* seconds, default 300 */
    int scan_interval;          /* seconds, default 600 */
    int max_cleanup_per_scan;   /* default 1 */
    int cleanup_cooldown;       /* seconds, default 30 */
    int blocked_backoff;        /* seconds, default 3600 */
    int closing_recovery_timeout; /* seconds, default 300 */
    int consecutive_stale_scans_required; /* default 2; consecutive stale scans before auto-cleanup */
    bool allow_orphan_reconciliation; /* default false; allow orphan reservation reconcile */
    bool session_only_enabled;      /* v2: policy.enabled for SESSION_ONLY */
    bool safe_enabled;              /* v2: policy.enabled for SAFE */
    char auto_cleanup_test_prefix[64]; /* test prefix for isolation */
    char cleanup_apn_allowlist[16][100]; /* max 16 APNs, each max 100 bytes */
    int cleanup_apn_allowlist_count;    /* number of entries in allowlist */

    /* Decision-level APN allowlists (v2) */
    char session_only_apn_allowlist[16][100];
    int session_only_apn_allowlist_count;
    bool session_only_apn_allowlist_set;      /* true if explicitly configured */
    char safe_cleanup_apn_allowlist[16][100];
    int safe_cleanup_apn_allowlist_count;
    bool safe_cleanup_apn_allowlist_set;
    char orphan_reconcile_apn_allowlist[16][100];
    int orphan_reconcile_apn_allowlist_count;
    bool orphan_reconcile_apn_allowlist_set;
    int apn_policy_version;                   /* 1=legacy, 2=decision-level */

    /* Automatic IMSI scope (v2) — three modes: deny_all=0, allowlist=1, all=2 */
    int automatic_imsi_mode;                  /* 0=deny_all, 1=allowlist, 2=all */
    bool automatic_imsi_mode_set;             /* true if explicit mode in config */
    char automatic_imsi_allowlist[64][16];    /* max 64 IMSIs, each max 16 bytes */
    int automatic_imsi_allowlist_count;

    /* ORPHAN automatic flag (v2) — currently not supported */
    bool auto_cleanup_orphan;

    /* Activation budget (v2) — limits total cleanups per activation window */
    int activation_budget_mode;         /* 0=limited, 1=unlimited */
    int activation_max_cleanup_attempts; /* max cleanup attempts per activation */
} ocs_lifecycle_config_t;

/*
 * Run a full lifecycle scan of all active Gy sessions.
 * If dry_run is true, no database writes are performed.
 * domain controls confirmation behavior:
 *   NONE: startup scan, no confirmation tracking
 *   OBSERVE: periodic dry-run, tracks confirmation
 *   EXECUTE: periodic write, tracks confirmation and executes
 * Returns true if scan completed successfully.
 */
bool ocs_session_lifecycle_scan(bool dry_run,
        ocs_lifecycle_confirmation_domain_t domain);

/*
 * Get the summary from the last scan.
 */
const ocs_lifecycle_summary_t *ocs_session_lifecycle_get_summary(void);

/*
 * Get the lifecycle configuration.
 */
const ocs_lifecycle_config_t *ocs_session_lifecycle_get_config(void);

/*
 * Initialize lifecycle module (parse config, etc).
 * Called during OCS startup.
 */
void ocs_session_lifecycle_init(void);

/*
 * Run startup scan if configured.
 * Called after MongoDB is initialized.
 */
void ocs_session_lifecycle_startup_scan(void);

/*
 * Dump lifecycle info as JSON for HTTP endpoint.
 */
struct MHD_Connection;
size_t ocs_dump_session_lifecycle_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

/*
 * Periodic lifecycle scan with auto-cleanup.
 * Called from the lifecycle timer callback.
 * Respects all safety gates: enabled, dry_run, periodic_scan,
 * auto_cleanup_enabled, initial_periodic_delay, cleanup_cooldown.
 */
void ocs_session_lifecycle_periodic_scan(void);

/*
 * Record the startup time for grace period enforcement.
 * Called once after OCS initialization completes.
 */
void ocs_session_lifecycle_set_startup_time(void);

/*
 * Finalize lifecycle module (stop timer, free resources).
 * Called during OCS shutdown.
 */
void ocs_session_lifecycle_final(void);

/*
 * Check if activation budget allows another cleanup attempt.
 * Returns true if budget allows, false if exhausted.
 */
bool ocs_session_lifecycle_activation_budget_allows(void);

/*
 * Consume one activation budget slot.
 * Called before attempting a cleanup claim.
 */
void ocs_session_lifecycle_activation_budget_consume(void);

/*
 * Record activation budget claim result.
 * claimed=true if the cleanup was successfully claimed.
 */
void ocs_session_lifecycle_activation_budget_record(bool claimed);

/*
 * Get current activation state as JSON string.
 * Caller must free the returned string with cJSON_free().
 */
char *ocs_session_lifecycle_get_activation_json(void);

/*
 * Parse session_lifecycle config block from YAML.
 * Called from ocs_context_parse_config.
 */
int ocs_session_lifecycle_parse_config(void *yaml_iter);

#ifdef __cplusplus
}
#endif

#endif /* OCS_SESSION_LIFECYCLE_H */
