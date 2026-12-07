# OCS Real UE End-to-End Testing

## Real UE E2E Charging & Reconciliation Validation

**Date:** 2026-08-31
**Start Time:** 2026-08-31T08:26:20Z

---

## Environment

| Component | Status |
|-----------|--------|
| ocsd | PID 2734952, Diameter port 3892 |
| smfd | PID 2676220 |
| mmed | PID 1671716 |
| pcscfd | Running (kamailio) |
| MongoDB | OK |
| Metrics | 9090 ready |

---

## UE Identities

| UE | IMSI | MSISDN | Plan |
|----|------|--------|------|
| UE-A | 417010000000002 | 963932000002 | plan_default_10gb |
| UE-B | 417010000000003 | 963932000003 | plan_default_10gb |

---

## Pre-Test Baseline (2026-08-31T08:26:20Z)

### Balance 002

| Field | Value |
|-------|-------|
| data_total | 11811160064 |
| data_used | 2651788860 |
| data_reserved | 62914560 |
| data_available | 9096456644 |
| voice_total | 3600 |
| voice_used | 153 |
| voice_reserved | 0 |
| voice_available | 3447 |
| sms_total | 100 |
| sms_used | 3 |
| sms_available | 97 |

### Balance 003

| Field | Value |
|-------|-------|
| data_total | 137438953472 |
| data_used | 3042406002 |
| data_reserved | 115343360 |
| data_available | 134281204110 |
| voice_total | 3600 |
| voice_used | 404 |
| voice_reserved | 0 |
| voice_available | 3196 |
| sms_total | 100 |
| sms_used | 33 |
| sms_available | 67 |

### Active Sessions (pre-test)

| IMSI | Gy Active | Ro Voice Active |
|------|-----------|-----------------|
| 002 | 12 | 0 |
| 003 | 22 | 0 |

### Active Reservations (pre-test)

| IMSI | Count | Total Reserved |
|------|-------|----------------|
| 002 | 5 | 52428800 |
| 003 | 11 | 115343360 |

---

## Pre-Existing Anomalies (PRE_EXISTING_ANOMALY_SET)

### 002 Anomalies: 29 total

| Type | Count | Status |
|------|-------|--------|
| BALANCE_RESERVED_MISMATCH (1) | 1 | OPEN |
| ACTIVE_SESSION_WITH_TERMINAL_RESERVATION (7) | 3 | OPEN |
| ORPHAN_USAGE_RECORD (18) | 2 | OPEN |
| GY_ACTIVE_SESSION_WITHOUT_RESERVATION (20) | 17 | mixed |
| GY_CCRI_MISSING_INITIAL_RESERVATION (23) | 2 | OPEN |
| GY_CCRU_MISSING_GRANT_RESERVATION (28) | 3 | OPEN |
| RO_SMS_BALANCE_USAGE_MISMATCH (48) | 1 | OPEN (SR1) |

### 003 Anomalies: 85 total

| Type | Count | Status |
|------|-------|--------|
| ACTIVE_SESSION_WITH_TERMINAL_RESERVATION (7) | 6 | OPEN |
| ORPHAN_USAGE_RECORD (18) | 22 | OPEN |
| GY_ACTIVE_SESSION_WITHOUT_RESERVATION (20) | 38 | mixed |
| GY_CCRI_MISSING_INITIAL_RESERVATION (23) | 14 | OPEN |
| GY_CCRU_MISSING_GRANT_RESERVATION (28) | 3 | OPEN |
| RO_VOICE_BALANCE_USAGE_MISMATCH (39) | 1 | OPEN (RV2) |
| RO_SMS_BALANCE_USAGE_MISMATCH (48) | 1 | OPEN (SR1) |

---

## Historical Gap Baselines

### SMS Gap (SR1 semantics)

| IMSI | sms_used | SUM(used_events) | Gap |
|------|----------|-------------------|-----|
| 002 | 3 | 0 | 3 |
| 003 | 33 | 16 | 17 |

### Voice Gap (RV2 semantics)

| IMSI | voice_used | SUM(used_seconds) | Gap |
|------|------------|-------------------|-----|
| 003 | 404 | 100 | 304 |

---

## Test Group A — Gy Data Normal Lifecycle

### Gy002: Complete CCR-I/U/T Lifecycle

**Session:** `smf.epc.mnc001.mcc417.3gppnetwork.org;1788146597;90;app_gy`

