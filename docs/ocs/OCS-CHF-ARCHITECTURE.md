# OCS Converged Charging (CHF) Architecture

Status: initial SBI foundation implemented and isolated-tested; not exposed to
the live core network. Local working evidence is kept under `reports/` and is
not committed.

## 1. Scope and position

The OCS is a single-process, single-writer charging system. This document
defines how a 5G CHF service-based interface (Nchf) is added **without** a second
financial authority:

```text
EPC PGW-C / SMF            IMS charging producer           5GC SMF
     |  Diameter Gy              |  Diameter Ro                  |  Nchf
     v                           v                               v
  Gy adapter                 Ro adapter                    CHF SBI adapter
     \___________________________|_______________________________/
                                 |
                    Unified Charging Contract
                    (service identity, units, request identity)
                                 |
                    Unified Financial Authority
       Rating / Tariff / Balance / Reservation / Usage / Settlement
                 Recovery / Replay / Reconciliation
                                 |
                      Existing MongoDB persistence
```

* One MongoDB database, one `ocsd` process, one authoritative writer. The
  existing instance lock and database writer lock stay in force.
* Protocol adapters are independent at the wire level. They do not own balances
  and must not implement a second mutation engine.
* CHF is disabled unless explicitly configured. The default `ocs.yaml` keeps
  the listener absent, so existing Gy/Ro deployments are unchanged.

## 2. Standards baseline

| Item | Value | Evidence |
|---|---|---|
| API specification | 3GPP TS 32.291 V17.45.0 | `lib/sbi/support/r17-20260316-openapitools-7.20.0/standard/TS32291_Nchf_ConvergedCharging.yaml` |
| OpenAPI document version | 3.1.12 | same file, `info.version` |
| Service API version in URI | `v3` | `servers[0].url = {apiRoot}/nchf-convergedcharging/v3` |
| Release baseline | Release 17 | the vendored OpenAPI set is the R17 set |
| HTTP transport | HTTP/2 (SBI), JSON | TS 29.500 / TS 29.501 |
| Architecture references | TS 32.240, TS 32.255, TS 32.290, TS 32.299, TS 23.501, TS 23.502, TS 29.244, TS 33.501 | design references, not implemented in full |

The R17/v3 documents were selected because they are the authoritative set
already vendored in this repository. The deployed 5GC network **does not
implement an Nchf client** (section 7), so this selection is a foundation
baseline, not a claim of live interoperability with the deployed SMF.

Not implemented in this iteration: Nchf notifications, one-time events,
SMS/IMS charging over Nchf, online/offline indicators other than the data
session path, and OAuth2. See section 10.

## 3. Protocol-neutral charging identity

File: `src/ocs/chf-identity.c`.

The identity is a length-delimited canonical string (`name=<length>:<value>|`)
hashed with SHA-256. Length prefixes make an absent optional field
distinguishable from an empty one, and field ordering is fixed.

Fields: protocol namespace (`nchf-convergedcharging/v3`), operation
(create/update/release), SUPI, NF consumer instance id, node functionality, PDU
session id, charging id, DNN, S-NSSAI (presence, SST, SD), invocation sequence
number, and — for Create only — the invocation timestamp.

Rules:

1. **No namespace collision.** Every persisted CHF session id is
   `chf-<32 hex>`. A Gy Session-Id and an Nchf ChargingDataRef with identical
   characters cannot address the same session, reservation, outcome or usage
   row.
2. **ChargingDataRef is not a Session-Id.** The reference identifies the
   charging data resource; it is derived from Create identity and is returned in
   the `Location` header. REQUEST identity inside the engine is
   `sha256(imsi|session_id|cc_request_type|cc_request_number)` with the
   namespaced `session_id`.
3. **DNN is not APN by assumption.** The CHF adapter maps the request DNN into
   the tariff lookup key because the current tariff model is APN-based. This is
   an explicit adapter mapping, not an assertion that the two identifiers are
   universally interchangeable. A future 5G-native tariff dimension needs its
   own rule model.
4. **Create reference excludes per-unit values.** A retransmission of the same
   Create body returns the same resource and replays the committed response. A
   changed body with the same Create identity is a payload conflict, not a new
   session.
5. **Integer widths.** Rating groups are `uint32`; volumes are `uint64` and are
   converted to the persisted `int64` only after a range check. JSON numbers are
   parsed through cJSON doubles, so values above 2^53-1 are rejected as
   `VOLUME_EXCEEDS_PERSISTED_RANGE` instead of being rounded. Accepted volumes
   are exact integers.

## 4. Shared account and quota contract

CHF and Gy operate on the same documents:

| Concern | Collection | Owner |
|---|---|---|
| Subscriber and plan | `ocs_subscribers`, `ocs_tariff_plans` | shared |
| Balance | `ocs_balances` | shared |
| Session | `ocs_sessions` (`session_id = chf-...` for Nchf) | shared |
| Reservation | `ocs_reservations` | shared |
| Usage | `ocs_usage_records` (service-aware unique key) | shared |
| Durable request outcome | `ocs_gy_request_outcomes` | shared |
| Allocation intent | `ocs_gy_allocations` | shared |

The invariant `total = used + reserved + available` is maintained by the same
conditional updates for every adapter. There is no shadow CHF balance and no
synchronisation step.

Concurrent Gy and Nchf requests compete for the same `data_available` through
the existing admission fence (see section 6). A granted unit always corresponds
to a durable reservation; the CHF response never advertises quota that was not
reserved.

## 5. Financial authority reuse

