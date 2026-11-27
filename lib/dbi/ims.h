#if !defined(OGS_DBI_INSIDE) && !defined(OGS_DBI_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_DBI_IMS_H
#define OGS_DBI_IMS_H

#ifdef __cplusplus
extern "C" {
#endif


/* The ogs_msisdn_data_s structure is always used with the db library. */
typedef struct ogs_msisdn_data_s {
    struct {
        uint8_t buf[OGS_MAX_IMSI_LEN];
        int len;
        char bcd[OGS_MAX_IMSI_BCD_LEN+1];
    } imsi;

    int num_of_msisdn;
    struct {
        uint8_t buf[OGS_MAX_MSISDN_LEN];
        int len;
        char bcd[OGS_MAX_MSISDN_BCD_LEN+1];
    } msisdn[OGS_MAX_NUM_OF_MSISDN];
} ogs_msisdn_data_t;

int ogs_dbi_msisdn_data(
        char *imsi_or_msisdn_bcd, ogs_msisdn_data_t *msisdn_data);

int ogs_dbi_ims_data(char *supi, ogs_ims_data_t *ims_data);

#ifdef __cplusplus
}
#endif

#endif /* OGS_DBI_IMS_H */
