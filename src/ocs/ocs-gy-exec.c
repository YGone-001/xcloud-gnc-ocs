/*
 * Multi-service Gy financial execution.
 *
 * One CCR may carry several services. Each service settles its own reservation
 * and authorizes its own grant, in canonical identity order, with a durable
 * whole-request outcome recording every step.
 */
#include <stdio.h>
#include <string.h>

#include "ogs-core.h"

#include "ocs-gy-exec.h"
#include "ocs-gy-service.h"

static void (*gy_exec_hook)(const char *point);

void ocs_gy_exec_set_test_hook(void (*hook)(const char *point))
{
    gy_exec_hook = hook;
}

static void gy_exec_point(const char *point)
{
    if (gy_exec_hook)
        gy_exec_hook(point);
}

static int hash_canonical(const char *canonical,
        char out[OCS_GY_OUTCOME_ID_LEN])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    int i;

    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, digest);
    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
    return 0;
}

int ocs_gy_request_fingerprint(const ocs_gy_request_t *req,
        char out[OCS_GY_OUTCOME_ID_LEN])
{
    char keys[OCS_GY_MAX_SERVICE_GROUPS][OCS_GY_SERVICE_KEY_LEN];
    int order[OCS_GY_MAX_SERVICE_GROUPS];
    char canonical[4096];
    size_t used_len = 0;
    int i, j;

    if (!req || !out)
        return -1;

    for (i = 0; i < req->count; i++) {
        if (ocs_gy_service_id_key(&req->groups[i].service, keys[i],
                    sizeof(keys[i])) != 0)
            return -1;
        order[i] = i;
    }
    /* Insertion sort by canonical key: order independent, bounded, no qsort
     * callback needed for a maximum of eight entries. */
    for (i = 1; i < req->count; i++) {
        int cur = order[i];
        for (j = i - 1; j >= 0 &&
                strcmp(keys[order[j]], keys[cur]) > 0; j--)
            order[j + 1] = order[j];
        order[j + 1] = cur;
    }

    canonical[0] = '\0';
    for (i = 0; i < req->count; i++) {
        const ocs_gy_service_group_t *g = &req->groups[order[i]];
        int n = snprintf(canonical + used_len,
                sizeof(canonical) - used_len,
                "%s|rq:%d:%llu|us:%d:%llu;",
                keys[order[i]], g->requested_present ? 1 : 0,
                (unsigned long long)g->requested_octets,
                g->used_total_present ? 1 : 0,
                (unsigned long long)g->used_total);
        if (n < 0 || (size_t)n >= sizeof(canonical) - used_len)
            return -1;
        used_len += (size_t)n;
    }
    return hash_canonical(canonical, out);
}

static int canonical_order(const ocs_gy_request_t *req, int *order)
{
    char keys[OCS_GY_MAX_SERVICE_GROUPS][OCS_GY_SERVICE_KEY_LEN];
    int i, j;

    for (i = 0; i < req->count; i++) {
        if (ocs_gy_service_id_key(&req->groups[i].service, keys[i],
                    sizeof(keys[i])) != 0)
            return -1;
        order[i] = i;
    }
    for (i = 1; i < req->count; i++) {
        int cur = order[i];
        for (j = i - 1; j >= 0 &&
                strcmp(keys[order[j]], keys[cur]) > 0; j--)
            order[j + 1] = order[j];
        order[j + 1] = cur;
    }
    return 0;
}

static void fill_pending_group(ocs_db_gy_group_t *dst,
        const ocs_gy_service_group_t *src, const char *imsi,
        const char *session_id, uint32_t cc_request_type,
        uint32_t cc_request_number)
{
    memset(dst, 0, sizeof(*dst));
    if (ocs_gy_service_id_key(&src->service, dst->service_key,
                sizeof(dst->service_key)) != 0)
        dst->service_key[0] = '\0';
    dst->rating_group = src->service.rating_group;
    dst->service_identifier = src->service.service_identifier;
    dst->rating_group_present = src->service.rating_group_present ? 1 : 0;
    dst->service_identifier_present =
            src->service.service_identifier_present ? 1 : 0;
    dst->requested_octets = (int64_t)src->requested_octets;
    dst->requested_present = src->requested_present ? 1 : 0;
    dst->used_octets = (int64_t)src->used_total;
    dst->used_present = src->used_total_present ? 1 : 0;
    dst->service_state = 0;
    dst->result_code = 0;

    ocs_gy_mutation_id(imsi, session_id, &src->service,
            cc_request_type == 3 ? "release" : "settle",
            cc_request_type, cc_request_number, dst->mutation_id);
    ocs_gy_usage_id(imsi, session_id, &src->service,
            cc_request_type, cc_request_number, dst->usage_id);
    (void)ocs_gy_usage_fingerprint(imsi, session_id, &src->service,
            cc_request_type, cc_request_number,
            src->used_total, src->used_total_present ? 1 : 0,
            src->requested_octets, src->requested_present ? 1 : 0,
            dst->usage_fingerprint);
}

/*
 * Persist the Usage row of a settled UPDATE service that receives no new
 * grant. Settlement is a durable financial effect; losing its Usage evidence
 * because the follow-up authorization was refused (schema unavailable, zero
 * quota, no balance, no tariff) would leave an unreconciled debit.
 */