The adapter calls the existing service-level execution path instead of
duplicating rating, balance or reservation logic:

| Existing function | Use from CHF |
|---|---|
| `ocs_db_select_tariff_rule` | unchanged, inside `ocs_gy_execute_multi` |
| `ocs_gy_execute_multi` | executes settle/grant per service with namespaced session id |
| `ocs_gy_request_fingerprint` | payload conflict detection |
| `ocs_db_gy_outcome_*` | durable whole-request outcome, replay and resume |
| `ocs_db_reserve_quota_service` | allocation intent, admission, balance CAS |
| `ocs_db_settle_remaining_session_reservations` | Release settles every remaining service |
| `ocs_db_close_reservations_by_session`, `ocs_db_close_session` | Release closes the session |
| `ocs_db_claim_session_termination` | Release claims the session before settling |
| `ocs_db_insert_usage_with_cca` | Usage evidence per service and request |

`ocs_gy_execute_multi` is **not** exposed as a CHF API. The CHF adapter owns
HTTP parsing, validation, resource semantics, status codes and the mapping to
the service-level call. The engine receives only protocol-neutral service data
(IMSI, namespaced session, DNN-as-APN, request type/number, rating groups,
units).

Mapping:

| Nchf | Engine |
|---|---|
| Create | `cc_request_type = 1` |
| Update | `cc_request_type = 2` |
| Release | `cc_request_type = 3` + settle remaining + close |
| `invocationSequenceNumber` | `cc_request_number` |
| `multipleUnitUsage[].ratingGroup` | service rating group (present) |
| `requestedUnit.totalVolume` | requested octets |
| `usedUnitContainer[].totalVolume` | summed used octets |
| `pduSessionInformation.dnnId` | tariff lookup APN |

## 6. SBI foundation

Files: `src/ocs/chf-context.c`, `src/ocs/chf-path.c`.

* Transport: the project's existing SBI HTTP/2 server (nghttp2 backend in
  `lib/sbi`). No new HTTP stack and no second event loop; the listener is
  polled by the OCS main loop.
* Listener: configured under `ocs.chf.sbi.server` and parsed by the shared
  `ogs_sbi_context_parse_server_config()`, so address, port, advertise, TLS
  key/cert and client verification use the same semantics as other NFs.
* Enable/disable: `ocs.chf.enabled`. Disabled means no SBI context and no
  listener; `/chf-info` reports `enabled=false`, `started=false`, `port=0`.
* Routing: exactly three POST resources:
  * `POST /nchf-convergedcharging/v3/chargingdata`
  * `POST /nchf-convergedcharging/v3/chargingdata/{ChargingDataRef}`
  * `POST /nchf-convergedcharging/v3/chargingdata/{ChargingDataRef}/release`
* Limits: `max_request_bytes` (default 65536, hard maximum 16 MiB) and
  `max_services` (default 8). A larger body is answered `413` before parsing;
  a larger rating-group count is `400`.
* Validation: JSON object, required invocation timestamp/sequence,
  `subscriberIdentifier` in `imsi-<digits>` form, NF consumer identification,
  PDU session charging information with DNN and PDU session id, at least one
  `multipleUnitUsage` entry, unique rating groups, volume units only.
* Errors use `application/problem+json` ProblemDetails with a stable `cause`.
* Consumer boundary: the request must carry `nfConsumerIdentification.nFName`;
  an optional `consumer_allowlist` restricts which NF instance ids may charge.
  OAuth2 and mTLS client authentication are **not** implemented; a deployment
  that exposes the listener beyond a trusted SCP/TLS boundary must terminate
  authentication in front of OCS (TS 33.501 scope).

### HTTP and financial semantics

| Operation | Success | Body |
|---|---|---|
| Create | `201` + `Location` | `ChargingDataResponse` with per-unit result codes |
| Update | `200` | `ChargingDataResponse` with per-unit result codes |
| Release | `204` | none |

HTTP status describes the operation; `multipleUnitInformation[].resultCode`
carries the charging result (2001, 5012, ...). They are not mechanically
converted into each other.

* Create with no authorized rating group answers `403` and a
  `ChargingDataResponse` body, because no charging session was created.
* A released resource answers `410` for a new invocation; a retransmission of
  the committed invocation still replays (`204` for Release, `200` for Update).
* An unknown reference is `404`; a stale sequence number is `400`; a reused
  identity with a different payload is `400`
  (`REQUEST_IDENTITY_CONFLICT`).

## 7. Durable financial recovery

The CHF path inherits every applied Gy fence:

1. Create/Update/Release are keyed by namespaced session + request type +
   sequence number in `ocs_gy_request_outcomes`.
2. A completed outcome is replayed without any financial work. A different
   fingerprint under the same identity is refused.
3. Update and Release admission rejects an invocation number that is not
   strictly newer than the highest recorded invocation for the session, unless
   it is an exact replay. This prevents an older Update from settling a newer
   reservation.
4. Release claims the session (`ocs_db_claim_session_termination`) before
   settling remaining reservations, so a lifecycle cleanup cannot settle the
   same reservation.
5. Grants use the durable allocation intent, admission token and balance
   receipt fences. A crash between steps is completed by recovery, never by
   recomputing a delta.
6. Usage rows use the service-aware unique identity. A schema that cannot
   represent the request refuses the grant (no financial effect) or quarantines
   the Usage as the existing engine specifies.

Known boundary: standalone MongoDB has no multi-document transaction. The
sequence is intent -> balance receipt -> reservation state; a crash is
converged by recovery and reconciliation, not by pretending the two writes are
atomic.

