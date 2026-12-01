# OCS Reconciliation Repair Safety Model

## Purpose

This document defines the safety model for repairing anomalies detected by the reconciliation engine. It establishes authority hierarchy, evidence confidence, execution safety, and repairability classification for each anomaly type.

**Scope:** Safety model analysis AND minimal repair engine implementation.

**Repair engine:** `src/ocs/repair-engine.c` / `repair-engine.h`
- CAS single-document apply only
- Production apply: DISABLED by default
- Test environment: disposable MongoDB + private `ocsd`
  (`misc/tools/ocs/run-recon-isolated.sh`), synthetic IMSI `999000000000001`
- Apply-path tests: `ocs-recon-harness repair-cas` calls the real
  `ocs_repair_apply()` against a verified disposable database (guard rejection,
  CAS mutation, duplicate claim, precondition change, eligibility matrix)

---

## 1. Repair Principles

Any repair operation MUST satisfy ALL of the following:

| Principle | Description |
|-----------|-------------|
| A. Authoritative source | Clear which collection/field is the source of truth |
| B. Deterministic transformation | Same input → same output, no randomness |
| C. Idempotent | Repeated execution produces same result (CAS-based, not event-lookup) |
| D. Safe repetition | Second execution is NO_OP via precondition check, not double-debit/credit |
| E. No fake events | Cannot create historical charging events that never occurred |
| F. Before/after evidence | Complete snapshot of state before and after repair |
| G. Auditable | All repairs logged to audit trail |
| H. Dry-run default | Production repairs default to dry-run mode |

---

## 2. Authority Hierarchy

### 2.1 ocs_usage_records

**Existing committed Usage record:**
- `AUTHORITATIVE_EVENT_EVIDENCE` for persisted fields (session_id, imsi, cc_request_type, cc_request_number, used_seconds, used_events, total_octets, charging_type, created_at)
- Represents what the PGW-C/SMF actually reported and was committed

**Usage ledger completeness:**
- `NOT_GUARANTEED_FOR_HISTORICAL_DATA`
- Historical data may have missing records due to runtime crashes

**Absence of Usage:**
- `DOES_NOT_PROVE_EVENT_DID_NOT_OCCUR`
- A debit may have been committed without a corresponding usage record (crash window)

### 2.2 ocs_balances Used Fields

The following fields are `DERIVED_OPERATIONAL_COUNTER`:

| Field | Description |
|-------|-------------|
| `data_used` | Accumulated from debit_data calls |
| `voice_used` | Accumulated from debit_voice calls |
| `sms_used` | Accumulated from debit_sms calls |

**Semantics:** Under a complete ledger, these should match the corresponding Usage aggregate. When historical mismatch exists, authority MUST be determined case-by-case. The balance used field is NOT globally authoritative over Usage, and Usage is NOT globally authoritative over balance used field.

### 2.3 ocs_balances Other Fields

| Field | Classification | Authority Source |
|-------|---------------|-----------------|
| `data_total` | Authoritative | Operator/tariff plan |
| `data_reserved` | Operational state | SUM(active reservations.reserved_octets) |
| `data_available` | Derived | data_total - data_used - data_reserved |
| `voice_total` | Authoritative | Operator/tariff plan |
| `voice_reserved` | Operational state | SUM(active voice reservations.current_reservation) |
| `voice_available` | Derived | voice_total - voice_used - voice_reserved |
| `sms_total` | Authoritative | Operator/tariff plan |
| `sms_available` | Derived | sms_total - sms_used |
| `version` | Operational state | Optimistic lock counter |

### 2.4 ocs_sessions Fields

| Field | Classification | Notes |
|-------|---------------|-------|
| `session_id`, `imsi` | Authoritative | From Diameter AVPs |
| `state` | Operational state | Lifecycle state |
| `used_seconds`, `used_total`, `granted_total` | Derived | Accumulated from CCR-U/T |
| `closed_at` | Historical evidence | Timestamp |

