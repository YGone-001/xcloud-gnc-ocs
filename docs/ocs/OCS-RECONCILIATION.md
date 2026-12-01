# OCS Reconciliation Engine

## Purpose

The OCS Reconciliation Engine is a **read-only** auditing layer that performs deterministic, idempotent consistency checks across all OCS MongoDB collections. It detects data anomalies, classifies them by severity, and produces explainable reports.

**Guarantees:**
- **READ ONLY** — never writes to business MongoDB collections
- **DETERMINISTIC** — same data snapshot → same results
- **IDEMPOTENT** — repeated scans produce identical anomaly IDs
- **EXPLAINABLE** — every anomaly includes human-readable explanation

## Architecture

The reconciliation engine uses a unified reconciliation framework:

- **Subscriber scan**: Per-subscriber consistency checks (balance, sessions, reservations, usage, events)
- **Global scan**: Cross-subscriber checks (orphan reservations, orphan usage)
- **History tracking**: Anomaly lifecycle management (`ocs_reconciliation_anomalies` collection)
- **Pagination**: Large result sets handled via page/page_size parameters
- **Metrics**: Prometheus counters for reconciliation runs, anomalies, and durations
- **Stable anomaly IDs**: SHA-256 based deterministic identity

All Ro Voice (RV1-RV9) and SMS (SR1-SR2) checks are implemented as part of the same subscriber scan, not as separate scanners.

## HTTP API

### Per-Subscriber Reconciliation

```
GET /reconciliation?imsi={imsi}
```

Returns detailed reconciliation result for a single subscriber including:
- Balance, session, reservation, usage, event counts
- Overall status (OK/WARNING/ERROR/CRITICAL)
- List of detected anomalies with stable IDs
- Truncation info if anomalies exceed256

### Global Summary

```
GET /reconciliation
```

Returns aggregate summary across all subscribers:
- Total subscribers checked
- Count by status (ok/warning/error/critical)
- Total anomalies by severity
- Duration

## Invariant Checks

### Balance Invariants

| ID | Check | Severity |
|----|-------|----------|
| B1 | `data_total == data_used + data_reserved + data_available` | CRITICAL |
| B2 | `SUM(active reservations) == balance.data_reserved` | CRITICAL |
| B3 | `data_available == data_total - data_used - data_reserved` | CRITICAL |

### Reservation Invariants

| ID | Check | Severity |
|----|-------|----------|
| R1 | Active reservation must have matching session | ERROR |
| R3 | Reservation state must be consistent with session state matrix | ERROR |

### Session Invariants

| ID | Check | Severity |
|----|-------|----------|
| S1 | Session state must be one of: active, closing, closed | ERROR |
| S2 | Closing session must not be stuck beyond timeout (300s default) | WARNING |
| S3 | Closed lifecycle session must have EVENT_WRITTEN stage | ERROR |

### Lifecycle Event Invariants

| ID | Check | Severity |
|----|-------|----------|
| E1 | Each cleanup_token must have exactly one lifecycle event | ERROR |
| E2 | Event IMSI/session/cleanup_token must match session | ERROR |
| E3 | SAFE event: reservation_updated=true, balance_update_performed=true, usage_created=false | CRITICAL |
| E4 | SESSION_ONLY event: reservation_updated=false, balance_update_performed=false | CRITICAL |
| E5 | ORPHAN event: released_bytes=0, balance_update_performed=false | ERROR |

### Usage Invariants

| ID | Check | Severity |
|----|-------|----------|
| U1 | No duplicate usage records (same session_id + cc_request_type + cc_request_number) | ERROR |
| U3 | Usage values must be non-negative | ERROR |

### Charging Interface Checks