## 8. NRF foundation

CHF builds a stable NF instance identity (derived from host, configuration path
and database URI when not configured) and an `nfProfile` document:

* `nfType = CHF`, `nfStatus = REGISTERED`
* `nfServices[0].serviceName = nchf-convergedcharging`
* `apiVersionInUri = v3`, `apiFullVersion = 3.1.12`
* scheme/address/port from the configured listener

The profile is registered by `src/ocs/chf-nrf.c` when `ocs.chf.nrf.enabled`
is true: NFRegister (PUT), heartbeat (PATCH with `application/json-patch+json`),
NFDeregister (DELETE), expiry and re-registration after an NRF restart. The
registration is opt-in; the default and live configuration keeps it disabled.
See `docs/ocs/OCS-CHF-NRF.md` for the contract and the 23-assertion
`chf-nrf` suite against a disposable nrfd.

The deployed NRF accepts NF profiles generically: it requires
`nfInstanceId`, `nfType` and `nfStatus`, and resolves service names through the
OpenAPI enum that already contains `nchf-convergedcharging`. It does not
implement a CHF-specific discovery path for an SMF that has no Nchf client.

## 9. SMF, UPF and IMS evolution

See `docs/ocs/OCS-CHF-SMF-INTEGRATION.md` for the audited evidence and the
concrete plan. Summary:

* The deployed SMF (xcloud 2.8.0, `R50V208-7-g50bbd5f5f`) has **no Nchf
  charging client**. Its charging is Diameter Gy over PFCP URR volume/time
  quotas.
* The UPF implements URR accumulation and quota/threshold reporting.
* Enabling Nchf requires an SMF charging-client implementation and an explicit
  per-session path selection. Running Gy and Nchf concurrently for one PDU
  session without an interworking contract is forbidden.
* Existing IMS Ro charging and the P-CSCF N5 policy interface are separate
  state machines; future IMS Nchf work belongs to an IMS charging function
  (IMS-GWF/CTF) per TS 32.260/32.275, not to the P-CSCF N5 path.

## 10. Explicit limitations

* Only PDU-session data charging with volume units is implemented.
* One `multipleUnitUsage` entry per rating group; duplicate rating groups are
  rejected rather than merged.
* No Nchf notifications, `oneTimeEvent`, SMS/IMS charging, or non-volume units.
* NRF NFStatusSubscribe is not implemented (no CHF subscriptions are needed);
  invalid response bodies and mTLS to a live NRF are not exercised.
* No OAuth2/mTLS consumer authentication; NF identification plus allowlist.
* JSON volume values are exact only up to 2^53-1 (documented and enforced).
* No live 5G SA charging claim: the deployed SMF cannot call Nchf.
* No application-level per-request timeout on the SBI listener; the shared
  nghttp2 transport handles connection liveness, and a stalled client stream is
  bounded only by the peer/connection. A request timeout is a next-step item.

## 11. Qualification

* `chf-foundation` (Fast and Full): real HTTP/2 requests against a disposable
  ocsd and MongoDB, covering Create/Update/Release financial effects, replay,
  payload conflict, stale sequence, released resource, validation, method,
  media type, size limit, unknown subscriber and the balance invariant.
* `chf-disabled` (Full): default deployment has no listener and no advertised
  profile; existing administrative endpoints are unaffected.
* `chf-crash-recovery` (Full): a real daemon crash at `after-service-grant`
  during an HTTP/2 Create; the retransmission after restart resumes the stored
  outcome, reserves exactly once and Release settles one 400-octet debit.
* `chf-nrf` (Full): 23 assertions for NFRegister, discovery, heartbeat,
  restart idempotency, NRF loss and recovery, graceful deregistration and
  unsupported API version rejection against a disposable loopback nrfd.
* All pre-existing Gy/Ro/SMS suites remain in the registry unchanged.

These are isolated, B-grade (isolated runtime) evidence. They are not a
Diameter-to-Nchf interworking test and not a live 5G charging acceptance.
## 15. Final usage hold and identity-aware Release settlement (2026-12-17)

When a CHF Update terminates service (zero/absent grant with Final-Unit TERMINATE) the
unspent entitlement is retained as a bounded non-forwarding HOLD reservation instead of being
returned to available immediately:

- The source reservation is settled with protocol 4 (`GY_MUTATION_PROTOCOL_HOLD`, plan fields
  `settle_held`, `settle_hold_target`, `settle_hold_operation_id`,
  `settle_hold_usage_fingerprint`). Debit is actual usage; the remaining entitlement is
  transferred into an active `grant_cc_request_type="HOLD"` reservation (deterministic _id
  derived from source reservation, operation identity and canonical usage fingerprint) while
  `data_reserved` stays unchanged for that remainder.
- The terminating Release settles the HOLD reservation with its final usage (totalVolume or
  uplink+downlink). Example: grant 1800, Update 1575, final Release 80UL+104DL = 184 gives
  total debit 1759, returned 41, zero outstanding reservation. Zero tail returns all 225;
  exact 225 closes with 0 returned; a 1-octet excess is charged as bounded overuse only when
  available funds cover it (no negative availability, no impact on other reservations).
- Identity-aware settlement uses the reservation identity, operation identity (`settle_` /
  `release` mutation id) and canonical usage fingerprint. A replay backed by the matching
  durable reservation/receipt is idempotent; the same operation with a different usage
  fingerprint is a conflict (HTTP 400); positive usage with no active reservation or matching
  receipt is UNMATCHED_TAIL and persists a visible unresolved outcome (HTTP 500
  FINAL_USAGE_UNRESOLVED) instead of returning 204 or recording a zero debit.