### 2.5 ocs_reservations Fields

| Field | Classification | Notes |
|-------|---------------|-------|
| `session_id`, `imsi` | Authoritative | From Diameter AVPs |
| `state` | Operational state | Lifecycle state |
| `reserved_octets`, `current_reservation` | Operational state | Current reservation |
| `used_octets`, `used_seconds` | Derived | Settled usage |
| `created_at`, `settled_at` | Historical evidence | Timestamps |

---

## 3. Historical Causality Wording Rules

### 3.1 Prohibited Wording

The following are PROHIBITED as specific historical proven diagnosis:

- "debit committed, usage missing" (as proven fact)
- "process crash between debit and usage insert" (as proven root cause)
- Any specific root cause stated as proven when it is only compatible

### 3.2 Required Wording

When describing production anomalies, use:

1. **Observed durable state:** e.g., `BALANCE_AHEAD_OF_COMMITTED_USAGE`
2. **Historical compatibility:** e.g., `COMPATIBLE_WITH_OLD_RUNTIME`, `COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS`, `COMPATIBLE_WITH_DUPLICATE_DEBIT_WINDOWS`
3. **Specific historical root cause:** `NOT_PROVEN`

---

## 4. Evidence Confidence Model

| Level | Definition |
|-------|-----------|
| **PROVEN** | Authoritative source exists, transformation is deterministic, all required fields present |
| **HIGH_CONFIDENCE** | Strong evidence but some ambiguity in interpretation or missing non-critical fields |
| **AMBIGUOUS** | Multiple interpretations possible, or critical fields missing |
| **UNSAFE** | Repair would violate principles (e.g., create fake events, forge history) |

---

## 5. Execution Safety Model

| Level | Definition |
|-------|-----------|
| **SAFE_AUTOMATIC** | All automatic eligibility criteria met (see Section 6) |
| **SAFE_MANUAL** | Deterministic action with operator approval required |
| **NOT_SAFE** | No repair action is safe with current evidence |

**Critical rule:** Evidence confidence and execution safety are INDEPENDENT dimensions. PROVEN evidence does NOT automatically imply SAFE_AUTOMATIC execution.

---

## 6. Automatic Repair Eligibility

```
automatic_allowed =
    evidence_confidence == PROVEN
    AND execution_safety == SAFE_AUTOMATIC
    AND preconditions_match (exact expected-before state verified)
    AND target_not_conflicting_with_live_runtime
    AND repair_action_tested (CAS semantics verified in test environment)
    AND deterministic_transformation
    AND exact expected_before state defined
    AND exact desired_after state defined
    AND CAS / transactional / resumable application semantics proven
    AND concurrency_conflict_controlled
    AND failure_retry_semantics_tested
    AND audit_evidence_durable
```

**PROVEN is necessary but NOT sufficient for automatic repair.**

---

## 7. ocs_events Role

**ocs_events = AUDIT TRAIL**

ocs_events is NOT the sole idempotency authority.

**Reason:** If a crash occurs after mutation but before event insert, a retry would double-apply the repair. Event-lookup cannot guarantee idempotency.

ocs_events can be used for:
- Audit trail
- Historical record of repairs
- Post-repair verification

ocs_events CANNOT be used for:
- Sole idempotency guarantee
- Crash-safe repair deduplication

---

## 8. Single-Document CAS Repair Design

### 8.1 RepairPlan Structure

```
anomaly_id
repair_operation_id

target_collection
target_document_id

expected_before    (exact document state or field snapshot)
desired_after      (exact document state or field after repair)

authority_source
confidence
execution_safety

automatic_allowed
```

### 8.2 repair_operation_id

```
SHA-256(
    anomaly_id
    + action_type
    + target_identity (collection + document_id)
    + canonical(expected_before)
    + canonical(desired_after)
)
```

