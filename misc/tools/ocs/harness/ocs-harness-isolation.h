/*
 * ocs-harness-isolation.h — runtime isolation verification for the C harnesses.
 *
 * A harness may only touch a database that the current test run created. The
 * shell runner writes a 0600 manifest and a marker document; this header
 * re-checks them against the live server and the recorded process, so a direct
 * invocation with a forged environment fails closed before any fixture is
 * written.
 *
 * Header-only on purpose: both harnesses link the same libocs but are built as
 * standalone binaries, and the check must not become a production entry point.
 */

#ifndef OCS_HARNESS_ISOLATION_H
#define OCS_HARNESS_ISOLATION_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mongoc/mongoc.h>
#include "sbi/openapi/external/cJSON.h"

static char harness_iso_error[512];

static const char *harness_iso_fail(const char *msg)
{
    snprintf(harness_iso_error, sizeof(harness_iso_error), "%s", msg);
    return harness_iso_error;
}

static char *harness_iso_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f);
    if (size < 0 || size > (1 << 20)) { fclose(f); return NULL; }
    rewind(f);

    char *buf = calloc(1, (size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    if (len) *len = (size_t)size;
    return buf;
}

static const char *harness_iso_json(cJSON *doc, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(doc, key);
    if (!item) return NULL;
    if (cJSON_IsString(item)) return item->valuestring;
    if (cJSON_IsNumber(item)) {
        static char num[32];
        snprintf(num, sizeof(num), "%d", item->valueint);
        return num;
    }
    return NULL;
}

/* Field 22 of /proc/<pid>/stat — process start time, unique per PID reuse. */
static bool harness_iso_proc_start(const char *pid, char *out, size_t len)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%s/stat", pid);

    FILE *f = fopen(path, "r");
    if (!f) return false;

    char line[4096];
    size_t n = fread(line, 1, sizeof(line) - 1, f);
    fclose(f);
    line[n] = '\0';

    /* The comm field may contain spaces; the state field follows the last ')'. */
    char *close_paren = strrchr(line, ')');
    if (!close_paren) return false;

    int field = 2;                     /* next token is field 3 (state) */
    char *save = NULL;
    for (char *tok = strtok_r(close_paren + 1, " ", &save); tok;
         tok = strtok_r(NULL, " ", &save)) {
        field++;
        if (field == 22) {
            snprintf(out, len, "%s", tok);
            return true;
        }
    }
    return false;
}

static bool harness_iso_cmdline_has(const char *pid, const char *needle)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%s/cmdline", pid);

    /* /proc files report size 0, so read until EOF instead of seeking. */
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    char buf[4096];
    size_t len = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[len] = '\0';

    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    return strstr(buf, needle) != NULL;
}

static bool harness_iso_server_dbpath(mongoc_client_t *client, char *out, size_t len)
{
    bson_t cmd = BSON_INITIALIZER;
    BSON_APPEND_INT32(&cmd, "getCmdLineOpts", 1);

    bson_t reply;
    bson_error_t error;
    bool ok = mongoc_client_command_simple(client, "admin", &cmd, NULL,
            &reply, &error);
    bson_destroy(&cmd);
    if (!ok) return false;

    bool found = false;
    bson_iter_t it;
    bson_iter_t sub;
    if (bson_iter_init(&it, &reply) &&
        bson_iter_find_descendant(&it, "parsed.storage.dbPath", &sub) &&
        BSON_ITER_HOLDS_UTF8(&sub)) {
        snprintf(out, len, "%s", bson_iter_utf8(&sub, NULL));
        found = true;
    }
    bson_destroy(&reply);
    return found;
}

/*
 * Parse and validate a mongodb URI: scheme, exactly one loopback host, numeric
 * port, one database name, and nothing else. Credentials, host lists and URI
 * options are rejected outright.
 */
static bool harness_iso_uri_db(const char *uri, char *out, size_t len)
{
    static const char *scheme = "mongodb://";
    size_t scheme_len = strlen(scheme);

    if (strncmp(uri, scheme, scheme_len) != 0) return false;
    if (strchr(uri, '@') || strchr(uri, ',') || strchr(uri, '?')) return false;

    const char *p = uri + scheme_len;
    const char *host = p;
    const char *host_end = strchr(p, ':');
    if (!host_end) return false;

    if (!((host_end - host == 9 && !strncmp(host, "127.0.0.1", 9)) ||
          (host_end - host == 9 && !strncmp(host, "localhost", 9)) ||
          (host_end - host == 5 && !strncmp(host, "[::1]", 5))))
        return false;

    const char *port = host_end + 1;
    if (*port < '0' || *port > '9') return false;
    while (*port >= '0' && *port <= '9') port++;
    if (*port != '/') return false;

    const char *db = port + 1;
    if (!*db || strchr(db, '/')) return false;

    snprintf(out, len, "%s", db);
    return out[0] != '\0';
}

/*
 * Verify the manifest contract. Returns NULL on success, otherwise a message.
 * Requires a live client connected to the URI in OCS_TEST_MONGODB_URI.
 */