- Uncovered overuse (availability insufficient) fails closed before any claim/plan write with
  `uncovered_overuse`; the HOLD remains active and the outcome is visibly refused.
- Crash recovery: an active reservation carrying a pending protocol-4 plan resumes the source
  reservation, not the HOLD reservation created by its interrupted plan; the HOLD creation
  is idempotent by deterministic _id. All claim/delta/finalise/usage/outcome crash boundaries
  are covered by `test-nchf-final-usage-crash.sh`.
- Bounded missing-final-report route: stale-session lifecycle cleanup settles a HOLD with zero
  usage, returns the unspent entitlement and records `hold_state=released_without_final_usage`
  and `final_usage_missing=true` with a warning, retaining evidence of unresolved exposure.
- Schema evolution is additive: hold fields are optional, old reservations without them keep
  default zero/empty values, and protocol-3 plans/records continue to follow the existing
  contracts.

## 16. Shared Gy + Nchf account concurrency, late Release and renewal carry (2026-12-18)

### 16.1 Late invocation on a closed or missing resource
- A new Update/Release invocation for a resource already closed by stale cleanup is never
  treated as successful settlement. If reported usage is positive, OCS persists a durable
  `ocs_gy_request_outcomes` row with `cca_result=5012`, `service_state=3`, the original
  `used_octets`, and `outcome_note="final_usage_unresolved_after_release"`; the HTTP response
  is 410 with Problem cause `FINAL_USAGE_UNRESOLVED_AFTER_RELEASE`. Balance and any later
  reservation are untouched.
- Late zero usage records closure only (`resource_released_zero_tail`, 410
  `CHARGING_DATA_RESOURCE_RELEASED`); a missing session records `resource_missing_zero_tail`
  (404 `CHARGING_DATA_REF_NOT_FOUND`). Identical replay returns the same durable 410/404 body;
  changed payload under the same request identity is rejected as 400
  `REQUEST_IDENTITY_CONFLICT` without touching the outcome.
- Genuine committed Release replay remains 200/204 idempotent through the normal outcome
  replay path. A late Release replay remains refused; it is never converted to 204.
- SMF validates Release dispositions separately: 200/204 is committed settlement; 410 with
  nonzero reported usage or cause `FINAL_USAGE_UNRESOLVED_AFTER_RELEASE` becomes UNRESOLVED
  journal/recovery exposure preserving reported `used/ul/dl`; bare/zero 410 is resource closure
  (`release_resource_closed`) and never financial success. Recovery treats UNRESOLVED release
  as terminal unresolved exposure instead of redispatching forever.

### 16.2 Renewal remaining-entitlement carry (protocol 5)
- On CCR-U / Nchf Update, OCS settles reported usage U from old reservation A but does not
  return the unused remainder R=max(A-U,0) to global availability. Desired policy grant G is
  capped by remaining credit `R + available`; the new active reservation holds
  `S = max(R, G_actual)` and only `max(0, S-R)` is taken from available. Balance delta is
  `used += debit`, `reserved += S-A`, `available -= extra + overuse_charge`.
- The new reservation is created through deterministic `_id = hash("gy.renew|source|op|fp")`
  with protocol 5 (`GY_MUTATION_PROTOCOL_RENEW`), `carried_octets`, `granted_octets` and
  `renew_operation_id`/`renew_usage_fingerprint`. A retry looks up its own source reservation
  by operation/fingerprint before selecting an active reservation, so it resumes rather than
  adopting the renewed target. Allocation audit row and committed state are recorded.
- Callers coordinate with the data plane: SMF subtracts usage already reported after the OCS
  baseline (`effective = max(0, G_ocs - (cur_cumulative - last_ocs_baseline))`) before
  installing the PFCP quota; UPF measures the new quota from its last acknowledged report
  snapshot, so in-flight old-grant bytes count against the new grant. The combination bounds
  total granted-then-forwarded bytes at `baseline + G_ocs` and never promises a byte twice.
  Zero renewal/FUI keeps the existing HOLD reservation path.

### 16.3 Identity namespace and account isolation
- Internal Nchf session ids are `chf-<ref>`; a Diameter Gy/Ro CCR whose Session-Id starts with
  the reserved `chf-` namespace is refused with `DIAMETER_INVALID_AVP_VALUE` before any
  financial work. A session_id already owned by another IMSI is refused
  (`OCS_GY_EXEC_CONFLICT`) before outcome or grant mutation.
- Settlement/renewal/release/sweep reservation queries are scoped by `imsi` as well as
  session/service identity; legacy reservation fallback is also imsi-scoped. Different IMSIs
  with identical apparent request identifiers remain financially isolated.
- CI registry now contains Fast 22 / Full 49 entries, including `chf-late-release`,
  `gy-nchf-shared-account` and `gy-nchf-mixed-crash`.

## 17. Dual-repo release gate closure: renewal ownership and honest late outcome (2026-12-18)

### 17.1 Renewal vs cleanup/termination ownership
- Protocol-5 renewal now installs a durable session admission token through
  `ocs_db_session_admit()` (deterministic id derived from session/service/operation/fingerprint)
  before any source settlement or target reservation mutation. Cleanup and termination claims
  use the existing conditional update requiring `admission_count == 0`, so a renewal winner
  cannot be prematurely claimed while its source/target mutation is in flight.