**Not dependent on free-text reason as core identity.**

### 8.3 CAS Apply Semantics

```
UPDATE target
SET desired_after
WHERE current_state == expected_before
```

**Result:**
- `matched = 1` → APPLIED
- `matched = 0` → Read current:
  - `current == desired_after` → ALREADY_APPLIED / NO_OP
  - Otherwise → PRECONDITION_CHANGED → ABORT → RECONCILIATION_REQUIRED

This is the foundation of single-document repair idempotency.

---

## 9. Delta Repair Semantics

**Prohibited:** Generic rule "must use $inc rather than $set"

**Correct:** Neither `$inc` nor `$set` is inherently idempotent.

**Both require:**
- CAS expected-before

**If using $inc:**
- Filter MUST bind exact before state/version
- `$inc` without CAS is NOT idempotent

**If using $set:**
- desired-after MUST be deterministically derived from PROVEN authority
- Same CAS expected-before required

**Choice depends on specific repair action.** Neither is universally preferred.

---

## 10. Multi-Document Repair Policy

If a repair requires modifying multiple documents simultaneously:

- Balance + Reservation
- Balance + Session
- Usage + Balance
- Multiple documents

**Independent CAS on each document is NOT atomic.**

**Must choose:**
- MongoDB TRANSACTION
- RESUMABLE_REPAIR_STATE_MACHINE
- NOT_SAFE

**Current status: NOT_IMPLEMENTED.**

```
MULTI_DOCUMENT_AUTO_REPAIR = NOT_SUPPORTED_UNTIL_PROVEN
```

---

## 10.5. Scan In Progress Protection

**机制：** `ocs_reconcile_global_scan()` 入口使用互斥锁 + `scan_in_progress` 标志防止并发扫描。

**验证方式：** `test-scan-overlap.sh`（确定性扫描重叠测试，5 项断言）

**防护原理：**
- `ocs_reconcile_global_scan()` 入口检查 `scan_in_progress` 标志
- 如果前一次扫描仍在运行，第二次调用立即返回并增加 `global_scan_skipped` 计数器
- 使用 `ogs_thread_mutex` 保护标志的读写，确保线程安全
- 确定性测试验证：扫描完成、指标暴露、锁释放、扫描独立性、无误报重叠

---

## 11. Repair Operation Durability Design

If a repair operation ledger is implemented in the future, it MUST support stages:

```
PLANNED → APPLYING → APPLIED → VERIFIED
                     ↓
                   FAILED
```

**Repair operation record MUST support:**
- Crash detection
- Resume / no-op
- Before/after evidence

**Current status: Design only, not implemented.**

ocs_events is retained for audit purposes only, NOT as the repair state machine.

---

## 12. Reservation Repair Safety

### 12.1 GENERIC_RESERVATION_STATE_MISMATCH

```
AUTO_REPAIR_SAFE = NOT_PROVEN
```

Each scenario requires individual analysis:

### 12.2 Scenario A: Session closed, Reservation active, Balance includes reservation

**Potential action:** Close reservation + release exact balance contribution

**Problem:** Multi-document repair (reservation + balance)

**Decision:** Automatic currently `NOT_SUPPORTED`

### 12.3 Scenario B: Session active, Reservation closed, TERM usage exists

**Potential action:** Resume session close

**Decision:** If current runtime T5 resume can handle this, prefer runtime retry/resume over generic repair.

### 12.4 Scenario C: Unattributed Balance reservation

**Decision:** `NO_SAFE_REPAIR`

Cannot attribute to specific reservation.

### 12.5 Scenario D: Metadata-only state flip without Balance settlement

**Decision:** `PROHIBITED`

**Lesson learned:** Metadata-only invalidation can create reserved mismatch. Any state change that affects balance invariants MUST include balance settlement.

---

## 13. Manual Repair Semantics

**HIGH_CONFIDENCE:** Maximum classification is `SAFE_MANUAL`