| ID | Check | Severity |
|----|-------|----------|
| Gy1 | Active Gy session should have active reservation | WARNING |
| Gy2 | Closed Gy session should not have active reservation | ERROR |
| Gy3 | Active session should not have terminal reservation (released/settled/orphaned) | ERROR |
| Ro1 | Voice usage seconds must be non-negative | ERROR |
| RV1 | SUM(active Ro reservations.current_reservation) == balance.voice_reserved | ERROR |
| RV2 | balance.voice_used == SUM(voice_time usage.used_seconds) | ERROR |
| RV3 | balance.voice_used == SUM(Ro session.used_seconds) | ERROR |
| RV4 | Active Ro reservation must have matching session | ERROR |
| RV5 | Active Ro session must have at least one INITIAL reservation | ERROR |
| RV7 | Active Ro session should not have TERMINATION usage record | ERROR |
| RV8 | Closed Ro session must have TERMINATION usage record | ERROR |
| RV9 | voice_used + voice_available == voice_total (when voice_total > 0) | CRITICAL |
| Ro2 | No duplicate SMS charge events | ERROR |
| SR1 | balance.sms_used == SUM(SMS EVENT usage.used_events) | ERROR |
| SR2 | sms_used + sms_available == sms_total (when sms_total > 0) | CRITICAL |

## Session/Reservation State Matrix

The reconciliation engine checks the following state combinations:

### Gy Active Session

| Session State | Reservation State | Result |
|---------------|-------------------|--------|
| active | active | OK |
| active | missing | GY_ACTIVE_SESSION_WITHOUT_RESERVATION (WARNING) |
| active | released/settled/orphaned | ACTIVE_SESSION_WITH_TERMINAL_RESERVATION (ERROR) |
| closing | any | OK (transient) |

### Gy Closed Session

| Session State | Reservation State | Result |
|---------------|-------------------|--------|
| closed | active | CLOSED_SESSION_WITH_ACTIVE_RESERVATION (ERROR) |
| closed | active + mid-recovery | OK (legitimate lifecycle window) |
| closed | terminal | OK |

### Lifecycle Recovery Window

A closed session with an active reservation is **not** flagged if:
- `cleanup_token` is present AND
- `cleanup_stage` is NOT `EVENT_WRITTEN`

This allows legitimate lifecycle recovery where the reservation is being cleaned up.

## Anomaly Types

### Current Supported Related Anomaly Types

Total: 13 types (9 Ro Voice + 4 SMS)

**Ro Voice (9 types):**
- RO_VOICE_NEGATIVE_USAGE
- RO_VOICE_RESERVED_AGGREGATE_MISMATCH (RV1)
- RO_VOICE_BALANCE_USAGE_MISMATCH (RV2)
- RO_VOICE_SESSION_USAGE_MISMATCH (RV3)
- RO_VOICE_RESERVATION_WITHOUT_SESSION (RV4)
- RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION (RV5)
- RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION (RV7)
- RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE (RV8)
- RO_VOICE_BALANCE_INVARIANT_VIOLATION (RV9)

**SMS (4 types):**
- DUPLICATE_SMS_CHARGE_EVENT
- ORPHAN_SMS_USAGE
- RO_SMS_BALANCE_USAGE_MISMATCH (SR1)
- RO_SMS_BALANCE_INVARIANT_VIOLATION (SR2)

### Ro Voice / SMS Deep Reconciliation Types

10 anomaly types introduced for Ro Voice and SMS deep reconciliation:

**Ro Voice (8 new):**
- RO_VOICE_RESERVED_AGGREGATE_MISMATCH (RV1)
- RO_VOICE_BALANCE_USAGE_MISMATCH (RV2)
- RO_VOICE_SESSION_USAGE_MISMATCH (RV3)
- RO_VOICE_RESERVATION_WITHOUT_SESSION (RV4)
- RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION (RV5)
- RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION (RV7)
- RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE (RV8)
- RO_VOICE_BALANCE_INVARIANT_VIOLATION (RV9)

**SMS (2 new):**
- RO_SMS_BALANCE_USAGE_MISMATCH (SR1)
- RO_SMS_BALANCE_INVARIANT_VIOLATION (SR2)

### Pre-Existing Types

3 types existed before Ro Voice / SMS deep reconciliation:
- RO_VOICE_NEGATIVE_USAGE
- DUPLICATE_SMS_CHARGE_EVENT
- ORPHAN_SMS_USAGE