static const char *harness_iso_verify(mongoc_client_t *client)
{
    const char *manifest_path = getenv("OCS_TEST_ISOLATION_MANIFEST");
    const char *run_id = getenv("OCS_TEST_RUN_ID");
    const char *uri = getenv("OCS_TEST_MONGODB_URI");

    if (!manifest_path || !*manifest_path)
        return harness_iso_fail("OCS_TEST_ISOLATION_MANIFEST is not set");
    if (!run_id || !*run_id)
        return harness_iso_fail("OCS_TEST_RUN_ID is not set");
    if (!uri || !*uri)
        return harness_iso_fail("OCS_TEST_MONGODB_URI is not set");

    struct stat st;
    if (stat(manifest_path, &st) != 0)
        return harness_iso_fail("isolation manifest not found");
    if ((st.st_mode & 0777) != 0600)
        return harness_iso_fail("isolation manifest must be mode 600");
    if (st.st_uid != geteuid())
        return harness_iso_fail("isolation manifest is not owned by this user");

    {
        long max_age = 7200;
        const char *env_age = getenv("OCS_TEST_MANIFEST_MAX_AGE");
        if (env_age && *env_age) {
            char *end = NULL;
            long v = strtol(env_age, &end, 10);
            if (end && *end == '\0' && v > 0) max_age = v;
        }
        time_t now = time(NULL);
        if (st.st_mtime > now + 60) {
            return harness_iso_fail("isolation manifest has a future timestamp");
        }
        if (now - st.st_mtime > max_age) {
            return harness_iso_fail("isolation manifest is stale");
        }
    }

    char *text = harness_iso_read_file(manifest_path, NULL);
    if (!text)
        return harness_iso_fail("cannot read the isolation manifest");

    cJSON *doc = cJSON_Parse(text);
    free(text);
    if (!doc)
        return harness_iso_fail("isolation manifest is not valid JSON");

    const char *msg = NULL;
    const char *m_run = harness_iso_json(doc, "run_id");
    const char *m_uri = harness_iso_json(doc, "uri");
    const char *m_db = harness_iso_json(doc, "db");
    const char *m_path = harness_iso_json(doc, "db_path");
    const char *m_work = harness_iso_json(doc, "workdir");
    const char *m_pid = harness_iso_json(doc, "mongo_pid");
    const char *m_start = harness_iso_json(doc, "mongo_start");
    const char *m_port = harness_iso_json(doc, "mongo_port");

    char uri_db[128] = {0};
    char live_path[512] = {0};

    if (!m_run || strcmp(m_run, run_id) != 0)
        msg = harness_iso_fail("run identity does not match the manifest");
    else if (!m_uri || strcmp(m_uri, uri) != 0)
        msg = harness_iso_fail("URI does not match the manifest");
    else if (!m_db || !m_path || !m_work || !m_pid || !m_start || !m_port)
        msg = harness_iso_fail("isolation manifest is incomplete");
    else if (!harness_iso_uri_db(uri, uri_db, sizeof(uri_db)) ||
             strcmp(uri_db, m_db) != 0)
        msg = harness_iso_fail("URI database does not match the manifest");
    else if (!strcmp(m_db, "xcloud") || !strncmp(m_db, "xcloud_", 7))
        msg = harness_iso_fail("production database names are not allowed");
    else if (!harness_iso_server_dbpath(client, live_path, sizeof(live_path)))
        msg = harness_iso_fail("cannot read the server dbPath");
    else if (strcmp(live_path, m_path) != 0)
        msg = harness_iso_fail("dbPath mismatch between manifest and server");
    else {
        /* Canonical containment: resolve both paths before comparing. */
        char real_live[PATH_MAX];
        char real_work[PATH_MAX];
        if (!realpath(live_path, real_live) || !realpath(m_work, real_work))
            msg = harness_iso_fail("cannot resolve the dbPath or working directory");
        else {
            size_t wlen = strlen(real_work);
            if (strncmp(real_live, real_work, wlen) != 0 ||
                (real_live[wlen] != '\0' && real_live[wlen] != '/'))
                msg = harness_iso_fail(
                        "dbPath is outside the runner working directory");
        }
    }

    if (!msg) {
        char start[64] = {0};
        char port_arg[32];
        snprintf(port_arg, sizeof(port_arg), "--port %s ", m_port);

        if (!harness_iso_proc_start(m_pid, start, sizeof(start)))
            msg = harness_iso_fail("manifest mongod is not running");
        else if (strcmp(start, m_start) != 0)
            msg = harness_iso_fail("mongod process identity changed");
        else if (!harness_iso_cmdline_has(m_pid, "--dbpath"))
            msg = harness_iso_fail("mongod command line does not carry a dbPath");
        else if (!harness_iso_cmdline_has(m_pid, m_path))
            msg = harness_iso_fail("mongod does not own the manifest dbPath");
        else if (!harness_iso_cmdline_has(m_pid, port_arg))
            msg = harness_iso_fail("mongod does not own the manifest port");
    }

    if (!msg) {
        bson_t *q = BCON_NEW("_id", BCON_UTF8(run_id),
                             "db_path", BCON_UTF8(m_path));
        bson_error_t error;
        mongoc_collection_t *marker_coll = mongoc_client_get_collection(
                client, m_db, "ocs_test_isolation");
        int64_t marker = mongoc_collection_count_documents(
                marker_coll, q, NULL, NULL, NULL, &error);
        bson_destroy(q);
        mongoc_collection_destroy(marker_coll);
        if (marker != 1)
            msg = harness_iso_fail("run marker missing from the test database");
    }

    cJSON_Delete(doc);
    return msg;
}

#endif /* OCS_HARNESS_ISOLATION_H */
