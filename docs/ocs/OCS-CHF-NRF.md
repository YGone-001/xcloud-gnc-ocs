# CHF NRF Integration

Status: implemented for Release 17 / NRF API v1. NRF registration is opt-in and
remains disabled in the default and live configuration.

## 1. Lifecycle

`src/ocs/chf-nrf.c` runs one control-plane thread per process:

| Operation | HTTP | Behaviour |
|---|---|---|
| NFRegister | `PUT {nrf}/nnrf-nfm/v1/nf-instances/{id}` | full NF profile; 200/201 success; `heartBeatTimer` read from the response |
| NFUpdate / heartbeat | `PATCH .../nf-instances/{id}` with `application/json-patch+json` | `[{"op":"replace","path":"/nfStatus","value":"REGISTERED"},{"op":"replace","path":"/load","value":0}]` |
| NFDeregister | `DELETE .../nf-instances/{id}` | sent on graceful shutdown; failure is logged, not fatal |
| Recovery | register retry with `retry_interval` | 404 on heartbeat triggers immediate re-registration; unreachable NRF expires the registration after 3 heartbeat intervals |

The NF instance id is stable across restarts (configured, or derived from
host/config path/database URI). A restart therefore updates the same NRF
instance instead of creating a duplicate.

## 1.1 Routing modes and SCP

`ocs.chf.nrf.mode` selects the transport beneath the same registration
lifecycle:

| Mode | Requirements | Behaviour |
|---|---|---|
| `direct` | `nrf.uri` | direct HTTP/2 to NRF; `scp.uri` must be absent |
| `scp` | `nrf.scp.uri` | HTTP/2 to SCP; Nnrf_NFManagement forwarded to NRF; never falls back to direct |
| `auto` (default) | at least one of `uri`/`scp.uri` | SCP if `scp.uri` is set, otherwise direct |

Invalid or contradictory configuration (for example `mode: scp` without
`scp.uri`, or `mode: direct` with `scp.uri`) fails startup.

In SCP mode every NF management request carries the headers required by the
deployed Open5GS SCP:

* `User-Agent: CHF` (requester NF type; SCP parses this field).
* `3gpp-Sbi-Discovery-target-nf-type: NRF`.
* `3gpp-Sbi-Discovery-service-names: nnrf-nfm`.

The HTTP request line is `/nnrf-nfm/v1/nf-instances/{id}` on the SCP base URI;
the SCP forwards it to the NRF and strips the discovery headers. The client
keeps one persistent HTTP/2 connection per process.

## 1.2 Discovery endpoint

The CHF profile advertises `nfServices[].ipEndPoints` with the listener IPv4
address, port and `TCP`, in addition to `apiPrefix`, `scheme` and optional
`fqdn`. Open5GS discovery uses `ipEndPoints` to build the target client; if an
`fqdn` is advertised it must also be resolvable, otherwise the SCP cannot
connect even though discovery returns a profile.

## 2. Service availability

* Registration starts only after the Nchf listener is running.
* If the NRF is unavailable, the listener keeps serving configured consumers;
  the state becomes `DEGRADED`/`EXPIRED`, and registration resumes when the
  NRF returns.
* A failed registration never disables financial execution.
* No service is advertised when the listener is not started; the profile marks
  `nfServiceStatus` as SUSPENDED in that case.

## 3. Profile

The profile contains `nfInstanceId`, `nfType`, `nfStatus`, optional FQDN,
IPv4 addresses, PLMN list, `heartBeatTimer`, and one `nchf-convergedcharging`
service with `apiVersionInUri = v3`, `apiFullVersion = 3.1.12`,
`allowedNfTypes = ["SMF"]`, scheme and `apiPrefix`. Only implemented
operations are advertised; notification and SMS/IMS Nchf are not.

## 4. Configuration

```yaml
ocs:
  chf:
    enabled: true
    sbi:
      server:
        - address: 127.0.0.1
          port: 7777
    nrf:
      enabled: true
      uri: http://127.0.0.1:7777
      api_version: v1
      heartbeat: 10
      retry_interval: 5
      fqdn: chf.localdomain
      plmn_mcc: "460"
      plmn_mnc: "02"
      tls:
        cacert: /etc/xcloud/tls/ca.crt
        client_cert: /etc/xcloud/tls/chf.crt
        client_key: /etc/xcloud/tls/chf.key
```

Only `api_version: v1` is accepted; any other value fails startup. TLS fields
are optional for an isolated loopback test and required before exposing the
registration outside a trusted boundary.

## 5. Qualification

`chf-nrf` starts a disposable `nrfd` on loopback and verifies 23 assertions:
registration, discovery by an SMF-shaped query, profile fields, heartbeat
counts, graceful deregistration, CHF restart (same instance id, no duplicate),
NRF restart with re-registration, registration expiry while charging continues,
recovery after the NRF returns, and rejection of an unsupported API version.

* `chf-scp` starts disposable `nrfd` + `scpd` and verifies 49 assertions:
  registration/heartbeat/deregistration through SCP, discovery through SCP,
  persistent CHF->SCP and SCP->NRF HTTP/2 connections, no direct CHF->NRF
  connection, CHF/SCP/NRF restart recovery, expiry without SCP, charging while
  NRF is down with bound routing, Nchf Create/Update/Release through SCP with
  exact balance/Usage agreement, Producer-Id, and config rejection.

Not exercised in this environment: NFStatusSubscribe (not required for a CHF
that has no subscriptions), invalid NRF response bodies, and TLS client
authentication against a live NRF.