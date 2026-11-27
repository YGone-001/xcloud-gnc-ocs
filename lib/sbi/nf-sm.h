#if !defined(OGS_SBI_INSIDE) && !defined(OGS_SBI_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_SBI_NF_SM_H
#define OGS_SBI_NF_SM_H

#ifdef __cplusplus
extern "C" {
#endif

void ogs_sbi_nf_fsm_init(ogs_sbi_nf_instance_t *nf_instance);
void ogs_sbi_nf_fsm_fini(ogs_sbi_nf_instance_t *nf_instance);

void ogs_sbi_nf_state_initial(ogs_fsm_t *s, ogs_event_t *e);
void ogs_sbi_nf_state_final(ogs_fsm_t *s, ogs_event_t *e);
void ogs_sbi_nf_state_will_register(ogs_fsm_t *s, ogs_event_t *e);
void ogs_sbi_nf_state_registered(ogs_fsm_t *s, ogs_event_t *e);
void ogs_sbi_nf_state_de_registered(ogs_fsm_t *s, ogs_event_t *e);
void ogs_sbi_nf_state_exception(ogs_fsm_t *s, ogs_event_t *e);

#define ogs_sbi_sm_debug(__e) \
    ogs_debug("%s(): %s", __func__, ogs_event_get_name(__e))

#ifdef __cplusplus
}
#endif

#endif /* OGS_SBI_NF_SM_H */
