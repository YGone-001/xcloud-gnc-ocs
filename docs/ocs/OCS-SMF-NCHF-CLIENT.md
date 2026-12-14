# Open5GS SMF Nchf Charging Client

Implemented in the Open5GS tree (`/usr/local/src/xcloud-5gs`, branch
`develop`, baseline `50bbd5f5f`). Gy remains the default; Nchf is opt-in and
was not deployed to the live core in this execution.

## 1. Files

| File | Role |
|---|---|
| `src/smf/nchf.c`, `nchf.h` | HTTP/2 client worker, ChargingDataRequest builder, response parser, CCA synthesis, selection |
| `src/smf/context.h` | `charging` configuration and per-session `nchf` state |
| `src/smf/context.c` | `smf.charging` parsing (path, DNN list, URI, timeout, retries, grant, rating group) |
| `src/smf/gy-path.c` | `smf_gy_send_ccr()` diverts to Nchf for the selected session |
| `src/smf/gsm-sm.c` | initial and termination paths skip the Gy peer requirement for Nchf |
| `src/smf/n4-handler.c` | URR usage report selects Nchf when the session path is Nchf |
| `src/smf/event.h/.c`, `smf-sm.c` | `SMF_EVT_NCHF_MESSAGE` adopted as the existing Gy CCA event |
| `configs/xcloud/smf.yaml.in` | documented, default-disabled `charging` block |

## 2. One authority per PDU session

`smf_sess_uses_nchf(sess)` is evaluated from static configuration and the
session DNN. It returns false for EPC sessions and when no CHF URI is
configured. Once true, `smf_gy_send_ccr()` never emits a Diameter message for
that session. There is no runtime path switching and no configuration that
sends both protocols for the same session.

```text
Gy (default):  SMF -> Diameter Gy -> OCS
Nchf (opt-in): SMF -> HTTP/2 Nchf -> OCS CHF -> same financial engine
```

## 3. Charging lifecycle

| Trigger | Nchf | Reused internal handling |
|---|---|---|
| PDU session establishment | Create (seq 0) | response synthesised as Gy CCA-I, then existing PFCP URR install |
| URR usage report / threshold | Update (seq++) with the delta | CCA-U path updates URR and sends PFCP modification |
| PDU session release | Release (seq++) | CCA-T path completes Gx/PFCP teardown |

The client stores `ChargingDataRef` in the session, reuses the timestamp and
sequence for retransmissions, and retries transport/5xx failures up to the
configured count. A deterministic 4xx/403/410 is not retried. A failure to
obtain a grant synthesises 5012, so the existing session-release path is used
rather than allowing uncharged traffic.

## 4. Units and identity

* SUPI: `imsi-<imsi_bcd>`.
* DNN: `sess->session.name`; PDU session id: `sess->psi`.
* Charging id: derived once from the SMF N4 SEID.
* Rating group: `smf.charging.nchf.rating_group` (default 0).
* Volumes: `uint64_t` octets, delta from the existing `sess->gy` counters;
  the JSON layer refuses values above 2^53-1.
* Initial grant: `initial_grant_bytes`; CHF's granted unit and validity replace
  it for URR installation. Threshold reporting is requested at 90%.

## 5. Configuration

```yaml
smf:
  charging:
    path: gy            # gy default; nchf for all 5GC sessions
    dnn_paths:          # optional per-DNN opt-in when path=gy
      - internet
    nchf:
      uri: http://127.0.0.1:7777
      timeout_ms: 3000
      retries: 2
      initial_grant_bytes: 1048576
      rating_group: 0
```

## 5.1 SCP routing contract for the next SMF iteration

The qualified topology is `SMF -> SCP -> CHF`. The next SMF client must not be
designed around a mandatory direct CHF URI:

* Discovery/initial Create: `User-Agent: SMF`,
  `3gpp-Sbi-Discovery-target-nf-type: CHF`,
  `3gpp-Sbi-Discovery-service-names: nchf-convergedcharging`.
* Subsequent Update/Release: bind to the producer via
  `3gpp-Sbi-Target-apiRoot` (from the discovered CHF profile) or
  `3gpp-Sbi-Discovery-target-nf-instance-id` plus the same target/service
  headers; do not run a new producer selection per request. The SCP returns
  `3gpp-Sbi-Producer-Id` on discovered responses.
* The CHF profile advertises `ipEndPoints` with its real listener port.

## 6. Qualification status

* Open5GS builds with the client (`ninja -C build`) and `meson test --suite unit`
  passes 3/3.
* No isolated 5GC + UE harness was executed in this environment; the live SMF
  was not started with Nchf, and no PDU session used the new path.
* Therefore `SMF_NCHF_CLIENT`, `NCHF_CREATE`, `NCHF_UPDATE`,
  `NCHF_RELEASE`, `PFCP_URR_INSTALLATION`, `QUOTA_EXHAUSTION` and the
  end-to-end financial classifications remain **NOT QUALIFIED**, not PASS.