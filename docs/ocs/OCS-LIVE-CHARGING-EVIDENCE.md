# OCS Live Charging Evidence and Ownership Contracts

## 1. Ro voice Usage fields

A committed Ro voice Usage row records one request's evidence:

| Field | Meaning |
|---|---|
| `granted_seconds` | New CC-Time granted by **this** request. 0 for TERMINATION, rejected or zero grants. |
| `used_seconds` | Usage reported by this request and settled. |
| `settled_reservation_seconds` | Quota available to this settlement before the reported usage. |
| `released_seconds` | Unused quota returned by a TERMINATION. UPDATE records 0 because its swap is not a return to available balance. |
| `overuse_seconds` | `max(0, used_seconds - settled_reservation_seconds)`. |
| `charged` | True only when this request actually debited the voice balance (`used_seconds > 0` and the debit succeeded). |

INITIAL does not write a Usage row. A zero-used TERMINATION writes a row with
`charged=false`, `granted_seconds=0`, and the full reservation in
`released_seconds`. Historical rows without the new fields are read as zero/false;
they are not rewritten.

## 2. SMS event attribution

The deployed IMS sends one Ro EVENT per leg and currently marks both legs
`Role-Of-Node = ORIGINATING`; `Called-Party-Address` is absent. OCS therefore has no
authoritative MO/MT classification or cross-leg message identity. Each EVENT has a
different Session-Id and is a distinct, independently billable operation.

Observed live result: 4 user-visible messages produced 8 EVENTs and 8 charged units
(4 per subscriber). This is not retransmission duplication; all operations completed
with `attempts=1`.

Recommended policy (not yet authorized for live change): sender-only charging.
It requires one of:

1. IMS marks the receiving leg as TERMINATING (or supplies an equivalent reliable
   MO/MT field), so OCS charges only the originating leg; or
2. IMS/SMSC supplies a stable message identity (for example a Message-ID AVP) that
   OCS can use for cross-leg deduplication.

Timestamps, caller/callee pairs and message size are not acceptable dedupe keys.
OCS must not collapse two legitimate messages that use different Session-Ids.

## 3. Single-writer ownership

`ocs_acquire_instance_lock()` takes an exclusive `flock` on `<ocs.yaml>.lock` before
database initialization. A second process using the same configuration exits before
it can perform any financial mutation. The kernel releases the lock on crash, which
is the point at which startup recovery may reclaim the previous incarnation's
admission tokens.

Deployment must stop the old process before starting the new one. A pre-lock binary
does not participate in the lock, so a mixed-version overlap is not permitted.

## 4. Quarantine recovery

When a committed settlement cannot persist its Usage row, the whole-request outcome
is state 3 (quarantined): the request answers 5012, balance/reservation effects stay
durable, and a retransmission retries only the idempotent Usage insert. Restoring the
service-aware schema completes the evidence and finalizes the outcome with 2001.
The operation never repeats the debit or discards the reservation.

## 5. Production Usage migration

The tool creates and verifies the service-aware index while the legacy index still
exists (state 3: new multi-service admission refused, single-service traffic
continues), then drops the exact legacy index. A crash leaves either state 3 or the
final state 2. After any request has two Usage rows, the legacy index cannot be
recreated; rollback must keep the service index and the new binary.

Production execution remains unauthorized. The current production schema is legacy
state 1; this iteration does not modify it.

## 6. Ro voice operation marker retirement

A completed UPDATE/TERMINATION is identified by its deterministic operation id.
Its hot balance markers (`ro_voice_<op>_old/_used/_after/_swap/_release`) exist only
while the operation can still be interrupted. Once the Usage row is durable the
operation is complete: replay is answered from that row, so the markers are moved
into `ocs_ro_voice_operation_archive` (lossless historical evidence) and removed
from the balance document. Retirement writes the archive first and only then unsets
the hot fields; a crash between the two is retried idempotently. A completed
retransmission with a different used value is rejected as a payload conflict rather
than replayed as success. The balance document therefore stays bounded by in-flight
operations instead of growing with every call.

## 7. SMS EVENT daemon recovery

The SMS ledger already used a durable operation identity, keyed balance claims,
receipts and a generation fence. The isolated daemon now exposes the real boundaries
to fault injection: before/after claim, after the debit, after the Usage row, after the
terminal COMPLETE transition and after marker cleanup. Actual encoded CCR-E requests
were crashed at each boundary and retransmitted against the same disposable database.
Every case produced exactly one debit, one Usage row and a terminal COMPLETE; a
replay after recovery changed nothing. A crash between COMPLETE and marker cleanup is
repaired on replay. The ledger also stores a payload hash, so the same event identity
with a different rating group is refused instead of being treated as a replay.

## 8. UPDATE settlement evidence

A CCR-U settles the previous reservation before it can authorize new quota. If the
new grant is refused (schema unavailable, zero quota, no balance, no matching rule)
the settled used octets still need a Usage row. The execution path now persists that
row for every such branch and quarantines the outcome when it cannot be represented.
The UPDATE quarantine regression covers a schema change during the settlement window,
a retransmission under the incompatible schema, closure of the session, and recovery
after the schema is restored. Recovery completes the missing Usage rows without a
second debit and without granting new quota to the closed session.

## 9. Writer key normalization

The database writer lock is keyed by a canonical form of the URI (host case folded,
`localhost` mapped to `127.0.0.1`, default port omitted, credentials and query options
ignored) plus the database name. Two configurations that spell the same effective
database differently are refused. This remains a single-host guarantee; a shared
database across hosts still requires an external single-writer arrangement.
