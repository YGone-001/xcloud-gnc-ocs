#include "core-config-private.h"

#if HAVE_EXECINFO_H
#include <execinfo.h>
#endif

#include "ogs-core.h"

OGS_GNUC_NORETURN void ogs_abort(void)
{
#if HAVE_BACKTRACE
    int i;
    int nptrs;
    void *buffer[100];
    char **strings;

    nptrs = backtrace(buffer, OGS_ARRAY_SIZE(buffer));
    ogs_fatal("backtrace() returned %d addresses", nptrs);

    strings = backtrace_symbols(buffer, nptrs);
    if (strings) {
        for (i = 1; i < nptrs; i++)
            ogs_log_print(OGS_LOG_FATAL, "%s\n", strings[i]);

        free(strings);
    }

    abort();
#elif defined(_WIN32)
    DebugBreak();
    abort();
    ExitProcess(127);
#else
    abort();
#endif
}
