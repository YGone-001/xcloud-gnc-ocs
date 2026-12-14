# Deployed SMF/UPF Charging Capability Audit and Nchf Integration Plan

Audit date: 2026-12-14. Read-only inspection of the deployed core network and its
source tree. No live SMF/UPF/PCF/NRF configuration was modified.

## 1. Deployed network identity

| Item | Observed value | Source |
|---|---|---|
| Core implementation | xcloud 2.8.0 (Open5GS 2.8.0 based) | `/usr/local/src/xcloud-5gs/meson.build` (`version : '2.8.0'`) |
| Source revision | `R50V208-7-g50bbd5f5f` | `git describe --tags --always` in `/usr/local/src/xcloud-5gs` |
| Source HEAD | `50bbd5f5f` (`develop`, `origin/develop`) | `git log` |
| Deployed SMF binary | `/usr/local/src/xcloud-5gs/install/bin/smfd` | `/proc/4064806/exe` |
| Deployed SMF SHA-256 | `04241ef378bffa769dde0d7e5ce938d7178d153fcc52fa99d8e7d5e49a39e6f4` | `sha256sum /proc/4064806/exe` |
| Deployed UPF | `upfd` (same tree) | process list / port 9090 owner |
| NRF | `127.0.0.10:7777` | `install/etc/xcloud/nrf.yaml` |
| PCF | `pcfd` on `127.0.0.13:9090` metrics | process/port list |
| OCS | `127.0.0.17:9090`, Diameter 3892, DB `xcloud` | running process identity |

## 2. SMF source composition (evidence)

`src/smf/meson.build` lists the compiled sources. The SBI-related files are
`sbi-path.c`, `nnrf-handler.c`, `nudm-*.c`, `nsmf-*.c`, `namf-*.c`,
`npcf-*.c`. There is **no `nchf` source file and no ChargingData client**.

Charging-related files that do exist:

| File | Role |
|---|---|
| `src/smf/fd-path.c` | Diameter init/final, ULI conversion to Gy AVPs |
| `src/smf/gy-path.c` | Gy CCR-I/U/T send and CCA callback |
| `src/smf/gy-handler.c` | CCA -> PFCP URR volume quota, volume threshold, validity time |
| `src/smf/pfcp-path.c` | PFCP usage report -> Gy Reporting-Reason mapping |
| `src/smf/n4-build.c` | PFCP Session Establishment/Modification with URR |

The UPF side implements URR accounting: `src/upf/context.c`
(`upf_sess_urr_acc_add`) accumulates octets/packets and triggers a usage report
when `volume_quota` or `volume_threshold` is reached. Time-based URR support
exists but the OCS grants volume quotas today.

Deployed SMF configuration (`install/etc/xcloud/smf.yaml`):

* `ctf.enabled: auto`
* `freeDiameter: .../freeDiameter/smf.conf` (Gy)
* SBI client points at the SCP (`http://127.0.0.200:7777`)
* no CHF client, no `nchf` server

## 3. Answers

| Question | Answer | Evidence class |
|---|---|---|
| Native Nchf charging in the deployed SMF | **No** | A (source/config) |
| EPC Gy charging | **Yes**, via PFCP URR | A (source/config), C for EPC live |
| Partial/local custom 5G charging | No Nchf. Gy/PFCP URR is shared by 4G and 5G sessions in this SMF | A |
| Reuse of Gy measurement for Nchf | Yes: the URR measurement and quota enforcement are protocol-independent | A |
| Additional Nchf client required | **Yes**, a new SMF charging client and path selection | A |
| PFCP URR capability | Volume quota/threshold reports and time triggers implemented in SMF and UPF | A |
| Live 5G SA charging evidence | **None.** Existing accepted reports cover LTE/EPC Gy (`apn=cmnet`) and IMS Ro. Registration or session establishment alone is not charging evidence | reports audit |

PDU session lifecycle, traced in source:

1. Establishment: SMF creates a PFCP session and installs URRs (`n4-build.c`).
2. Policy: PCF provides the policy decision; Gy CCA provides quotas.
3. Usage: UPF reports URR usage; SMF maps the trigger to Gy and sends CCR-U.
4. Quota exhaustion: UPF reports at the volume quota; the SMF requests a new grant.
5. Release: SMF sends CCR-T and removes URRs with the PFCP session.

