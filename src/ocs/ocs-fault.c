/*
 * Test-only fault injection for the isolated OCS daemon.
 *
 * Activation requires all of:
 *   - OCS_TEST_FAULT_POINT names a known durable boundary;
 *   - /proc/self/exe resolves inside an install-isolated prefix;
 *   - the -c configuration file lives in a generated /tmp/ocs-isolated-<run>
 *     directory and points at a loopback MongoDB that is not the production
 *     port 27017.
 *
 * When any check fails the failpoint is refused and the refusal is logged, so
 * a stray variable in a production environment cannot arm it. The action is
 * either "crash" (_exit, no cleanup: the durable state is left exactly as the
 * boundary wrote it) or "hold" (wait for a release file, to open a race
 * window deterministically).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <errno.h>
#include <time.h>

#include "ocs-fault.h"
#include "ocs-db.h"
#include "ocs-gy-exec.h"
#include "ocs-sms-op.h"

static char fault_point[64];
static char fault_action[16];
static char fault_marker[PATH_MAX];
static char fault_release[PATH_MAX];
static int fault_timeout = 60;
static int fault_skip;
static int fault_armed;
static int fault_matches;
static int fault_fired;
static int fault_repeat = 1; /* fail action: 1 = legacy one-shot, 0 = unlimited */
static int fault_fail_count;

static int read_file(const char *path, char *buf, size_t len)
{
    int fd;
    ssize_t n;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

static int exe_is_isolated(void)
{
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);

    if (n <= 0)
        return 0;
    path[n] = '\0';
    return strstr(path, "/install-isolated/") != NULL;
}

/* The -c argument of this process, or empty. */
static int config_path(char *out, size_t len)
{
    static char cmdline[4096];
    char *p, *end;
    int fd;
    ssize_t n;

    /* /proc/self/cmdline is NUL separated, so strlen() only sees argv[0]. */
    fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, cmdline, sizeof(cmdline) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    end = cmdline + n;
    for (p = cmdline; p < end; p += strlen(p) + 1) {
        if (strcmp(p, "-c") == 0 && p + strlen(p) + 1 < end) {
            ogs_cpystrn(out, p + strlen(p) + 1, len);
            return 0;
        }
    }
    return -1;
}

static int config_is_disposable(const char *path)
{
    const char *tmp = getenv("TMPDIR");
    char prefix[PATH_MAX];
    char content[4096];
    char *line;

    if (!tmp || !tmp[0])
        tmp = "/tmp";
    snprintf(prefix, sizeof(prefix), "%s/ocs-isolated-", tmp);
    if (strncmp(path, prefix, strlen(prefix)) != 0)
        return 0;
    if (read_file(path, content, sizeof(content)) != 0)
        return 0;

    /* db_uri must be loopback and must not be the production port. */
    line = strstr(content, "db_uri:");
    if (!line)
        return 0;
    {
        char *nl = strchr(line, '\n');
        char saved = 0;
        int ok;

        if (nl)
            saved = *nl, *nl = '\0';
        ok = strstr(line, "127.0.0.1:") != NULL &&
                strstr(line, "27017") == NULL;
        if (nl)
            *nl = saved;
        return ok;
    }
}