- If cleanup or termination already claimed the session (state not active), renewal admission
  fails with `OCS_DB_SETTLE_NOT_ADMITTED`. The execution path then settles reported usage
  against the existing source without renewing, and the session state gate withholds any new
  grant (5012/no grant); no target reservation is created. A renewal winner releases its
  admission after the atomic source/target settlement returns; crash at `after-renew-admit`
  leaves the durable token to be adopted by the same request identity on retry (or reclaimed by
  the bounded stale-admission sweep after an incarnation change).
- The new `renewal-ownership` suite (Fast+Full) drives real Gy and Nchf protocol-5 renewals to
  `after-renew-admit` hold, proves cleanup cannot claim, verifies the atomic contract
  (`before release: 0/800/9200/1` for Gy; `0/1000/9000/1` for Nchf; no target reservation),
  releases and verifies one carried target settlement; a cleanup-first case proves a late CCR-U
  returns 5012 with no grant and no target reservation. The legacy `session-admission-race`
  suite remains on the legacy UPDATE allocation path with its original deterministic assertions
  (18/18).

### 17.2 Late usage outcome persistence must precede any receipt-like disposition
- `chf_persist_late_outcome()` returns success only after begin + all group writes + finish
  have durably produced state=1. An existing state=0 record with the same request identity and
  fingerprint is resumed; a different fingerprint returns conflict (-2 -> HTTP 400
  `REQUEST_IDENTITY_CONFLICT`) without overwrite. Persistence failure returns -1 and the
  handler responds HTTP 503 cause `LATE_USAGE_OUTCOME_PERSIST_FAILED`, never 404/410 as if a
  durable closure/unresolved receipt existed. A completed state=1 record replays its durable
  410 disposition with no new financial effect.
- Explicit isolated fault points `late-outcome-begin`, `late-outcome-group`,
  `late-outcome-finish`, `late-outcome-after-finish` support bounded `fail` and daemon
  `crash` injection. The new `nchf-late-outcome-failure` suite (Fast+Full) proves begin/group/
  finish failures and begin/group/finish crashes never fabricate a receipt; after failure or
  restart the same identity/fingerprint completes exactly once and conflict does not overwrite.
- Registry now Fast 24 / Full 51, including `renewal-ownership` and
  `nchf-late-outcome-failure`; the daemon crash matrix includes the `after-renew-admit` update
  boundary (17 boundaries).

---

## 18. Protocol-5 after-archive UPDATE recovery and exact admission release (2026-12-23)

### 18.1 Defect and durable boundary

A protocol-5 UPDATE settles the source reservation, creates the active renewal target,
finalises the source, retires its applied receipt and then writes the lossless operation
archive before removing the hot fence (`gy_retire_locked`, after-archive boundary). A
process exit at this boundary leaves:

- source reservation `state=settled`, `settle_state=settled`, `settle_protocol=5`
  with exact `settle_operation_id` / `settle_usage_fingerprint`;
- active renewal target with matching source/operation/fingerprint and reserved/granted/carried;
- durable request outcome pending (state 0, or state 3 for quarantined Usage recovery);
- renewal session admission token still installed on `ocs_sessions.admissions`, with
  `admission_count=1`;
- balance already debited/carried (isolated fixture: `400/1000/8600`) and the source hot
  fence archived but not yet removed.

Replaying the same CCR-U finds the exact settled source and previously returned the stored
renewal answer without releasing that admission token. CCR-T was then refused with 5012 by
`ocs_db_claim_session_termination` because `admission_count` remained non-zero; tail quota
(`1000`) and the target reservation stayed active. The original crash matrix reported
`after-archive:update` 11 PASS / 6 FAIL at this point.

### 18.2 Exact release contract

On replay of a settled renewal source, `gy_renew_replay_release()` (ocs-db.c) re-validates
the exact durable evidence before retiring anything:

1. source reservation matches subscriber/session/APN/service key, protocol 5, exact operation
   id + usage fingerprint, settled/settled state and recorded target/granted/carried/reserved;
2. target reservation exists for that exact source/operation/fingerprint/service and expected
   amounts when reserved > 0;
3. request outcome for this exact UPDATE group exists and is resumable/completed (state 0,
   1 or 3; state 2 / missing / mismatched group is rejected);
4. balance conservation holds, active target is covered by `data_reserved`, and any present
   receipt belongs to this exact operation/protocol/target/amounts;
5. the exact deterministic admission id
   `sha256("gy.renew-admit|session|service_key|operation|usage_fingerprint")[:24]` is removed
   through the existing single-document conditional `ocs_db_session_release_admission()`.

Before release, a matching receipt is retired conditionally and `gy_retire_locked()` finishes
the archive/hot-fence cleanup. No content/number/time-window matching and no bulk token clear
is performed; other services, sessions, subscribers and legitimate in-flight tokens remain
untouched. Mismatched or staged-incomplete evidence returns `OCS_DB_SETTLE_CONFLICT` (9)
without modifying token, balance, reservation or archive.

### 18.3 Failure and uncertainty semantics

- If admission release (or its prerequisite cleanup) fails, or the isolated-only
  `renew-replay-before-admission-release` / `renew-replay-after-admission-release` seam fails,
  the renewal path returns `OCS_DB_SETTLE_RECOVERY_PENDING` (12). `ocs_gy_execute_multi`
  leaves the durable outcome uncompleted (state 0) and answers an incomplete CCA, never a
  successful durable 2001; retry after the fault clears replays idempotently to 2001.
- A second exit at the cleanup boundary (fault after `after-archive` during replay) leaves
  the same recoverable pending state; the next cold start completes replay and CCR-T.