The same lifecycle must feed Nchf once an SMF Nchf client exists.

## 4. Integration plan

### 4.1 One authoritative producer

Each PDU session selects exactly one charging protocol before the first
charging request:

```text
session.charging_protocol = gy | nchf      (persisted in the SMF session)
```

Selection is configuration-driven (for example per DNN/S-NSSAI), never
opportunistic. Enabling both for one session is refused. The OCS also refuses
to treat one accounting lifecycle as two producers: Gy and CHF identities are
namespaced and the balance is shared, but the SMF must not send both paths for
the same usage.

### 4.2 SMF Nchf client

* Reuse `pfcp` URR measurement and quota enforcement unchanged.
* Add `nchf-path.c`: build `ChargingDataRequest` (SUPI, NF identification,
  invocation timestamp/sequence, PDU session information, multiple unit usage,
  requested/used volume), send POST with retry, parse `ChargingDataResponse`.
* Store `ChargingDataRef` in the session context; Update and Release use it.
* Sequence numbers are per charging data resource, monotonic, and reused on
  retransmission.
* Release must be attempted on PDU session release even if the session is
  already being torn down locally; the OCS treats it as idempotent.
* Failure mapping: 4xx is a protocol/config error; 5xx/transport errors are
  retried; no CCA-like grant is invented when the CHF did not answer.

### 4.3 Trigger points

| Trigger | Nchf operation |
|---|---|
| First PFCP session established / first URR installed | Create |
| URR volume/time report or quota exhaustion | Update |
| PDU session release / URR removal | Release |

### 4.4 Rollout gates

1. Isolated SMF build with a synthetic CHF (the `chf-foundation` endpoint)
   and a disposable database.
2. Lab SMF with Nchf enabled for one test DNN only, Gy retained for all other
   DNNs. No change to the live SMF until the owner authorizes it.
3. Owner-authorized live 5G data session with exact use/balance evidence.
4. IMS evolution afterwards (section 5).

## 5. IMS Nchf evolution

Current state: IMS charging is Diameter Ro, terminated by the OCS Ro adapter.

The deployed P-CSCF (Kamailio `pcscfd`, `/etc/xCloud/gcc/pcscf`) has an
operational N5 interface implemented by the local `ims_n5` module
(`/usr/local/src/xcloud-gcc/src/modules/ims_n5`, read-only inspection):

* `n5_http.c` uses libcurl with `CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE`,
  explicit connect/request timeouts and a forked worker pool;
* JSON bodies are built by a local `n5_json` helper, not by an OpenAPI model
  library;
* `nrf_client.c` performs `nnrf-disc` discovery of the PCF;
* the module implements `Npcf_PolicyAuthorization` (N5 policy), not charging.

The N5 module is therefore a **policy** state machine. Its HTTP/2, JSON and NRF
helper code is reusable infrastructure for a future IMS charging client, but
its session, transaction and callback state must not be reused as the charging
path.

The correct functional split is defined by TS 32.260 and TS 32.275:

* IMS charging is produced by an IMS charging function (IMS-GWF / CTF logical
  role), which may be co-located with the S-CSCF process but is not the P-CSCF
  N5 policy function.
* `S-CSCF` and `IMS-GWF` are not interchangeable standardized functions.
* Protocol selection is per dialog or per event (for example voice session vs
  SMS event), explicit and persisted, never inferred from a timeout or a
  message shape.

Target design:

* Existing Ro remains the default for IMS until an Nchf path is qualified.
* A new IMS Nchf adapter uses the same OCS financial authority with an
  `ims-` namespace and Ro/SMS-equivalent semantics (voice reserved/used,
  SMS events, charging party).
* Replay: IMS request identity includes the dialog/event identity and the
  invocation sequence, mirroring the CHF contract.
* No double charging during transition: a dialog/event has exactly one active
  producer protocol.
* Do not modify the existing P-CSCF N5 implementation in this execution.

## 6. Outstanding dependencies

* SMF Nchf client implementation (source-backed, separate task).
* Live SMF/UPF/PCF authorization for any 5G charging test.
* NRF registration authorization for the CHF NF profile.
* A verified interworking contract before any simultaneous Gy+Nchf session is
  permitted (not planned).