**Requirements:**
- Deterministic action
- expected-before validation
- Operator approval
- Audit trail
- Post-reconciliation verification

**AMBIGUOUS / UNSAFE:** `NO_REPAIR`

---

## 14. Production Candidate Classification

### 14.1 SMS Candidates

| Candidate | IMSI | Observed State | Historical Compatibility | Root Cause | Authority | Evidence | Execution | Auto | Manual | Repairability |
|-----------|------|----------------|-------------------------|------------|-----------|----------|-----------|------|--------|---------------|
| SMS002 | 417010000000002 | BALANCE_AHEAD_OF_COMMITTED_USAGE (+3) | COMPATIBLE_WITH_OLD_RUNTIME, COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |
| SMS003 | 417010000000003 | BALANCE_AHEAD_OF_COMMITTED_USAGE (+17) | COMPATIBLE_WITH_OLD_RUNTIME, COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |
| SMS012 | 417010000000012 | BALANCE_AHEAD_OF_COMMITTED_USAGE (+2) | COMPATIBLE_WITH_OLD_RUNTIME, COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |

### 14.2 Voice003 Candidates

| Candidate | Type | Observed State | Historical Compatibility | Root Cause | Authority | Evidence | Execution | Auto | Manual | Repairability |
|-----------|------|----------------|-------------------------|------------|-----------|----------|-----------|------|--------|---------------|
| Voice003 RV2 | BALANCE_USAGE_MISMATCH | voice_used=304, usage_sum=0 | COMPATIBLE_WITH_OLD_RUNTIME, COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |
| Voice003 RV3 | SESSION_USAGE_MISMATCH | session_sum=471, usage_sum=0 | COMPATIBLE_WITH_OLD_RUNTIME | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |
| Voice003 RV8 | CLOSED_SESSION_NO_TERM | 9 closed sessions, 0 TERM usage | COMPATIBLE_WITH_OLD_RUNTIME | NOT_PROVEN | NONE_PROVEN | AMBIGUOUS | NOT_SAFE | NO | NO | NOT_REPAIRABLE_WITH_CURRENT_EVIDENCE |

---

## 15. Summary Statistics

| Category | Count |
|----------|-------|
| Automatic candidates | 0 |
| Manual candidates | 0 |
| No-safe-repair candidates | 6 |

**Note:** Reservation scenario patterns (Section 12) are design patterns, not production candidates. They are NOT included in this count unless a specific production anomaly matches that pattern.

---

## 16. Dry-Run Repair Plan Schema

```json
{
  "anomaly_id": "sha256-hex",
  "repair_operation_id": "sha256-hex",
  "imsi": "string",
  "anomaly_type": "enum",

  "evidence": {
    "observed_state": "string",
    "historical_compatibility": ["string"],
    "root_cause": "NOT_PROVEN | PROVEN",
    "details": {}
  },

  "authority_source": "NONE_PROVEN | AUTHORITATIVE_EVENT_EVIDENCE | DERIVED_OPERATIONAL_COUNTER | ...",
  "evidence_confidence": "PROVEN | HIGH_CONFIDENCE | AMBIGUOUS | UNSAFE",
  "execution_safety": "SAFE_AUTOMATIC | SAFE_MANUAL | NOT_SAFE",

  "proposed_action": "REPAIR_BALANCE_DELTA | REPAIR_SESSION_STATE | REPAIR_RESERVATION_STATE | REPAIR_USAGE_RECONSTRUCTION | REPAIR_METADATA_ONLY | NO_SAFE_REPAIR",
  "application_mode": "CAS_SINGLE_DOCUMENT | TRANSACTION | RESUMABLE_STATE_MACHINE | NONE",

  "target_collection": "string | null",
  "target_document_id": "string | null",
  "expected_before": "object | null",
  "desired_after": "object | null",

  "preconditions": {
    "target_exists": "boolean | null",
    "state_matches_expected": "boolean | null",
    "no_active_runtime_conflict": "boolean | null"
  },

  "automatic_allowed": false,
  "manual_allowed": false,

  "notes": "string"
}
```