- After successful replay: update fixture state is `400/1000/8600` before CCR-T, then
  `400/0/9600` after CCR-T, with two settled reservations, two committed allocations, three
  complete outcomes, two Usage rows, closed session and zero active admissions.
- Wire replay/termination remain idempotent; repeated CCR-U after outcome completion returns
  its stored answer, repeated CCR-T returns the existing closed-session response without
  reopening a reservation or charging twice.

### 18.4 Regression layers

- `test-daemon-crash-recovery.sh` / `test-daemon-crash-matrix.sh`: the 17-point daemon crash
  matrix (one `after-archive:update` point among 17; not the 51-suite Full denominator).
- `test-gy-after-archive-recovery.sh`: segmented real-peer U replay then T, control + three
  independent cold-restart runs, real PID/start-time change, admission/outcome/usage/fence
  snapshots.
- `test-gy-renew-replay-guard.sh`: DB-layer guard matrix (identity/version mismatch, missing
  target/outcome, bad receipt, balance mismatch, token isolation) via production functions.
- `test-gy-renew-replay-overlap.sh`: completed UPDATE replay while a second legal operation's
  token is held on the same session; CCR-T stays blocked until that operation completes
  naturally, then closes cleanly; adjacent subscriber/session untouched.
- `test-gy-replay-failure-seams.sh`: pre-release failure, post-release uncertainty and a
  second cleanup-boundary process exit; all recover to 2001 and final 400/0/9600.
- Fault injection is only enabled for isolated install trees and disposable loopback
  databases; production daemons never arm these points. No database schema change is required.

---

## 19. Completed-renewal residual admission recovery and Release-first closure (2026-12-24)

### 19.1 Defect chain

A protocol-5 renewal installs its deterministic admission token before the first
source/target mutation and normally releases it after the renewal response is
durable.  Two historical paths can leave that exact token on an active session
while the owning UPDATE already has a durable successful COMPLETE outcome:

1. an older OCS binary replays a settled renewal source (for example after an
   `after-archive` crash of the newer binary) and returns its stored 200 answer
   without retiring the token;
2. the completed-outcome fast path in `ocs_gy_execute_multi()` then returns the
   stored 200 without entering the settled-source replay path that would retire
   it.

The normal Release-first path (real SMF already accepted 200 and only sends
Release) then reaches `ocs_db_claim_session_termination()`, whose existing
`admission_count = 0` CAS correctly refuses with HTTP 503
`SESSION_HAS_OUTSTANDING_GRANT`.  The gate remains correct: only a proven
completed own operation may release its residual token.

### 19.2 Implementation surface

- `ocs_db_recover_completed_renew_admissions(imsi, session_id, apn, only_request_id)`
  in `src/ocs/ocs-db.c` is the financial-neutral recovery helper.
- `chf-path.c` calls it with `only_request_id = NULL` only for a non-replay
  Release on an `active` session, immediately before the unchanged
  `ocs_db_claim_session_termination()` CAS.  A pending/unproven result aborts
  with the existing 503 `SESSION_HAS_OUTSTANDING_GRANT` cause; a zero-token
  result continues through the original claim, termination settlement and
  session close.
- `ocs-gy-exec.c` calls it with the exact computed request id before returning
  a stored `state=1, cca_result=2001` UPDATE replay.  Ordinary completed
  replay with no residual admission token takes a read of the session and then
  a no-op fast path (no source/target/receipt history is required).
- Release-first may process multiple completed UPDATE outcome groups of the same
  session independently; each token needs its own exact proof.  In-flight,
  other-owner, unknown or unproven tokens are left in place and keep blocking
  the existing close CAS until they complete naturally.

### 19.3 Durable proof contract (all required)

| Evidence layer | Exact checks |
|---|---|
| Session | exact `session_id`, matching `imsi`/`apn`, `state=active`, numeric `admission_count == number of admission keys`, bounded <=64 keys of 24-hex form |
| Completed outcome | exact `_id = sha256("gy.request|imsi|session|2|number")`, matching session/imsi/apn, `cc_request_type=2`, `state=1`, `cca_result=2001`, 64-hex request fingerprint |
| Completed group | canonical service key recomputed and equal; `mutation_id`, `usage_id`, `usage_fingerprint` recomputed from imsi/session/service/type/number/used/requested and equal; `result_code=2001`; `service_state=2` |
| Settled source | exactly one reservation for session/imsi/apn/service with `settle_protocol=5`, exact operation/fingerprint, `state=settled`, `settle_state=settled`, `used == settle_used == settle_debit == group used`, `settle_overuse=0`, `reserved == settle_reserved`, valid `renew_*` fields and positive `settle_fence` |
| Renewal target | when target reserved >0, exactly one exact reservation by id/source/op/fp/service with `reserved/granted/carried`, `renew_source_used_octets`, `renew_source_reserved_octets` matching source and state in `active|settled|closed` |
| Single Usage | exactly one durable Usage row for session/imsi/apn/type=UPDATE/number/service with `total_octets == group used`, `granted_octets == group granted`, `result_code=2001` |
| Ledger | balance exists and `used + reserved + available == total`; if target state is active then `reserved >= target_reserved` |
| Receipt/fence/archive | a present receipt must match exact protocol 5/op/fp/target/reserved and fence present; when receipt is already retired, the independent terminal archive document must match exact token/session/imsi/apn/service/settle/used/debit/released/fence, and any present hot fence must match `settle_fence` |
| Owning admission | `sha256("gy.renew-admit|session|service_key|operation|usage_fingerprint")[:24]` must equal the exact key present in the session admissions map |

