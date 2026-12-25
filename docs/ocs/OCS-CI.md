# OCS CI Architecture

Two remote jobs and one local entry point share a single suite registry. Coverage is
preserved: every suite that existed before the split still runs in Full CI and in the
local qualification, and the Fast subset only moves suites earlier, it never removes them.

## 1. Components

| Component | Path | Role |
|---|---|---|
| Suite registry | `misc/tools/ocs/lib/ci-suites.sh` | single source of suite names, group membership and exact commands |
| Group runner | `misc/tools/ocs/run-ci-group.sh <fast\|full>` | runs a group serially, times each suite, emits annotations and a job summary |
| Local qualification | `misc/tools/ocs/run-full-qualification.sh` | rebuilds `install-isolated/` and runs the full group |
| Workflow | `.github/workflows/ci.yml` | `shell syntax`, `fast checks` (push/PR), `full qualification` (manual) |
| Setup action | `.github/actions/setup-isolated/action.yml` | dependencies, MongoDB, isolated build, artifact verification |

The registry is the only place a suite may be added or removed. Workflows and the local
qualification call it, so they cannot drift apart.

## 2. Fast CI

Trigger: every push to `develop`, every pull request, and manual dispatch. Target wall clock
5–10 minutes; the 2026-12-09 Fast job measured 395 s before the admission and multi-service
crash-smoke additions, which add roughly 100–110 s.

