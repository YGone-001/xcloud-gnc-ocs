# OCS Ro 测试指南

> Ro IMS 语音计费完整实现
>
> **当前状态**：Ro 已完成全部实现，包括 CCR-I/U/T、voice balance 扣减、FUI TERMINATE、
> 0 秒余额拒绝、Ro metrics、Ro endpoints。Kamailio S-CSCF 端到端测试已通过。

## Overview

OCS Ro path is implemented in `src/ocs/ocs-ro-path.c`. It detects Ro CCR by checking:

1. `Service-Context-Id` contains `32260@3gpp.org`
2. `Service-Information` contains `IMS-Information` AVP

## What's Implemented

- Ro CCR-I/T handling with voice_time quota
- Ro CCR-U with used_seconds settlement + new grant
- voice balance deduction (voice_total/used/reserved/available)
- FUI TERMINATE when voice_available < quota_per_grant
- DIAMETER_CREDIT_LIMIT_REACHED when voice_available = 0
- MongoDB session/usage/reservation with `interface_type="ro"`
- 11 Ro Prometheus metrics
- `/session-info?interface_type=ro` and `/usage-info?interface_type=ro` endpoints

## Testing Methods

### Method 1: Kamailio S-CSCF with ims_charging

The most realistic test. Enable `WITH_RO` in S-CSCF config:

```bash
# /etc/kamailio_scscf/scscf.cfg
#!define WITH_RO
#!define RO_FORCED_PEER "ocs.epc.mnc001.mcc417.3gppnetwork.org"
```

```xml
<!-- /etc/kamailio_scscf/scscf.xml -->
<Peer FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org"
      Realm="epc.mnc001.mcc417.3gppnetwork.org"
      port="3892"/>
```

### Method 2: freeDiameter test client

If `dcc` tool is available:

```bash
# Send Ro CCR-I
dcc -D ocs.epc.mnc001.mcc417.3gppnetwork.org \
    -a 4 \
    -c 272 \
    -s "test-session-001" \
    --cc-request-type 1 \
    --cc-request-number 0 \
    --subscription-id-type 1 \
    --subscription-id-data 417010000000003 \
    --service-context-id "32260@3gpp.org"
```

### Method 3: Python pyDiameter

```python
#!/usr/bin/env python3
# pip install pyDiameter
from pyDiameter.pyDiameter import DiameterMessage

msg = DiameterMessage()
msg.add_avp("Session-Id", "test-session-001")
msg.add_avp("Auth-Application-Id", 4)
msg.add_avp("CC-Request-Type", 1)  # INITIAL
msg.add_avp("CC-Request-Number", 0)
msg.add_avp("Service-Context-Id", "32260@3gpp.org")
msg.add_avp("Subscription-Id", [
    ("Subscription-Id-Type", 1),  # IMSI
    ("Subscription-Id-Data", "417010000000003")
])
# Send to 10.10.0.139:3892
```

## MongoDB Verification

```bash
# Check Ro sessions
mongosh xcloud --eval 'db.ocs_sessions.find({interface_type:"ro"}).sort({created_at:-1}).limit(5).pretty()'

# Check Ro usage records
mongosh xcloud --eval 'db.ocs_usage_records.find({interface_type:"ro"}).sort({created_at:-1}).limit(5).pretty()'
```

## Log Verification

```bash
grep -i "Ro CCR\|interface_type\|voice_time\|IMS-Information" \
    /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -20
```

## Expected MongoDB Session Document

```javascript
{
  "session_id": "...",
  "imsi": "417010000000003",
  "apn": "",
  "state": "active",
  "interface_type": "ro",
  "calling_party": "sip:963932000001@ims...",
  "called_party": "sip:963932000002@ims...",
  "service_context_id": "32260@3gpp.org",
  "granted_seconds": 60,
  "used_seconds": 0,
  "charging_type": "voice_time",
  "rating_group": 0,
  "service_identifier": 0
}
```

## Expected MongoDB Usage Document

```javascript
{
  "session_id": "...",
  "imsi": "417010000000003",
  "apn": "",
  "interface_type": "ro",
  "cc_request_type": "TERMINATION",
  "cc_request_number": 1,
  "input_octets": 0,
  "output_octets": 0,
  "total_octets": 0,
  "charging_type": "voice_time",
  "charged": false,
  "used_seconds": 60,
  "granted_seconds": 0,
  "service_context_id": "32260@3gpp.org"
}
```

## Limitations — 已全部解决

> ~~No voice balance deduction~~ → ✅ 已完成
> ~~No FUI (Final Unit Indication) for voice~~ → ✅ 已完成
> ~~CCR-U returns SUCCESS but no new grant~~ → ✅ 已完成
> ~~No Ro metrics counters~~ → ✅ 已完成
> ~~No Ro-specific endpoints~~ → ✅ 已完成
> ~~No Kamailio integration yet~~ → ✅ 已完成 Kamailio 集成

## 相关文档

- 部署手册：`docs/ocs/OCS-GY-RO-DEPLOYMENT.md`
- 测试手册：`docs/ocs/OCS-GY-RO-TESTING.md`
- 排障手册：`docs/ocs/OCS-GY-RO-TROUBLESHOOTING.md`
- 设计评估：`docs/ocs/OCS-RO-DESIGN-EVALUATION.md`
- DB 字段说明：`docs/ocs/OCS-DB-DESCRIBER.md`