Only after all checks pass does the helper retire an exact matching receipt
(conditional single-document update), finish `gy_retire_locked()` archive/fence
cleanup, and remove only the exact admission key through the existing
single-document conditional `ocs_db_session_release_admission()`.  It never
changes balance, reservation amounts/state, outcome state/result, Usage rows,
or history.  Cleanup/read/write failure returns
`OCS_DB_SETTLE_RECOVERY_PENDING`; evidence missing/mismatch returns a conflict
which the public helper reports as pending while leaving every record untouched.

### 19.4 Diagnostics, idempotency, failure seams

- Logs record `completed renew recovery: proof-verified|retired|no-op|pending/mismatch|other-owner/missing-proof|fault before/after admission release`
  with session id, admission key and (when matched) exact request/source/op.
  No token content is guessed and no bulk sweep is used.
- Already-removed token: re-entry sees zero residual tokens and takes the
  no-op path; conditional release cannot decrement twice.
- Isolated-only fault points:
  `completed-renew-before-admission-release`,
  `completed-renew-after-admission-release`,
  `completed-renew-before-close-claim`.  They prove failure before release
  leaves the token, failure after release returns an uncertain 503 without
  fake 204/Usage/close, and a crash after token retirement before close is
  recoverable by retrying the same Release.
- Existing 503 `SESSION_HAS_OUTSTANDING_GRANT`,
  `LATE_USAGE_OUTCOME_PERSIST_FAILED`, `FINAL_USAGE_UNRESOLVED_AFTER_RELEASE`
  and normal 204 contracts are unchanged.  No schema, pricing or journal
  change is introduced.

### 19.5 Rollback boundary

The new recovery belongs only to this candidate.  An older binary does not
gain it: given a residual completed-renewal token it still returns stored 200
and its Release still fails with 503.  Do not roll back to the old OCS while
any unknown/pending/in-flight residual admission token exists; first complete
candidate replay/recovery (Release-first or exact Update replay) and confirm
zero admission tokens, or keep the candidate.  Never clear tokens, edit
ledger/Usage/history, or assert a zero tail to bypass the gate.

### 19.6 Qualification mapping (A01-A09)

- A01/A02/A03/A04/A05/A06/A09 isolated evidence:
  `test-nchf-completed-renew-recovery.sh` (A01 baseline failure and candidate
  Release-first tail 60; A03 completed U replay; control; A04 three fault
  seams; A06 in-flight other token preserved then naturally retired),
  `test-nchf-completed-renew-proof.sh` (A05/A06 proof/identity negative matrix,
  receipt/archive, scope/amount/ledger/Usage mismatches, other-owner/sibling/cross-service
  preservation), `test-nchf-completed-renew-release-first.sh` (A02 real SMF
  baseline 503; A03 real SMF/UPF Release-first three cold switches plus no-fault
  control, real tail 56, final 980/0/99020).
- A07/A08 existing controls: `test-chf-foundation.sh`,
  `test-nchf-late-release.sh`, `test-nchf-late-outcome-failure.sh`,
  `test-nchf-final-usage.sh`, `test-nchf-hold-missing-usage.sh`,
  `test-gy-nchf-shared-account.sh`, `test-gy-nchf-mixed-crash.sh`,
  `test-gy-after-archive-recovery.sh`, `test-gy-renew-replay-guard.sh`,
  `test-gy-renew-replay-overlap.sh`, `test-gy-replay-failure-seams.sh`,
  `test-daemon-crash-matrix.sh`, `test-diameter-gy.sh`, and the OCS Fast
  24-suite group (denominator unchanged).
- Real SMF evidence requires the frozen Core build (`smfd`/`upfd`/
  `quota-fixture`) and the preserved old/baseline OCS binaries; it is kept
  outside the hosted OCS CI suite denominator.


---

## 20. Long-session renewal ownership discovery (2026-12-24)

The previous recovery helper could prove an owner exactly but discovered candidate
completed UPDATE outcomes from a fixed first-64 historical query.  That coupled
proof sufficiency to an arbitrary history window.  Section 19 proof checks are
unchanged; only discovery is extended:

| Path | Discovery behavior | Cost bound |
|---|---|---|
| Immutable locator (new admissions) | The admission token records a 64-hex `request_id` locator while canonical key/proof still use the existing canonical admission identity. Re-entry resolves the owner by point-reading `ocs_gy_request_outcomes._id == request_id`; a malformed, missing or mismatched locator is pending/no proof and never falls back to a scan. Retry refresh updates only `at`/`instance`, never the locator. | One indexed outcome point read, independent of session history length |
| Legacy opaque token (old admissions) | No locator is guessed. For the session's exact scope (`session_id`, `apn`, `imsi`, `grant_cc_request_type=UPDATE`) the helper pages reservations sorted by `grant_cc_request_number`, computes deterministic request identity from the number, then point-reads the outcome. Each candidate still goes through the full immutable proof. | 64 rows/page, 128 rows/request budget, 4096 cumulative rows cap; continuation state `renew_discovery={after_number,scanned_total,exhausted,updated_at}` on the session; cleared after success. Missing required index returns named `index-unavailable` pending, never a full scan. |

The legacy scan hint is the production reservation identity index
`{session_id:1, apn:1, grant_cc_request_type:1, grant_cc_request_number:1}`
(unique in deployment).  Outcome reads use `_id:1`.  Exhausted/no-progress
returns pending and keeps the token; it does not infer absence or retire anything.
Only a fully proven exact owner is retired, and the original closing CAS and
conditional admission removal remain the only closure/permission gates.