static void write_marker(const char *point)
{
    char buf[256];
    int fd;
    int n;

    if (!fault_marker[0])
        return;
    n = snprintf(buf, sizeof(buf), "point=%s pid=%d at=%ld\n",
            point, (int)getpid(), (long)time(NULL));
    fd = open(fault_marker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    if (write(fd, buf, (size_t)n) != n) {
        close(fd);
        return;
    }
    fsync(fd);
    close(fd);
}

static void hold_until_released(const char *point)
{
    int waited = 0;

    while (waited < fault_timeout * 10) {
        if (fault_release[0] && access(fault_release, F_OK) == 0) {
            ogs_info("[ocs-fault] point=%s released after %dms",
                    point, waited * 100);
            return;
        }
        usleep(100000);
        waited++;
    }
    ogs_warn("[ocs-fault] point=%s hold timed out after %ds, continuing",
            point, fault_timeout);
}

static int fault_point_check(const char *point)
{
    int is_fail = (strcmp(fault_action, "fail") == 0);

    if (!fault_armed)
        return 0;
    if (!point || strcmp(point, fault_point) != 0)
        return 0;
    if (is_fail) {
        if (fault_repeat == 1 && fault_fired)
            return 0;
        if (fault_repeat > 1 && fault_fail_count >= fault_repeat)
            return 0;
    } else if (fault_fired) {
        return 0;
    }

    /*
     * A point shared by several requests (for example after-service-grant on
     * CCR-I and CCR-U) can be skipped a fixed number of times so a scenario can
     * reach the same boundary on a later request without changing the point.
     */
    fault_matches++;
    if (fault_matches <= fault_skip)
        return 0;

    if (!is_fail)
        fault_fired = 1;
    write_marker(point);

    if (strcmp(fault_action, "hold") == 0) {
        ogs_warn("[ocs-fault] holding at %s (release file %s)",
                point, fault_release[0] ? fault_release : "-");
        hold_until_released(point);
        return 0;
    }

    if (is_fail) {
        fault_fail_count++;
        if (fault_repeat == 1)
            fault_fired = 1;
        ogs_error("[ocs-fault] failing operation at %s (pid %d repeat=%d "
                  "count=%d)", point, (int)getpid(), fault_repeat,
                fault_fail_count);
        return 1;
    }

    /*
     * Simulated crash: skip every shutdown path so the process dies exactly
     * with the durable state the boundary produced. 90 is not a normal exit
     * code, so the supervisor and the test can tell an injected crash from a
     * clean stop.
     */
    ogs_error("[ocs-fault] crashing at %s (pid %d)", point, (int)getpid());
    _exit(90);
    return 0;
}

static void fault_point_hit(const char *point)
{
    (void)fault_point_check(point);
}

int ocs_fault_test_point(const char *point)
{
    return fault_point_check(point);
}

int ocs_fault_active(void)
{
    return fault_armed;
}

int ocs_fault_init(void)
{
    const char *point = getenv("OCS_TEST_FAULT_POINT");
    const char *action = getenv("OCS_TEST_FAULT_ACTION");
    const char *marker = getenv("OCS_TEST_FAULT_MARKER");
    const char *release = getenv("OCS_TEST_FAULT_RELEASE");
    const char *timeout = getenv("OCS_TEST_FAULT_TIMEOUT");
    char cfg[PATH_MAX];

    if (!point || !point[0])
        return 0;

    if (!exe_is_isolated() || config_path(cfg, sizeof(cfg)) != 0 ||
        !config_is_disposable(cfg)) {
        ogs_error("[ocs-fault] refused: process is not the isolated test "
                "daemon (exe isolated=%d config=%s)",
                exe_is_isolated(), cfg[0] ? cfg : "-");
        return 0;
    }

    ogs_cpystrn(fault_point, point, sizeof(fault_point));
    ogs_cpystrn(fault_action, action && action[0] ? action : "crash",
            sizeof(fault_action));
    if (strcmp(fault_action, "crash") != 0 &&
        strcmp(fault_action, "hold") != 0 &&
        strcmp(fault_action, "fail") != 0) {
        ogs_error("[ocs-fault] refused: unknown action '%s'", fault_action);
        return 0;
    }
    if (marker)
        ogs_cpystrn(fault_marker, marker, sizeof(fault_marker));
    if (release)
        ogs_cpystrn(fault_release, release, sizeof(fault_release));
    if (timeout)
        fault_timeout = atoi(timeout);
    if (getenv("OCS_TEST_FAULT_SKIP"))
        fault_skip = atoi(getenv("OCS_TEST_FAULT_SKIP"));
    if (getenv("OCS_TEST_FAULT_REPEAT"))
        fault_repeat = atoi(getenv("OCS_TEST_FAULT_REPEAT"));
    if (fault_repeat < 0)
        fault_repeat = 0;

    fault_armed = 1;
    ocs_db_set_test_hook(fault_point_hit);
    ocs_gy_exec_set_test_hook(fault_point_hit);
    ocs_sms_op_set_test_hook(fault_point_hit);

    ogs_warn("[ocs-fault] armed point=%s action=%s skip=%d repeat=%d "
            "pid=%d config=%s",
            fault_point, fault_action, fault_skip, fault_repeat,
            (int)getpid(), cfg);
    return 0;
}
