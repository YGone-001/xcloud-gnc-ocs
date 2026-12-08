#!/bin/bash
# run-ci-group.sh — run a CI suite group from the single suite registry.
#
# Usage: ./misc/tools/ocs/run-ci-group.sh <fast|full> [--keep-going]
#
# The group definitions and the exact commands live in lib/ci-suites.sh, so the
# GitHub workflows and the local canonical qualification run the same suites.
# Suites run serially: the isolated runner binds fixed HTTP/Diameter ports, so
# parallel execution is not safe until dynamic listener allocation is proven.
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
# shellcheck source=lib/ci-suites.sh
. "$HERE/lib/ci-suites.sh"

GROUP=""
KEEP_GOING=0
for arg in "$@"; do
    case "$arg" in
        fast|full) GROUP="$arg" ;;
        --keep-going) KEEP_GOING=1 ;;
        *) echo "usage: $0 <fast|full> [--keep-going]" >&2; exit 2 ;;
    esac
done
if [ -z "$GROUP" ]; then
    echo "usage: $0 <fast|full> [--keep-going]" >&2
    exit 2
fi

OCSD="$ROOT/install-isolated/bin/ocsd"
for bin in "$OCSD" "$ROOT/build-isolated/src/ocs/ocs-charging-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-recon-harness" \
           "$ROOT/build-isolated/src/ocs/ocs-diameter-peer"; do
    if [ ! -x "$bin" ]; then
        echo "ABORT: required isolated artifact missing: $bin" >&2
        echo "       run ./compile-isolated.sh first; production install/ is never used" >&2
        exit 3
    fi
done

cd "$ROOT" || exit 3

# Serialise groups: every suite binds the same fixed test ports. The canonical
# qualification already holds the outer lock and sets OCS_QUALIFICATION_LOCK_HELD,
# so only standalone group runs take this one. The lock is cooperative: it
# cannot stop a process that ignores it, which is why the qualification keeps
# its own source/artifact drift checks.
LOCK_DIR="${TMPDIR:-/tmp}/ocs-ci-group.lock"
GROUP_LOCK_HELD=0
if [ "${OCS_QUALIFICATION_LOCK_HELD:-0}" != "1" ]; then
    for attempt in 1 2; do
        if mkdir "$LOCK_DIR" 2>/dev/null; then
            printf '%s %s\n' "$$" "$(date -u +%s)" > "$LOCK_DIR/holder"
            GROUP_LOCK_HELD=1
            break
        fi
        holder="$(awk '{print $1}' "$LOCK_DIR/holder" 2>/dev/null || true)"
        if [ -n "$holder" ] && kill -0 "$holder" 2>/dev/null; then
            echo "ABORT: another suite group is running (pid $holder)" >&2
            exit 6
        fi
        echo "removing stale group lock (holder '${holder:-unknown}' is gone)"
        rm -rf "$LOCK_DIR"
    done
    [ "$GROUP_LOCK_HELD" = "1" ] || { echo "ABORT: cannot acquire $LOCK_DIR" >&2; exit 6; }
    trap 'rm -rf "$LOCK_DIR"' EXIT INT TERM
fi

HEAD="$(git rev-parse HEAD 2>/dev/null || echo unknown)"
DIRTY="$(git status --porcelain 2>/dev/null | wc -l)"
LOG_DIR="${TMPDIR:-/tmp}/ocs-ci-${GROUP}-$$"
mkdir -p "$LOG_DIR"

echo "ci group:   $GROUP"
echo "source:     $HEAD"
echo "tree:       $DIRTY uncommitted path(s)"
echo "isolated:   $OCSD (sha256 $(sha256sum "$OCSD" | cut -d' ' -f1))"
echo "logs:       $LOG_DIR"
echo ""

TOTAL=0
FAILED=0
declare -a RESULTS=()

# Baseline orphan test processes. Only processes that appear during this group
# are attributed to it; a leftover from an earlier interrupted run is reported
# but does not fail an otherwise clean group.
collect_test_processes() {
    local d pid args exe
    for d in /proc/[0-9]*; do
        pid="${d#/proc/}"
        [ -r "$d/cmdline" ] || continue
        args="$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)" || continue
        exe="$(readlink -f "$d/exe" 2>/dev/null)" || continue
        case "$exe" in
            "$ROOT/install-isolated/bin/ocsd") echo "ocsd:$pid" ;;
        esac
        case "$args" in
            *"--dbpath ${TMPDIR:-/tmp}/ocs-isolated-"*) echo "mongod:$pid" ;;
        esac
    done
}
PRE_LEAKS="$(collect_test_processes)"

for suite in $(ci_suite_list "$GROUP"); do
    title="$(ci_suite_title "$suite")"
    echo "::group::$suite — $title"
    log="$LOG_DIR/$suite.log"
    start=$SECONDS
    ( ci_suite_run "$suite" ) 2>&1 | tee "$log"
    rc=${PIPESTATUS[0]}
    elapsed=$((SECONDS - start))
    TOTAL=$((TOTAL + elapsed))
    echo "::endgroup::"
    if [ "$rc" = "0" ]; then
        echo "PASS  $suite (${elapsed}s)"
        RESULTS+=("| $suite | PASS | ${elapsed}s |")
    else
        echo "FAIL  $suite (rc=$rc, ${elapsed}s) log=$log"
        echo "::error title=$suite::suite failed (rc=$rc, ${elapsed}s); log $log"
        RESULTS+=("| $suite | FAIL | ${elapsed}s |")
        FAILED=$((FAILED + 1))
        if [ "$KEEP_GOING" != "1" ]; then
            break
        fi
    fi
done

# Leak gate: no isolated daemon and no disposable mongod may outlive this group.
leaks=""
pre_existing=0
for entry in $(collect_test_processes); do
    if printf '%s\n' "$PRE_LEAKS" | grep -qx "$entry"; then
        pre_existing=$((pre_existing + 1))
        continue
    fi
    leaks="$leaks $entry"
done
if [ "$pre_existing" != "0" ]; then
    echo "WARN  pre-existing leftover test process(es) before this group: $pre_existing"
fi
if [ -n "$leaks" ]; then
    echo "FAIL  leaked test processes:$leaks"
    echo "::error title=isolation-leak::leaked test processes:$leaks"
    FAILED=$((FAILED + 1))
fi

echo ""
echo "ci group $GROUP: suites=$((${#RESULTS[@]})) failed=$FAILED duration=${TOTAL}s"
printf '%s\n' "${RESULTS[@]}"

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
        echo "## CI group: $GROUP"
        echo ""
        echo "| Suite | Result | Duration |"
        echo "|---|---|---|"
        printf '%s\n' "${RESULTS[@]}"
        echo ""
        echo "Source: \`$HEAD\` ($DIRTY uncommitted paths)  "
        echo "Isolated binary sha256: \`$(sha256sum "$OCSD" | cut -d' ' -f1)\`  "
        echo "Total suite time: ${TOTAL}s"
    } >> "$GITHUB_STEP_SUMMARY"
fi

if [ "$FAILED" = "0" ]; then
    rm -rf "$LOG_DIR"
    exit 0
fi
exit 1