The proof's renewal target check now queries immutable target facts (`_id`,
session/imsi/apn/service, grant type/number, source id and reserved/granted/
carried/source-used fields) rather than mutable `renew_operation_id` linkage,
which later renewals legitimately overwrite.  Source protocol-5 / operation /
fingerprint, completed outcome, single Usage, receipt/fence/archive and owning
canonical admission key remain mandatory and fail closed on contradiction.

Compatibility: new locator metadata is additive; older readers ignore it and
old opaque tokens remain writable.  No production schema migration, history
rewrite or TTL/sweep was added.  A new candidate cannot hand a residual token to
an old binary (old binary still returns stored Update 200 and Release 503).

---

## 21. Legacy admission continuation, owner hints and re-entry (2026-12-25)

Section 20's single session-global `renew_discovery` cursor is superseded for
legacy discovery by an exact-token schema v2.  The proof contract, locator
direct lookup, closing CAS, HOLD/FUI, billing and protocol behavior are
unchanged.  Only discovery/continuation metadata and its test-only re-entry
seam changed.

### 21.1 Progress schema and ownership

```text
renew_discovery = {
  v: 2,
  rev: <monotonic revision>,
  legacy: {
    <exact canonical 24-hex admission token>: {
      after_number, scanned_total, returned_total,
      exhausted, rechecks, pending_request_id?, updated_at?
    }
  },
  updated_at
}
```

- Progress is keyed by the exact canonical admission token, not by a
  session-global cursor.  A token-set change preserves entries for still-present
  tokens and drops only exact tokens that have left the admission map; a new
  token starts with its own zero budget and cannot inherit an old token's
  cursor or budget.  No token is guessed, unset or regenerated.
- `scanned_total` is the durable **budget reserved before issuing a query**
  (capped by allowed rows), `returned_total` is the rows actually returned, and
  `after_number` is the last observed reservation sequence.  A page returning
  fewer rows than allowed marks that token `exhausted`.  `pending_request_id`
  is an owner hint (`ocs_gy_request_outcomes._id`, 64-hex) learned from a real
  scanned outcome; it is discovery only, never financial permission.
- Progress uses conditional single-document writes: mode 0 requires no
  `renew_discovery`, v1 conversion requires legacy progress with no top-level
  `v`, and mode 2 requires `v:2` plus exact `rev` and exact anchor-token
  presence, `state=active`, matching session/scope.  Revision increments on
  success; a failed/stale condition leaves the prior durable state intact and
  never invents a confirmed write.  Successful recovery clears the whole
  progress object only after the final residual admission is gone.

### 21.2 Exact re-entry and bounded budgets

- Each legacy token has a cumulative discovery budget of **4096** query rows.
  Each request has a shared **128**-row legacy scan budget across all tokens and
  each database page is at most **64** rows.  Per-token cap scope is the exact
  unresolved canonical token: the same token cannot escape via generation or
  restart, while a genuinely distinct legal token has its own independent
  budget.  Before each query, allowed rows are the minimum of 64, request
  remainder, token cap remainder and surviving page budget; the reserved rows
  are durably charged before the query is sent.  Once the cap or request budget
  is exhausted no next page or probe is issued and no budget is reset by
  restart, repeated Release or token-set churn.
- Before scanning a new page, every token's `pending_request_id` hint is
  point-read through the existing exact outcome `_id` path.  A completed owner
  is applied/proved under the unchanged full immutable proof and exact
  admission release; a transient proof/release failure leaves both the token
  and its hint for the next same-request re-entry.
- `exhausted` tokens permit a single bounded recheck from row 0
  (`rechecks<=1`) so late evidence is not hidden forever; the recheck still
  charges the same cumulative budget and never reopens a capped token.  Missing
  required reservation/outcome indexes return `index-unavailable` without a
  fallback COLLSCAN.  Progress write failure marks `legacy_progress_failed`,
  skips retirement for that attempt, and keeps the token blocked.  The
  `completed-renew-before-proof` isolated failpoint covers proof-time failure
  after discovery; `completed-renew-before-admission-release` / `-after-` and
  the existing crash seam remain the financial write fences.
- Legacy v1 progress is read conservatively instead of trusting its unscoped
  `after_number`: discovery resumes from row 0 and the old `scanned_total`
  (clamped to 4096) is charged as already-spent budget to every current legacy
  token.  Malformed v1/v2 or contradictory fields fail closed as
  `state-conflict`; no migration, backfill or arithmetic reset is performed.

### 21.3 Diagnostics and rollback boundary

Logs include per-page `legacy-discovery` summaries (after, scanned, rows,
reserved, exhausted, budget, cap, rechecks-stalled, pages, remaining), per-token
`legacy-token-progress` with pending-hint flag, and named pending reasons
(`budget-exhausted`, `cap-exhausted`, `exhausted-no-owner`, `index-unavailable`,
`progress-write-uncertain`, `state-conflict`).  Eligible vs blocked remains:
only an exact accepted COMPLETE outcome with complete source/target/Usage/
receipt/fence/archive proof can retire its owning exact token; pending,
quarantined, in-flight, other-owner or unresolved tokens remain blocked by the
original close CAS.

Older binaries ignore the additive v2 metadata but still cannot recover a
residual opaque token safely (stored Update 200, Release 503).  Do not roll back
while any token is pending/unknown/in-flight or a progress write is uncertain;
complete candidate recovery to zero admissions or keep the candidate.  No
production schema migration, history rewrite, TTL/sweep or Core/IMS change is
introduced.
