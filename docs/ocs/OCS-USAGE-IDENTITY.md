# OCS Usage Identity and Schema Contract

## 1. What a Usage row identifies

A Gy Usage row is the durable evidence of one service of one request:

```
session_id + cc_request_type + cc_request_number + service_key
```

`service_key` is the canonical Gy service identity already used by reservations and outcomes:
`apn:<hex>|rg:<value>|si:<value>`, with absent Rating-Group / Service-Identifier encoded as absent
rather than as zero. Ro voice and SMS Usage rows use their own identity (session + event identity)
and are not affected by this key.

## 2. Production index and runtime preflight

The production database historically carries

```
{ session_id: 1, cc_request_type: 1, cc_request_number: 1 } unique
```

which can only hold one row per request. On startup the daemon reads the index set and classifies it:

| State | Meaning | Multi-service admission |
|---|---|---|
| 0 | no verified unique index | **refused** — no durable identity contract |
| 1 | verified legacy request-level unique index | **refused before any financial effect** |
| 2 | verified service-aware unique index | **allowed** |
| 3 | both verified indexes | **refused** — the legacy index still rejects the second service |
| 4 | unrecognized, partial, sparse, collated, hidden or non-ready unique index | **refused** |

A usable index must have the exact key order, `unique: true`, and no
`partialFilterExpression`, `sparse`, `collation`, `hidden`, `valid: false` or
`buildInProgress`. Any other unique index on the collection makes the schema ambiguous and state 4.
Names are not trusted; the key document is inspected in order.

`ocs_db_usage_multi_ready()` is the single admission predicate (`state == 2`). A new multi-service
INITIAL on any other state is answered 5012 with no outcome document, no reservation and no balance
change. UPDATE still settles the usage already granted but withholds new grants (2001, grant 0, FUI),
and TERMINATION still settles; a completed outcome always replays before the schema gate. The schema
is re-read before a decision, so a database migrated at runtime becomes usable without a restart.

## 3. Write path

`ocs_db_insert_usage_with_cca()` writes `service_key` with every Gy row. On E11000 it reads the
existing row and compares the identity and amounts:

* same service, same amounts → idempotent replay (`OCS_DB_INSERT_DUPLICATE`);
* different service or different amounts → identity conflict, logged and returned as a real error.

A duplicate key is therefore never blindly treated as success.

If the required row cannot be represented after a committed financial effect (for example a schema
regression after admission), the whole-request outcome is stored with state 3 (quarantined): the
balance and reservation evidence stay authoritative, the request answers 5012, and a retransmission
resumes only the idempotent Usage insert. It never repeats the debit, discards the reservation, or
reports 2001 as if the evidence had been persisted.

## 4. Migration

`misc/tools/ocs/ocs-usage-index-migrate.sh`:

```bash
ocs-usage-index-migrate.sh --uri mongodb://127.0.0.1:27017/xcloud            # preflight only
ocs-usage-index-migrate.sh --uri mongodb://127.0.0.1:27017/xcloud --apply   # create service-aware, then drop legacy
```

Preflight validates the exact index definitions, reports the document count, documents without
`service_key`, and duplicate identities; it refuses ambiguous unique indexes and duplicates. Apply
creates `{session_id, cc_request_type, cc_request_number, service_key} unique` **while the legacy
index still exists**, verifies the new index, and only then drops the exact legacy index. Between the
two stages the database is state 3, so the daemon refuses new multi-service admission; a crash can
only leave that safe state or the already-migrated state. The tool is idempotent, never modifies
documents, and refuses a non-loopback URI. Idempotency is not crash safety; the ordering is.

Rollback boundary: the legacy index can be recreated only while no request has more than one Usage
row. After a multi-service request has persisted two rows, restoring the old index (or the old
binary as a universal rollback) is not possible. Production execution of the migration requires
separate owner authorization.

## 5. Test parity

Disposable databases are unconstrained by default. Suites that depend on the uniqueness contract run
with `OCS_TEST_USAGE_SCHEMA=service|legacy|both|none|partial|wrong_order|extra_unique`, which makes
the isolated runner create the exact production-equivalent index set before the daemon starts. The
multi-service, compatibility and migration suites rely on it; a schema-less database is never
treated as production parity. `gy-multi-exec`, `diameter-gy` and every multi-service suite require
`service` explicitly.
