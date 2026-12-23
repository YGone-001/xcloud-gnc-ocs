#!/bin/bash
# ci-suites.sh — single registry of CI suites.
#
# Every suite is defined once here and used by:
#   * .github/workflows/ci.yml   (fast and full jobs)
#   * misc/tools/ocs/run-ci-group.sh
#   * misc/tools/ocs/run-full-qualification.sh
#
# Keep commands identical to the historical workflow so coverage is preserved.

CI_FAST_SUITES=(
    charging-integrity
    charging-cross-process
    accounting-contract
    gy-mutation-fencing
    gy-durable-allocation
    session-lifecycle
    isolation-config
    isolation-negatives
    http-boundary
    tariff-preflight
    tariff-selection
    gy-service-identity
    diameter-smoke
    daemon-crash-smoke
    session-closure-race
    session-admission-race
    multi-service-crash-smoke
    multi-service-usage
    sms-crash-smoke
    chf-foundation
    chf-final-usage
    chf-late-release
    renewal-ownership
    nchf-late-outcome-failure
)

# Full CI is the complete matrix: the fast subset plus every remaining suite.
CI_FULL_SUITES=(
    charging-integrity
    charging-cross-process
    legacy-charged-path
    reconciliation-harness
    isolation-negatives
    isolation-config
    http-boundary
    repair-cas
    stale-worker
    accounting-contract
    gy-mutation-fencing
    tariff-selection
    gy-service-identity
    gy-multi-exec
    gy-fence-capacity
    gy-fence-retirement
    gy-durable-allocation
    tariff-preflight
    session-lifecycle
    diameter-smoke
    daemon-crash-recovery
    session-closure-race
    session-admission-race
    session-cleanup-crash
    multi-service-crash-smoke
    multi-service-crash-recovery
    ro-crash-recovery
    ro-marker-lifecycle
    ro-archive-boundary
    sms-crash-smoke
    sms-crash-recovery
    multi-service-usage
    usage-schema-compat
    usage-index-migration
    quarantine-recovery
    quarantine-update
    chf-foundation
    chf-final-usage
    chf-late-release
    renewal-ownership
    nchf-late-outcome-failure
    gy-nchf-shared-account
    gy-nchf-mixed-crash
    chf-disabled
    chf-crash-recovery
    chf-final-usage-crash
    chf-missing-final-usage
    chf-nrf
    chf-scp
    diameter-gy
    reconciliation-suites
)

