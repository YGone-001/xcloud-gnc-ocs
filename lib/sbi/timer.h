#if !defined(OGS_SBI_INSIDE) && !defined(OGS_SBI_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_SBI_TIMER_H
#define OGS_SBI_TIMER_H

#ifdef __cplusplus
extern "C" {
#endif

void ogs_timer_nf_instance_registration_interval(void *data);
void ogs_timer_nf_instance_heartbeat_interval(void *data);
void ogs_timer_nf_instance_no_heartbeat(void *data);
void ogs_timer_nf_instance_validity(void *data);
void ogs_timer_subscription_validity(void *data);
void ogs_timer_subscription_patch(void *data);
void ogs_timer_sbi_client_wait_expire(void *data);

#ifdef __cplusplus
}
#endif

#endif /* OGS_SBI_TIMER_H */