| Type | Severity | Description |
|------|----------|-------------|
| BALANCE_ACCOUNTING_MISMATCH | CRITICAL | Balance equation violated |
| BALANCE_RESERVED_MISMATCH | CRITICAL | Reservation sum doesn't match balance |
| BALANCE_AVAILABLE_MISMATCH | CRITICAL | Available value incorrect |
| ACTIVE_RESERVATION_WITHOUT_SESSION | ERROR | Orphaned reservation |
| ACTIVE_SESSION_WITH_TERMINAL_RESERVATION | ERROR | Active session has released/settled/orphaned reservation |
| CLOSED_SESSION_WITH_ACTIVE_RESERVATION | ERROR | State inconsistency |
| UNKNOWN_SESSION_STATE | ERROR | Invalid session state |
| STUCK_CLOSING_SESSION | WARNING | Closing session too old |
| CLOSED_SESSION_INCOMPLETE_LIFECYCLE | ERROR | Closed session missing EVENT_WRITTEN |
| MISSING_LIFECYCLE_EVENT | ERROR | Expected event not found |
| DUPLICATE_LIFECYCLE_EVENT | ERROR | Multiple events for same token |
| LIFECYCLE_EVENT_SESSION_MISMATCH | ERROR | Event cleanup_token doesn't match session |
| SAFE_EVENT_ACCOUNTING_MISMATCH | CRITICAL | SAFE event fields wrong |
| SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE | CRITICAL | SESSION_ONLY modified balance |
| ORPHAN_RECONCILE_ACCOUNTING_MISMATCH | ERROR | ORPHAN event modified balance |
| DUPLICATE_USAGE_RECORD | ERROR | Duplicate business key |
| INVALID_USAGE_VALUE | ERROR | Negative usage values |
| GY_ACTIVE_SESSION_WITHOUT_RESERVATION | WARNING | Active Gy session without reservation |
| GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION | ERROR | Closed Gy session with active reservation |
| RO_VOICE_NEGATIVE_USAGE | ERROR | Negative voice usage seconds |
| RO_VOICE_RESERVED_AGGREGATE_MISMATCH | ERROR | RV1: voice_reserved ≠ SUM(active Ro Voice reservation.current_reservation) |
| RO_VOICE_BALANCE_USAGE_MISMATCH | ERROR | RV2: voice_used ≠ SUM(voice_time usage.used_seconds) |
| RO_VOICE_SESSION_USAGE_MISMATCH | ERROR | RV3: voice_used ≠ SUM(Ro session.used_seconds) |
| RO_VOICE_RESERVATION_WITHOUT_SESSION | ERROR | RV4: Active Ro reservation has no matching session |
| RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION | ERROR | RV5: Active Ro session has no INITIAL reservation |
| RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION | ERROR | RV7: Active session has TERMINATION usage |
| RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE | ERROR | RV8: Closed session missing TERMINATION usage |
| RO_VOICE_BALANCE_INVARIANT_VIOLATION | CRITICAL | RV9: voice_used + voice_available ≠ voice_total |
| DUPLICATE_SMS_CHARGE_EVENT | ERROR | Duplicate SMS charge event |
| ORPHAN_SMS_USAGE | WARNING | SMS usage without matching session |
| RO_SMS_BALANCE_USAGE_MISMATCH | ERROR | SR1: sms_used ≠ SUM(SMS EVENT usage.used_events) |
| RO_SMS_BALANCE_INVARIANT_VIOLATION | CRITICAL | SR2: sms_used + sms_available ≠ sms_total |

## Stable Anomaly ID

Each anomaly gets a deterministic SHA-256 based ID:
```
SHA256(anomaly_type + imsi + session_id + reservation_id + extra_key)
```

### Identity Fields (changes → different ID)
- anomaly_type, IMSI, session_id, reservation_id, extra_key

### Non-Identity Fields (changes → same ID)
- severity, expected, actual, explanation, checked_at

### Verified Properties
- Repeated scan ×10 → identical anomaly_id
- Session identity change (A→B) → different anomaly_id
- Reservation identity change (A→B) → different anomaly_id
- Description-only change (expected/actual) → same anomaly_id

## Anomaly Truncation

When a subscriber has more than 256 anomalies (OCS_RECON_API_RETURN_CAP):

