# CHF NRF Integration Foundation

Status: NF profile prepared and exposed read-only; registration **not started**.
Live NRF service discovery must not be changed without separate owner
authorization.

## 1. Identity

The CHF NF instance id is stable across restarts:

* `ocs.chf.nf_instance_id` when configured; otherwise derived from
  `sha256(hostname | ocs.yaml path | db_uri)` and formatted as a UUID.
* NF type: `CHF`.
* NF status: `REGISTERED` in the prepared profile.
* Service: `nchf-convergedcharging`, API `v3`, full version `3.1.12`.

## 2. Prepared NF profile

`GET /chf-info` (administrative endpoint, never a financial mutation path)
returns the profile when CHF is enabled:

```json
{
  "nfInstanceID": "<stable uuid>",
  "nfType": "CHF",
  "nfStatus": "REGISTERED",
  "ipv4Addresses": ["127.0.0.1"],
  "nfServices": [{
    "serviceInstanceID": "nchf-convergedcharging-1",
    "serviceName": "nchf-convergedcharging",
    "scheme": "http",
    "nfServiceStatus": "REGISTERED",
    "apiPrefix": "http://127.0.0.1:7777/nchf-convergedcharging/v3",
    "versions": [{
      "apiVersionInUri": "v3",
      "apiFullVersion": "3.1.12"
    }]
  }]
}
```

## 3. Registration contract (to implement)

| Operation | HTTP | Purpose |
|---|---|---|
| Register / replace | `PUT {nrf}/nnrf-nfm/v1/nf-instances/{nfInstanceId}` | create or refresh the profile |
| Heartbeat | `PATCH {nrf}/nnrf-nfm/v1/nf-instances/{nfInstanceId}` with `{"nfStatus":"REGISTERED"}` | keep the profile alive |
| Deregister | `DELETE {nrf}/nnrf-nfm/v1/nf-instances/{nfInstanceId}` | remove on graceful shutdown |

Requirements before enabling:

1. HTTP/2 to the NRF with SBI JSON encoding and TLS per deployment.
2. Registration retry and recovery after NRF restart; deregistration only on
   graceful shutdown.
3. Heartbeat interval from `ocs.chf.nrf.heartbeat` (default 10 s), never
   shorter than the NRF validity expectation.
4. Failure must not disable the charging listener: discovery is a control-plane
   concern; financial service continues.
5. Do not advertise operations that are not implemented. Only
   `nchf-convergedcharging` Create/Update/Release are implemented; the profile
   does not claim notification or SMS/IMS services.

## 4. Deployed NRF observations

The deployed NRF (`127.0.0.10:7777`) validates NF profiles generically: it
requires `nfInstanceId`, `nfType` and `nfStatus`, stores the NF instance and
resolves service names through `OpenAPI_service_name`, which already contains
`nchf-convergedcharging`. There is no CHF-specific registration path, and no
SMF in the deployed network performs Nchf discovery.

Therefore registration would succeed technically but would advertise a service
no consumer uses, while changing live service discovery — which is outside the
current authorization. It is intentionally left as
`PREPARED_NOT_STARTED`.

## 5. Test plan (isolated only)

1. Synthetic NRF on loopback: assert PUT body, path, content type and NF
   instance id; return 201 then 200.
2. Heartbeat: assert PATCH and that a transient failure is retried.
3. Deregistration on graceful shutdown: assert DELETE exactly once.
4. Restart: assert the same NF instance id and a repeat PUT, not a new
   registration.
5. Failure isolation: NRF unreachable does not stop the SBI listener or
   financial execution.

These tests must use a disposable NRF/synthetic peer, never the live NRF.