**When NO_SAFE_REPAIR:** target/actions may be null.

---

## 17. History Lifecycle

**Post-repair anomaly resolution:**
1. Anomaly is NOT immediately marked RESOLVED after repair
2. Subsequent complete reconciliation scans must verify anomaly is absent
3. Only after `OCS_RECON_RESOLUTION_MISSING_SCANS` (2) consecutive absent detections → RESOLVED

**Prohibition:**
- MUST NOT directly set anomaly status to RESOLVED
- MUST NOT bypass normal history lifecycle
- MUST NOT assume repair fixed issue without verification

---

## 18. Known Unsafe Cases

### 18.1 SMS Balance > Usage Sum

**Why unsafe:**
- Cannot prove sms_used is wrong (debit may have been legitimately committed)
- Cannot create fake usage records (violates principle E)
- Observed state: `BALANCE_AHEAD_OF_COMMITTED_USAGE`
- Historical compatibility: `COMPATIBLE_WITH_OLD_RUNTIME`, `COMPATIBLE_WITH_DEBIT_WITHOUT_USAGE_WINDOWS`
- Specific root cause: `NOT_PROVEN`

**Correct approach:** Document as historical artifact, do not repair.

### 18.2 Voice Balance > Usage Sum

**Why unsafe:**
- Cannot determine authoritative value (balance vs session vs usage all unreliable)
- Cannot reconstruct missing usage records (missing cc_request_number)
- Observed state: `BALANCE_AHEAD_OF_COMMITTED_USAGE`
- Historical compatibility: `COMPATIBLE_WITH_OLD_RUNTIME`
- Specific root cause: `NOT_PROVEN`

**Correct approach:** Document as historical artifact, do not repair.

### 18.3 Session Missing TERM Usage

**Why unsafe:**
- Cannot prove TERM usage should exist (session may have been closed differently)
- Cannot reconstruct TERM usage (missing required fields)
- May be intentional (session closed by lifecycle, not CCR-T)

**Correct approach:** Document as historical artifact, do not repair.

---

## 19. Repair Engine Implementation

### 19.1 Scope

Implemented:
- A. RepairPlan generation (from anomaly history)
- B. Dry-run validation (no target mutation)
- C. Durable repair-operation record (`ocs_repair_operations` collection)
- D. Single-document CAS apply
- E. Crash/retry semantics (C1/C2/C3 recovery)
- F. Audit event (`ocs_events` collection)
- G. Verification state (read target after apply)
- H. Production write guard (production IMSIs blocked)

NOT implemented:
- `APPLICATION_MODE_TRANSACTION` (multi-document atomic)
- `APPLICATION_MODE_RESUMABLE_MULTI` (resumable state machine)
- `REPAIR_USAGE_RECONSTRUCTION` (fake event prevention)

### 19.2 Files

| File | Purpose |
|------|---------|
| `src/ocs/repair-engine.h` | API and data structures |
| `src/ocs/repair-engine.c` | Implementation |
| `misc/tools/ocs/test-repair-engine.sh` | Synthetic test suite |

### 19.3 ocs_repair_operations Collection

**Unique index:** `repair_operation_id` (ascending)

**Fields:**
- `repair_operation_id` — deterministic SHA-256 hex
- `anomaly_id`, `imsi`, `anomaly_type`
- `action_type`, `app_mode`
- `target_collection`, `target_document_id`
- `confidence`, `exec_safety`
- `automatic_allowed`, `manual_allowed`
- `state` — PLANNED(0) / APPLYING(1) / APPLIED(2) / VERIFIED(3) / FAILED(4) / PRECONDITION_FAILED(5)
- `expected_before`, `desired_after`
- `created_at`, `updated_at`, `applied_at`, `verified_at`
- `attempt_count`, `last_error`
- `before_evidence`, `after_evidence`