# Human-readable grouping mirrors the historical workflow step names.
ci_suite_title() {
    case "$1" in
        charging-integrity)     echo "Charging integrity suite" ;;
        charging-cross-process) echo "Cross-process and crash recovery" ;;
        legacy-charged-path)    echo "Legacy charged-path simulations" ;;
        reconciliation-harness) echo "Reconciliation harness (review closure, scan overlap)" ;;
        isolation-negatives)    echo "Isolation negative tests" ;;
        isolation-config)       echo "Isolated daemon configuration and sockets" ;;
        http-boundary)          echo "Production HTTP boundary regression" ;;
        repair-cas)             echo "Repair Engine actual C apply path" ;;
        stale-worker)           echo "Stale-worker mutation fencing" ;;
        accounting-contract)    echo "Unified accounting mutation contract (R1-R5)" ;;
        gy-mutation-fencing)    echo "Gy durable mutation fencing and receipt retirement" ;;
        tariff-selection)       echo "Deterministic tariff rule selection" ;;
        gy-service-identity)    echo "Gy canonical service identity and boundaries" ;;
        gy-multi-exec)          echo "Gy multi-service execution, recovery and replay" ;;
        gy-fence-capacity)      echo "Gy fence admission capacity (cross-process)" ;;
        gy-fence-retirement)    echo "Gy operation retirement and historical evidence" ;;
        gy-durable-allocation)  echo "Gy durable allocation and crash recovery" ;;
        tariff-preflight)       echo "Tariff configuration compatibility preflight" ;;
        session-lifecycle)      echo "Session lifecycle cleanup through the daemon" ;;
        diameter-smoke)         echo "Encoded Diameter smoke (Gy, Ro voice, Ro SMS)" ;;
        daemon-crash-smoke)     echo "Daemon crash recovery smoke (two durable boundaries)" ;;
        daemon-crash-recovery)  echo "Daemon crash recovery across every durable boundary" ;;
        session-closure-race)   echo "Session closure concurrent with a CCR-U" ;;
        session-admission-race) echo "Durable session admission versus cleanup claim" ;;
        session-cleanup-crash)   echo "Cleanup crash between two service settlements" ;;
        multi-service-crash-smoke) echo "Multi-service daemon crash smoke (two boundaries)" ;;
        multi-service-crash-recovery) echo "Multi-service daemon crash recovery across boundaries" ;;
        ro-crash-recovery)      echo "Ro voice debit/swap/usage daemon crash recovery" ;;
        ro-marker-lifecycle)    echo "Ro voice marker retirement and replay lifecycle" ;;
        ro-archive-boundary)    echo "Ro archive-before-unset interruption and replay" ;;
        sms-crash-smoke)        echo "SMS EVENT daemon crash smoke" ;;
        sms-crash-recovery)     echo "SMS EVENT daemon crash recovery across boundaries" ;;
        quarantine-update)      echo "Quarantined Gy UPDATE settlement recovery" ;;
        multi-service-usage)    echo "Multi-service Usage persistence under the service-aware index" ;;
        usage-schema-compat)    echo "Multi-service refusal under incompatible Usage indexes" ;;
        usage-index-migration)  echo "Usage index preflight, migration and post-migration multi-service" ;;
        quarantine-recovery)    echo "Quarantined Usage recovery and idempotent retransmission" ;;
        diameter-gy)            echo "Diameter Gy integration" ;;
        reconciliation-suites)  echo "Reconciliation and repair suites" ;;
        chf-foundation)         echo "Nchf_ConvergedCharging SBI foundation (HTTP/2, financial outcome)" ;;
        chf-disabled)           echo "CHF disabled default and existing runtime isolation" ;;
        chf-crash-recovery)     echo "Nchf Create daemon crash, durable recovery and replay" ;;
        chf-nrf)                echo "CHF NRF registration, heartbeat, recovery and deregistration" ;;
        chf-scp)                echo "CHF SBI routing through SCP (NRF management and Nchf)" ;;
        chf-final-usage)        echo "Nchf termination hold, final usage settlement and release identity" ;;
        chf-final-usage-crash)  echo "Nchf final usage crash recovery at every financial write" ;;
        chf-missing-final-usage) echo "Nchf HOLD bounded cleanup when final Release is missing" ;;
        chf-late-release)       echo "Late Release after resource cleanup, nonzero/zero/missing and Gy isolation" ;;
        renewal-ownership)      echo "Protocol-5 renewal admission versus cleanup ownership" ;;
        nchf-late-outcome-failure) echo "Late outcome persistence failure/crash honesty and resume" ;;
        gy-nchf-shared-account) echo "Gy+Nchf shared-account concurrency, renewal carry and unit isolation" ;;
        gy-nchf-mixed-crash)    echo "Mixed-protocol crash recovery for renewal and HOLD" ;;
        *) echo "$1" ;;
    esac
}

ci_suite_list() {
    case "$1" in
        fast) printf '%s\n' "${CI_FAST_SUITES[@]}" ;;
        full) printf '%s\n' "${CI_FULL_SUITES[@]}" ;;
        *) echo "unknown group: $1" >&2; return 2 ;;
    esac
}

