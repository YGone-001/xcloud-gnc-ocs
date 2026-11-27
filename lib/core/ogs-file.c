#include "ogs-core.h"

int ogs_file_read_full(
        const char *filename, void *buf, size_t nbytes, size_t *bytes_read)
{
    FILE *fp = NULL;
    size_t total_read = 0, amt;

    ogs_assert(filename);
    ogs_assert(buf);
    ogs_assert(nbytes);

    fp = fopen(filename, "rb");
    if (!fp) {
        ogs_error("Cannot find file [%s]", filename);
        return OGS_ERROR;
    }

    amt = fread(buf, 1, nbytes, fp);

    if (bytes_read != NULL)
        *bytes_read = amt;

    fclose(fp);

    if (amt > 0)
        return OGS_OK;

    ogs_error("Cannot read file [name:%s,amt:%d,total_read:%d]",
            filename, (int)amt, (int)total_read);
    return OGS_ERROR;
}
