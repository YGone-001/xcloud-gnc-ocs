<p align="center">
  <img src="assets/xCloud_picture.png" alt="xCloud" width="140">
</p>

# xCloud OCS

**English** | [简体中文](README.zh-CN.md)

xCloud OCS is the online charging system for xCloud 4G EPC and 5G SA core networks,
providing Gy, Ro and Sy charging over Diameter.

## Features

- **Gy**: data charging (CCR-I/U/T, quota management, Final-Unit-Indication, idempotency)
- **Ro**: IMS voice charging and SMS event charging
- **Reconciliation**: 48 anomaly types, lifecycle tracking, repair engine
- **Session lifecycle**: stale/orphan detection, configurable cleanup, crash recovery
- **Monitoring**: HTTP monitoring endpoints (15+) and Prometheus metrics
- **Tooling**: regression test scripts and operations tools

## Interfaces

- Gy / Ro / Sy over Diameter
- Integrated with SMF/PGW-C (Gy) and IMS (Ro)

## Prerequisites

Ubuntu 24.04 with:

```text
build-essential meson ninja-build pkg-config
libsctp-dev libssl-dev libgcrypt20-dev libmongoc-dev libbson-dev
libyaml-dev libmicrohttpd-dev libcurl4-gnutls-dev libnghttp2-dev
libtins-dev libtalloc-dev
```

## Build

```bash
./compile.sh                 # development build: build/ -> install/
./compile.sh R50V208p1       # explicit version
./lic_compile.sh R50V208p1   # delivery build: build-lic/ -> lic_install/ (stripped)
```

- Third-party dependencies are vendored under `subprojects/`; no network access is required.
- `ocsd -v` reports the product name and version (for example `xcloud-gnc-ocs R50V208p1`).

## Runtime

- Started manually inside a `screen` session named `ocs`.
- Binary: `<prefix>/bin/ocsd`
- Configuration: `<prefix>/etc/xcloud/ocs.yaml`
- Logs: `<prefix>/var/log/xcloud/ocs.log`
- Diameter listener: 3892; HTTP monitoring: 9090
- Database: `mongodb://localhost/xcloud`

## Configuration

- `configs/xcloud/ocs.yaml.in`: OCS configuration template
- `configs/freeDiameter/ocs.conf.in`: Diameter configuration template
- TLS certificates are not shipped: generate them into `<prefix>/etc/xcloud/tls`
  with `misc/make-certs.sh` before the first start

## Testing

- OCS regression scripts: `misc/tools/ocs/`

## Documentation

- OCS documentation: `docs/ocs/`
- OCS operations tooling: `misc/tools/ocs/README-OCS.md`

## Delivery Packaging

Delivery artifacts are produced by `lic_compile.sh` into `lic_install/` and packaged
with the separate packaging repository.