1. All anomalies are detected and stored (up to OCS_RECON_MAX_ANOMALIES=512)
2. All detected anomalies are sorted deterministically (sort-before-truncate)
3. Only the top 256 by sorted order are returned
4. Metrics use `total_anomalies_detected` for accurate counting

API fields:
- `anomaly_count_returned`: number of anomalies in the response (capped at 256)
- `anomaly_count_total`: actual total detected (may exceed 256)
- `anomalies_truncated`: `true` if total > 256

## Deterministic Ordering

Anomalies are sorted by:
1. Severity DESC (CRITICAL > ERROR > WARNING)
2. Type ASC (enum value)
3. Session ID ASC (lexicographic)
4. Reservation ID ASC (lexicographic)
5. Anomaly ID ASC (SHA-256 hex, tie-breaker)

This ordering is applied BEFORE truncation to ensure consistent top-256 selection.

## Metrics

| Metric | Type | Description |
|--------|------|-------------|
| `ocs_reconciliation_runs_total` | counter | Total reconciliation scans |
| `ocs_reconciliation_subscribers_checked_total` | counter | Total subscribers checked |
| `ocs_reconciliation_anomalies_total` | counter | Total anomalies detected (uncapped) |
| `ocs_reconciliation_warning_total` | counter | WARNING anomalies |
| `ocs_reconciliation_error_total` | counter | ERROR anomalies |
| `ocs_reconciliation_critical_total` | counter | CRITICAL anomalies |

## Anomaly Coverage Classification (38 types)

### RUNTIME_TESTED (35)

| Anomaly Type | Test |
|--------------|------|
| BALANCE_ACCOUNTING_MISMATCH | T2/T4 |
| BALANCE_RESERVED_MISMATCH | T3 |
| BALANCE_AVAILABLE_MISMATCH | T4 |
| ACTIVE_RESERVATION_WITHOUT_SESSION | T6 |
| CLOSED_SESSION_WITH_ACTIVE_RESERVATION | T8 |
| ACTIVE_SESSION_WITH_TERMINAL_RESERVATION | T9 |
| UNKNOWN_SESSION_STATE | T10 |
| STUCK_CLOSING_SESSION | T11 |
| CLOSED_SESSION_INCOMPLETE_LIFECYCLE | T12 |
| MISSING_LIFECYCLE_EVENT | T13 |
| DUPLICATE_LIFECYCLE_EVENT | T14 |
| LIFECYCLE_EVENT_SESSION_MISMATCH | T15 |
| SAFE_EVENT_ACCOUNTING_MISMATCH | T16 |
| SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE | T17 |
| ORPHAN_RECONCILE_ACCOUNTING_MISMATCH | T18/T19 |
| DUPLICATE_USAGE_RECORD | T20 |
| INVALID_USAGE_VALUE | T22 |
| GY_ACTIVE_SESSION_WITHOUT_RESERVATION | T23 |
| GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION | T24 |
| DUPLICATE_SMS_CHARGE_EVENT | T25 |
| RO_VOICE_NEGATIVE_USAGE | T27 |
| RO_VOICE_RESERVED_AGGREGATE_MISMATCH | test-reconciliation-ro-voice.sh RV1 |
| RO_VOICE_BALANCE_USAGE_MISMATCH | test-reconciliation-ro-voice.sh RV2 |
| RO_VOICE_SESSION_USAGE_MISMATCH | test-reconciliation-ro-voice.sh RV3 |
| RO_VOICE_RESERVATION_WITHOUT_SESSION | test-reconciliation-ro-voice.sh RV4 |
| RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION | test-reconciliation-ro-voice.sh RV5 |
| RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION | test-reconciliation-ro-voice.sh RV7 |
| RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE | test-reconciliation-ro-voice.sh RV8 |
| RO_VOICE_BALANCE_INVARIANT_VIOLATION | test-reconciliation-ro-voice.sh RV9 |
| RO_SMS_BALANCE_USAGE_MISMATCH | test-reconciliation-sms.sh SR1 |
| RO_SMS_BALANCE_INVARIANT_VIOLATION | test-reconciliation-sms.sh SR2 |
| ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER | test-reconciliation-global.sh |
| GY_CCRI_MISSING_INITIAL_RESERVATION | test-reconciliation-gy-ccri.sh |
| GY_CCRI_DUPLICATE_INITIAL_RESERVATION | test-reconciliation-gy-ccri.sh |
| GY_CCRI_INVALID_REQUEST_NUMBER | test-reconciliation-gy-ccri.sh |
| GY_CCRI_INITIAL_GRANT_MISMATCH | test-reconciliation-gy-ccri.sh |