### 19.4 CAS Apply Semantics

```
UPDATE target
SET desired_after
WHERE current_state == expected_before
```

- `matched=1` → APPLIED (one mutation)
- `matched=0` → read current:
  - `current == desired_after` → ALREADY_APPLIED (zero mutations)
  - Otherwise → PRECONDITION_CHANGED (zero mutations)

### 19.5 Crash Recovery

| Crash Point | State at Crash | Recovery Action |
|-------------|---------------|-----------------|
| C1 | APPLYING, no target mutation | Safe continue or re-claim |
| C2 | Target mutated, operation not APPLIED | Read target → ALREADY_APPLIED → update operation |
| C3 | APPLIED, audit not written | No re-mutation, write missing audit |

### 19.6 Eligibility Guard

```
automatic_allowed =
    confidence == PROVEN
    AND exec_safety == SAFE_AUTOMATIC
    AND app_mode == CAS_SINGLE_DOCUMENT
    AND expected_before not empty
    AND desired_after not empty
    AND target complete
```

### 19.7 Production Guard

Production IMSIs (hardcoded):
- `417010000000001`
- `417010000000002`
- `417010000000003`
- `417010000000012`

Apply blocked for all production IMSIs when `production_disabled=true`.
Dry-run allowed (read-only).

### 19.8 Test Results

```
24 PASS / 0 FAIL / 24 TOTAL
```

Tests cover:
- Unique index enforcement
- Dry-run safety (no target mutation)
- Eligibility guard (AMBIGUOUS rejected)
- Production guard (production IMSIs blocked)
- CAS apply (single mutation)
- Repeated apply (NO_OP)
- Precondition changed (external mutation)
- Different operations (independent)
- Operation state machine
- Audit event
- Crash C2 recovery (target mutated, operation not APPLIED)
- Crash C3 recovery (APPLIED, audit missing)
- Reconciliation lifecycle (VERIFIED ≠ RESOLVED)
- Operation ID determinism

---

*Document created: 2026-08-21*
*Last updated: 2026-09-01*
*Analysis based on: source code runtime semantics, production data snapshot*
*Repair engine implemented: August 2026*
*Review workflow implemented: August 2026*
*Production writes: NONE*

---

## 20. Operator Review Workflow

### 20.1 Overview

The operator review workflow provides a stateless, read-only interface for operators to review proposed repair actions before execution. It generates review objects from anomaly history records and the repair engine, presenting evidence, eligibility assessment, and blocked reasons.

**Implementation files:**
- `src/ocs/repair-review.h` — Review struct, enums, API
- `src/ocs/repair-review.c` — Review generation, formatting, HTTP endpoint
- `misc/tools/ocs/ocs-repair-review.sh` — CLI tool
- `misc/tools/ocs/test-repair-review.sh` — Test suite (R1-R14)

### 20.2 Recommendation Taxology

| Recommendation | Description |
|----------------|-------------|
| `AUTO_ELIGIBLE` | Confidence=PROVEN or HIGH + exec_safety=SAFE_AUTO + app_mode=CAS_SINGLE + automatic_allowed=true |
| `MANUAL_REVIEW_REQUIRED` | Confidence=PROVEN or HIGH + exec_safety=SAFE_MANUAL + manual_allowed=true |
| `NO_SAFE_REPAIR` | action=NO_SAFE_REPAIR, or confidence=AMBIGUOUS/UNSAFE, or exec_safety=NOT_SAFE, or both automatic/manual=false |
| `STALE_PLAN` | Evidence changed between review generation and approval |
| `APPLICATION_MODE_UNSUPPORTED` | app_mode ≠ CAS_SINGLE |
| `PRODUCTION_APPLY_DISABLED` | Production environment + auto-eligible path |