| Suite | Why it is fast-critical |
|---|---|
| `charging-integrity` | single-process debit/idempotency fundamentals |
| `charging-cross-process` | multi-process crash recovery |
| `accounting-contract` | R1–R5 accounting mutation contract |
| `gy-mutation-fencing` | fence/receipt retirement correctness |
| `gy-durable-allocation` | allocation intent, recovery, exactly-once grant |
| `session-lifecycle` | daemon-level abnormal cleanup (the step that failed in runs #29/#30) |
| `isolation-config` | generated configuration, listeners, manifest |
| `isolation-negatives` | forged environment and cross-instance rejection |
| `http-boundary` | production HTTP handler database boundary |
| `tariff-preflight` | tariff compatibility and fail-closed selection |
| `tariff-selection` | rule eligibility, specificity, priority and ambiguity (12 s) |
| `gy-service-identity` | service key identity and absent-vs-zero identifiers (7 s) |
| `diameter-smoke` | encoded Diameter: Gy grant/settle/terminate, replay, refusal, Ro voice, Ro SMS (54 s) |
| `daemon-crash-smoke` | two durable interruption boundaries with a real daemon crash (58 s) |
| `session-closure-race` | cleanup held between recount and close, concurrent CCR-U refused (15 s) |
| `session-admission-race` | cleanup cannot claim a session with an outstanding durable admission (18 s) |
| `multi-service-crash-smoke` | two multi-service durable boundaries (initial grant, update settlement) (~80 s) |
| `sms-crash-smoke` | one real CCR-E crash boundary with ledger recovery and replay (~60 s) |
| `chf-foundation` | real HTTP/2 Nchf Create/Update/Release, replay, conflict, sequence and validation (~25 s) |
| `chf-final-usage` | real Nchf termination HOLD, 184/0/225/226-octet final tails, replay/conflict, competing reservation and two services |
| `chf-late-release` | late nonzero/zero/missing Release after cleanup, replay/restart/conflict and Gy isolation |
| `renewal-ownership` | protocol-5 renewal durable admission vs cleanup, Gy and Nchf barriers, cleanup-first refusal |
| `nchf-late-outcome-failure` | late outcome begin/group/finish failure and crash honesty, resume/replay/conflict |

A Fast failure blocks deployment of that candidate.

`diameter-smoke` is a selection, not a matrix: it sends real encoded messages through the
production handlers with the same synthetic peer the Full matrix uses, and asserts the financial
state after each step. It covers Gy CCR-I/U/T with a grant, duplicate CCR-U/CCR-T replayed without
a second debit, a refused INITIAL with no side effects, Ro voice CCR-I/U/T with CC-Time, and a Ro
SMS CCR-E whose request number is replayed. The complete 16-minute Gy matrix stays in Full CI.

## 3. Full CI

Trigger: manual only (`workflow_dispatch`), and required before release or formal
qualification milestones. It runs the complete matrix: the Fast subset plus

`legacy-charged-path`, `reconciliation-harness`, `repair-cas`, `stale-worker`,
`tariff-selection`, `gy-service-identity`, `gy-multi-exec`, `gy-fence-capacity`,
`gy-fence-retirement`, `diameter-gy`, `reconciliation-suites`, `session-cleanup-crash`,
`multi-service-crash-recovery`, `ro-crash-recovery`, `ro-marker-lifecycle`,
`ro-archive-boundary`, `sms-crash-smoke`, `sms-crash-recovery`, `multi-service-usage`,
`usage-schema-compat`, `usage-index-migration`, `quarantine-recovery`, `quarantine-update`,
`chf-foundation`, `chf-final-usage`, `chf-disabled`, `chf-crash-recovery`,
`chf-final-usage-crash`, `chf-missing-final-usage`, `chf-late-release`,
`gy-nchf-shared-account`, `gy-nchf-mixed-crash`, `chf-nrf`, `chf-scp`.

The registry currently holds 24 Fast and 51 Full entries. Multi-service financial suites
(`gy-multi-exec`, `diameter-gy`, `multi-service-*`) run with `OCS_TEST_USAGE_SCHEMA=service`;
the compatibility suite deliberately runs `none`, `legacy`, `both`, `partial`, `wrong_order`
and `extra_unique` to prove the fail-closed policy.

`diameter-gy` sends real encoded Diameter requests through a synthetic responder; the
reconciliation group covers nine scripts. These dominate the runtime and are intentionally not
part of Fast.

Manual invocation (either form):

```bash
gh workflow run ci.yml --ref develop        # GitHub CLI, requires authentication
# or: Actions > ci > Run workflow > branch develop
```

A Full run is never cancelled by a later ordinary push: the concurrency group includes the
trigger name and `cancel-in-progress` is disabled for `workflow_dispatch`.

## 4. Local canonical qualification

```bash
./misc/tools/ocs/run-full-qualification.sh
```

Execution boundary before and after the run:

* A cooperative lock (`${TMPDIR:-/tmp}`/ocs-qualification.lock) refuses to start a
  second qualification; a standalone group run takes `ocs-ci-group.lock` so two groups
  cannot bind the same fixed test ports.
* The source SHA, `git status` output and `git diff HEAD` hash are captured before
  the build and compared after the suites.
* Each isolated artifact (`ocsd`, both harnesses, the synthetic peer, the smoke script)
  is hashed before and after.
* The production startup binary hash, its inode, and the live `ocsd` PID with executable
  path and start time are captured before and after.
* A change to the tree or the artifacts exits 5 and prints
  `ABORTED_EXTERNAL_INTERFERENCE`; a change to the production binary or the live process
  exits 4. Neither is reported as PASS.

The locks are cooperative. They stop a second run that respects them; they cannot stop another
session from editing the tree or replacing `install/bin/ocsd`. The fingerprint comparison is
the backstop, and it reports interference instead of ignoring it.

It rebuilds the isolated prefix from the current working tree, verifies that the harnesses and
`install-isolated/bin/ocsd` exist, runs the full group through the same registry, prints a
per-suite table, fails on the first failing suite, and fails if any isolated daemon or disposable
mongod survived the run. The production startup binary `install/bin/ocsd` is hashed before and
after; any change aborts the qualification.

Targeted work can use the group runner directly after `./compile-isolated.sh`:

```bash
./misc/tools/ocs/run-ci-group.sh fast
./misc/tools/ocs/run-ci-group.sh full --keep-going
```

## 5. Isolation and binary provenance

* The isolated tree is `build-isolated/` → `install-isolated/`; `install/` is never written by
  CI or by the qualification.
* Every suite resolves `install-isolated/bin/ocsd`; the runner aborts if that path resolves to
  the production binary.
* Runners record the executable path and SHA-256 in a 0600 manifest and re-verify it before
  fixture writes.
* The group runner refuses to start when a required artifact is missing; a missing binary is a
  hard failure, never a fallback to an older build.
* Suites run serially. The isolated runner binds fixed HTTP/Diameter ports, so parallel suites
  are not safe until dynamic listener allocation is proven. Correctness wins over wall clock.
* A suite that leaks a daemon or a disposable mongod fails the group. Orphaned isolated daemons
  and disposable mongods whose dbpath no longer exists are reaped before a run starts; a foreign
  client already connected to the disposable database aborts the run.

## 6. Failure diagnostics

* Every suite runs inside a `::group::` block in the Actions log.
* A failure emits `::error title=<suite>::suite failed (rc=N, Ts); log <path>` so the failing
  suite is visible in the check annotations without reading logs.
* The group writes a Markdown table (suite, result, duration) plus source SHA, dirty-path count
  and binary SHA-256 to the job summary.
* `run-recon-isolated.sh` and the lifecycle suite also emit assertion-level annotations.
* No `continue-on-error`; a missing dependency, timeout or skipped mandatory suite is a failure.

## 7. Release qualification policy

1. Implement and review the change.
2. Run the local canonical full qualification on the candidate tree.
3. Commit and push to `origin/develop`.
4. Verify Fast CI for the exact pushed SHA.
5. For a release or formal qualification milestone, trigger Full CI for the same SHA and verify
   every job.
6. Deploy only a candidate whose exact SHA passed the required CI; then perform live handset
   qualification through the existing `screen -x ocs` session.

A CI-only change (workflow, test script, documentation) does not require restarting the live OCS,
but it never qualifies pending product code that is bundled in the same branch. Missing evidence
is not PASS, and a Fast pass is not a Full pass.

## 8. Suite-to-group mapping

| Historical step | Suite | Fast | Full | Local full |
|---|---|---|---|---|
| charging integrity | `charging-integrity` | yes | yes | yes |
| cross-process | `charging-cross-process` | yes | yes | yes |
| legacy charged-path (5 scripts) | `legacy-charged-path` | no | yes | yes |
| reconciliation harness | `reconciliation-harness` | no | yes | yes |
| isolation negatives | `isolation-negatives` | yes | yes | yes |
| isolation config | `isolation-config` | yes | yes | yes |
| HTTP boundary | `http-boundary` | yes | yes | yes |
| repair C apply path | `repair-cas` | no | yes | yes |
| stale-worker fencing | `stale-worker` | no | yes | yes |
| accounting contract | `accounting-contract` | yes | yes | yes |
| Gy mutation fencing | `gy-mutation-fencing` | yes | yes | yes |
| tariff selection | `tariff-selection` | yes | yes | yes |
| service identity | `gy-service-identity` | yes | yes | yes |
| multi-service execution | `gy-multi-exec` | no | yes | yes |
| fence capacity | `gy-fence-capacity` | no | yes | yes |
| fence retirement | `gy-fence-retirement` | no | yes | yes |
| durable allocation | `gy-durable-allocation` | yes | yes | yes |
| tariff preflight | `tariff-preflight` | yes | yes | yes |
| session lifecycle cleanup | `session-lifecycle` | yes | yes | yes |
| Diameter protocol smoke (Gy, Ro voice, Ro SMS) | `diameter-smoke` | yes | yes | yes |
| Daemon crash at two boundaries | `daemon-crash-smoke` | yes | yes | yes |
| Daemon crash at every durable boundary (17) | `daemon-crash-recovery` | no | yes | yes |
| Session closure race with CCR-U | `session-closure-race` | yes | yes | yes |
| Diameter Gy integration | `diameter-gy` | no | yes | yes |
| reconciliation + repair (9 scripts) | `reconciliation-suites` | no | yes | yes |
| Nchf SBI foundation | `chf-foundation` | yes | yes | yes |
| Nchf final usage settlement and identities | `chf-final-usage` | yes | yes | yes |
| Nchf final usage crash boundaries | `chf-final-usage-crash` | no | yes | yes |
| Nchf HOLD missing final Release cleanup | `chf-missing-final-usage` | no | yes | yes |
| Late Release after resource cleanup | `chf-late-release` | yes | yes | yes |
| Protocol-5 renewal vs cleanup ownership | `renewal-ownership` | yes | yes | yes |
| Late outcome persistence failure/crash honesty | `nchf-late-outcome-failure` | yes | yes | yes |
| Gy+Nchf shared-account concurrency | `gy-nchf-shared-account` | no | yes | yes |
| Mixed-protocol crash recovery | `gy-nchf-mixed-crash` | no | yes | yes |
| CHF disabled default | `chf-disabled` | no | yes | yes |
| Nchf Create crash recovery | `chf-crash-recovery` | no | yes | yes |
| CHF NRF registration lifecycle | `chf-nrf` | no | yes | yes |
| CHF SBI routing through SCP | `chf-scp` | no | yes | yes |

## 9. Measured performance

| Configuration | Duration | Notes |
|---|---|---|
| Previous workflow (#28, `12507f6`) | 37 min job | sequential, 29 steps, everything on every push |
| Previous workflow, same SHA, test time | 2224 s | 1010 s Diameter + 546 s reconciliation + 422 s legacy |
| Local Fast group (10 suites, first split) | 192–195 s | measured 2026-12-08, warm build |
| Remote Fast CI, first split (#32, `bdb975b`) | 244 s job | 10 suites |
| Local Fast group (13 suites, closing candidate) | 332 s suites, 335 s wall clock | `461abff`, warm build |
| Remote Fast CI, closing candidate (#34, `461abff`) | 298 s job, 301 s workflow | 13 suites incl. `diameter-smoke` |
| Local full qualification, 22 suites (`461abff`) | 2612 s suites, 2617 s elapsed | includes rebuild, clean drift check |
| Remote Full CI | pending manual run | complete matrix |

## 10. Test-only daemon failpoints

`src/ocs/ocs-fault.c` installs the existing test hooks
(`ocs_db_set_test_hook`, `ocs_gy_exec_set_test_hook`) inside the daemon only when all of these hold:

* `OCS_TEST_FAULT_POINT` names a boundary;
* `/proc/self/exe` resolves inside an `install-isolated/` prefix;
* the `-c` configuration lives in a generated `/tmp/ocs-isolated-<run>` directory;
* that configuration's `db_uri` is loopback and not the production port 27017.

Any failure logs a refusal and leaves the daemon unarmed; a stray variable in production cannot arm
it. The action is `crash` (`_exit(90)`: no shutdown path, durable state exactly as the boundary
wrote it), `hold` (wait for a release file, to open a race window deterministically), or
`fail` (explicit internal fault points return an operation failure without exiting; callers
must not treat an unpersisted write as success). `OCS_TEST_FAULT_SKIP` skips the first N
matches, so a point shared by CCR-I and CCR-U can be reached on the later request.

Boundaries: `after-outcome-begin`, `after-alloc-intent`, `after-alloc-claim`,
`after-alloc-balance`, `before-alloc-activate`, `after-alloc-activate`,
`after-alloc-commit`, `after-service-grant`, `before-outcome-finish`,
`after-outcome-finish`, `after-settle-claim`, `after-settle-delta`,
`before-settle-finalise`, `after-service-settle`, `after-archive`,
`session-cleanup`, `session-cleanup-remaining`, `before-session-close`, `after-renew-admit`,
and the late-outcome persistence boundaries `late-outcome-begin`, `late-outcome-group`,
`late-outcome-finish`, `late-outcome-after-finish`.

Each crash scenario asserts: the marker exists, the daemon is gone, the interrupted durable state,
a fresh daemon recovers on the same database, the retransmitted request is answered once, exactly
one debit, one reservation per grant, one committed allocation intent, one usage record per request
and a balance invariant. The closure race asserts a concurrent CCR-U is refused and no quota is
stranded on the closed session.
## 2026-12-18 shared-account qualification suites

- `chf-late-release` (Fast+Full): late nonzero/zero/missing Release after HOLD cleanup,
  authentic replay vs unresolved refusal, conflict and restart, and Gy reservation isolation.
- `gy-nchf-shared-account` (Full): synchronized Gy+Nchf Initial/Create, constrained 700+300
  allocation and 420/210 settlement, renewal carry/partial/zero, HOLD isolation, exhaustion,
  service/APN independence, adversarial namespace and cross-account collision, Ro unit
  isolation and deterministic 8-iteration burst.
- `gy-nchf-mixed-crash` (Full): isolated OCS crash at renewal/HOLD commit boundaries while
  the peer session stays active; replay resumes exactly once.

- `renewal-ownership` (Fast+Full): protocol-5 renewal durable admission barrier
  (`after-renew-admit`), cleanup blocked while renewal owns the session, Nchf serialized
  renewal barrier, and cleanup-first refusal with no new reservation/grant.
- `nchf-late-outcome-failure` (Fast+Full): begin/group/finish bounded fail and daemon crash;
  no 410/404 before state=1 persists; partial state=0 resumed by same identity/fingerprint;
  replay/conflict preserve usage and balance.

Registry: Fast 24 / Full 51.


## Long-session local qualification suites (2026-12-24)

`test-nchf-long-session-discovery.sh` and `test-nchf-long-session-release-first.sh`
are guarded local qualification commands for the long-session owner-discovery
work; `test-nchf-completed-renew-proof.sh` / `…-recovery.sh` were extended in
place.  They are intentionally not added to `misc/tools/ocs/lib/ci-suites.sh`,
so Fast remains 24 and Full remains 51 (no denominator change and no automatic
dispatch).  Use `OCS_TEST_RESERVATION_INDEX=deploy` when invoking the isolated
runner directly for legacy-fallback tests; the real SMF script seeds the same
unique index in its own disposable database.  Full CI 51 was NOT_RUN for this
local candidate; exact-SHA remote CI is pending manual push.

## Legacy admission cursor ownership local qualification suites (2026-12-25)

`test-nchf-legacy-cursor-reentry.sh`, `test-nchf-legacy-cursor-cap.sh` and
`test-nchf-legacy-cursor-release-first.sh` are guarded local qualification
commands for exact per-token legacy discovery progress, pending-owner hints,
bounded late-evidence rechecks and strict 64/page + 128/request + 4096/token
budgets.  They are intentionally not added to
`misc/tools/ocs/lib/ci-suites.sh` and do not change workflow triggers or the
registry denominator (Fast 24 / Full 51).  `test-nchf-long-session-discovery.sh`
and the completed-renew proof/recovery scripts remain the C08/C09 regression
entries.  Local C01–C09 runs and real frozen SMF/UPF Release-first evidence are
kept under local ignored `reports/`; exact-SHA hosted CI for this candidate is
PENDING manual push and Full 51 is NOT_RUN.  Old binaries must not be treated
as safe rollback while unknown/pending/in-flight residual admission tokens or
uncertain progress writes exist.