### DEFERRED_TO_GLOBAL_SCAN (2)

| Anomaly Type | Reason |
|--------------|--------|
| ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER | Per-subscriber scan cannot find orphan reservations |
| ORPHAN_USAGE_RECORD | Requires cross-subscriber orphan detection |
| ORPHAN_SMS_USAGE | Requires cross-subscriber orphan SMS detection |

### NOT_CHECKABLE_WITH_CURRENT_SCHEMA (1)

| Anomaly Type | Reason |
|--------------|--------|
| SESSION_REFERENCES_MISSING_RESERVATION | No explicit reservation_id field on session document |

## Fault-State Detectability

### Ro Voice Fault Mapping

| Fault Type | Detected By | Notes |
|------------|-------------|-------|
| I-CRASH1 (reservation gap) | RV1 | voice_reserved ≠ SUM(active reservations) |
| I-CRASH2 (reservation durable, session missing) | RV4 | Reservation exists without matching session |
| CCR-U durable inconsistency | RV1/RV2/RV3 | Detected by balance/usage/session checks |
| CCR-T partial state | RV1/RV7/RV8 | TERM usage state checks |
| Compensation incomplete | RV1/RV2 | Reserved aggregate or usage mismatch |

### SMS Fault Mapping

| Fault Type | Detected By | Notes |
|------------|-------------|-------|
| debit committed + Usage missing | SR1 | sms_used > SUM(used_events) |
| Usage exists + debit missing | SR1 | sms_used < SUM(used_events) |
| compensation incomplete | SR1 and/or SR2 | Balance or arithmetic mismatch |
| zero-balance normal rejection | EXPECTED_NO_ANOMALY | No anomaly expected |

**Note:** Reconciliation detects but does NOT auto-repair anomalies.

## Ro Voice Rule Scope

All Ro Voice checks use strict scope filtering:
- `interface_type = "ro"`
- `charging_type = "voice_time"`

**Important:** Do not use the naive rule `Reservation.granted != Session.current_reservation`. The `granted` field records the INITIAL historical grant, while `current_reservation` tracks the current outstanding grant. After CCR-U, these can legitimately differ.

## SMS Rule Scope

SMS checks use strict scope filtering:
- `interface_type = "ro"`
- `charging_type = "sms_event"`
- `cc_request_type = "EVENT"`

**Authoritative usage formula:**
```
COMMITTED_SMS_USAGE = SUM(used_events)
WHERE charging_type = "sms_event" AND cc_request_type = "EVENT"
```

**Note:** `COUNT(Usage documents)` is NOT authoritative usage. When each SMS has `used_events=1`, count can serve as an auxiliary observation.

## Testing

```bash
# Run full test suite (production DB xcloud, IMSI prefix 99999000000200*)
bash misc/tools/ocs/test-reconciliation.sh

# Ro Voice reconciliation (RV1-RV9, IMSI prefix 99999000000700*)
bash misc/tools/ocs/test-reconciliation-ro-voice.sh

# SMS reconciliation (SR1-SR2, IMSI prefix 99999000000800*)
bash misc/tools/ocs/test-reconciliation-sms.sh

# Gy reconciliation (CCR-I/U/T anomaly detection)
bash misc/tools/ocs/test-reconciliation-gy-ccri.sh
bash misc/tools/ocs/test-reconciliation-gy-ccru.sh
bash misc/tools/ocs/test-reconciliation-gy-ccrt.sh

# Per-subscriber (production)
curl -s "http://127.0.0.17:9090/reconciliation?imsi=001" | jq .

# Global summary
curl -s "http://127.0.0.17:9090/reconciliation" | jq .
```

### Test Data Isolation