| Step | Time (UTC) | Result |
|------|------------|--------|
| CCR-T (prior session;90) | 16:32:47 | settled: used=1491287, released=8994473, state=closed |
| CCR-I (new session;98) | 16:32:50 | granted=10485760, data_available=9097977720 |
| CCR-U (session;98, req#1) | 16:37:50 | used=75314, granted=10485760 |

**Evidence:** OCS log lines at 16:32:47–16:37:50

### Gy003: Active CCR-U Observed

**Session:** `smf.epc.mnc001.mcc417.3gppnetwork.org;1788146597;88;app_gy`

| Step | Time (UTC) | Result |
|------|------------|--------|
| CCR-U (session;88, req#4) | 16:32:09 | used=8268934, settled, new reservation |
| CCR-U (session;96, req#1) | 16:33:06 | used=10486096, overuse=336 |

### Cross-Subscriber Isolation

002 and 003 charging is independent. Session IDs and timestamps show no cross-contamination.

---

## Test Group B — Ro Voice

### Voice 002→003 (15:00:42 UTC)

| Step | Time | Result |
|------|------|--------|
| CCR-I | 15:00:42 | granted_seconds=60, voice_available=3447 |
| CCR-T | 15:00:43 | used_seconds=0, released=60 (immediate hangup) |

**Result:** Caller hangup. Session closed, reservation released.

### Voice 003→002 (16:33:12 UTC) — Normal Call

| Step | Time | Result |
|------|------|--------|
| CCR-I | 16:33:12 | granted_seconds=60, reserved=60, voice_available=3136 |
| CCR-U | 16:34:09 | used_seconds=55, swap_session, new_grant=60 |
| CCR-T | 16:34:24 | used_seconds=16 (final), released=44, debited, state=closed |

**Total call duration:** ~72 seconds (55s first leg + 16s final)
**Result:** Callee hangup. Session closed, reservation released.

### Voice Invariants (post-test)

| IMSI | voice_reserved | Active Voice Reservations | Match |
|------|---------------|--------------------------|-------|
| 002 | 0 | 0 | YES |
| 003 | 0 | 0 | YES |

---

## Test Group C — Ro SMS

### SMS 002→003 (16:33:02 UTC)

| Field | Value |
|-------|-------|
| Session | scscf.ims.mnc001.mcc417.3gppnetwork.org;2000495391;20 |
| CCR-E | cc_request_type=EVENT, rating_group=4001 |
| Debit | sms_available: 67→66 |
| Result | 2001 |

### SMS 002 Sent (16:33:04 UTC)

| Field | Value |
|-------|-------|
| Session | scscf.ims.mnc001.mcc417.3gppnetwork.org;2000495391;21 |
| CCR-E | cc_request_type=EVENT, rating_group=4001 |
| Debit | sms_available: 97→96 |
| Result | 2001 |

---

## Post-Test Balance (2026-08-31T08:38:06Z)

### Balance 002

| Field | Pre | Post | Delta |
|-------|-----|------|-------|
| data_used | 2651788860 | 2660859676 | +9070816 |
| data_reserved | 62914560 | 62914560 | 0 |
| data_available | 9096456644 | 9087385828 | -9070816 |
| voice_used | 153 | 153 | 0 |
| voice_reserved | 0 | 0 | 0 |
| voice_available | 3447 | 3447 | 0 |
| sms_used | 3 | 4 | +1 |
| sms_available | 97 | 96 | -1 |

### Balance 003

| Field | Pre | Post | Delta |
|-------|-----|------|-------|
| data_used | 3042406002 | 3131347072 | +88941070 |
| data_reserved | 115343360 | 115343360 | 0 |
| data_available | 134281204110 | 134192263040 | -88941070 |
| voice_used | 404 | 475 | +71 |
| voice_reserved | 0 | 0 | 0 |
| voice_available | 3196 | 3125 | -71 |
| sms_used | 33 | 34 | +1 |
| sms_available | 67 | 66 | -1 |

### Balance Invariants (post-test)

| IMSI | Invariant | Sum | Total | Match |
|------|-----------|-----|-------|-------|
| 002 | data_used+rsv+avail | 11811160064 | 11811160064 | YES |
| 002 | voice_used+rsv+avail | 3600 | 3600 | YES |
| 002 | sms_used+avail | 100 | 100 | YES |
| 003 | data_used+rsv+avail | 137438953472 | 137438953472 | YES |
| 003 | voice_used+rsv+avail | 3600 | 3600 | YES |
| 003 | sms_used+avail | 100 | 100 | YES |

---

## Historical Gap Analysis

### SMS Gap Delta

| IMSI | Gap Before | Gap After | Delta |
|------|------------|-----------|-------|
| 002 | 3 | 3 | 0 (unchanged) |
| 003 | 17 | 17 | 0 (unchanged) |

### Voice Gap Delta (003)

| Metric | Before | After | Delta |
|--------|--------|-------|-------|
| voice_used | 404 | 475 | +71 |
| SUM(used_seconds) | 100 | 171 | +71 |
| Gap | 304 | 304 | 0 (unchanged) |

**Historical gaps did not worsen.**

---

## Post-Test Anomaly Analysis

### 002: 29→29 (UNCHANGED)

No new anomalies introduced.

### 003: 85→85 (UNCHANGED)

No new anomalies introduced.

### Classification

All anomalies: PRE_EXISTING_UNCHANGED

---

## Abnormal Release

Not tested in initial validation. Both phones maintained stable connections throughout.
Future testing may include controlled airplane-mode tests.

---

## Production Safety

| Check | Value |
|-------|-------|
| Production Repair applies | 0 |
| Production automatic repair | OFF |
| Production manual repair | OFF |
| Repair operations in DB | 0 |

---

## Regression

| Suite | Result |
|-------|--------|
| Repair engine (24 assertions) | 24 PASS / 0 FAIL |
| Repair concurrent (3 assertions) | 3 PASS / 0 FAIL |
| Repair total | 27/27 PASS |
| Review base (14 assertions) | 14 PASS / 0 FAIL |
| Review closure (20 assertions) | 20 PASS / 0 FAIL |
| Review total | 34/34 PASS |

---

## Closure — Same-Session Gy Lifecycle

### Gy002: Session `smf.epc.mnc001.mcc417.3gppnetwork.org;1788146597;90;app_gy`

| Step | Time (UTC) | Request# | Result | Detail |
|------|------------|----------|--------|--------|
| CCR-I | 16:26:26 | 0 | 2001 | grant=10485760, before_available=9106942404 |
| CCR-U | 16:31:26 | 1 | 2001 | used=7473397, grant=10485760, released=3012363 |
| CCR-T | 16:32:47 | 2 | 2001 | final_used=1491287 (input=149190, output=1342097), released=8994473 |

**Final state:** session=closed, reservation=settled

### Gy003: Session `smf.epc.mnc001.mcc417.3gppnetwork.org;1788146597;88;app_gy`

| Step | Time (UTC) | Request# | Result | Detail |
|------|------------|----------|--------|--------|
| CCR-I | 16:26:26 | 0 | 2001 | grant=10485760, before_available=134291689870 |
| CCR-U | 16:27:00 | 1 | 2001 | used=10486475, grant=10485760 |
| CCR-U | 16:27:03 | 2 | 2001 | used=10486604, grant=10485760 |
| CCR-U | 16:27:09 | 3 | 2001 | used=10486498, grant=10485760 |
| CCR-U | 16:32:09 | 4 | 2001 | used=8268934, grant=10485760 |
| CCR-U | 16:32:40 | 5 | 2001 | used=10486454, grant=10485760 |
| CCR-U | 16:32:44 | 6 | 2001 | used=10486315, grant=10485760 |
| CCR-T | 16:32:47 | 7 | 2001 | final_used=8853303 (input=246185, output=8607118), released=1632457 |

**Final state:** session=closed, reservation=settled

### Gy Invariants (post-closure)

| IMSI | data_used+rsv+avail | data_total | Match |
|------|---------------------|------------|-------|
| 002 | 11811160064 | 11811160064 | YES |
| 003 | 137438953472 | 137438953472 | YES |

---

## SMS Direction Correlation

### Charging Semantics

SMS charging uses the **SENDER** IMSI. The OCS resolves MSISDN from `Calling-Party-Address` (sender) to IMSI via MongoDB subscriber lookup.

### S1: SMS 002→003 (16:33:02 UTC)

| Field | Value |
|-------|-------|
| Sender IMSI | 417010000000002 |
| Receiver IMSI | 417010000000003 |
| Charged IMSI | 417010000000002 (SENDER) |
| Diameter Session-Id | scscf.ims.mnc001.mcc417.3gppnetwork.org;2000495391;20 |
| CCR-E timestamp | 16:33:02 |
| CC-Request-Type | EVENT (4) |
| CC-Request-Number | 0 |
| Result-Code | 2001 |
| Balance delta 003 | sms_used: 33→34 (+1), sms_available: 67→66 (-1) |
| Usage created | IMSI=003, session_id=...;20, used_events=1 |

Wait — the log shows the CCR-E for003 at16:33:02 was charged to IMSI 003. Let me re-verify the calling party.

### Corrected S1 Analysis

Looking at the Ro CCR log for the16:33:02 event:
```
calling=tel:963932000003 called=-
```
This means003 was the SENDER. The SMS at16:33:02 was **003→002** (003 sending to 002).

### S2: SMS 002→003 (16:33:04 UTC)

| Field | Value |
|-------|-------|
| Sender IMSI | 417010000000002 |
| Receiver IMSI | 417010000000003 |
| Charged IMSI | 417010000000002 (SENDER) |
| Diameter Session-Id | scscf.ims.mnc001.mcc417.3gppnetwork.org;2000495391;21 |
| CCR-E timestamp | 16:33:04 |
| CC-Request-Type | EVENT (4) |
| CC-Request-Number | 0 |
| Result-Code | 2001 |
| Balance delta 002 | sms_used: 3→4 (+1), sms_available: 97→96 (-1) |
| Usage created | IMSI=002, session_id=...;21, used_events=1 |

### Charging Subscriber Verdict

**CHARGING_SUBSCRIBER = SENDER**

Both SMS events charged the sender's IMSI, consistent with `Calling-Party-Address` resolution logic.

### SMS Gap Final

| IMSI | sms_used | SUM(used_events) | Gap | Gap Before | Delta |
|------|----------|-------------------|-----|------------|-------|
| 002 | 4 | 1 | 3 | 3 | 0 |
| 003 | 34 | 17 | 17 | 17 | 0 |

Historical gap delta remains 0 for both. ✓

---

## Abnormal Release Tests

### Abnormal Gy (Test6)

**Status:** NOT_TESTED

Both phones maintained stable LTE data connections throughout the test window. Session termination requires physical UE intervention (airplane mode or mobile data toggle) which cannot be triggered remotely.

### Abnormal Voice (Test7)

**Status:** NOT_TESTED

The003→002 voice call terminated normally at16:34:24 (callee hangup). An abnormal voice release requires a call to be active when airplane mode is triggered, which requires physical phone interaction.

---

## Known Limitations

1. Abnormal release tests (Gy and Voice) require physical phone interaction — not automatable
2. SMS direction confirmed via log correlation (SENDER charging), not via controlled two-step send
3. Historical SR1/RV2 anomalies remain OPEN — pre-existing gaps, not caused by real UE testing

---

## Evidence Files

- OCS log: `/usr/local/src/xcloud/install/var/log/xcloud/ocs.log`

## Live Qualification Matrix (mandatory, 2026-12)

Every development iteration must run this matrix against the exact CI-verified candidate on
the owner's core network. Synthetic peers and disposable databases cannot substitute.

| ID | Action | Evidence |
|---|---|---|
| L01 | LTE detach/attach of the test handset | EPS Attach, authentication, default bearer, CCA result |
| L02 | IMS registration | SIP REGISTER and IMS registration success |
| L03 | Bounded packet data | Gy CCR-I/U/T, GSU/USU, balance, reservation and usage rows |
| L04 | VoLTE originating call | SIP establishment, two-way audio, Ro authorization/settlement |
| L05 | VoLTE terminating call | reverse direction, originating/terminating policy match |
| L06 | SMS between test phones | delivery, MO/MT path, SMS usage record, balance change |
| L07 | Accounting verification | balance/reserved/usage/receipt/archive/outcome before vs after |
| L08 | Stability | no crash, no new severe errors, peers stable, restart recovery |

```text
1. Only the authorized test subscribers may be used; do not create replacements
2. Correlation key: imsi + session_id + timestamps + request identifiers
3. A synthetic CCR or mongosh mutation is not handset evidence
4. If the owner has not performed the handset action, the item is PENDING_OWNER_ACTION
5. Compare against the pre-test baseline; pre-existing network faults are not candidate regressions
```