**HIGH_CONFIDENCE semantics (frozen):**
- HIGH_CONFIDENCE can enter SAFE_MANUAL path → MANUAL_REVIEW_REQUIRED
- HIGH_CONFIDENCE can enter SAFE_AUTO path → AUTO_ELIGIBLE
- Only AMBIGUOUS/UNSAFE are rejected at confidence layer

### 20.3 Blocked Reasons

Specific explainability strings when recommendation is not AUTO_ELIGIBLE:

| Reason | Meaning |
|--------|---------|
| `NO_SAFE_REPAIR_AVAILABLE` | No safe repair action exists for this anomaly type |
| `AUTHORITY_NONE_PROVEN` | Confidence is AMBIGUOUS or UNSAFE |
| `HISTORICAL_LEDGER_INCOMPLETE` | Confidence is AMBIGUOUS (partial data) |
| `EXECUTION_NOT_SAFE` | exec_safety is NOT_SAFE |
| `APPLICATION_MODE_UNSUPPORTED` | Requires multi-document or usage reconstruction |
| `PRODUCTION_APPLY_DISABLED` | Production environment, apply blocked |
| `AUTOMATIC_NOT_ALLOWED` | automatic_allowed=false |
| `MANUAL_NOT_ALLOWED` | manual_allowed=false |

### 20.4 Review State Model

```
PENDING_REVIEW → APPROVED
PENDING_REVIEW → REJECTED
PENDING_REVIEW → STALE (evidence changed)
PENDING_REVIEW → EXPIRED (TTL exceeded)
```

### 20.5 Approval Guards

- Cannot APPROVE a review with recommendation=NO_SAFE_REPAIR
- Cannot APPROVE when recommendation=MANUAL_REVIEW_REQUIRED and manual_allowed=false
- Cannot APPROVE when evidence_fingerprint changed (stale detection)

### 20.5.1 Stateless / Non-Durable Approval Boundary

**SUPPORTED:**
- Review generation (read-only, stateless)
- Approval/rejection policy evaluation (in-memory, per-invocation)

**NOT SUPPORTED:**
- Approval state persistence (no MongoDB collection)
- Durable reviewer audit trail
- Approval authorization for later apply
- RBAC / authentication integration

**Behavior:** APPROVE/REJECT state exists only in the current HTTP response memory. CLI `--approve`/`--reject` are policy evaluation only — they do NOT persist state. Server restart loses all approval decisions.

### 20.5.2 HIGH_CONFIDENCE Semantics

**CRITICAL RULE:** `HIGH_CONFIDENCE` MUST NEVER produce `AUTO_ELIGIBLE`.

Only `PROVEN` confidence can enter the auto-eligible path. `HIGH_CONFIDENCE` is insufficient for automatic repair execution because:
- PROVEN = all 4 evidence axes verified (state, transaction, timeline, semantics)
- HIGH = 3 of 4 axes verified — the missing axis could mask a false positive

**Recommendation derivation (Layer 6-8):**

| Confidence | Exec Safety | Auto/Manual Allowed | Recommendation |
|---|---|---|---|
| PROVEN | SAFE_AUTO | auto + CAS_SINGLE | AUTO_ELIGIBLE |
| PROVEN | SAFE_AUTO | non-CAS or prod DB | PRODUCTION_BLOCKED / MODE_UNSUPPORTED |
| PROVEN | SAFE_MANUAL | manual | MANUAL_REVIEW_REQUIRED |
| HIGH | SAFE_AUTO | any | MANUAL_REVIEW_REQUIRED (blocked: HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO) |
| HIGH | SAFE_AUTO | no manual | NO_SAFE_REPAIR (blocked: MANUAL_NOT_ALLOWED) |
| HIGH | SAFE_MANUAL | manual | MANUAL_REVIEW_REQUIRED |
| AMBIGUOUS/UNSAFE | any | any | NO_SAFE_REPAIR |