Reconciliation test scripts no longer touch the production DB. They run through
`misc/tools/ocs/run-recon-isolated.sh`, which starts a disposable `mongod`
(random loopback port, temporary `dbPath` verified through `getCmdLineOpts`)
plus a private `ocsd` on its own metrics and Diameter ports, then exports
`OCS_TEST_MONGODB_URI`, `OCS_TEST_OCS_HTTP` and `OCS_TEST_ISOLATION_CONFIRMED`.
Fixtures still use dedicated IMSI prefixes (`99999000000200*`) inside that
throw-away database.

No reconciliation endpoint accepts a database selector: `?test_db=` is ignored
by `/reconciliation`, `/reconciliation/scan`, `/reconciliation/anomalies`,
`/reconciliation/history` and `/repair-review`. The internal `_db` variants of
the scanner and history APIs remain available to C test code only.

### Test environment identity

`run-recon-isolated.sh` writes a 0600 manifest (`isolation.json`) into its
run directory and a marker document into the disposable database. Before its
first fixture write every test proves, through `lib/ocs-test-env.sh` or the C
harness, that:

* the manifest is fresh, owned by the caller and names the same run id;
* the URI in the environment is exactly the manifest URI and only one loopback
  endpoint;
* the live server reports the manifest `dbPath` (`getCmdLineOpts`) and that
  path sits inside the run directory;
* the recorded mongod PID is alive with the same start time and owns that
  `dbPath` and port;
* the run marker document exists in that database;
* for HTTP tests, the daemon is the recorded PID, runs the generated
  configuration, owns the HTTP port and serves the marker subscriber.

`OCS_TEST_ISOLATION_CONFIRMED` is no longer sufficient on its own.

The daemon configuration is generated from scratch (test Identity/Realm,
loopback listeners, private TLS, no `ConnectPeer`); nothing is inherited from
the installed production files. `test-isolation-negatives.sh` proves eleven
rejection paths without mutating the decoy database, and
`test-isolation-config.sh` asserts the generated configuration and runtime
sockets.

## Anomaly History Lifecycle

Anomalies are tracked across scans in the `ocs_reconciliation_anomalies` collection:

```
NEW → OPEN → PERSISTING → RESOLVED
```

- **NEW**: First detection in current scan
- **OPEN**: Detected again in subsequent scan (same stable anomaly_id)
- **PERSISTING**: Detected in 3+ consecutive scans
- **RESOLVED**: Not detected in 2 consecutive complete scans

When a resolved anomaly re-appears, it transitions back to OPEN (reopened).

Each anomaly document includes:
- `anomaly_id`: Stable SHA-256 based identity
- `type`: Anomaly type enum name
- `imsi`: Subscriber IMSI
- `severity`: CRITICAL / ERROR / WARNING
- `status`: NEW / OPEN / PERSISTING / RESOLVED
- `expected` / `actual` / `explanation`: Human-readable evidence
- `first_seen_at` / `last_seen_at` / `resolved_at`: Timestamps
- `consecutive_detections`: Counter for persistence tracking

## Known Limitations

- Session/reservation/usage record limits per subscriber scan (2048/4096/4096)
- Stuck closing session timeout uses hardcoded300s default
- BSON double values are handled (mongosh stores numbers as doubles by default)
- Single ocsd process concurrency model is supported; multiple ocsd sharing same MongoDB is NOT SUPPORTED / NOT PROVEN
- `ccri_lock` / `db_lock` may serialize cross-subscriber paths (performance limitation, not correctness failure)

## Execution Policy

| Capability | Status |
|------------|--------|
| Periodic reconciliation | SUPPORTED (capability exists) |
| Production periodic execution | OFF by policy/default |
| Manual read-only reconciliation | SUPPORTED |
| Automatic repair/remediation | NOT SUPPORTED (read-only by design) |

**Production write policy:**
- Business collections (`ocs_balances`, `ocs_sessions`, `ocs_reservations`, `ocs_usage_records`): READ ONLY during reconciliation
- Metadata collection (`ocs_reconciliation_anomalies`): ALLOWED WRITE for anomaly lifecycle tracking

## Future Work

- Repair workflow for historical gaps
- Production periodic reconciliation (currently disabled)
