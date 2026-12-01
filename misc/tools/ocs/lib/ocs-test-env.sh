#!/bin/bash
# ocs-test-env.sh — shared isolation guard for OCS test scripts.
#
# Every OCS integration test must point at an explicit, disposable MongoDB
# instance. There is no implicit fallback to mongodb://localhost/xcloud, and a
# URI that looks like the production database is rejected.
#
# Usage (from a test script):
#   . "$(dirname "$0")/lib/ocs-test-env.sh"
#   ocs_test_env_require

ocs_test_env_die() {
    echo "ABORT: $*" >&2
    exit 3
}

# Print the database name encoded in a mongodb:// URI.
ocs_test_env_dbname() {
    local uri="$1" rest db
    rest="${uri#mongodb://}"
    case "$rest" in
        */*) db="${rest#*/}" ;;
        *)   db="" ;;
    esac
    db="${db%%\?*}"
    printf '%s' "$db"
}

ocs_test_env_require() {
    local uri="${OCS_TEST_MONGODB_URI:-}" db

    if [ -z "$uri" ]; then
        ocs_test_env_die "OCS_TEST_MONGODB_URI is not set (no implicit database fallback)"
    fi

    case "$uri" in
        mongodb://127.0.0.1:*|mongodb://localhost:*|mongodb://\[::1\]:*) ;;
        *)
            ocs_test_env_die "OCS_TEST_MONGODB_URI must point at a loopback host, got '$uri'"
            ;;
    esac

    db="$(ocs_test_env_dbname "$uri")"
    if [ -z "$db" ]; then
        ocs_test_env_die "OCS_TEST_MONGODB_URI must name an explicit test database"
    fi
    case "$db" in
        xcloud|xcloud_*)
            ocs_test_env_die "refusing to use production database '$db'"
            ;;
    esac

    if [ -z "${OCS_TEST_ISOLATION_CONFIRMED:-}" ]; then
        ocs_test_env_die "OCS_TEST_ISOLATION_CONFIRMED is not set (disposable instance not verified)"
    fi
}

# Return the HTTP base URL of the isolated OCS instance, or abort.
# The URL must be loopback: a remote host would be a shared deployment.
ocs_test_env_http() {
    local url
    url="$(printenv OCS_TEST_OCS_HTTP 2>/dev/null || true)"
    if [ -z "$url" ]; then
        ocs_test_env_die "OCS_TEST_OCS_HTTP is not set (use run-recon-isolated.sh)"
    fi
    case "$url" in
        http://127.0.0.1:*|http://localhost:*|http://[::1]:*) ;;
        *)
            ocs_test_env_die "OCS_TEST_OCS_HTTP must point at a loopback host, got '$url'"
            ;;
    esac
    printf '%s' "$url"
}
