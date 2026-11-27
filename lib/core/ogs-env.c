#include "core-config-private.h"

#include "ogs-core.h"

char *ogs_env_get(const char *envvar)
{
#ifdef HAVE_GETENV
    return getenv(envvar);
#else
    return NULL;
#endif
}


int ogs_env_set(const char *envvar, const char *value)
{
#if defined(HAVE_SETENV)

    if (0 > setenv(envvar, value, 1)) {
        ogs_log_message(OGS_LOG_ERROR, ogs_errno, "setenv() failed");
        return OGS_ERROR;
    }
    return OGS_OK;

#elif defined(HAVE_PUTENV)

    char buf[OGS_HUGE_LEN];

    if (ogs_snprintf(buf, OGS_HUGE_LEN, "%s=%s", envvar, value) < 0) {
        ogs_error("snprintf() failed");
        return OGS_ERROR; 
    }
    if (0 > putenv(buf)) {
        ogs_log_message(OGS_LOG_ERROR, ogs_errno, "putenv() failed");
        return OGS_ERROR;
    }
    return OGS_OK;

#else
    ogs_error("Not implemented");
    return OGS_ERROR;
#endif
}


int ogs_env_delete(const char *envvar)
{
#ifdef HAVE_UNSETENV

    if (0 > unsetenv(envvar)) {
        ogs_error("unsetenv() failed");
        return OGS_ERROR; 
    }
    return OGS_OK;

#else
    /* hint: some platforms allow envvars to be unset via
     *       putenv("varname")...  that isn't Single Unix spec,
     *       but if your platform doesn't have unsetenv() it is
     *       worth investigating and potentially adding a
     *       configure check to decide when to use that form of
     *       putenv() here
     */
    ogs_error("Not implemented");
    return OGS_ERROR;
#endif
}