ci_suite_run() {
    local suite="$1"
    case "$suite" in
        charging-integrity)
            ./misc/tools/ocs/test-charging-integrity.sh ;;
        charging-cross-process)
            ./misc/tools/ocs/test-charging-cross-process.sh ;;
        legacy-charged-path)
            set -e
            for s in test-sms-event-safety.sh test-ccrt-failure-safe.sh \
                     test-ccru-failure-safe.sh test-ccri-crash-durability.sh \
                     test-cross-path-concurrency.sh; do
                echo "=== $s"
                ./misc/tools/ocs/run-legacy-isolated.sh "misc/tools/ocs/$s"
            done ;;
        reconciliation-harness)
            set -e
            ./misc/tools/ocs/test-repair-review-closure.sh
            ./misc/tools/ocs/test-scan-overlap.sh ;;
        isolation-negatives)
            ./misc/tools/ocs/test-isolation-negatives.sh ;;
        isolation-config)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-isolation-config.sh ;;
        http-boundary)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-http-boundary.sh ;;
        repair-cas)
            set -e
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-repair-cas.sh
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-repair-index.sh ;;
        stale-worker)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-stale-worker-cross.sh ;;
        accounting-contract)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-accounting-contract.sh ;;
        gy-mutation-fencing)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-gy-mutation-fencing.sh ;;
        tariff-selection)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-tariff-selection.sh ;;
        gy-service-identity)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-gy-service-identity.sh ;;
        gy-multi-exec)
            OCS_TEST_USAGE_SCHEMA=service \
                ./misc/tools/ocs/run-recon-isolated.sh \
                misc/tools/ocs/test-gy-multi-exec.sh ;;
        diameter-gy)
            OCS_TEST_USAGE_SCHEMA=service \
                ./misc/tools/ocs/test-diameter-gy.sh ;;
        gy-fence-capacity)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-gy-fence-capacity.sh ;;
        gy-fence-retirement)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-gy-fence-retirement.sh ;;
        gy-durable-allocation)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-gy-durable-allocation.sh ;;
        tariff-preflight)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-tariff-preflight.sh ;;
        session-lifecycle)
            OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000005010 \
                OCS_TEST_LIFECYCLE_INTERVAL=2 \
                ./misc/tools/ocs/run-recon-isolated.sh \
                misc/tools/ocs/test-session-lifecycle-cleanup.sh ;;
        diameter-smoke)
            ./misc/tools/ocs/test-diameter-smoke.sh ;;
        daemon-crash-smoke)
            OCS_CRASH_POINTS="after-outcome-begin:initial,after-alloc-balance:initial" \
                ./misc/tools/ocs/test-daemon-crash-matrix.sh ;;
        daemon-crash-recovery)
            ./misc/tools/ocs/test-daemon-crash-matrix.sh ;;
        multi-service-usage)
            OCS_TEST_USAGE_SCHEMA=service \
                ./misc/tools/ocs/test-multi-service-usage.sh ;;
        usage-schema-compat)
            ./misc/tools/ocs/test-usage-schema-compat.sh ;;
        usage-index-migration)
            ./misc/tools/ocs/test-usage-index-migration.sh ;;
        quarantine-recovery)
            OCS_TEST_USAGE_SCHEMA=service \
                OCS_TEST_FAULT_POINT=after-service-settle \
                OCS_TEST_FAULT_ACTION=hold \
                ./misc/tools/ocs/test-quarantine-recovery.sh ;;
        session-closure-race)
            OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000005210 \
                OCS_TEST_LIFECYCLE_INTERVAL=2 \
                OCS_TEST_FAULT_POINT=before-session-close \
                OCS_TEST_FAULT_ACTION=hold \
                ./misc/tools/ocs/test-session-closure-race.sh ;;
        session-admission-race)
            OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000005220 \
                OCS_TEST_LIFECYCLE_INTERVAL=2 \
                OCS_TEST_FAULT_POINT=after-session-admit \
                OCS_TEST_FAULT_ACTION=hold \
                ./misc/tools/ocs/test-session-admission-race.sh ;;
        session-cleanup-crash)
            OCS_TEST_LIFECYCLE=1 OCS_TEST_LIFECYCLE_IMSI=999000000005230 \
                OCS_TEST_LIFECYCLE_INTERVAL=2 \
                OCS_TEST_FAULT_POINT=session-cleanup \
                OCS_TEST_FAULT_SKIP=1 OCS_TEST_FAULT_ACTION=crash \
                ./misc/tools/ocs/test-session-cleanup-crash.sh ;;
        multi-service-crash-smoke)
            OCS_MS_CRASH_CASES='after-service-grant:initial:0 after-service-settle:update:0' \
                ./misc/tools/ocs/test-multi-service-crash-matrix.sh ;;
        multi-service-crash-recovery)
            ./misc/tools/ocs/test-multi-service-crash-matrix.sh ;;
        ro-crash-recovery)
            ./misc/tools/ocs/test-ro-crash-matrix.sh ;;
        ro-marker-lifecycle)
            OCS_TEST_DIAMETER_PEER=1 \
                ./misc/tools/ocs/run-recon-isolated.sh \
                misc/tools/ocs/test-ro-marker-lifecycle.sh ;;
        ro-archive-boundary)
            OCS_TEST_DIAMETER_PEER=1 OCS_TEST_FAULT_POINT=after-ro-archive \
                OCS_TEST_FAULT_ACTION=crash OCS_TEST_FAULT_SKIP=1 \
                ./misc/tools/ocs/run-recon-isolated.sh \
                misc/tools/ocs/test-ro-archive-boundary.sh ;;
        sms-crash-smoke)
            OCS_SMS_CRASH_CASES="after-sms-usage" \
                ./misc/tools/ocs/test-sms-crash-matrix.sh ;;
        sms-crash-recovery)
            ./misc/tools/ocs/test-sms-crash-matrix.sh ;;
        quarantine-update)
            OCS_TEST_DIAMETER_PEER=1 OCS_TEST_USAGE_SCHEMA=service \
                OCS_TEST_FAULT_POINT=after-service-settle \
                OCS_TEST_FAULT_ACTION=hold \
                ./misc/tools/ocs/run-recon-isolated.sh \
                misc/tools/ocs/test-quarantine-update.sh ;;
        chf-foundation)
            ./misc/tools/ocs/test-chf-foundation.sh ;;
        chf-disabled)
            ./misc/tools/ocs/run-recon-isolated.sh misc/tools/ocs/test-chf-disabled.sh ;;
        chf-crash-recovery)
            OCS_TEST_CHF=1 OCS_TEST_FAULT_POINT=after-service-grant \
                OCS_TEST_FAULT_ACTION=crash \
                ./misc/tools/ocs/test-chf-crash-recovery.sh ;;
        chf-nrf)
            ./misc/tools/ocs/test-chf-nrf.sh ;;
        chf-scp)
            ./misc/tools/ocs/test-chf-scp.sh ;;
        chf-final-usage)
            ./misc/tools/ocs/test-nchf-final-usage.sh ;;
        chf-final-usage-crash)
            ./misc/tools/ocs/test-nchf-final-usage-crash.sh ;;
        chf-missing-final-usage)
            ./misc/tools/ocs/test-nchf-hold-missing-usage.sh ;;
        chf-late-release)
            ./misc/tools/ocs/test-nchf-late-release.sh ;;
        renewal-ownership)
            set -e
            ./misc/tools/ocs/test-renewal-ownership.sh
            ./misc/tools/ocs/test-gy-after-archive-recovery.sh
            ./misc/tools/ocs/test-gy-renew-replay-guard.sh
            ./misc/tools/ocs/test-gy-renew-replay-overlap.sh
            ./misc/tools/ocs/test-gy-replay-failure-seams.sh ;;
        nchf-late-outcome-failure)
            ./misc/tools/ocs/test-nchf-late-outcome-failure.sh ;;
        gy-nchf-shared-account)
            ./misc/tools/ocs/test-gy-nchf-shared-account.sh ;;
        gy-nchf-mixed-crash)
            ./misc/tools/ocs/test-gy-nchf-mixed-crash.sh ;;
        reconciliation-suites)
            set -e
            for s in test-reconciliation.sh test-reconciliation-history.sh \
                     test-reconciliation-global.sh test-reconciliation-deferred.sh \
                     test-reconciliation-pagination.sh \
                     test-reconciliation-stabilization.sh \
                     test-reconciliation-gy-ccri.sh \
                     test-repair-engine.sh test-repair-review.sh; do
                echo "=== $s"
                ./misc/tools/ocs/run-recon-isolated.sh "misc/tools/ocs/$s"
            done ;;
        *)
            echo "unknown suite: $suite" >&2
            return 2 ;;
    esac
}