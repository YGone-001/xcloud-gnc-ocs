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
| 0 | no unique index | allowed (no constraint can collide; replay/outcome prevent duplicates) |
| 1 | legacy request-level unique index | **refused before any financial effect** |
| 2 | service-aware unique index (includes `service_key`) | allowed |
| 3 | both indexes | **refused** — the legacy index still rejects the second service |

`ocs_db_usage_multi_ready()` is the single admission predicate. A multi-service request on an
incompatible schema is answered 5012 with no outcome document, no reservation and no balance change,
so the refusal leaves nothing to recover. The schema is re-read before a refusal, so a database
migrated at runtime becomes usable without restarting the daemon.

## 3. Write path

`ocs_db_insert_usage_with_cca()` writes `service_key` with every Gy row. On E11000 it reads the
existing row and compares the identity and amounts:

* same service, same amounts → idempotent replay (`OCS_DB_INSERT_DUPLICATE`);
* different service or different amounts → identity conflict, logged and returned as a real error.

A duplicate key is therefore never blindly treated as success.

## 4. Migration

`misc/tools/ocs/ocs-usage-index-migrate.sh`:

```bash
ocs-usage-index-migrate.sh --uri mongodb://127.0.0.1:27017/xcloud            # preflight only
ocs-usage-index-migrate.sh --uri mongodb://127.0.0.1:27017/xcloud --apply   # drop legacy, create service-aware
```

Preflight reports the index state, document count, documents without `service_key`, and duplicate
identities; it refuses to apply when duplicates exist. Apply drops the legacy index and creates
`{session_id, cc_request_type, cc_request_number, service_key} unique`, is idempotent, never modifies
documents, and refuses a non-loopback URI.

Rollback boundary: the legacy index can be recreated only while no request has more than one Usage
row. After a multi-service request has persisted two rows, restoring the old index (or the old
binary as a universal rollback) is not possible. Production execution of the migration requires
separate owner authorization.

## 5. Test parity

Disposable databases are unconstrained by default. Suites that depend on the uniqueness contract run
with `OCS_TEST_USAGE_SCHEMA=service|legacy|both`, which makes the isolated runner create the
production-equivalent index set before the daemon starts. The multi-service, compatibility and
migration suites rely on it; a schema-less database is never treated as production parity.