static int gy_persist_update_usage(const char *session_id, const char *imsi,
        const char *apn, uint32_t cc_request_type, uint32_t cc_request_number,
        ocs_db_gy_group_t *row)
{
    return ocs_db_insert_usage_with_cca(session_id, imsi, apn,
            (int)cc_request_type, (int)cc_request_number,
            0, 0, (uint64_t)row->used_octets,
            row->charging_type[0] ? row->charging_type : "data_volume",
            (int)row->result_code, (uint64_t)row->granted_octets,
            row->validity_time, row->final_unit, row->final_unit_action,
            row->rating_group, row->rating_group_present,
            row->service_identifier, row->service_identifier_present,
            row->rule_id);
}

ocs_gy_exec_rc_t ocs_gy_execute_multi(const ocs_gy_request_t *req,
        const char *imsi, const char *session_id, const char *apn,
        uint32_t cc_request_type, uint32_t cc_request_number,
        ocs_db_gy_outcome_t *outcome)
{
    ocs_db_gy_outcome_t pending;
    ocs_db_gy_outcome_t existing;
    ocs_db_outcome_rc_t orc;
    ocs_db_subscriber_t subscriber;
    ocs_db_tariff_plan_t plan;
    ocs_db_balance_t balance;
    char request_id[OCS_GY_OUTCOME_ID_LEN];
    char fingerprint[OCS_GY_OUTCOME_ID_LEN];
    int order[OCS_GY_MAX_SERVICE_GROUPS];
    int i;
    int all_done = 1;
    int resuming = 0;
    int usage_pending = 0;
    int plan_ok = 1;

    if (!req || !imsi || !session_id || !apn || !outcome)
        return OCS_GY_EXEC_ERROR;
    if (req->count <= 0 || req->count > OCS_GY_OUTCOME_MAX_GROUPS)
        return OCS_GY_EXEC_ERROR;

    {
        int owner_conflict = ocs_db_session_owner_conflict(session_id, imsi);
        if (owner_conflict > 0) {
            ogs_error("[ocs] session identity owned by another subscriber: "
                      "session=%s imsi=%s", session_id, imsi);
            return OCS_GY_EXEC_CONFLICT;
        }
        if (owner_conflict < 0)
            return OCS_GY_EXEC_ERROR;
    }

    ocs_gy_request_id(imsi, session_id, cc_request_type,
            cc_request_number, request_id);
    if (ocs_gy_request_fingerprint(req, fingerprint) != 0)
        return OCS_GY_EXEC_ERROR;

    /* Durable replay or conflicting reuse of the same request identity. */
    orc = ocs_db_gy_outcome_load(request_id, &existing);
    if (orc == OCS_DB_OUTCOME_ERROR)
        return OCS_GY_EXEC_ERROR;
    if (orc == OCS_DB_OUTCOME_EXISTS) {
        if (!strcmp(existing.fingerprint, fingerprint)) {
            /*
             * A completed outcome - including a rejected one - must replay its
             * stored answer. Only state 0 is an interrupted execution that may
             * be resumed. Treating a completed rejection as resumable used to
             * re-finish it as 2001 on retransmission.
             */
            if (existing.state >= 1 && existing.state != 3) {
                /*
                 * A successful COMPLETE Update may still carry the exact
                 * renewal admission token created before the original
                 * execution (for example an older daemon completed the
                 * stored answer without retiring it).  Retire only that
                 * proven own token; ordinary historical COMPLETE replay
                 * without residual tokens takes the no-op fast path.
                 */
                if (cc_request_type == 2 && existing.state == 1 &&
                        existing.cca_result == 2001) {
                    int rrc = ocs_db_recover_completed_renew_admissions(
                            imsi, session_id, apn, request_id);

                    if (rrc != OGS_OK)
                        ogs_warn("[ocs] completed replay residual renewal "
                                 "admission not retired: request=%s rc=%d",
                                request_id, rrc);
                }
                *outcome = existing;
                ogs_info("[ocs] multi-service replay: request=%s state=%d",
                        request_id, existing.state);
                return OCS_GY_EXEC_REPLAY;
            }
            /*
             * State 0 is an interruption before the outcome was finalized.
             * State 3 is an explicit quarantine: the financial effect is
             * durable but a Usage row could not be represented (for example a
             * schema regression after admission). Both are resumable so the
             * missing evidence can be completed without repeating the effect.
             */
            resuming = 1;
            ogs_warn("[ocs] multi-service resume: request=%s state=%d "
                     "usage_pending=%s", request_id, existing.state,
                    existing.state == 3 ? "yes" : "no");
        } else {
            ogs_error("[ocs] multi-service request id reused with a "
                      "different payload: request=%s", request_id);
            return OCS_GY_EXEC_CONFLICT;
        }
    }

    /*
     * Multi-service new-admission preflight.
     *
     * A new INITIAL may only be financially executed if every service of it
     * can be represented afterwards. A verified service-aware unique index is
     * required: a missing index provides no durable identity, and a legacy or
     * dual index rejects the second row. Refusal happens before any mutation,
     * including the outcome document, so it leaves nothing to recover.
     *
     * UPDATE and TERMINATION must still settle what was already admitted. They
     * are not refused here; the grant loop withholds new grants when the
     * contract is unavailable, and Usage persistence that cannot be represented
     * is quarantined for retry instead of being reported as settled evidence.
     */
    if (req->count > 1)
        ocs_db_refresh_usage_schema();
    if (req->count > 1 && !ocs_db_usage_multi_ready() && !resuming &&
        cc_request_type == 1) {
        ogs_error("[ocs] multi-service INITIAL refused: no verified "
                 "service-aware Usage index (state=%d, services=%d) imsi=%s "
                 "session=%s type=%d number=%d",
                ocs_db_usage_schema_state(), req->count, imsi, session_id,
                (int)cc_request_type, (int)cc_request_number);
        return OCS_GY_EXEC_SCHEMA;
    }
    if (req->count > 1 && !ocs_db_usage_multi_ready())
        ogs_warn("[ocs] multi-service settlement-only: new grants withheld "
                 "(schema state=%d) imsi=%s session=%s type=%d number=%d",
                ocs_db_usage_schema_state(), imsi, session_id,
                (int)cc_request_type, (int)cc_request_number);

    if (ocs_db_find_subscriber_by_imsi(imsi, &subscriber) != OGS_OK) {
        ogs_warn("[ocs] multi-service subscriber not found: imsi=%s", imsi);
        return OCS_GY_EXEC_UNAVAILABLE;
    }
    /*
     * Only a new session is gated on subscriber eligibility. CCR-U/CCR-T do
     * not re-check status: an already authorized session must still settle
     * its usage after the subscription is suspended.
     */
    if (cc_request_type == 1 && !ocs_db_subscriber_is_active(&subscriber)) {
        ogs_warn("[ocs] multi-service subscriber not active: imsi=%s "
                 "status=%s", imsi, subscriber.status);
        return OCS_GY_EXEC_UNAVAILABLE;
    }
    if (ocs_db_find_tariff_plan(subscriber.plan_id, &plan) != OGS_OK) {
        /*
         * A missing plan must not block settlement of an existing grant:
         * historical usage is settled from the reservation snapshot. Only
         * new authorization is refused.
         */
        ogs_warn("[ocs] plan not found, settlement only: imsi=%s plan=%s",
                imsi, subscriber.plan_id);
        memset(&plan, 0, sizeof(plan));
        plan_ok = 0;
    }

    memset(&pending, 0, sizeof(pending));
    if (resuming) {
        pending = existing;
    } else {
    ogs_cpystrn(pending.request_id, request_id, sizeof(pending.request_id));
    ogs_cpystrn(pending.fingerprint, fingerprint, sizeof(pending.fingerprint));
    ogs_cpystrn(pending.session_id, session_id, sizeof(pending.session_id));
    ogs_cpystrn(pending.imsi, imsi, sizeof(pending.imsi));
    ogs_cpystrn(pending.apn, apn, sizeof(pending.apn));
    pending.cc_request_type = cc_request_type;
    pending.cc_request_number = cc_request_number;
    pending.group_count = req->count;
    pending.state = 0;

    for (i = 0; i < req->count; i++)
        fill_pending_group(&pending.groups[i], &req->groups[i], imsi,
                session_id, cc_request_type, cc_request_number);
    }

    if (canonical_order(req, order) != 0)
        return OCS_GY_EXEC_ERROR;

    if (!resuming) {
    orc = ocs_db_gy_outcome_begin(&pending);
    if (orc == OCS_DB_OUTCOME_EXISTS) {
        if (ocs_db_gy_outcome_load(request_id, &existing) !=
                OCS_DB_OUTCOME_EXISTS)
            return OCS_GY_EXEC_ERROR;
        if (strcmp(existing.fingerprint, fingerprint) != 0)
            return OCS_GY_EXEC_CONFLICT;
        *outcome = existing;
        return existing.state == 1 ? OCS_GY_EXEC_REPLAY : OCS_GY_EXEC_ERROR;
    }
    if (orc != OCS_DB_OUTCOME_OK)
        return OCS_GY_EXEC_ERROR;

    gy_exec_point("after-outcome-begin");
    }

    if (cc_request_type == 1 || cc_request_type == 2) {
        if (ocs_db_find_balance_by_imsi(imsi, &balance) != OGS_OK) {
            (void)ocs_db_gy_outcome_finish(request_id, 5012, 2);
            return OCS_GY_EXEC_UNAVAILABLE;
        }
    } else {
        memset(&balance, 0, sizeof(balance));
    }

    for (i = 0; i < req->count; i++) {
        const ocs_gy_service_group_t *g = &req->groups[order[i]];
        ocs_db_gy_group_t *row = &pending.groups[order[i]];
        ocs_db_tariff_rule_t rule;
        ocs_db_tariff_decision_t decision;
        ocs_tariff_select_status_t sel;
        ocs_gy_grant_policy_t policy;
        int64_t new_available = 0;
        int exhausted = 0;
        int settle_rc;
        int settled_already = 0;
        int pre_rule_valid = 0;

        row->result_code = 2001;

        if (resuming && row->service_state >= 1) {
            /*
             * The service was already settled (or granted) before the worker
             * died. Settled financial state is durable, but the usage record is
             * written after it, so an interruption in between would lose that
             * usage permanently. The insert is idempotent (unique key on
             * session, request type and number): a completed service reports a
             * duplicate and nothing changes.
             *
             * service_state 3 is a recorded failure, not a completion; keeping
             * all_done false prevents a retry from turning it into 2001.
             */
            if (row->service_state == 3)
                all_done = 0;
            /*
             * An UPDATE interrupted between settlement and the new grant has
             * service_state 1 with no grant from this request. It must not be
             * skipped: settlement already happened, but the authorisation was
             * never issued. Adoption below handles the other crash ordering
             * (grant committed, group row not stored).
             */
            if (cc_request_type == 2 && row->service_state == 1) {
                int64_t adopted = 0;
                int granted_by_this = 0;

                if (ocs_db_active_reservation_granted_by(session_id, apn,
                            g->service.rating_group,
                            g->service.rating_group_present,
                            g->service.service_identifier,
                            g->service.service_identifier_present,
                            "UPDATE", (int)cc_request_number,
                            &adopted, &granted_by_this) == OGS_OK &&
                    granted_by_this && adopted > 0) {
                    row->granted_octets = adopted;
                    row->service_state = 2;
                    if (cc_request_type != 1 &&
                        ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                                (int)cc_request_type, (int)cc_request_number,
                                0, 0, (uint64_t)row->used_octets,
                                row->charging_type[0] ?
                                    row->charging_type : "unknown",
                                (int)row->result_code,
                                (uint64_t)row->granted_octets,
                                row->validity_time, row->final_unit,
                                row->final_unit_action,
                                row->rating_group, row->rating_group_present,
                                row->service_identifier,
                                row->service_identifier_present,
                                row->rule_id) != OGS_OK) {
                        usage_pending = 1;
                        all_done = 0;
                    }
                    (void)ocs_db_gy_outcome_store_group(request_id,
                            order[i], row);
                    continue;
                }
                settled_already = 1;
            } else if (cc_request_type == 2 || cc_request_type == 3) {
                int urc = ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                        (int)cc_request_type, (int)cc_request_number,
                        0, 0, (uint64_t)row->used_octets,
                        row->charging_type[0] ? row->charging_type : "unknown",
                        (int)row->result_code,
                        (uint64_t)row->granted_octets,
                        row->validity_time, row->final_unit,
                        row->final_unit_action,
                        row->rating_group, row->rating_group_present,
                        row->service_identifier,
                        row->service_identifier_present,
                        row->rule_id);

                if (urc != OCS_DB_INSERT_OK &&
                    urc != OCS_DB_INSERT_DUPLICATE) {
                    /*
                     * The financial effect is already durable; only its Usage
                     * row is missing. Keep the service state as completed so a
                     * retry performs the idempotent insert and then finishes,
                     * and mark the outcome quarantined rather than claiming
                     * the evidence was persisted.
                     */
                    usage_pending = 1;
                    all_done = 0;
                    (void)ocs_db_gy_outcome_store_group(request_id,
                            order[i], row);
                }
            }
            continue;
        }

        if (resuming) {
            int64_t existing_reserved = 0;
            int granted_by_this = 0;
            int renew_pending = 0;

            /*
             * A protocol-5 renewal may have created its target reservation
             * before the source finish/crash boundary. Resume the source
             * settlement through the renewal path; adopting the target here
             * would strand the source receipt and the renewal admission.
             */
            if (cc_request_type == 2) {
                renew_pending = ocs_db_gy_renew_operation_present(imsi,
                        session_id, apn,
                        g->service.rating_group,
                        g->service.rating_group_present,
                        g->service.service_identifier,
                        g->service.service_identifier_present,
                        row->mutation_id, row->usage_fingerprint);
                if (renew_pending < 0)
                    return OCS_GY_EXEC_ERROR;
            }
            if (!renew_pending &&
                ocs_db_active_reservation_granted_by(session_id, apn,
                        g->service.rating_group,
                        g->service.rating_group_present,
                        g->service.service_identifier,
                        g->service.service_identifier_present,
                        cc_request_type == 1 ? "INITIAL" : "UPDATE",
                        (int)cc_request_number,
                        &existing_reserved, &granted_by_this) == OGS_OK &&
                granted_by_this && existing_reserved > 0) {
                /* The grant by this request was committed before the crash. */
                row->granted_octets = existing_reserved;
                row->service_state = 2;
                if (cc_request_type != 1 &&
                    ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                            (int)cc_request_type, (int)cc_request_number,
                            0, 0, (uint64_t)row->used_octets,
                            row->charging_type[0] ?
                                row->charging_type : "unknown",
                            (int)row->result_code,
                            (uint64_t)row->granted_octets,
                            row->validity_time, row->final_unit,
                            row->final_unit_action,
                            row->rating_group, row->rating_group_present,
                            row->service_identifier,
                            row->service_identifier_present,
                            row->rule_id) != OGS_OK) {
                    usage_pending = 1;
                    all_done = 0;
                }
                if (ocs_db_gy_outcome_store_group(request_id, order[i],
                            row) != OGS_OK)
                    all_done = 0;
                continue;
            }
        }

        /*
         * Pre-select the Update tariff/policy so a positive renewal can carry
         * the old remainder and allocate the new grant in one durable step.
         */
        if (cc_request_type == 2 && plan_ok) {
            sel = ocs_db_select_tariff_rule_u32(subscriber.plan_id,
                    g->service.apn, g->service.rating_group,
                    g->service.rating_group_present,
                    g->service.service_identifier,
                    g->service.service_identifier_present,
                    &rule, &decision);
            if (sel == OCS_TARIFF_SELECT_OK) {
                policy = ocs_gy_resolve_grant(&plan, &rule,
                        decision.rule_quota_present ? true : false,
                        decision.rule_validity_present ? true : false);
                if (policy.valid &&
                    !strcmp(rule.charging_type, "data_volume"))
                    pre_rule_valid = 1;
            }
        }

        /* 1. Settle the previous reservation of this service, if any. */
        if (!settled_already && (cc_request_type == 2 || cc_request_type == 3)) {
            int hold_mode = 0;

            /*
             * Nchf termination hold.  When an Update will not be able to
             * authorize a positive grant (policy/schema/session refusal), the
             * unspent entitlement must stay reserved as a bounded non-forwarding
             * HOLD until the terminating Release reports final usage instead of
             * being returned to available for another session.
             */
            if (req->chf_identified && cc_request_type == 2) {
                int can_grant = 1;
                char sstate[24] = "";
                ocs_db_tariff_rule_t pre_rule;
                ocs_db_tariff_decision_t pre_dec;
                ocs_gy_grant_policy_t pre_policy;
                ocs_tariff_select_status_t pre_sel;

                if (req->count > 1 && !ocs_db_usage_multi_ready())
                    can_grant = 0;
                if (can_grant &&
                    (ocs_db_get_session_state(session_id, sstate,
                         sizeof(sstate)) != OGS_OK ||
                     strcmp(sstate, "active") != 0))
                    can_grant = 0;
                if (can_grant && plan_ok) {
                    pre_sel = ocs_db_select_tariff_rule_u32(subscriber.plan_id,
                            g->service.apn, g->service.rating_group,
                            g->service.rating_group_present,
                            g->service.service_identifier,
                            g->service.service_identifier_present,
                            &pre_rule, &pre_dec);
                    if (pre_sel != OCS_TARIFF_SELECT_OK)
                        can_grant = 0;
                    else if (strcmp(pre_rule.charging_type, "data_volume") != 0)
                        can_grant = 0;
                    else {
                        pre_policy = ocs_gy_resolve_grant(&plan, &pre_rule,
                                pre_dec.rule_quota_present ? true : false,
                                pre_dec.rule_validity_present ? true : false);
                        if (!pre_policy.valid || pre_policy.grant <= 0)
                            can_grant = 0;
                    }
                } else if (can_grant) {
                    can_grant = 0;
                }
                if (!can_grant)
                    hold_mode = 1;
            }

            if (cc_request_type == 2 && pre_rule_valid &&
                    (!req->chf_identified || hold_mode == 0)) {
                ocs_db_renew_request_t renew_req;
                ocs_db_renew_result_t renew_res;
                int renew_rc;

                memset(&renew_req, 0, sizeof(renew_req));
                renew_req.desired_grant = policy.grant;
                renew_req.grant_type = "UPDATE";
                renew_req.grant_number = (int)cc_request_number;
                renew_req.rule_id = rule.rule_id;
                renew_req.charging_type = rule.charging_type;
                renew_req.unit = rule.unit;
                renew_req.validity_time = (int32_t)policy.validity_time;
                renew_req.result_code = 2001;
                renew_req.final_unit = policy.grant > 0 ? 0 : 1;
                renew_req.final_unit_action = 0;

                renew_rc = ocs_db_renew_active_reservation_by_service_identified(
                        imsi, session_id, apn,
                        g->service.rating_group,
                        g->service.rating_group_present,
                        g->service.service_identifier,
                        g->service.service_identifier_present,
                        g->used_total,
                        row->mutation_id, row->usage_fingerprint,
                        &renew_req, req->chf_identified ? 1 : 0,
                        &new_available, &exhausted, &renew_res);
                if (renew_rc == OCS_DB_SETTLE_RECOVERY_PENDING) {
                    /*
                     * The financial settlement is durable, but its renewal
                     * admission or cleanup could not be retired yet. Leave
                     * the outcome resumable instead of marking a temporary
                     * internal failure as a permanent rejection.
                     */
                    ogs_warn("[ocs] renewal recovery pending: imsi=%s "
                             "session=%s service=%s type=%d number=%d",
                            imsi, session_id, row->service_key,
                            (int)cc_request_type, (int)cc_request_number);
                    return OCS_GY_EXEC_ERROR;
                }
                if (renew_rc == OCS_DB_SETTLE_OK) {
                    row->settled_used = (int64_t)g->used_total;
                    row->granted_octets = renew_res.granted_octets;
                    ogs_cpystrn(row->rule_id, rule.rule_id,
                            sizeof(row->rule_id));
                    ogs_cpystrn(row->charging_type, rule.charging_type,
                            sizeof(row->charging_type));
                    ogs_cpystrn(row->unit, rule.unit, sizeof(row->unit));
                    row->validity_time = policy.validity_time;
                    row->final_unit = renew_res.granted_octets > 0 ? 0 : 1;
                    row->final_unit_action = 0;
                    row->result_code = 2001;
                    row->service_state = 2;
                    if (renew_res.target_reserved_octets > 0 &&
                        renew_res.carried_octets > 0)
                        ogs_cpystrn(row->outcome_note, "renewal_carry",
                                sizeof(row->outcome_note));
                    if (gy_persist_update_usage(session_id, imsi, apn,
                                cc_request_type, cc_request_number,
                                row) != OGS_OK) {
                        usage_pending = 1;
                        all_done = 0;
                    }
                    if (ocs_db_gy_outcome_store_group(request_id,
                                order[i], row) != OGS_OK)
                        all_done = 0;
                    gy_exec_point("after-service-settle");
                    continue;
                }
                if (renew_rc == OCS_DB_SETTLE_NOT_ADMITTED) {
                    /*
                     * Cleanup or termination already owns this session.  Do
                     * not renew or create a new reservation; settle the usage
                     * reported by this request against the existing source (if
                     * still claimable) and let the state gate withhold any
                     * grant below.
                     */
                    ogs_warn("[ocs] renewal refused by session ownership: "
                             "imsi=%s session=%s service=%s type=%d number=%d",
                            imsi, session_id, row->service_key,
                            (int)cc_request_type, (int)cc_request_number);
                    settle_rc =
                        ocs_db_settle_active_reservation_by_service_identified(
                            imsi, session_id, apn,
                            g->service.rating_group,
                            g->service.rating_group_present,
                            g->service.service_identifier,
                            g->service.service_identifier_present,
                            g->used_total,
                            row->mutation_id, row->usage_fingerprint,
                            hold_mode, &new_available, &exhausted,
                            NULL, NULL, 0);
                    ogs_cpystrn(row->outcome_note, "renewal_not_admitted",
                            sizeof(row->outcome_note));
                } else {
                    settle_rc = renew_rc;
                }
            } else if (req->chf_identified) {
                int64_t held_out = 0;
                char hold_target[25] = "";

                settle_rc = ocs_db_settle_active_reservation_by_service_identified(
                        imsi, session_id, apn,
                        g->service.rating_group,
                        g->service.rating_group_present,
                        g->service.service_identifier,
                        g->service.service_identifier_present,
                        g->used_total,
                        row->mutation_id, row->usage_fingerprint,
                        hold_mode, &new_available, &exhausted,
                        &held_out, hold_target, sizeof(hold_target));
                if (settle_rc == OCS_DB_SETTLE_OK && held_out > 0) {
                    row->held_octets = held_out;
                    ogs_cpystrn(row->hold_target_reservation_id,
                            hold_target,
                            sizeof(row->hold_target_reservation_id));
                    ogs_cpystrn(row->outcome_note, "hold_created",
                            sizeof(row->outcome_note));
                }
            } else {
                settle_rc = ocs_db_settle_active_reservation_by_service(
                        imsi, session_id, apn,
                        g->service.rating_group,
                        g->service.rating_group_present,
                        g->service.service_identifier,
                        g->service.service_identifier_present,
                        g->used_total, &new_available, &exhausted);
            }
            if (settle_rc == OCS_DB_SETTLE_ERROR ||
                settle_rc == OCS_DB_SETTLE_UNMATCHED_TAIL ||
                settle_rc == OCS_DB_SETTLE_CONFLICT ||
                settle_rc == OCS_DB_SETTLE_UNCOVERED_OVERUSE) {
                row->service_state = 3;
                row->result_code = 5012;
                if (settle_rc == OCS_DB_SETTLE_UNMATCHED_TAIL)
                    ogs_cpystrn(row->outcome_note,
                            "unmatched_positive_tail",
                            sizeof(row->outcome_note));
                else if (settle_rc == OCS_DB_SETTLE_CONFLICT)
                    ogs_cpystrn(row->outcome_note,
                            "settlement_identity_conflict",
                            sizeof(row->outcome_note));
                else if (settle_rc == OCS_DB_SETTLE_UNCOVERED_OVERUSE)
                    ogs_cpystrn(row->outcome_note,
                            "uncovered_overuse",
                            sizeof(row->outcome_note));
                else
                    ogs_cpystrn(row->outcome_note,
                            "settlement_error",
                            sizeof(row->outcome_note));
                if (settle_rc != OCS_DB_SETTLE_ERROR)
                    ogs_error("[ocs] unresolved final usage imsi=%s session=%s "
                              "service=%s type=%d number=%d used=%llu note=%s",
                            imsi, session_id, row->service_key,
                            (int)cc_request_type, (int)cc_request_number,
                            (unsigned long long)g->used_total,
                            row->outcome_note);
                all_done = 0;
                (void)ocs_db_gy_outcome_store_group(request_id,
                        order[i], row);
                continue;
            }
            row->settled_used = (int64_t)g->used_total;
            row->service_state = 1;
            gy_exec_point("after-service-settle");

            /* Settlement may have released quota: refresh before granting. */
            if (cc_request_type == 2 &&
                ocs_db_find_balance_by_imsi(imsi, &balance) != OGS_OK) {
                row->service_state = 3;
                row->result_code = 5012;
                all_done = 0;
                (void)ocs_db_gy_outcome_store_group(request_id,
                        order[i], row);
                continue;
            }
        }

        /*
         * A grant must never land on a session that cleanup has already
         * claimed. The claim moves the session to "closing" before it settles
         * and recounts, so a CCR-U racing the cleanup is refused here instead
         * of creating a reservation that the close would strand.
         */
        if (cc_request_type == 2) {
            char state[24] = "";

            if (ocs_db_get_session_state(session_id, state,
                        sizeof(state)) != OGS_OK || strcmp(state, "active") != 0) {
                ogs_warn("[ocs] CCR-U on a session that is no longer active: "
                        "imsi=%s session=%s state=%s — no grant",
                        imsi, session_id, state[0] ? state : "missing");
                row->granted_octets = 0;
                row->final_unit = 1;
                row->final_unit_action = 0;
                row->service_state = 3;
                row->result_code = 5012;
                all_done = 0;
                (void)ocs_db_gy_outcome_store_group(request_id, order[i], row);
                continue;
            }
        }

        /*
         * A multi-service group may only receive a new grant under the
         * verified service-aware contract. UPDATE still settles the reported
         * usage above; without the contract it answers 2001 with zero grant
         * and Final-Unit-Indication TERMINATE. INITIAL is refused as a whole
         * before any effect, but a schema change during the loop must not
         * authorize a grant whose Usage row cannot exist.
         */
        if (req->count > 1 && !ocs_db_usage_multi_ready()) {
            row->granted_octets = 0;
            row->final_unit = 1;
            row->final_unit_action = 0;
            if (cc_request_type == 1) {
                row->result_code = 5012;
                row->service_state = 3;
                all_done = 0;
            } else {
                row->result_code = 2001;
                row->service_state = 2;
                if (gy_persist_update_usage(session_id, imsi, apn,
                            cc_request_type, cc_request_number, row)
                        != OGS_OK) {
                    usage_pending = 1;
                    all_done = 0;
                }
            }
            ogs_warn("[ocs] multi-service grant withheld: schema state=%d "
                     "imsi=%s session=%s service=%s type=%d",
                    ocs_db_usage_schema_state(), imsi, session_id,
                    row->service_key, (int)cc_request_type);
            (void)ocs_db_gy_outcome_store_group(request_id, order[i], row);
            continue;
        }

        /* 2. Authorize new quota (CCR-I and CCR-U only). */
        if (cc_request_type == 3) {
            row->granted_octets = 0;
            row->final_unit = 1;
            row->final_unit_action = 0;
            if (row->service_state == 0)
                row->service_state = 1;
            if (ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                        (int)cc_request_type, (int)cc_request_number,
                        0, 0, (uint64_t)row->used_octets,
                        row->charging_type[0] ? row->charging_type : "unknown",
                        (int)row->result_code,
                        (uint64_t)row->granted_octets,
                        row->validity_time, row->final_unit,
                        row->final_unit_action,
                        row->rating_group, row->rating_group_present,
                        row->service_identifier,
                        row->service_identifier_present,
                        row->rule_id) != OGS_OK) {
                usage_pending = 1;
                all_done = 0;
            }
            if (ocs_db_gy_outcome_store_group(request_id, order[i],
                        row) != OGS_OK)
                all_done = 0;
            continue;
        }

        sel = plan_ok ? ocs_db_select_tariff_rule_u32(subscriber.plan_id,
                g->service.apn, g->service.rating_group,
                g->service.rating_group_present,
                g->service.service_identifier,
                g->service.service_identifier_present, &rule, &decision) :
                OCS_TARIFF_SELECT_NO_MATCH;
        if (!plan_ok)
            ogs_cpystrn(decision.reason, "plan_unavailable",
                    sizeof(decision.reason));
        if (sel != OCS_TARIFF_SELECT_OK) {
            /*
             * No rule for a new grant. On CCR-U/T the historical usage was
             * already settled against the reservation above, so the request
             * still succeeds: the service simply receives no further quota.
             * A CCR-I has nothing to settle and is refused.
             */
            if (cc_request_type == 1) {
                row->result_code = 5012;
                row->service_state = 3;
                all_done = 0;
            } else {
                row->result_code = 2001;
                row->service_state = 2;
                row->final_unit = 1;
                row->final_unit_action = 0;
                if (gy_persist_update_usage(session_id, imsi, apn,
                            cc_request_type, cc_request_number, row)
                        != OGS_OK) {
                    usage_pending = 1;
                    all_done = 0;
                }
            }
            row->granted_octets = 0;
            (void)ocs_db_gy_outcome_store_group(request_id, order[i], row);
            continue;
        }

        ogs_cpystrn(row->rule_id, rule.rule_id, sizeof(row->rule_id));
        ogs_cpystrn(row->charging_type, rule.charging_type,
                sizeof(row->charging_type));
        ogs_cpystrn(row->unit, rule.unit, sizeof(row->unit));

        if (strcmp(rule.charging_type, "data_volume") != 0 &&
            strcmp(rule.charging_type, "free") != 0) {
            ogs_warn("[ocs] unsupported charging dimension: imsi=%s "
                     "rule=%s charging_type=%s",
                    imsi, rule.rule_id, rule.charging_type);
            row->result_code = 5012;
            row->service_state = 3;
            row->granted_octets = 0;
            all_done = 0;
            if (cc_request_type == 2 &&
                gy_persist_update_usage(session_id, imsi, apn,
                        cc_request_type, cc_request_number, row) != OGS_OK)
                usage_pending = 1;
            (void)ocs_db_gy_outcome_store_group(request_id, order[i], row);
            continue;
        }

        policy = ocs_gy_resolve_grant(&plan, &rule,
                decision.rule_quota_present ? true : false,
                decision.rule_validity_present ? true : false);
        if (!policy.valid) {
            row->result_code = 5012;
            row->service_state = 3;
            row->granted_octets = 0;
            all_done = 0;
            if (cc_request_type == 2 &&
                gy_persist_update_usage(session_id, imsi, apn,
                        cc_request_type, cc_request_number, row) != OGS_OK)
                usage_pending = 1;
            (void)ocs_db_gy_outcome_store_group(request_id, order[i], row);
            continue;
        }

        row->validity_time = policy.validity_time;

        if (!strcmp(rule.charging_type, "free")) {
            /*
             * Free service: advertise the grant without reservation. The
             * reported usage is recorded (U/T only, INITIAL writes none, like
             * a paid service) so the free authorization stays auditable, but
             * it never touches the balance.
             */
            row->granted_octets = policy.grant;
            row->final_unit = 0;
            row->final_unit_action = 0;
            row->service_state = 2;
            if (cc_request_type != 1 &&
                ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                        (int)cc_request_type, (int)cc_request_number,
                        0, 0, (uint64_t)row->used_octets, "free", 2001,
                        (uint64_t)row->granted_octets,
                        row->validity_time, 0, 0,
                        row->rating_group, row->rating_group_present,
                        row->service_identifier,
                        row->service_identifier_present,
                        row->rule_id) != OGS_OK) {
                usage_pending = 1;
                all_done = 0;
            }
            if (ocs_db_gy_outcome_store_group(request_id, order[i],
                        row) != OGS_OK)
                all_done = 0;
            gy_exec_point("after-service-grant");
            continue;
        }

        if (policy.grant <= 0) {
            /* Explicit zero grant: no reservation, tell the peer to stop. */
            row->granted_octets = 0;
            row->final_unit = 1;
            row->final_unit_action = 0;
            row->service_state = 2;
            if (cc_request_type == 2 &&
                gy_persist_update_usage(session_id, imsi, apn,
                        cc_request_type, cc_request_number, row) != OGS_OK) {
                usage_pending = 1;
                all_done = 0;
            }
            if (ocs_db_gy_outcome_store_group(request_id, order[i],
                        row) != OGS_OK)
                all_done = 0;
            continue;
        }

        if (balance.data_available <= 0) {
            row->granted_octets = 0;
            row->final_unit = 1;
            row->final_unit_action = 0;
            row->service_state = 2;
            if (cc_request_type == 2 &&
                gy_persist_update_usage(session_id, imsi, apn,
                        cc_request_type, cc_request_number, row) != OGS_OK) {
                usage_pending = 1;
                all_done = 0;
            }
            if (ocs_db_gy_outcome_store_group(request_id, order[i],
                        row) != OGS_OK)
                all_done = 0;
            continue;
        }

        {
            int64_t reserved = 0;
            int reserve_rc = ocs_db_reserve_quota_service(session_id, imsi,
                    apn, g->service.rating_group,
                    g->service.rating_group_present,
                    g->service.service_identifier,
                    g->service.service_identifier_present,
                    cc_request_type == 1 ? "INITIAL" : "UPDATE",
                    (int)cc_request_number, policy.grant, 2001,
                    (int32_t)policy.validity_time, 0, 0,
                    NULL, NULL, rule.rule_id, &reserved);

            if (reserve_rc != OCS_DB_INSERT_OK) {
                row->granted_octets = 0;
                row->final_unit = 1;
                row->final_unit_action = 0;
                row->service_state = 2;
                row->result_code = 5012;
                all_done = 0;
            } else {
                row->granted_octets = reserved;
                row->final_unit = 0;
                row->final_unit_action = 0;
                row->service_state = 2;
                balance.data_available -= reserved;
                if (balance.data_available < 0)
                    balance.data_available = 0;
            }
        }

        if (cc_request_type != 1 &&
            ocs_db_insert_usage_with_cca(session_id, imsi, apn,
                    (int)cc_request_type, (int)cc_request_number,
                    0, 0, (uint64_t)row->used_octets,
                    row->charging_type[0] ? row->charging_type : "unknown",
                    (int)row->result_code, (uint64_t)row->granted_octets,
                    row->validity_time, row->final_unit,
                    row->final_unit_action, row->rating_group,
                    row->rating_group_present, row->service_identifier,
                    row->service_identifier_present,
                    row->rule_id) != OGS_OK) {
            usage_pending = 1;
            all_done = 0;
        }

        if (ocs_db_gy_outcome_store_group(request_id, order[i], row) !=
                OGS_OK)
            all_done = 0;
        gy_exec_point("after-service-grant");
    }

    if (cc_request_type == 1) {
        int64_t total_granted = 0;
        int authorized = 0;

        for (i = 0; i < req->count; i++) {
            total_granted += pending.groups[i].granted_octets;
            if (pending.groups[i].result_code == 2001)
                authorized++;
        }
        /*
         * A refused INITIAL is not an established charging session. Creating a
         * row for it made rejected authorizations look like active sessions and
         * accumulated rows on every retry. Intentional zero grants and free
         * services still answer 2001, so they keep their session.
         */
        if (authorized > 0) {
            (void)ocs_db_insert_session(session_id, imsi, apn,
                    (int)cc_request_number,
                    (uint64_t)(total_granted > 0 ? total_granted : 0),
                    pending.groups[0].rating_group,
                    pending.groups[0].rating_group_present,
                    pending.groups[0].service_identifier,
                    pending.groups[0].service_identifier_present,
                    pending.groups[0].rule_id);
        } else {
            ogs_warn("[ocs] INITIAL rejected by every service, no session "
                     "created: imsi=%s session=%s groups=%d",
                    imsi, session_id, req->count);
        }
    }

    gy_exec_point("before-outcome-finish");

    {
        /*
         * State 3 is a quarantine, not a completed answer: the financial
         * effect and every balance movement are durable, but at least one
         * Usage row could not be represented. The stored amounts remain the
         * authoritative evidence, and a retransmission resumes only the
         * idempotent Usage insert. Returning 5012 while keeping the outcome
         * resumable avoids claiming that persistence succeeded.
         */
        int final_state = all_done ? 1 : (usage_pending ? 3 : 2);

        if (ocs_db_gy_outcome_finish(request_id, all_done ? 2001 : 5012,
                    final_state) != OGS_OK)
            return OCS_GY_EXEC_ERROR;
        if (usage_pending)
            ogs_error("[ocs] USAGE_PERSISTENCE_RECOVERY_REQUIRED request=%s "
                      "imsi=%s session=%s services=%d — financial effect is "
                      "durable, Usage evidence is quarantined",
                    request_id, imsi, session_id, req->count);
    }

    if (ocs_db_gy_outcome_load(request_id, outcome) !=
            OCS_DB_OUTCOME_EXISTS)
        return OCS_GY_EXEC_ERROR;

    ogs_info("[ocs] multi-service request=%s services=%d result=%u state=%d",
            request_id, req->count, outcome->cca_result, outcome->state);

    /* Durable result committed; the CCA has not been delivered yet. */
    gy_exec_point("after-outcome-finish");
    return all_done ? OCS_GY_EXEC_OK : OCS_GY_EXEC_ERROR;
}
