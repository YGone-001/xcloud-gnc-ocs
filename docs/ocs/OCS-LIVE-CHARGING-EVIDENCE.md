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