### 20.5.3 Six Production Candidates — Real Current State

Queried 2026-08-27 against `ocs_reconciliation_anomalies`:

| Anomaly Type | Count | Statuses | Persisting (>50 consecutive) |
|---|---|---|---|
| `RO_VOICE_RESERVED_AGGREGATE_MISMATCH` | 3 | 2 OPEN, 1 NEW | 1 (consecutive=96) |
| `RO_VOICE_BALANCE_USAGE_MISMATCH` | 3 | 1 OPEN, 2 NEW | 2 (consecutive=96, 40) |
| `RO_VOICE_RESERVATION_WITHOUT_SESSION` | 1 | 1 NEW | 1 (consecutive=86) |
| `RO_SMS_BALANCE_USAGE_MISMATCH` | 5 | 1 OPEN, 4 NEW | 4 (all consecutive=96) |
| `RO_VOICE_BALANCE_INVARIANT_VIOLATION` | 1 | 1 OPEN (CRITICAL) | 0 |
| `RO_SMS_BALANCE_INVARIANT_VIOLATION` | 0 | — | — |

**Status codes:** 0=NEW, 1=OPEN, 2=RESOLVED

**Persisting anomalies** (consecutive >50): These are long-running data integrity issues in production, not transient. They indicate real balance/usage mismatches observed across 40-96 consecutive reconciliation scans.

All production anomalies return `NO_SAFE_REPAIR` recommendation (no PROVEN evidence, no SAFE_AUTO execution path).

### 20.6 API

**HTTP Endpoint:** `GET /repair-review`

| Parameter | Description |
|-----------|-------------|
| `?anomaly-id=<id>` | Generate review for specific anomaly |
| `?imsi=<imsi>` | Generate reviews for all anomalies of an IMSI |

The endpoint always reads the databases configured in `ocs.yaml`. It accepts no
parameter that changes the database target: `?test_db=…` is ignored (historical
documentation that listed `?test_db=` here is obsolete). The
synthetic review generator (`?synthetic=1`, `?action=`, `?confidence=`,
`?exec_safety=`, `?app_mode=`, `?automatic_allowed=`, `?manual_allowed=`) is no
longer routed over HTTP; it is exercised in-process by
`ocs-recon-harness review-closure` (see `test-repair-review-closure.sh`).

**CLI:** `misc/tools/ocs/ocs-repair-review.sh`

```bash
# Review specific anomaly
ocs-repair-review.sh --anomaly-id <id>

# Review all anomalies for an IMSI
ocs-repair-review.sh --imsi <imsi>

# List available anomalies
ocs-repair-review.sh --list

# JSON or text output
ocs-repair-review.sh --anomaly-id <id> --json
ocs-repair-review.sh --anomaly-id <id> --text
```

### 20.7 Test Matrix

14 assertions (R1-R14) in `test-repair-review.sh`:

| Test | Assertion |
|------|-----------|
| R1 | Review generates from a real anomaly |
| R2 | NO_SAFE_REPAIR recommendation for anomalies without safe repairs |
| R3 | Blocked reasons present for NO_SAFE_REPAIR |
| R4 | Review ID stable across regeneration |
| R5 | Evidence fingerprint present |
| R6 | Approve guard: cannot approve NO_SAFE_REPAIR |
| R7 | Stale review detection mechanism present |
| R8 | Reject PENDING review state transition |
| R9 | Reject guard: state machine enforced |
| R10 | JSON output structure valid |
| R11 | HTTP endpoint accessible |
| R12 | IMSI-scoped batch query returns array |
| R13 | Production guard blocks apply |
| R14 | Review recommendation consistency |

### 20.8 Production Safety

- Review generation is READ-ONLY (no MongoDB writes)
- Approval/rejection are stateless (no MongoDB collection)
- Production apply remains DISABLED
- Evidence freshness protected by SHA-256 fingerprint
