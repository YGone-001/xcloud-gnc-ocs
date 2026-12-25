# OCS Gy/Ro 测试手册

xCloud OCS Gy 数据计费、Ro IMS 语音计费、Ro SMS 事件计费测试流程。

---

## 环境信息

```text
OCS Diameter: 10.10.0.139:3892
OCS Metrics:  127.0.0.17:9090
OCS 日志:     /usr/local/src/xcloud/install/var/log/xcloud/ocs.log
MongoDB:      xcloud
测试 IMSI:    417010000000003
默认套餐:     plan_default_10gb
```

---

## 1. OCS 基础启动检查

```bash
# 检查进程
ps aux | grep ocsd | grep -v grep

# 检查端口监听
ss -lntup | grep -E "3892|9090"

# 健康检查
curl -s http://127.0.0.17:9090/ocs-info | jq .
```

预期：`status=ok`, `mongodb=connected`

---

## 2. Diameter Peer 检查

```bash
# 检查日志中的 CONNECTED 信息
grep "CONNECTED TO" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：

```text
CONNECTED TO 'smf.epc.mnc001.mcc417.3gppnetwork.org'
CONNECTED TO 'scscf.ims.mnc001.mcc417.3gppnetwork.org'
```

如有 `UNKNOWN_PEER` 或 `NO_COMMON_APPLICATION`，检查 freeDiameter 配置。

---

## 3. 余额初始化

```bash
# 使用 seed 工具初始化
mongosh xcloud misc/tools/ocs/ocs-seed-subscriber.js

# 或手动恢复余额
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    data_total:NumberLong("10737418240"),
    data_used:NumberLong("0"),
    data_reserved:NumberLong("0"),
    data_available:NumberLong("10737418240"),
    voice_total:NumberLong("3600"),
    voice_used:NumberLong("0"),
    voice_reserved:NumberLong("0"),
    voice_available:NumberLong("3600"),
    sms_total:NumberLong("100"),
    sms_used:NumberLong("0"),
    sms_available:NumberLong("100"),
    updated_at:new Date()
  }}
)'

# 清理旧 session/reservation
mongosh xcloud --eval '
db.ocs_sessions.updateMany({imsi:"417010000000003", state:"active"}, {$set:{state:"closed", closed_at:new Date()}});
db.ocs_reservations.updateMany({imsi:"417010000000003", state:"active"}, {$set:{state:"closed", closed_at:new Date()}});
'

# 验证
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq .
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq .
```

预期：`data_available=10737418240`, `voice_available=3600`, `sms_available=100`, `invariant_ok=true`, `billing ok=true`

---

## 4. Gy 数据计费测试

### 4.1 正常 internet APN 扣费测试

```bash
# 触发 UE attach（internet APN），等待 PGW-C 发送 CCR-I
# 观察日志
tail -f /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | grep -E "CCR-I|CCA-I|CCR-U|CCA-U|CCR-T|CCA-T|reserve|settle"

# 查看 Ro metrics
curl -s http://127.0.0.17:9090/metrics | grep '^ocs_ccr_'
```

预期日志：

```text
CCR-I imsi=417010000000003 apn=internet plan_id=plan_default_10gb charging_type=data_volume data_available=... quota_per_grant=10485760 granted=10485760
CCA-I imsi=417010000000003 apn=internet granted=10485760 validity=300 final_unit=false
```

验证 MongoDB：

```bash
# 查看余额变化
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"417010000000003"}).pretty()'

# 查看 session
curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003&state=active" | jq .

# 查看 reservation
curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003&state=active" | jq .
```

预期：`data_reserved=10485760`, `data_available` 减少

### 4.2 Gy ims APN free 测试

ims APN 使用 `free` charging_type，不创建 reservation。

```bash
# 查看 ims APN session
curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003&apn=ims" | jq .
```

预期：`charged=false`, `charging_type=free`

### 4.3 Gy 低余额 FUI 测试

```bash
# 设置余额为 5MB（低于单次授权 10MB）
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{data_available:NumberLong("5242880"), data_total:NumberLong("5242880"), data_used:NumberLong("0"), data_reserved:NumberLong("0"), updated_at:new Date()}}
)'

# 触发 UE attach，观察 CCA-I
grep -i "final_unit\|FUI\|TERMINATE" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：`final_unit=true`, `final_unit_action=TERMINATE`, `granted=5242880`

---

## 5. Ro IMS 语音计费测试

### 5.1 正常 IMS 通话测试

```bash
# 确认 IMS 注册在线
# 发起 IMS 通话，保持 75~90 秒，挂断

# 观察 Ro 日志
grep -i "Ro CCR\|Ro CCA\|voice" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -20
```

预期日志：

```text
Ro CCR-I imsi=417010000000003 ... calling=sip:963932000003@... called=sip:963932000002@... rating_group=100
Ro CCA-I imsi=417010000000003 ... granted_seconds=60 validity=60 final_unit=false
Ro CCR-U imsi=417010000000003 ... used_seconds=55
Ro CCA-U imsi=417010000000003 ... granted_seconds=60
Ro CCR-T imsi=417010000000003 ... used_seconds=13 state=closed
Ro CCA-T imsi=417010000000003 ... state=closed result_code=2001
```

### 5.2 验证 voice balance 扣减

```bash
# 查看余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {voice_used, voice_reserved, voice_available, invariant_ok}'
```

预期：`voice_used` 增加, `voice_reserved=0`, `voice_available=3600-voice_used`, `invariant_ok=true`

### 5.3 验证 Ro session/usage

```bash
# Ro session
curl -s "http://127.0.0.17:9090/session-info?interface_type=ro" | jq '.session_info[-1]'

# Ro usage records
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro" | jq '.usage_records[] | {cc_request_type, used_seconds, created_at}'

# Ro UPDATE usage
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro&cc_request_type=UPDATE" | jq '.total_count'
```

预期：session 包含 `calling_party`, `called_party`, `granted_seconds`, `used_seconds`

### 5.4 Ro 低余额 FUI 测试

```bash
# 设置 voice_available=30
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    voice_total:NumberLong("3600"),
    voice_used:NumberLong("3570"),
    voice_reserved:NumberLong("0"),
    voice_available:NumberLong("30"),
    updated_at:new Date()
  }}
)'

# 发起 IMS 通话

# 检查日志
grep -i "FUI\|final_unit\|TERMINATE\|grant_seconds=30" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：

```text
Ro CCR-I ... low voice balance, enabling FUI TERMINATE: voice_available=30 grant=30
Ro CCA-I ... granted_seconds=30 final_unit=true final_unit_action=TERMINATE
```

### 5.5 Ro 0 秒余额拒绝测试

```bash
# 设置 voice_available=0
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    voice_total:NumberLong("3600"),
    voice_used:NumberLong("3600"),
    voice_reserved:NumberLong("0"),
    voice_available:NumberLong("0"),
    updated_at:new Date()
  }}
)'

# 尝试发起 IMS 通话

# 检查日志
grep -i "CREDIT_LIMIT\|no voice balance\|reject" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：

```text
Ro CCR-I no voice balance: imsi=417010000000003 voice_available=0
```

通话被拒绝，S-CSCF 返回 402 Payment Required。

---

## 6. Ro SMS Event Charging 测试

### 6.1 正常 SMS 扣费测试

```bash
# 确认 SMS 余额充足
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {sms_total, sms_used, sms_available}'

# 从手机发送 1 条短信

# 观察 OCS 日志
grep -i "CCR-E\|EVENT_REQUEST\|sms_event\|sms_rg4001" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# 查看 SMS 余额变化
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {sms_used, sms_available, invariant_ok}'
```

预期：

```text
sms_used: 0 → 1
sms_available: 100 → 99
invariant_ok: true
```

验证 SMS usage record：

```bash
# 查询 SMS usage
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro&charging_type=sms_event" | jq '.usage_info[-1]'

# MongoDB 直接查询
mongosh xcloud --eval 'db.ocs_usage_records.find({charging_type:"sms_event"}).sort({created_at:-1}).limit(1).pretty()'
```

预期字段：

```text
cc_request_type: "EVENT"
charging_type: "sms_event"
tariff_rule_id: "sms_rg4001_si1"
used_events: 1
granted_events: 1
result_code: 2001
charged: true
```

### 6.2 SMS 0 余额拒绝测试

```bash
# 设置 SMS 余额为 0
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    sms_total:NumberLong("100"),
    sms_used:NumberLong("100"),
    sms_available:NumberLong("0"),
    updated_at:new Date()
  }}
)'

# 验证 billing-check
mongosh xcloud misc/tools/ocs/ocs-check-billing.js

# 从手机发送 1 条短信（预期发送失败）

# 检查 OCS 日志
grep -i "4012\|CREDIT_LIMIT\|sms_available=0" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：

```text
OCS 返回 DIAMETER_CREDIT_LIMIT_REACHED (4012)
S-CSCF 返回 402 Payment Required
手机短信发送失败
sms_used 不增加（仍为 100）
sms_available 不为负（仍为 0）
```

### 6.3 恢复 SMS 余额

```bash
# 恢复 SMS 余额
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    sms_total:NumberLong("100"),
    sms_used:NumberLong("0"),
    sms_available:NumberLong("100"),
    updated_at:new Date()
  }}
)'

# 验证
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

---

## 7. Metrics 验证

```bash
# 全部 Ro metrics
curl -s http://127.0.0.17:9090/metrics | grep '^ocs_ro_'

# 全部 Gy metrics
curl -s http://127.0.0.17:9090/metrics | grep '^ocs_' | grep -v '^ocs_ro_'
```

Ro metrics 列表：

| 指标 | 类型 | 说明 |
|------|------|------|
| `ocs_ro_ccr_initial_total` | counter | Ro CCR-I 总数 |
| `ocs_ro_ccr_update_total` | counter | Ro CCR-U 总数 |
| `ocs_ro_ccr_terminate_total` | counter | Ro CCR-T 总数 |
| `ocs_ro_fui_returned_total` | counter | Ro FUI TERMINATE 返回总数 |
| `ocs_ro_credit_limit_reached_total` | counter | Ro 0 余额拒绝总数 |
| `ocs_ro_voice_seconds_granted_total` | counter | 授权语音秒数累计 |
| `ocs_ro_voice_seconds_used_total` | counter | 使用语音秒数累计 |
| `ocs_ro_sessions_active` | gauge | 活跃 Ro session 数 |
| `ocs_ro_reservations_active` | gauge | 活跃 Ro reservation 数 |
| `ocs_ro_voice_available` | gauge | 所有用户 voice_available 总和 |
| `ocs_ro_voice_reserved` | gauge | 所有用户 voice_reserved 总和 |

Ro SMS metrics 列表：

| 指标 | 类型 | 说明 |
|------|------|------|
| `ocs_ro_sms_ccr_event_total` | counter | 收到 SMS CCR-E 请求总数 |
| `ocs_ro_sms_events_charged_total` | counter | 成功扣费 SMS 事件总数 |
| `ocs_ro_sms_credit_limit_reached_total` | counter | SMS 余额不足拒绝总数 |
| `ocs_ro_sms_idempotent_replay_total` | counter | SMS 幂等重放总数 |
| `ocs_ro_sms_available` | gauge | 所有用户 sms_available 总和 |
| `ocs_ro_sms_used` | gauge | 所有用户 sms_used 总和 |

**SMS Metrics 说明**：SMS event charging 已纳入 usage/billing/balance/tariff endpoint 和 Prometheus metrics。Counter 为进程生命周期累计值（重启归零），Gauge 由 MongoDB 周期同步（每 10 秒）。SMS 扣费数据可通过以下方式查询：
- `/metrics` → `ocs_ro_sms_*` 指标
- `/balance-info` → `sms_total/sms_used/sms_available`
- `/usage-info?charging_type=sms_event` → SMS usage records
- `/billing-check` → sms invariant 检查

Gy metrics 列表：

| 指标 | 类型 | 说明 |
|------|------|------|
| `ocs_sessions_active` | gauge | 活跃 Gy session 数 |
| `ocs_reservations_active` | gauge | 活跃 Gy reservation 数 |
| `ocs_subscribers_active` | gauge | 活跃签约用户数 |
| `ocs_ccr_initial_total` | counter | Gy CCR-I 总数 |
| `ocs_ccr_update_total` | counter | Gy CCR-U 总数 |
| `ocs_ccr_terminate_total` | counter | Gy CCR-T 总数 |
| `ocs_fui_returned_total` | counter | Gy FUI 返回总数 |
| `ocs_idempotent_replay_total` | counter | Gy 幂等重放总数 |
| `ocs_gy_lifecycle_safe_total` | counter | lifecycle 扫描 safe session 总数 |
| `ocs_gy_lifecycle_session_only_total` | counter | lifecycle 扫描仅 session 无 reservation 总数 |
| `ocs_gy_lifecycle_blocked_total` | counter | lifecycle 扫描 BLOCKED session 总数 |
| `ocs_gy_lifecycle_candidates` | gauge | lifecycle 可清理候选 session 数 |
| `ocs_gy_lifecycle_pending_confirmation` | gauge | stale 但未达连续确认阈值的 session 数 |
| `ocs_gy_lifecycle_confirmed_candidates` | gauge | 已达连续确认阈值的候选 session 数 |

---

## 8. Endpoint 验证

### 健康检查

```bash
curl -s http://127.0.0.17:9090/ocs-info | jq .
```

### Billing Check

```bash
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq .
```

检查项：balance_invariant, subscriber_balance, active_reservation_session, reservation_sum, usage_idempotency, reservation_idempotency, ims_apn_free

### Tariff Check

```bash
curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq .
```

检查项：plan_exists, rule_id_unique, charging_type_valid, default_internet_rule, default_ims_rule

### Balance Info

```bash
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq .
```

### Session Info

```bash
# 所有 session
curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003" | jq .

# 仅 Ro session
curl -s "http://127.0.0.17:9090/session-info?interface_type=ro" | jq .

# 仅 active session
curl -s "http://127.0.0.17:9090/session-info?state=active" | jq .
```

### Usage Info

```bash
# 所有 usage
curl -s "http://127.0.0.17:9090/usage-info?imsi=417010000000003" | jq .

# 仅 Ro usage
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro" | jq .

# Ro UPDATE usage
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro&cc_request_type=UPDATE" | jq .

# 已扣费 usage
curl -s "http://127.0.0.17:9090/usage-info?charged=true" | jq .
```

---

## 9. MongoDB 常用查询

```bash
# 查看余额
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"417010000000003"}).pretty()'

# 查看 active session
mongosh xcloud --eval 'db.ocs_sessions.find({imsi:"417010000000003", state:"active"}).pretty()'

# 查看 Ro session
mongosh xcloud --eval 'db.ocs_sessions.find({interface_type:"ro"}).sort({created_at:-1}).limit(5).pretty()'

# 查看 Ro usage
mongosh xcloud --eval 'db.ocs_usage_records.find({interface_type:"ro"}).sort({created_at:-1}).limit(10).pretty()'

# 查看 active reservation
mongosh xcloud --eval 'db.ocs_reservations.find({imsi:"417010000000003", state:"active"}).pretty()'

# 查看 tariff plan
mongosh xcloud --eval 'db.ocs_tariff_plans.find({plan_id:"plan_default_10gb"}).pretty()'

# 查看审计事件
mongosh xcloud --eval 'db.ocs_events.find({imsi:"417010000000003"}).sort({created_at:-1}).limit(10).pretty()'
```

---

## 10. 余额恢复命令

测试后恢复余额到初始状态：

```bash
mongosh xcloud --eval '
db.ocs_balances.updateOne(
  {imsi:"417010000000003"},
  {$set:{
    data_total:NumberLong("10737418240"),
    data_used:NumberLong("0"),
    data_reserved:NumberLong("0"),
    data_available:NumberLong("10737418240"),
    voice_total:NumberLong("3600"),
    voice_used:NumberLong("0"),
    voice_reserved:NumberLong("0"),
    voice_available:NumberLong("3600"),
    sms_total:NumberLong("100"),
    sms_used:NumberLong("0"),
    sms_available:NumberLong("100"),
    updated_at:new Date()
  }}
)'

# 清理 stale session/reservation
mongosh xcloud --eval '
db.ocs_sessions.updateMany({imsi:"417010000000003", state:"active"}, {$set:{state:"closed", closed_at:new Date()}});
db.ocs_reservations.updateMany({imsi:"417010000000003", state:"active"}, {$set:{state:"closed", closed_at:new Date()}});
'

# 验证
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

---

## 11. Session Lifecycle Scanner 验证

### 11.1 检查扫描结果

```bash
# 查看 session lifecycle 扫描结果
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .
```

预期输出：

```json
{
  "session_lifecycle": {
    "enabled": true,
    "dry_run": true,
    "startup_scan": true,
    "periodic_scan": false,
    "last_scan_at": "...",
    "sessions_scanned": 0,
    "reservations_scanned": 0,
    "safe_total": 0,
    "session_only_total": 0,
    "blocked_total": 0,
    "candidates": 0
  }
}
```

### 11.2 验证 Lifecycle Metrics

```bash
# 查看 4 个 lifecycle metrics
curl -s http://127.0.0.17:9090/metrics | grep 'ocs_gy_lifecycle_'
```

预期指标：

| 指标 | 类型 | 说明 |
|------|------|------|
| `ocs_gy_lifecycle_safe_total` | counter | 扫描结果为 safe 的 session 总数 |
| `ocs_gy_lifecycle_session_only_total` | counter | 仅有 session 无 reservation 的计数 |
| `ocs_gy_lifecycle_blocked_total` | counter | 被 BLOCKED 的 session 总数 |
| `ocs_gy_lifecycle_candidates` | gauge | 当前可清理的候选 session 数 |
| `ocs_gy_lifecycle_pending_confirmation` | gauge | stale 但未达连续确认阈值的 session 数 |
| `ocs_gy_lifecycle_confirmed_candidates` | gauge | 已达连续确认阈值的候选 session 数 |

### 11.3 验证 Dry-Run 不修改 MongoDB

```bash
# 记录扫描前的 session 数量
mongosh xcloud --eval 'db.ocs_sessions.countDocuments({state:"active"})'

# 重启 OCS（触发 startup_scan）
# ...

# 再次检查 session 数量（应不变）
mongosh xcloud --eval 'db.ocs_sessions.countDocuments({state:"active"})'
```

预期：dry_run=true 时，active session 数量不变，scanner 不写入任何数据。

### 11.4 对比 JS 审计工具

```bash
# 使用 JS 审计工具扫描 stale sessions（只读）
OCS_STALE_AFTER_SECONDS=3600 mongosh xcloud misc/tools/ocs/ocs-audit-stale-sessions.js
```

比较 JS 工具输出与 `/session-lifecycle-info` 的结果，确认一致性。

---

## 12. 手动单 Session 清理测试（ocs-session-cleanup.js）

### 12.1 Plan 模式测试

```bash
# 获取一个 active session_id
mongosh xcloud --eval 'db.ocs_sessions.findOne({state:"active"}, {session_id:1})'

# Plan 模式（只读，不修改数据库）
OCS_SESSION_ID="<session_id>" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期输出：session 状态、balance 快照、reservation 列表、清理步骤预览。Plan 有效期 60 秒。

### 12.2 Apply 模式测试

```bash
# 使用 plan 输出的 session_id 执行清理
OCS_SESSION_ID="<session_id>" OCS_APPLY=1 OCS_CONFIRM_SESSION_ID="<session_id>" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：
- session state: active -> closing -> closed
- reservation state: active -> closed
- balance invariant 保持成立
- ocs_events 写入 `session_lifecycle_close` 事件

### 12.3 幂等测试

```bash
# 对已 closed 的 session 重复执行 apply
OCS_SESSION_ID="<session_id>" OCS_APPLY=1 OCS_CONFIRM_SESSION_ID="<session_id>" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：输出 `ALREADY_CLOSED`，不修改数据库。

### 12.4 BLOCKED session 拒绝测试

```bash
# 查找 BLOCKED session（如果存在）
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.session_lifecycle'

# 尝试清理 BLOCKED session（预期被拒绝）
OCS_SESSION_ID="<blocked_session_id>" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：工具拒绝清理 BLOCKED session，输出 BLOCKED 原因。

### 12.5 allow_manual_cleanup 未启用时测试

```yaml
# 确保 ocs.yaml 中 allow_manual_cleanup: false（默认值）
```

```bash
# 不带 OCS_ALLOW_MANUAL_OVERRIDE=1 执行
OCS_SESSION_ID="<session_id>" OCS_PLAN=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：工具拒绝执行，提示 `allow_manual_cleanup` 未启用。

### 12.6 验证 cleanup stage 记录

清理成功后检查 MongoDB：

```bash
# 查看 session 的 cleanup 字段
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<session_id>"}, {cleanup_token:1, cleanup_stage:1, state:1})'

# 查看审计事件
mongosh xcloud --eval 'db.ocs_events.find({event_type:"session_lifecycle_close"}).sort({created_at:-1}).limit(1).pretty()'
```

预期：
- `cleanup_stage`: EVENT_WRITTEN
- `state`: closed
- ocs_events 有 `session_lifecycle_close` 记录

### 12.7 Plan Binding 测试

Plan 严格只读（零数据库写入），生成无状态 `plan_token`。Apply 必须同时携带 `plan_hash` 和 `plan_token`。

```bash
# Test 1: 正常 Plan + Apply
PLAN_OUT=$(OCS_SESSION_ID="lifecycle-test-xxx" OCS_PLAN=1 OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js 2>&1)
HASH=$(echo "$PLAN_OUT" | grep '^plan_hash:' | awk '{print $2}')
TOKEN=$(echo "$PLAN_OUT" | grep '^plan_token:' | awk '{print $2}')

OCS_SESSION_ID="lifecycle-test-xxx" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-xxx" \
  OCS_CONFIRM_PLAN_HASH="$HASH" \
  OCS_CONFIRM_PLAN_TOKEN="$TOKEN" \
  OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# Test 2: 缺少 Token（预期 MISSING_PLAN_TOKEN）
OCS_SESSION_ID="lifecycle-test-xxx" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-xxx" \
  OCS_CONFIRM_PLAN_HASH="$HASH" \
  OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# Test 3: 错误 Hash（预期 PLAN_HASH_MISMATCH）
OCS_SESSION_ID="lifecycle-test-xxx" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-xxx" \
  OCS_CONFIRM_PLAN_HASH="0000...0000" \
  OCS_CONFIRM_PLAN_TOKEN="$TOKEN" \
  OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# Test 4: Claim 后 APN 变化（预期 RECOVERY_BLOCKED / SESSION_APN_CHANGED）
# 1. Claim session（Apply 成功）
# 2. 修改 session.apn
# 3. 再次 Apply（Resume）
```

预期：
- Test 1: `result: success`, `database_writes > 0`
- Test 2: `reason: MISSING_PLAN_TOKEN`, `database_writes: 0`
- Test 3: `reason: PLAN_HASH_MISMATCH`, `database_writes: 0`
- Test 4: `reason: SESSION_APN_CHANGED`, `database_writes: 0`

### 12.8 Claim 后 Decision 重校验测试

```bash
# Test 5: Claim SESSION_ONLY → 新增 Reservation → Resume（预期 RECOVERY_BLOCKED）
# 1. 创建 SESSION_ONLY 条件（resCount=0, reserved=0）
# 2. Plan + Apply（Claim 成功，SESSION_ONLY 写入 total_writes=2）
# 3. 重置 session 到 state=closing, cleanup_stage=CLAIMED
# 4. 插入新 active Reservation
# 5. 再次 Apply（Resume）
# 预期: RECOVERY_BLOCKED, CLEANUP_DECISION_CHANGED
# frozen_decision=SESSION_ONLY, current_decision=SAFE, database_writes=0

# Test 6: Claim SAFE → Reservation 消失 → Resume（降级 SESSION_ONLY）
# 1. 创建 SAFE 条件（resCount=1, reserved 匹配 balance）
# 2. Plan + Apply（Claim 成功）
# 3. 重置 session 到 CLAIMED
# 4. 删除 Reservation
# 5. Resume
# 预期: 降级为 SESSION_ONLY 继续执行
```

### 12.9 SESSION_CLOSED Event 恢复测试

```bash
# Test 7: SESSION_CLOSED 缺 Event → 写入 Event
# 1. 插入 session: state=closed, cleanup_stage=SESSION_CLOSED, cleanup_token 存在
# 2. 不插入 Event
# 3. Apply（Resume）
# 预期: 写入 Event, cleanup_stage=EVENT_WRITTEN
# database_writes: session_modified=1, event_inserted=1, total_writes=2

# Test 8: SESSION_CLOSED Event 已存在 → 仅更新 stage
# 1. 插入 session: state=closed, cleanup_stage=SESSION_CLOSED
# 2. 预插入 Event
# 3. Apply（Resume）
# 预期: 仅更新 cleanup_stage=EVENT_WRITTEN
# database_writes: session_modified=1, event_inserted=0, total_writes=1

# Test 9: EVENT_WRITTEN 重复恢复
# 1. session: state=closed, cleanup_stage=EVENT_WRITTEN
# 2. Apply
# 预期: ALREADY_CLOSED, database_writes=0
```

### 12.10 写入矩阵验证

三种 Decision 的 `database_writes` 必须精确匹配：

| Decision | session | reservation | balance | event | usage | total |
|----------|:---:|:---:|:---:|:---:|:---:|:---:|
| SESSION_ONLY | 1 | 0 | 0 | 1 | 0 | 2 |
| SAFE | 1 | 1 | 1 | 1 | 0 | 4 |
| ORPHAN | 1 | 1 | 0 | 1 | 0 | 3 |

### 12.11 审计字段对齐验证

JS Manual Cleanup 与 C Lifecycle Worker 的审计字段必须一致：

```bash
# Apply 后验证 Session 审计字段
mongosh xcloud --eval '
var s = db.ocs_sessions.findOne({session_id:"<session_id>"});
printjson({
  cleanup_trigger: s.cleanup_trigger,      // "manual"
  cleanup_stage: s.cleanup_stage,           // "EVENT_WRITTEN"
  last_update_at: s.last_update_at,         // 不得变化
  closed_at: s.closed_at,                   // 晚于 last_update_at
  cleanup_expected_last_update_at: s.cleanup_expected_last_update_at
});
'

# 验证 Event 审计字段
mongosh xcloud --eval '
var e = db.ocs_events.findOne({
  session_id:"<session_id>",
  event_type:"session_lifecycle_close"
});
printjson({
  trigger: e.trigger,                       // 与 Session.cleanup_trigger 一致
  operator_name: e.operator_name,           // "manual-cli"
  last_activity_at: e.last_activity_at,     // 原始 last_update_at
  stale_age_seconds: e.stale_age_seconds,   // > 0
  classification: e.classification          // "stale" / "very_stale"
});
'
```

必须满足：

| 检查项 | 要求 |
|--------|------|
| `Session.cleanup_trigger == Event.trigger` | 一致 |
| `Event.operator_name` | `manual-cli`（工具标识，不替代 trigger） |
| `last_update_at` before/after | 不变 |
| `closed_at` | 存在且晚于 `last_update_at` |
| `Event.last_activity_at` | 等于原 `last_update_at` |
| `Event.stale_age_seconds` | > 0 |
| `Event.classification` | 与 Plan 分类一致 |

Resume 路径同样适用：`cleanup_trigger` 从 Session 冻结字段恢复，不得被改为 `recovery` 或 `manual-cli`。

---

## 13. Periodic Lifecycle Auto-Cleanup 测试

### 13.0 测试配置

使用测试前缀 `lifecycle-test-auto-` 作为 session ID，避免污染正常测试数据。

临时修改 `ocs.yaml` 启用 auto-cleanup：

```yaml
session_lifecycle:
  dry_run: false
  periodic_scan: true
  auto_cleanup_enabled: true
  scan_interval: 30
  max_cleanup_per_scan: 1
  startup_cleanup: false
```

重启 OCS 使配置生效，确认 `/session-lifecycle-info` 显示 `periodic_scan=true`, `auto_cleanup_enabled=true`。

### 13.1 SAFE Auto-Cleanup 测试

创建一个带 active reservation 的测试 session，等待 inactivity_timeout 到期后由 periodic scanner 自动清理。

```bash
# 插入测试 session 和 reservation
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-safe-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
db.ocs_reservations.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  state: "active",
  reserved_bytes: NumberLong("10485760"),
  created_at: new Date(Date.now() - 7200000),
  updated_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# 记录清理前余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {data_reserved, data_available}'

# 等待 scan_interval + inactivity_timeout 到期（约 60 秒）
sleep 65

# 检查 session 状态
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-safe"}}, {state:1, cleanup_stage:1})'

# 检查 reservation 状态
mongosh xcloud --eval 'db.ocs_reservations.findOne({session_id:{$regex:"lifecycle-test-auto-safe"}}, {state:1})'

# 检查 lifecycle 事件
mongosh xcloud --eval 'db.ocs_events.find({session_id:{$regex:"lifecycle-test-auto-safe"}, event_type:"session_lifecycle_close"}).pretty()'

# 检查余额已恢复
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {data_reserved, data_available}'
```

预期：
- session `state=closed`, `cleanup_stage=EVENT_WRITTEN`
- reservation `state=closed`
- `ocs_events` 写入 `session_lifecycle_close` 事件
- `data_reserved` 减少，`data_available` 增加对应数量
- 日志出现 `periodic cleanup safe session_id=lifecycle-test-auto-safe-...`

### 13.2 SESSION_ONLY Auto-Cleanup 测试

创建一个无 reservation 的测试 session，验证 SESSION_ONLY 清理路径。

```bash
# 插入无 reservation 的测试 session
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-sessiononly-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("0"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# 等待下一次扫描
sleep 65

# 验证 session 已关闭
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-sessiononly"}}, {state:1, cleanup_stage:1})'

# 验证无余额变化（SESSION_ONLY 不涉及 reservation）
grep "periodic cleanup session_only" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -3
```

预期：
- session `state=closed`, `cleanup_stage=EVENT_WRITTEN`
- 余额不变（无 reservation 需释放）
- 日志出现 `periodic cleanup session_only session_id=lifecycle-test-auto-sessiononly-...`

### 13.3 BLOCKED Skip 测试

创建一个 invariant 不一致的 session，验证 scanner 跳过并标记为 BLOCKED。

```bash
# 插入一个 data_reserved 异常的 session（与 balance 不匹配）
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-blocked-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# 等待扫描
sleep 65

# 验证 session 仍为 active（未被清理）
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-blocked"}}, {state:1})'

# 检查日志中的 BLOCKED 记录
grep "periodic cleanup blocked\|BLOCKED" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

预期：
- session `state=active`（未被修改）
- 日志出现 BLOCKED 原因（如 reservation sum mismatch）
- `ocs_gy_lifecycle_blocked_total` counter 增加

### 13.4 Fresh Skip 测试

创建一个最近有活动的 session，验证 scanner 不选为候选。

```bash
# 插入最近活动的 session（last_update_at = 当前时间）
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-fresh-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(),
  last_update_at: new Date(),
  created_at: new Date()
});
print("created session: " + sid);
'

# 等待扫描
sleep 65

# 验证 session 仍为 active
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-fresh"}}, {state:1})'

# 验证 candidates 计数不包含此 session
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.session_lifecycle | {candidates, sessions_scanned}'
```

预期：
- session `state=active`（未被修改）
- `candidates` 不包含此 session
- 日志中无此 session 的清理记录

### 13.5 Max Cleanup Per Scan 测试

配置 `max_cleanup_per_scan=1`，创建 2 个 SAFE session，验证每次扫描只清理 1 个。

```bash
# 插入 2 个测试 session
mongosh xcloud --eval '
var sid1 = "lifecycle-test-auto-max1-" + Date.now();
var sid2 = "lifecycle-test-auto-max2-" + Date.now();
db.ocs_sessions.insertMany([{
  session_id: sid1,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
},{
  session_id: sid2,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
}]);
print("created: " + sid1 + ", " + sid2);
'

# 等待第一次扫描
sleep 35

# 检查：应有 1 个 closed，1 个仍 active
mongosh xcloud --eval '
var closed = db.ocs_sessions.countDocuments({session_id:{$regex:"lifecycle-test-auto-max"}, state:"closed"});
var active = db.ocs_sessions.countDocuments({session_id:{$regex:"lifecycle-test-auto-max"}, state:"active"});
print("closed=" + closed + " active=" + active);
'

# 等待第二次扫描
sleep 35

# 验证 2 个都已 closed
mongosh xcloud --eval '
var closed = db.ocs_sessions.countDocuments({session_id:{$regex:"lifecycle-test-auto-max"}, state:"closed"});
print("closed=" + closed);
'
```

预期：
- 第一次扫描后：1 个 closed，1 个 active
- 第二次扫描后：2 个都 closed
- 日志显示每次扫描最多清理 1 个 session

### 13.6 Closing Recovery 测试

手动将 session 设为 closing + stage=CLAIMED，重启 OCS，验证 recovery 完成清理。

```bash
# 插入测试 session
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-recovery-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "closing",
  cleanup_stage: "CLAIMED",
  cleanup_token: "test-token-recovery",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# 重启 OCS（startup_cleanup=false，但 periodic_scan 会处理 closing session）

# 等待 periodic scan
sleep 35

# 验证 session 恢复完成
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-recovery"}}, {state:1, cleanup_stage:1})'
```

预期：
- session `state=closed`, `cleanup_stage=EVENT_WRITTEN`
- 日志出现 recovery 相关记录
- 无异常或崩溃

### 13.7 CCR-T During Cleanup 测试

当 session 正在被 auto-cleanup 处理时，发送 CCR-T，验证返回 2001 且无 double-release。

```bash
# 插入测试 session（模拟长时间清理中）
mongosh xcloud --eval '
var sid = "lifecycle-test-auto-ccrt-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
db.ocs_reservations.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  state: "active",
  reserved_bytes: NumberLong("10485760"),
  created_at: new Date(Date.now() - 7200000),
  updated_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# 触发 UE detach（PGW-C 发送 CCR-T）
# 同时 periodic scanner 也在处理此 session

# 观察日志
tail -f /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | grep -E "CCR-T|CCA-T|lifecycle|cleanup|double"

# 验证结果
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:{$regex:"lifecycle-test-auto-ccrt"}}, {state:1, cleanup_stage:1})'
```

预期：
- CCR-T 返回 result_code=2001
- session `state=closed`
- 无 double-release（balance 只扣减一次）
- 日志无 error 或 panic

### 13.8 清理测试数据

所有测试完成后，清理测试 session 和恢复配置。

```bash
# 清理测试 session
mongosh xcloud --eval '
db.ocs_sessions.deleteMany({session_id:{$regex:"lifecycle-test-auto-"}});
db.ocs_reservations.deleteMany({session_id:{$regex:"lifecycle-test-auto-"}});
db.ocs_events.deleteMany({session_id:{$regex:"lifecycle-test-auto-"}});
'

# 恢复生产配置
```

恢复 `ocs.yaml` 为生产值：

```yaml
session_lifecycle:
  dry_run: true
  periodic_scan: false
  auto_cleanup_enabled: false
```

重启 OCS 并验证配置生效：

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.session_lifecycle | {dry_run, periodic_scan, auto_cleanup_enabled}'
```

预期：`dry_run=true`, `periodic_scan=false`, `auto_cleanup_enabled=false`

---

## 14. APN 执行门禁测试

### 14.1 测试配置

使用测试前缀 `lifecycle-test-apn-gate-` 作为 session ID。

临时修改 `ocs.yaml` 启用 manual cleanup：

```yaml
session_lifecycle:
  allow_manual_cleanup: true
  cleanup_apn_allowlist:
    - internet
```

### 14.2 Internet SESSION_ONLY 测试

创建 internet APN 的 stale session，验证可以正常清理。

```bash
mongosh xcloud --eval '
var sid = "lifecycle-test-apn-gate-internet-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "internet",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "data_volume",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# Plan 测试
mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js \
  --eval "var OCS_SESSION_ID='lifecycle-test-apn-gate-internet-<TIMESTAMP>'; var OCS_PLAN=1; var OCS_TEST_MODE=1;"

# Apply 测试
mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js \
  --eval "var OCS_SESSION_ID='lifecycle-test-apn-gate-internet-<TIMESTAMP>'; var OCS_APPLY=1; var OCS_CONFIRM_SESSION_ID='lifecycle-test-apn-gate-internet-<TIMESTAMP>'; var OCS_TEST_MODE=1;"
```

预期：
- Plan: `decision=SESSION_ONLY`, `cleanup_apn_allowed=true`
- Apply: `result=success`, `database_writes={"session_modified":1,...,"total_writes":2}`
- Event 包含 `session_apn="internet"`, `cleanup_apn_allowed=true`, `cleanup_apn_policy_name="session_only_apn_allowlist"`, `cleanup_apn_policy_version=2`

### 14.3 IMS SESSION_ONLY 阻断测试

创建 ims APN 的 stale session，验证被 APN 门禁阻断。

```bash
mongosh xcloud --eval '
var sid = "lifecycle-test-apn-gate-ims-" + Date.now();
db.ocs_sessions.insertOne({
  session_id: sid,
  imsi: "417010000000003",
  apn: "ims",
  state: "active",
  interface_type: "gy",
  cc_request_number: 0,
  charging_type: "free",
  granted_total: NumberLong("10485760"),
  used_total: NumberLong("0"),
  started_at: new Date(Date.now() - 7200000),
  last_update_at: new Date(Date.now() - 7200000),
  created_at: new Date(Date.now() - 7200000)
});
print("created session: " + sid);
'

# Plan 测试
mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js \
  --eval "var OCS_SESSION_ID='lifecycle-test-apn-gate-ims-<TIMESTAMP>'; var OCS_PLAN=1; var OCS_TEST_MODE=1;"
```

预期：
- Plan: `decision=BLOCKED`, `blocked_reason=APN_NOT_ALLOWED_FOR_SESSION_ONLY`
- `cleanup_apn_allowed=false`
- `cleanup_apn_policy_name="session_only_apn_allowlist"`

### 14.4 相似 APN 阻断测试

测试以下 APN 是否被正确阻断：
- `internet2`
- `myinternet`
- `internet.example`

所有相似 APN 应被 `APN_NOT_ALLOWED_FOR_SESSION_ONLY` 阻断（v2 策略）。

### 14.5 APN 规范化测试

测试 `" Internet "`（带空格）是否被规范化为 `internet` 并允许执行。

### 14.6 Event APN 审计字段验证

检查 lifecycle event 是否包含以下字段：
- `session_apn`
- `cleanup_apn_allowed`
- `cleanup_apn_policy_version`
- `session_updated`
- `reservation_updated`
- `balance_update_performed`
- `usage_created`

### 14.7 测试验证状态

以下测试已实际运行验证：

| 测试 | 验证方式 |
|------|----------|
| Internet SESSION_ONLY Plan/Apply | 测试 session + 真实 Session 351 |
| IMS SESSION_ONLY BLOCKED | 测试 session + C scanner 一致 |
| 缺失 APN BLOCKED | C 代码路径 + JS Plan 路径 |
| 相似 APN BLOCKED（精确匹配） | C is_apn_cleanup_allowed 逻辑 |
| APN 规范化（trim/lowercase） | C normalize_apn 逻辑 |
| 直接 Apply APN 门禁 | JS Apply 路径 APN 检查 |
| 重复 Apply 零写入 | Session 322 + Session 351 |
| C scanner 与 JS Plan 一致 | IMS session 两者均 BLOCKED |

以下测试仅代码路径检查、尚未实际运行：

| 测试 | 说明 |
|------|------|
| Internet SAFE Apply 实际写入计数 | 无 SAFE 候选可测试 |
| Internet ORPHAN Apply 实际写入计数 | 无 ORPHAN 候选可测试 |
| 多 APN allowlist 运行测试 | 当前配置仅允许 internet |
| 各 cleanup stage 的 APN 变化恢复测试 | 需构造特定 stage 场景 |

---

## 15. Orphan Reservation Reconciliation 测试

### 14.1 测试配置

使用测试前缀 `lifecycle-test-orphan-` 作为 session ID，避免污染正常测试数据。

临时修改 `ocs.yaml` 启用 orphan reconciliation：

```yaml
session_lifecycle:
  allow_orphan_reconciliation: true
  allow_manual_cleanup: true
```

重启 OCS 使配置生效。

### 14.2 Plan 测试

创建一个 orphan reservation 场景（active reservation, balance.data_reserved=0），验证 Plan 输出 ORPHAN_RESERVATION_RECONCILE 决策。

```bash
# 插入测试数据：subscriber + balance (data_reserved=0) + session + active reservation
# 执行 Plan
OCS_SESSION_ID="lifecycle-test-orphan-1" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：`decision=ORPHAN_RESERVATION_RECONCILE`, `planned_released_bytes=0`

### 14.3 Apply 测试

```bash
OCS_SESSION_ID="lifecycle-test-orphan-1" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-orphan-1" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：
- session closed
- reservation state=orphaned
- balance 完全不变（data_total/data_used/data_reserved/data_available）
- event 写入一条 `session_lifecycle_orphan_reconcile`
- usage 不新增

### 14.4 重复 Apply 幂等测试

```bash
# 对已处理的 session 重复 apply
OCS_SESSION_ID="lifecycle-test-orphan-1" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-orphan-1" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：`ALREADY_CLOSED`，balance_delta=0，reservation_delta=0，usage_delta=0

### 14.5 合法 FRESH Session 允许测试

同 IMSI 存在 FRESH session，但其 reservation 已反映在 balance 中时，ORPHAN 应被允许。

```bash
# 创建场景：
# - target orphan session (VERY_STALE) + 10MB reservation
# - FRESH session + 10MB reservation
# - balance.data_reserved = 10MB (仅 FRESH session 的)
# 验证 non_target_sum(10MB) == balance_reserved(10MB)
OCS_SESSION_ID="lifecycle-test-orphan-partition-t02;sess1;app_gy" OCS_PLAN=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：`ORPHAN_RESERVATION_RECONCILE`，`Partition Match: true`

### 14.6 多 Reservation 阻断测试

同一 session 有多个 active reservation 时，ORPHAN 应被 BLOCKED。

```bash
OCS_SESSION_ID="lifecycle-test-orphan-multi" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：`BLOCKED`，`reason=DUPLICATE_ACTIVE_RESERVATION`

### 14.7 分区 Mismatch 阻断测试

当非目标 reservation sum 不等于 balance.data_reserved 时，说明存在其他未对账的 reservation，必须 BLOCKED。

```bash
# 创建场景：
# - target orphan=10MB
# - non-target reservation=20MB
# - balance.data_reserved=10MB (不匹配)
OCS_SESSION_ID="lifecycle-test-orphan-partition-t04;sess1;app_gy" OCS_PLAN=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

预期：`BLOCKED`，`reason=SUBSCRIBER_RESERVATION_PARTITION_MISMATCH`

### 14.7.1 第二 Orphan 阻断测试

当存在第二个 orphan reservation 时，non_target_sum 会偏大，导致分区 mismatch。

```bash
# 创建场景：
# - target orphan=10MB, 另一个 orphan=10MB, normal=10MB
# - balance.data_reserved=10MB
# non_target_sum=20MB != balance_reserved=10MB
```

预期：`BLOCKED`，`reason=SUBSCRIBER_RESERVATION_PARTITION_MISMATCH`

### 14.8 故障恢复测试

#### Test A: CLAIMED 后中断

手动设置 session 为 `state=closing, cleanup_stage=CLAIMED`，reservation 仍为 active。重新 Apply 后必须复用原 cleanup_token，reservation active→orphaned 一次，balance 不变，event=1。

#### Test B: ORPHAN_RESERVATION_INVALIDATED 后中断

手动设置 `cleanup_stage=ORPHAN_RESERVATION_INVALIDATED`，reservation 已为 orphaned。重新 Apply 不得再次修改 reservation，只关闭 session 并写 event。

#### Test C: SESSION_CLOSED 后中断

手动设置 `cleanup_stage=SESSION_CLOSED`，session 已 closed。重新 Apply 只补写 event。

### 14.9 并发 Apply 测试

对同一隔离 session 同时运行两个 Apply。必须只有一个 active→closing 成功，另一个返回 ALREADY_CLOSING 或 ABORTED_PRECONDITION_CHANGED。reservation 只更新一次，event 只有一条。

### 14.10 billing-check 验证

Apply 前：billing-check 报告 RESERVATION_MISMATCH（active reservation 与 balance.data_reserved 不匹配）。
Apply 后：billing-check 恢复 true（reservation state=orphaned，不计入 active sum）。

### 14.11 清理测试数据

```bash
# 清理所有 orphan 测试数据
mongosh xcloud --eval '
db.ocs_sessions.deleteMany({session_id:{$regex:"lifecycle-test-orphan-"}});
db.ocs_reservations.deleteMany({session_id:{$regex:"lifecycle-test-orphan-"}});
db.ocs_balances.deleteMany({imsi:{$regex:"lifecycle-test-orphan-"}});
db.ocs_subscribers.deleteMany({imsi:{$regex:"lifecycle-test-orphan-"}});
db.ocs_events.deleteMany({session_id:{$regex:"lifecycle-test-orphan-"}});
db.ocs_usage_records.deleteMany({session_id:{$regex:"lifecycle-test-orphan-"}});
'
```

### 14.12 恢复安全配置

```yaml
session_lifecycle:
  allow_orphan_reconciliation: false
  allow_manual_cleanup: false
```

---

## 15. 抓包命令

```bash
# 抓 Diameter 流量
sudo tcpdump -i any -nn -s0 -w gy_ro_ocs.pcap 'port 3892 or port 3890 or port 3870'

# 只抓 OCS 端口
sudo tcpdump -i any -nn -s0 -w ocs.pcap 'port 3892'
```

用 Wireshark 过滤 `diameter` 查看 CCR/CCA 消息。

---

## 16. Retroactive 审计补录测试

### 16.1 测试配置

使用 `ocs-record-manual-reconciliation-audit.js` 工具，验证 retroactive 审计 event 的幂等性和准确性。

### 16.2 IMSI 001 审计补录测试

```bash
# Plan
OCS_IMSI="417010000000001" OCS_PLAN=1 \
  OCS_RESOURCE="data_volume" \
  OCS_REASON_CODE="DATA_AVAILABLE_INVARIANT_CORRECTION" \
  OCS_REASON="Correct historical data_available exceeding data_total by 10MB" \
  OCS_BEFORE='{"data_available":137449172921}' \
  OCS_AFTER='{"data_available":137438687161}' \
  OCS_SOURCE="mongosh_direct_update" \
  OCS_REFERENCE="manual-reconciliation-audit" \
  OCS_ORIGINAL_OPERATION_TIME_KNOWN="false" \
  OCS_IDEMPOTENCY_KEY="manual-reconciliation-audit:417010000000001" \
  OCS_METADATA_GAP="true" \
  OCS_METADATA_GAP_FIELDS='["version"]' \
  OCS_COMMIT_CONTEXT="cf9e42b9b" \
  mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js

# Apply
OCS_IMSI="417010000000001" OCS_CONFIRM_IMSI="417010000000001" OCS_APPLY=1 \
  ... (同上参数) \
  mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js
```

预期：
- Plan: `BALANCE WILL NOT BE MODIFIED`，输出完整 event schema
- Apply: `event_inserted: 1`, `database_writes: 1`
- Balance 完全不变
- billing-check 仍为 ok=true

### 16.3 IMSI 012 审计补录测试

```bash
# Plan + Apply（参数见 README-OCS.md 示例）
```

预期：
- `reason_code=ORPHAN_RESERVED_BALANCE_CORRECTION`
- `before={data_reserved:10485760, data_available:19327352832}`
- `after={data_reserved:0, data_available:19337838592}`
- `delta={data_reserved:-10485760, data_available:10485760}`

### 16.4 幂等测试

重复执行 Apply，预期：
- `already_recorded: true`
- `event_inserted: 0`
- `database_writes: 0`
- Event count 仍为 1
- Balance 不变

### 16.5 确认 IMSI 不匹配测试

```bash
OCS_IMSI="417010000000001" OCS_CONFIRM_IMSI="417010000000002" OCS_APPLY=1 ...
```

预期：工具拒绝执行，提示 `OCS_CONFIRM_IMSI must exactly match OCS_IMSI`

### 16.6 验证状态

以下测试已实际运行验证：

| 测试 | 结果 |
|------|------|
| IMSI 001 Plan | 正确输出 before/after/delta/metadata_gap |
| IMSI 001 Apply | event_inserted=1, balance 不变 |
| IMSI 012 Plan | 正确输出 before/after/delta/metadata_gap |
| IMSI 012 Apply | event_inserted=1, balance 不变 |
| IMSI 001 幂等重试 | already_recorded=true, database_writes=0 |
| IMSI 012 幂等重试 | already_recorded=true, database_writes=0 |

---

## 17. Lifecycle Configuration Schema v2 测试

### 17.1 Canonical 默认安全配置

使用 canonical observe-only 配置启动 OCS：

```yaml
session_lifecycle:
  enabled: true
  scan:
    startup: true
    interval: 0
  execution:
    dry_run: true
    manual_enabled: false
    automatic_enabled: false
    max_per_scan: 1
  thresholds:
    inactivity: 3600
    very_stale: 86400
    max_lifetime: 86400
    confirmation_scans: 2
  recovery:
    closing_timeout: 300
  policies:
    session_only:
      enabled: true
      automatic: false
      apns: [internet]
    safe:
      enabled: true
      automatic: false
      apns: [internet]
    orphan_reconcile:
      enabled: false
      automatic: false
      apns: [internet]
```

确认：

```bash
# Endpoint
curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep config_schema
# → config_schema: "unified"

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep config_source
# → config_source: "v2"

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep legacy_fields_mapped
# → legacy_fields_mapped: 0

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep scan_enabled
# → scan_enabled: false

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep automatic_cleanup_effective
# → automatic_cleanup_effective: false
```

### 17.2 Legacy 兼容

使用 legacy flat 配置启动 OCS：

```yaml
session_lifecycle:
  enabled: true
  dry_run: true
  startup_scan: true
  periodic_scan: false
  scan_interval: 600
  inactivity_timeout: 3600
  very_stale_timeout: 86400
  max_lifetime: 86400
  consecutive_stale_scans_required: 2
  allow_orphan_reconciliation: false
  cleanup_apn_allowlist:
    - internet
```

确认：

```bash
# 日志
grep 'deprecated' /var/log/xcloud/ocs.log
# → WARNING: deprecated legacy configuration detected (schema_version=1 config_source=v1_legacy) ...

# Endpoint
curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep config_schema
# → config_schema: "unified"

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep config_source
# → config_source: "v1_legacy"

curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool | grep legacy_fields_mapped
# → legacy_fields_mapped: 15
```

### 17.3 混用配置失败

```yaml
session_lifecycle:
  schema_version: 2
  dry_run: true          # ← legacy flat key
  execution:
    dry_run: true
```

预期：OCS 启动失败，日志包含 `mixed session_lifecycle v1 and v2 configuration is not allowed`

### 17.4 Unknown Key 失败

```yaml
execution:
  automatic_enable: true   # ← typo, missing 'd'
```

预期：OCS 启动失败，日志包含 `unknown execution key 'automatic_enable'`

### 17.5 Unsupported Version 失败

```yaml
session_lifecycle:
  schema_version: 3
```

预期：OCS 启动失败，日志包含 `unsupported schema_version: 3`

### 17.6 自动执行多重门禁

分别验证以下条件不满足时数据库零写入：

| 条件 | 配置 | 预期 |
|------|------|------|
| interval=0 | `scan.interval: 0` | periodic_scan=false, 不调度 |
| dry_run=true | `execution.dry_run: true` | 扫描但不写 |
| automatic_enabled=false | `execution.automatic_enabled: false` | 不自动写 |
| policy.enabled=false | `policies.safe.enabled: false` | 该 Decision 不执行 |
| policy.automatic=false | `policies.safe.automatic: false` | 该 Decision 不自动写 |
| APN 不允许 | `policies.safe.apns: []` | 拒绝所有 APN |

### 17.7 Startup Scan 永远只读

即使配置了 `dry_run=false` + `automatic_enabled=true`，startup scan 仍强制 dry_run=true。

```bash
grep 'lifecycle scan started' /var/log/xcloud/ocs.log | head -1
# → dry_run=true
```

### 17.8 JS CLI 兼容

```bash
# v2 marker
mongosh xcloud --eval 'var OCS_SESSION_ID="<session_id>"; var OCS_PLAN=1; load("ocs-session-cleanup.js")'
# → [INFO] Config: enabled=true dry_run=true periodic_scan=false allow_manual_cleanup=false
# → [ERR] Manual cleanup is disabled
```

JS 工具读取 MongoDB effective marker，不理解原始 YAML schema。v1 和 v2 对 JS 工具透明。
| billing-check 持续通过 | 两者 ok=true |

### 17.9 IMSI Scope 三态模式

Automatic cleanup 支持三种 IMSI 范围模式：

| 模式 | 配置 | 行为 |
|------|------|------|
| `deny_all` | `scope.automatic_imsi_mode: deny_all` | 拒绝所有 Automatic Cleanup |
| `allowlist` | `scope.automatic_imsi_mode: allowlist` + `scope.automatic_imsi_allowlist: [...]` | 仅允许列表中的 IMSI |
| `all` | `scope.automatic_imsi_mode: all` | 所有满足其他门禁的用户均可进入 |

**默认值**：`deny_all`（最安全）

**兼容性**：如果配置存在 `automatic_imsi_allowlist` 但没有 `automatic_imsi_mode`：
- 非空列表 → effective mode=allowlist
- 空列表 → effective mode=deny_all
- 输出一次 deprecation warning

**Manual Cleanup 不受 Scope 影响**。

### 17.10 ORPHAN Recovery 状态机

ORPHAN Recovery 包含以下阶段：

```
CLAIMED
  → ORPHAN_RESERVATION_INVALIDATED (reservation 标记为 orphaned)
  → SESSION_CLOSED
  → EVENT_WRITTEN
```

每个阶段都有前置/后置条件检查，失败则进入 `RECOVERY_BLOCKED`。

**ORPHAN Claim 后 Decision 变化**：如果在 CLAIMED 阶段，non-target reservation sum 不再等于 `balance.data_reserved`，说明 ORPHAN 条件已改变，recovery 必须阻断：

```
RECOVERY_BLOCKED
reason=CLEANUP_DECISION_CHANGED
frozen_decision=ORPHAN_RESERVATION_RECONCILE
```

数据库零写入：Reservation 未被修改，Balance 未被修改，Event=0。

### 17.11 closed Session Event 补写

进程重启后，`state=closed` + `cleanup_stage=SESSION_CLOSED` 的 session 会被自动补写 lifecycle Event。

### 17.12 配置错误正常退出

进程重启后，`state=closed` + `cleanup_stage=SESSION_CLOSED` 的 session 会被自动补写 lifecycle Event。

### 17.12 配置错误正常退出

配置验证失败时，OCS 进程以非零退出码退出，不产生 core dump，不打印 Assertion failed。

```bash
# 测试：deny_all + 非空列表
./bin/ocsd -c /tmp/test.yaml 2>&1 | grep "FATAL"
# → FATAL: xCloud initialization failed. Aborted
```

以下配置组合必须 FATAL 退出：

| 配置 | 错误原因 |
|------|----------|
| `all` + 非空 allowlist | all mode cannot have non-empty automatic_imsi_allowlist |
| `allowlist` + 空列表 | allowlist mode requires at least one IMSI |
| `deny_all` + 非空列表 | deny_all mode cannot have non-empty automatic_imsi_allowlist |
| `orphan_reconcile.automatic=true` | orphan automatic=true is not supported |
| `inactivity < 600` | inactivity_timeout must be >= 600 seconds |

### 17.13 all 模式仍受完整 Automatic 门禁

`automatic_imsi_mode: all` 仅表示 IMSI 范围不限制，但仍受以下门禁：

- Decision policy (`session_only/safe/orphan_reconcile.enabled` + `automatic`)
- APN policy (`policies.*.apns`)
- `max_per_scan` 每轮限制
- `dry_run` 模式
- `automatic_enabled` 总开关
- confirmation 机制

### 17.14 max_per_scan 每轮限制

`max_per_scan` 是每次 Periodic invocation 的 Claim/Write 硬上限，不是 Confirmation 候选数量限制。

语义：
- 全局单轮限制，覆盖所有 IMSI、APN、Decision
- 已确认但预算不足的候选进入 `DEFERRED_MAX_PER_SCAN`
- Deferred 候选下一轮重新验证 Fingerprint，未变化则保持 confirmed
- Dry-run 模式不受限制，仍观察和报告所有候选

```
Round 1: 6 confirmed, attempted=1, processed=1, deferred=5
Round 2: 5 confirmed, attempted=1, processed=1, deferred=4
Round 3: 4 confirmed, attempted=1, processed=1, deferred=3
Round 4: 3 confirmed, attempted=1, processed=1, deferred=2
Round 5: 2 confirmed, attempted=1, processed=1, deferred=1
Round 6: 1 confirmed, attempted=1, processed=1, deferred=0
```

扫描汇总日志包含：`attempted/claimed/processed/failed/deferred/max_per_scan`

### 17.14.1 Billing 灰度前置条件

任何生产 Automatic 灰度开始前必须满足：

```
billing-check ok=true
errors=0
data_reserved == active_reservation_sum（仅计算 state:"active" 的 Reservation）
data_invariant=true
```

任一目标 IMSI 不满足 → 停止灰度，不得依靠 Cleanup 过程自然恢复。

### 17.15 active + SESSION_CLOSED 非法状态组合

`state=active` + `cleanup_stage=SESSION_CLOSED` 是非法状态组合，表示数据库状态不一致。

诊断行为：
- 被 scanner 发现时 → `BLOCKED`，原因 `SESSION_STATE_STAGE_MISMATCH`
- 不关闭 Session
- 不写 Event
- 不修改 Reservation
- 不修改 Balance

### 17.16 Confirmation Domain 隔离

Confirmation 使用两个独立 Domain：

```text
OBSERVE:  Periodic Dry-run 累积
EXECUTE:  Periodic Write 累积
```

规则：

1. **Startup Scan 不推进 Confirmation**：Startup 使用 `domain=NONE`，不创建/更新 Confirmation Entry，不累积计数。
2. **OBSERVE 和 EXECUTE 独立计数**：Dry-run 累积的 OBSERVE Counter 不能授权 EXECUTE 操作。
3. **Decision-specific SHA-256 Fingerprint**：不同 Decision 使用不同字段集合计算 SHA-256。SESSION_ONLY 不绑定无关 Balance/Internet Reservation；SAFE 绑定实际写入前置状态；ORPHAN 绑定 Reservation partition。任何字段变化 → counter 重置为1。
4. **非候选状态清除 Entry**：FRESH、SUSPECT、BLOCKED、APN_NOT_ALLOWED、AUTOMATIC_IMSI_NOT_ALLOWED 等 → 清除该 Session 所有 Domain 的 Entry。
5. **OCS 重启后 Counter 清零**：Entry 存储在进程内存中，不持久化到 MongoDB。
6. **`confirmation_scans=N`**：连续 N 次状态一致的 Periodic Execute 扫描后才执行 Cleanup。

日志标识：

```text
CONFIRMATION_RESET      — fingerprint 变化，counter 重置
CONFIRMATION_CLEARED    — 非候选状态，Entry 删除
DRY_RUN_CONFIRMED       — OBSERVE domain 达到阈值（不执行）
```

### 17.17 Decision-specific SHA-256 Fingerprint 字段

Fingerprint 使用 SHA-256 计算，日志打印前16位十六进制。不同 Decision 使用不同字段集合：

**Common fields (all decisions)**：
```text
Session:  session_id, imsi, normalized_apn, state, last_activity_at
Class:    classification, close_reason, raw decision, confirmation domain
Config:   inactivity_timeout, very_stale_timeout, max_lifetime, confirmation_scans
Policy:   decision policy enabled, decision policy automatic
APN:      cleanup_apn_policy_name, cleanup_apn_policy_version
```

**SESSION_ONLY specific**：
```text
target active Reservation count (normally 0)
```

不绑定：balance、subscriber-level reservation、non-target reservation。

**SAFE specific** (all common + SESSION_ONLY fields plus):
```text
target Reservation details (ID, granted, used, reserved bytes)
target active reserved sum
subscriber active reserved sum
balance.data_reserved, balance.data_available
balance_invariant_ok, reservation_sum_matches_balance
```

**ORPHAN specific** (all SAFE fields plus):
```text
non-target active Reservation count and reserved sum
reservation_partition_matches
```

任何字段变化 → SHA-256 Fingerprint 变化 → Counter 重置为1。
日志格式：`old_fp=0123456789abcdef new_fp=fedcba9876543210`（前16位十六进制）。

---

## 18. POLICY_DISABLED / POLICY_AUTOMATIC_DISABLED 语义

### 18.1 POLICY_DISABLED

当 `session_only.enabled=false`（或 `safe.enabled=false`、`orphan_reconcile.enabled=false`）时，
对应的 Cleanup Decision 会被降级为 `BLOCKED`，`blocked_reason=POLICY_DISABLED`。

**日志示例：**
```text
[ocs] lifecycle plan: session=xxx decision=BLOCKED reason=POLICY_DISABLED
```

**Confirmation 语义：**
- POLICY_DISABLED 会清除该 Session 的所有 Confirmation Entry（OBSERVE + EXECUTE）。
- 重新启用 Policy 后，Confirmation 从 1 开始重新计数。

### 18.2 POLICY_AUTOMATIC_DISABLED

当 `session_only.enabled=true` 但 `session_only.automatic=false` 时，
EXECUTE domain 的 Cleanup Decision 会被降级为 `BLOCKED`，`blocked_reason=POLICY_AUTOMATIC_DISABLED`。

**日志示例：**
```text
[ocs] lifecycle plan: session=xxx decision=BLOCKED reason=POLICY_AUTOMATIC_DISABLED
```

**OBSERVE domain 不受影响：**
- OBSERVE domain（dry-run）不需要 `automatic=true`，可以继续跟踪 Confirmation。
- 只有 EXECUTE domain 会检查 `automatic` 标志。

**Confirmation 语义：**
- POLICY_AUTOMATIC_DISABLED 会清除 EXECUTE Entry。
- OBSERVE Entry 可以保留。
- 重新开启 `automatic=true` 后，EXECUTE Confirmation 从 1 开始重新计数。

### 18.3 APN/Scope 拒绝清除 EXECUTE Confirmation

当 Session APN 不在 Allowlist 中（`APN_NOT_ALLOWED_FOR_SESSION_ONLY`）或
IMSI 不在 Scope Allowlist 中（`AUTOMATIC_IMSI_NOT_ALLOWED`）时，
对应的 EXECUTE Confirmation Entry 会被清除。

恢复允许后，Confirmation 从 1 开始重新计数。

### 18.4 Confirmation 重启后清零

OCS 重启后，内存中的 Confirmation 计数器全部清零。
Startup scan（domain=NONE）不跟踪 Confirmation。
第一次 Periodic scan 从 consecutive=1 开始。

---

## 19. Activation Budget 测试

### 19.1 Test A：activation=1（真实运行验证）

配置：`max_per_scan=1`, `activation_budget.mode=limited`, `max_cleanup_attempts=1`

准备3个 confirmed SESSION_ONLY/SAFE 候选，启动 periodic scan。

**真实结果**：

```text
Round1: attempted=1 processed=1 deferred=2 activation_attempted=1 remaining=0 budget_exhausted=true
Round2: attempted=0 processed=0 reason=DEFERRED_ACTIVATION_BUDGET_EXHAUSTED
Round3: attempted=0 processed=0 reason=DEFERRED_ACTIVATION_BUDGET_EXHAUSTED
```

最终：Event count=1，仅1个 session 被清理。

### 19.2 Test B：activation=3（真实运行验证）

配置：`max_per_scan=1`, `activation_budget.mode=limited`, `max_cleanup_attempts=3`

准备3个 confirmed 候选。

**真实结果**：

```text
Round1: attempted=1 processed=1 deferred=2 activation_attempted=1 remaining=2
Round2: attempted=1 processed=1 deferred=1 activation_attempted=2 remaining=1
Round3: attempted=1 processed=1 deferred=0 activation_attempted=3 remaining=0 budget_exhausted=true
```

最终：Event count=3，所有3个 session 被清理。

### 19.3 Config Validation（真实运行验证）

| 配置 | 结果 |
|------|------|
| `mode=invalid` | FATAL，无 assert，无 core |
| `max_cleanup_attempts=0` | FATAL |
| `max_cleanup_attempts=-1` | FATAL |
| `mode=unlimited`（无 max_cleanup_attempts） | 合法启动 |
| `mode=limited`（缺 max_cleanup_attempts） | 使用默认值1，合法启动 |

### 19.4 OCS Restart 语义

Activation Budget 是进程生命周期级安全预算，不是跨进程持久化预算。

```text
max_cleanup_attempts=1 的实际含义：
每次新的 Automatic EXECUTE Activation 最多尝试一次 Cleanup。
OCS restart → 新 Activation → 新 Budget。
```

以下事件产生新 Activation：
- OCS 进程重启
- Automatic 重新开启（automatic_enabled 从 false 变为 true）
- 配置变化（activation-relevant config hash 变化）
- Scope/Policy 变化

新 Activation 的效果：
- activation_attempted=0
- EXECUTE confirmation 全部清除
- 新的 activation_id

### 19.5 Metrics 验证

```bash
curl -s http://127.0.0.17:9090/metrics | grep 'ocs_gy_lifecycle_activation'
```

预期4个 Metrics：

```text
ocs_gy_lifecycle_activation_attempted_total
ocs_gy_lifecycle_activation_processed_total
ocs_gy_lifecycle_activation_failed_total
ocs_gy_lifecycle_activation_budget_exhausted_total
```

### 19.6 Endpoint 验证

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.session_lifecycle.activation'
```

Budget 耗尽后预期：

```json
{
  "activation_remaining": 0,
  "activation_budget_exhausted": true
}
```

---

## 20. Deterministic Candidate Ordering Tests

### 20.1 Test S1 — Mixed Classifications

建立5个 Session，不同 classification 和 last_activity：

| Session | Classification | last_activity |
|---------|---------------|---------------|
| A | STALE | 50000s ago |
| B | VERY_STALE | 100000s ago |
| C | VERY_STALE | 90000s ago |
| D | STALE | 5000s ago |
| E | VERY_STALE | 90000s ago |

预期排序：B, C, E, A, D

验证方式：检查 `lifecycle candidate` 日志顺序。

### 20.2 Test S2 — Tie-Breaker

建立3个 Session，classification 和 last_activity 完全相同，Session-Id 不同：

- `lifecycle-tie-003`
- `lifecycle-tie-001`
- `lifecycle-tie-002`

预期排序：001, 002, 003（Session-Id ASC）

### 20.3 Test S3 — Reverse Insertion

以 C, B, A 顺序插入 MongoDB，但业务排序要求 A, B, C（按 last_activity）。

验证排序不依赖 ObjectId / insertion order。

### 20.4 Test S4 — Allowlist Order Independence

allowlist = [B, A]，但 A 的 sort priority 更高时必须先处理 A。

### 20.5 Budget + Sort Combination

建立5个 candidate，`max_per_scan=1`，`activation_max=2`。

预期：
- Cleanup #1 = sorted candidate #1
- Cleanup #2 = sorted candidate #2
- candidate #3+ blocked

---

## 21. Recovery Fault Injection Tests

以下测试仅在隔离环境执行，不操作生产数据。

### 21.1 R1 — CLAIMED Crash

Crash 点：`CLAIMED`

Recovery 后最终达到 `EVENT_WRITTEN`，且：
- Reservation release exactly once
- Balance update exactly once
- Session close exactly once
- Event write exactly once

### 21.2 R2 — RESERVATION_CLOSED Crash

Crash 点：`RESERVATION_CLOSED`

Recovery 继续 BALANCE_UPDATED → SESSION_CLOSED → EVENT_WRITTEN。
Reservation 不得二次 release。

### 21.3 R3 — BALANCE_UPDATED Crash

Crash 点：`BALANCE_UPDATED`

Recovery 不得再次修改 Balance。最终 Session closed once, Event once。

### 21.4 R4 — SESSION_CLOSED Crash

Crash 点：`SESSION_CLOSED`

Recovery 仅完成 Event 步骤。不得再次 release Reservation 或 update Balance。

### 21.5 R5 — EVENT_WRITTEN Repeated Recovery

已到 `EVENT_WRITTEN`，连续运行 recovery ×5 + periodic scan ×5。

Event 数量始终为1，业务写入不增加。

### 21.6 SESSION_ONLY Recovery

SESSION_ONLY fixture 的 Recovery 回归：
- Reservation 修改 = 0
- Balance 修改 = 0
- Usage 修改 = 0
- Session close exactly once
- Event exactly once

---

## 22. Reconciliation Engine 测试

### 22.1 Per-Subscriber Reconciliation

```bash
curl -s "http://127.0.0.17:9090/reconciliation?imsi=417010000000003" | jq .
```

验证：
- `status` 字段存在（OK/WARNING/ERROR/CRITICAL）
- `summary` 包含所有计数字段
- `anomalies` 数组包含详细异常信息
- 每个 anomaly 有 `anomaly_id`（SHA-256 hex）
- 每个 anomaly 有 `type`、`severity`、`explanation`

### 22.2 Global Summary

```bash
curl -s "http://127.0.0.17:9090/reconciliation" | jq .
```

验证：
- `checked_subscribers` = 生产 subscriber 数量
- `ok_subscribers + warning_subscribers + error_subscribers + critical_subscribers` = `checked_subscribers`
- `duration_ms` > 0

### 22.3 Stable Anomaly ID

对同一 IMSI 执行10次 reconciliation：
```bash
for i in $(seq 110); do
  curl -s "http://127.0.0.17:9090/reconciliation?imsi=417010000000003" | jq -r '.reconciliation.anomalies[0].anomaly_id'
done | sort -u
```

验证：所有 anomaly_id 完全一致。

### 22.4 Read-Only Verification

对生产 IMSI 执行 reconciliation 前后对比 MongoDB：
```bash
# Before
mongosh xcloud --eval '
  db.ocs_balances.findOne({imsi:"417010000000003"}).version
  db.ocs_sessions.countDocuments({imsi:"417010000000003"})
  db.ocs_reservations.countDocuments({imsi:"417010000000003"})
  db.ocs_usage_records.countDocuments({imsi:"417010000000003"})
  db.ocs_events.countDocuments({imsi:"417010000000003"})
'

# Run reconciliation
curl -s "http://127.0.0.17:9090/reconciliation?imsi=417010000000003" > /dev/null

# After — must be identical
mongosh xcloud --eval '
  db.ocs_balances.findOne({imsi:"417010000000003"}).version
  db.ocs_sessions.countDocuments({imsi:"417010000000003"})
  db.ocs_reservations.countDocuments({imsi:"417010000000003"})
  db.ocs_usage_records.countDocuments({imsi:"417010000000003"})
  db.ocs_events.countDocuments({imsi:"417010000000003"})
'
```

### 22.5 Billing-Check Parity

Balance invariant 和 reservation sum 检查必须与 `/billing-check` 一致：
```bash
curl -s "http://127.0.0.17:9090/billing-check" | jq '.billing_check.ok'
curl -s "http://127.0.0.17:9090/reconciliation" | jq '.reconciliation.critical_subscribers'
```

如果 `billing_check.ok=true`，则 `critical_subscribers` 应为0。

### 22.6 Metrics

```bash
curl -s "http://127.0.0.17:9090/metrics" | grep ocs_reconciliation
```

验证新增 metrics：
- `ocs_reconciliation_runs_total`
- `ocs_reconciliation_subscribers_checked_total`
- `ocs_reconciliation_anomalies_total`
- `ocs_reconciliation_warning_total`
- `ocs_reconciliation_error_total`
- `ocs_reconciliation_critical_total`

### 22.7 测试数据隔离

所有 Reconciliation fixture 测试通过 `misc/tools/ocs/run-recon-isolated.sh` 运行：脚本启动一次性 `mongod`（随机 loopback 端口、临时 dbPath、经 `getCmdLineOpts` 校验）与私有 `ocsd`（独立 metrics 端口与 Diameter 端口），导出 `OCS_TEST_MONGODB_URI`、`OCS_TEST_OCS_HTTP`、`OCS_TEST_ISOLATION_CONFIRMED` 后再执行测试。测试只写这个一次性库，不再对生产库 `xcloud` 造数或清理。

所有 Reconciliation / Repair HTTP 接口均不接受数据库选择参数：`?test_db=` 会被忽略，数据库由 `ocs.yaml` 固定。synthetic 评审已迁移到 `ocs-recon-harness review-closure`，不再有 HTTP 入口。

**运行测试：**
```bash
bash misc/tools/ocs/test-reconciliation.sh
```

**清理：** 脚本 trap EXIT，用 `deleteMany` 删除测试前缀数据（`ocs_subscribers/balances/sessions/reservations/usage_records/events/reconciliation_anomalies`）。

**Anomaly ID 稳定性：** 身份字段（type, imsi, session_id, reservation_id, extra_key）决定 ID；非身份字段（severity, expected, actual, explanation）变化不影响 ID。

**排序：** severity DESC → type ASC → session_id ASC → reservation_id ASC → anomaly_id ASC。排序在截断前执行，确保300+异常时返回一致的top256。

---

## 23. SMS Safety Tests

**脚本：** `misc/tools/ocs/test-sms-event-safety.sh`
**Database:** 生产库 `xcloud`（IMSI 前缀 `99999000000500*`，退出时 `deleteMany` 清理）
**SMS Balance:** 每个 test case 自动创建 `sms_total=100, sms_used=0, sms_available=100`

验证 SMS Event-Report-Request/Answer (EVT) 路径的安全性：

| Test | Case | 验证 |
|------|------|------|
| S1 | 正常 SMS Event | sms_used 从 0→1, sms_available 从 100→99 |
| S2 | SMS Event 幂等性 | 重复 Event 不产生双扣费 |
| S3 | SMS 余额耗尽 | sms_available=0 时拒绝 SMS |
| S4 | SMS + Data 并发 | data 和 SMS 计数器独立，互不干扰 |
| S5 | SMS 余额边界 | sms_available=1 时允许最后一条 SMS |

```bash
bash misc/tools/ocs/test-sms-event-safety.sh
```

**并发安全性说明：**
- 旧 runtime 中 concurrent same EVENT 曾可产生 double debit
- Current: exactly-once within supported same-process model
- SMS 余额在 settle 时扣减（reserve 时仅预留）

---

## 24. SMS Reconciliation Tests

**脚本：** `misc/tools/ocs/test-reconciliation-sms.sh`
**Database:** 生产库 `xcloud`（IMSI 前缀 `99999000000800*`，session_id 前缀 `test-sms-re-*`）
**隔离:** 专用测试 IMSI/session 前缀 + `deleteMany` 清理（无独立测试库、无环境变量覆盖）

验证 SMS 对账规则 SR1 和 SR2：

| Test | Case | Rule | 验证 |
|------|------|------|------|
| 1 | SR1 Positive | SR1 | sms_used > SUM(used_events) 时产生 `RO_SMS_BALANCE_USAGE_MISMATCH` |
| 2 | SR1 Inverse | SR1 | sms_used < SUM(used_events) 时同样产生异常 |
| 3 | SR1 Healthy | SR1 | sms_used = SUM(used_events) 时无 SR1 异常 |
| 4 | SR2 Violated | SR2 | sms_used + sms_available ≠ sms_total 时产生 `RO_SMS_BALANCE_INVARIANT_VIOLATION` |
| 5 | SR2 Healthy | SR2 | 等式成立时无 SR2 异常 |
| 6 | SR2 Negative | SR2 | sms_total=0 且 sms_used=0 时不产生异常 |
| 7 | Crash Residue | SR2 | 残留 reservation 不影响 SR2 判断（reservation 不参与 SMS 等式） |
| 8 | Compensation Failure | SR1 | sms_used > SUM(used_events) 表示补偿失败 |
| 9 | Opposite Direction | SR1 | sms_used < SUM(used_events) 表示 Event 多于 Balance |
| 10 | Duplicate Usage | SR1 | 重复 usage_record 不影响 SR1（SUM 会放大） |
| 11 | Multi-Event | SR1 | 多条 Event 累加后与 sms_used 比较 |
| 12 | Production Scan | — | 对生产 IMSI 执行 SMS 对账不影响业务数据 |
| 13 | Stable Anomaly-ID | — | 同一异常多次扫描产生相同 anomaly_id |
| 14 | History Lifecycle | — | NEW→OPEN→PERSISTING→RESOLVED 状态流转 |

```bash
bash misc/tools/ocs/test-reconciliation-sms.sh
```

**关键实现：**
- SMS balance 使用独立字段 (`sms_total`, `sms_used`, `sms_available`)
- `COMMITTED_SMS_USAGE = SUM(ocs_usage_records)` WHERE `charging_type='sms_event' AND cc_request_type='EVENT'`
- SMS reservation 使用 `ocs_reservations` WHERE `charging_type='sms_events'`
- SMS 余额在 settle 时扣减（reserve 时仅预留）

---

## 25. Ro Voice Reconciliation Tests

**脚本：** `misc/tools/ocs/test-reconciliation-ro-voice.sh`
**Database:** 生产库 `xcloud`（IMSI 前缀 `99999000000700*`，session_id 前缀 `test-re-*`）
**隔离:** 专用测试 IMSI/session 前缀 + `deleteMany` 清理（无独立测试库、无环境变量覆盖）

验证 Ro Voice 对账规则 RV1-RV5, RV7-RV9：

| Test | Case | Rule | 验证 |
|------|------|------|------|
| 1 | RV1 Healthy | RV1 | SUM(active_voice_reservations) = balance.voice_reserved |
| 2 | RV1 Violated | RV1 | 不等时产生 `RO_VOICE_RESERVATION_BALANCE_MISMATCH` |
| 3 | RV2 Healthy | RV2 | voice_used = SUM(voice_events) |
| 4 | RV2 Violated | RV2 | 不等时产生 `RO_VOICE_BALANCE_USAGE_MISMATCH` |
| 5 | RV3 Healthy | RV3 | active voice sessions = active voice reservations |
| 6 | RV3 Violated | RV3 | 不等时产生 `RO_VOICE_SESSION_RESERVATION_MISMATCH` |
| 7 | RV4 | RV4 | 存在 active reservation 但无 active session → `RO_VOICE_RESERVATION_WITHOUT_SESSION` |
| 8 | RV5 | RV5 | 存在 active session 但无 active reservation → `RO_VOICE_SESSION_WITHOUT_RESERVATION` |
| 9 | RV7 | RV7 | TERM usage 但 session 仍 active → `RO_VOICE_TERM_USAGE_ACTIVE_SESSION` |
| 10 | RV8 | RV8 | closed session 缺少 TERM usage → `RO_VOICE_CLOSED_SESSION_NO_TERM` |
| 11 | RV9 | RV9 | voice_used + voice_available ≠ voice_total → `RO_VOICE_BALANCE_INVARIANT_VIOLATION` |
| 12 | Multi-Session | RV3 | 多个 voice session 时 RV3 检查 count 匹配 |
| 13 | Production Scan | — | 对生产 IMSI 执行 Ro Voice 对账不影响业务数据 |
| 14 | Stable Anomaly-ID | — | 同一异常多次扫描产生相同 anomaly_id |
| 15 | History Lifecycle | — | NEW→OPEN→PERSISTING→RESOLVED 状态流转 |

```bash
bash misc/tools/ocs/test-reconciliation-ro-voice.sh
```

**关键实现：**
- Voice balance 使用独立字段 (`voice_total`, `voice_used`, `voice_available`, `voice_reserved`)
- `COMMITTED_VOICE_USAGE = SUM(ocs_usage_records)` WHERE `charging_type='voice_time' AND cc_request_type='TERMINATION'`
- Voice reservation 使用 `ocs_reservations` WHERE `interface_type='ro' AND charging_type='voice_time'`
- Voice session 使用 `ocs_sessions` WHERE `charging_type='voice_time'`
- Gy data reservations (`interface_type=null, charging_type=data_volume`) 不计入 Ro Voice 对账

---

## 26. Test Classification Policy

测试套件按以下分类：

| 分类 | 说明 |
|------|------|
| CURRENT_REGRESSION | 当前有效的回归测试，必须全部通过 |
| PRE_FIX_REPRODUCER | 修复前的问题复现脚本（历史参考） |
| PRE_FIX_SIMULATION | 修复前的模拟场景（历史参考） |
| ANALYSIS_TOOL | 分析工具，非回归测试 |
| MIXED | 混合套件，包含 CURRENT 和 PRE_FIX 测试 |

**MIXED 套件示例：**

- `test-ro-capacity-concurrency.sh`: C2/C4/C5/C6=CURRENT, C1/C3=PRE_FIX
- `test-ro-multi-session.sh`: M4-M9=CURRENT, M1-M3=PRE_FIX

不要把整个 MIXED suite 当成 PRE_FIX 排除。

---

## 27. Frozen Regression Baseline

**Current Baseline:**

| 指标 | 值 |
|------|-----|
| Unique CURRENT regression suites | 29 |
| CURRENT assertions | 376 |
| PASS | 376 |
| FAIL | 0 |
| TIMEOUT | 0 |
| NONZERO EXIT | 0 |
| PRE_FIX suites | 3 (no assertions) |
| MIXED suites (PRE_FIX + CURRENT) | 3 |

**注：** 逐 suite 实测：29 CURRENT suites 含 376 CURRENT 断言。3 PRE_FIX suites（test-cross-path-concurrency.sh, test-ro-fault-matrix-r.sh, test-ccri-race-reproducer.sh）无断言。3 MIXED suites 的 PRE_FIX cases 已排除。

历史计数 373 包含了 MIXED suites 中的 PRE_FIX assertions。修正后仅计 CURRENT/POST_FIX_REGRESSION assertions。scan-overlap 更新：5→7 断言（新增 C_ACCEPTED + endpoint check）。

逐 suite 断言分布（CURRENT only）：

| Suite | CURRENT | PRE_FIX | Notes |
|-------|---------|---------|-------|
| test-reconciliation.sh | 28 | 0 | |
| test-reconciliation-history.sh | 14 | 0 | |
| test-reconciliation-global.sh | 15 | 0 | |
| test-reconciliation-deferred.sh | 9 | 0 | |
| test-reconciliation-pagination.sh | 17 | 0 | P2 overlap: code-verified (MHD single-threaded) |
| test-reconciliation-stabilization.sh | 11 | 0 | |
| test-reconciliation-gy-ccri.sh | 14 | 0 | |
| test-reconciliation-gy-ccru.sh | 8 | 0 | |
| test-reconciliation-gy-ccrt.sh | 7 | 0 | |
| test-reconciliation-gy-session-lock.sh | 22 | 0 | |
| test-reconciliation-gy-recovery.sh | 33 | 0 | |
| test-reconciliation-gy-concurrency.sh | 20 | 0 | |
| test-reconciliation-gy-race.sh | 17 | 0 | |
| test-reconciliation-gy-timeline.sh | 13 | 0 | |
| test-reconciliation-ro-voice.sh | 14 | 0 | |
| test-reconciliation-sms.sh | 16 | 0 | |
| test-ccri-c1-c2.sh | 8 | 0 | |
| test-ccri-crash-durability.sh | 16 | 0 | |
| test-ccri-r2-barrier.sh | 7 | 0 | |
| test-ccri-session-lock.sh | 7 | 0 | |
| test-ccrt-failure-safe.sh | 9 | 0 | |
| test-ccru-failure-safe.sh | 11 | 0 | |
| test-ro-ccri-safety.sh | 10 | 0 | |
| test-ro-ccrt-settlement.sh | 6 | 0 | |
| test-ro-ccrt-settlement-v2.sh | 6 | 0 | |
| test-ro-multi-session.sh | 6 | 1 | M1 = PRE_FIX |
| test-ro-capacity-concurrency.sh | 4 | 1 | C1 = PRE_FIX |
| test-sms-event-safety.sh | 21 | 2 | T3 = PRE_FIX |
| test-scan-overlap.sh | 7 | 0 | deterministic scan overlap (A/B/C workers + endpoint) |
| **Total** | **376** | **5** | |

---

## 28. Protocol-5 after-archive UPDATE recovery tests (2026-12-23)

The segmented regression for the `after-archive:update` boundary lives in the
`renewal-ownership` suite in addition to the original 17-point crash matrix.

| Script | Layer | Coverage |
|---|---|---|
| `test-daemon-crash-recovery.sh` | real isolated daemon + peer | 17-point matrix entry `after-archive:update`; original combined retransmission |
| `test-gy-after-archive-recovery.sh` | real isolated daemon + peer | no-fault control and 3 cold-restart runs; separate CCR-U replay then CCR-T; PID/start-time change; U replay twice; T idempotence |
| `test-gy-renew-replay-guard.sh` | DB layer via `ocs-recon-harness` | exact source/target/outcome/receipt proof; mismatch/staged-incomplete evidence keeps token; token isolation across service/session |
| `test-gy-renew-replay-overlap.sh` | real daemon + peer + production admission API | another legal operation's token blocks CCR-T until that operation completes naturally; neighbour untouched |
| `test-gy-replay-failure-seams.sh` | real daemon + isolated-only fault seams | failure before release, uncertainty after release, second cleanup-boundary exit; retry recovers without false complete |

Expected update-shape snapshots (10000 total, quota 1000):

- baseline crash point: balance `400/1000/8600`, 2 reservations, 2 allocations, 2 outcomes
  (1 complete + 1 pending), source settled, target active, admission token present.
- after exact U replay: `400/1000/8600`, 2 reservations (1 settled + 1 active), 2 committed
  allocations, 2 complete outcomes, 1 Usage, admission count 0, source archived/fence retired.
- after CCR-T(0): `400/0/9600`, 2 settled reservations, 2 committed allocations, 3 complete
  outcomes, 2 Usage rows, session closed, no active reservation/admission, target archived.

Commands (isolated artifacts only; `./compile-isolated.sh` first):

```bash
misc/tools/ocs/test-gy-after-archive-recovery.sh
misc/tools/ocs/test-gy-renew-replay-guard.sh
misc/tools/ocs/test-gy-renew-replay-overlap.sh
misc/tools/ocs/test-gy-replay-failure-seams.sh
OCS_CRASH_POINTS=after-archive:update misc/tools/ocs/test-daemon-crash-matrix.sh
misc/tools/ocs/test-daemon-crash-matrix.sh   # all 17 points, not Full 51 suites
```

The isolated-only fault points `renew-replay-before-admission-release` and
`renew-replay-after-admission-release` are refused outside an isolated install tree
and disposable loopback database. Production behavior on ordinary failures remains the
existing 402/5012/recovery contract; this build adds no schema migration or pricing change.

---

## 29. Completed-renewal residual admission recovery tests (2026-12-24)

| Script | Layer | Cases / coverage |
|---|---|---|
| `test-nchf-completed-renew-recovery.sh` | real isolated OCS + CHF HTTP/2 | `a01-baseline` (candidate crash after-archive -> old replay 200 COMPLETE token unchanged -> R 503 -> baseline 4d0d140 replay 200 and R 503 -> fixed candidate Release-first 204, tail 60, final 460/0/99540); `a03-replay` (completed U replay retires own token, funds/outcome/Usage unchanged, then R 204); `a03-control` (no-fault, replay idempotence); `a04-before`/`a04-after`/`a04-crash` (fault seams and safe retry); `a06-other-token` (legal in-flight token B preserved while own token A retires; Release 503; real Update naturally retires B; final R 204) |
| `test-nchf-completed-renew-proof.sh` | DB layer via `ocs-recon-harness completed-renew-recover` | positive full proof and receipt-present path; no-token historical no-op without historical data; `only_request_id` match/mismatch; negative proof matrix for missing source/target/archive/receipt, protocol/scope/fingerprint/amount/fence/ledger/Usage/outcome state mismatches; different owner, count/map mismatch, extra other-owner token, cross-service token, and sibling-session preservation |
| `test-nchf-completed-renew-release-first.sh` | real isolated `smfd`/`upfd`/`quota-fixture` + OCS old/baseline/candidate | `a03-control` no-fault real tail 56 -> 980/0/99020; `a03-release-first` ×3 independent cold switches (candidate crash -> old OCS accepts SMF Update retry -> candidate restored; SMF sends only Release, no Update replay; first Release 204 with real tail 56 and final 980/0/99020); `a02-baseline` (baseline 4d0d140 returns 503 `SESSION_HAS_OUTSTANDING_GRANT`; SMF sees Release 503 and never commits; funds 924/1000/98076 and token remain) |

Commands (isolated artifacts only):

```bash
./compile-isolated.sh   # candidate in install-isolated; build/testing keeps install/ untouched
misc/tools/ocs/test-nchf-completed-renew-recovery.sh
misc/tools/ocs/test-nchf-completed-renew-proof.sh
misc/tools/ocs/test-nchf-completed-renew-release-first.sh
```

The real SMF script also needs the frozen Core build artifacts and the preserved
baseline binary (env `TC_OCS_BASELINE_BIN`; default
`/tmp/xcloud-ocs-baseline/install-isolated/bin/ocsd`, built from 4d0d140 in a
detached worktree).  Fault seams used by these tests:

- `completed-renew-before-admission-release` / `completed-renew-after-admission-release`
  (action `fail`, one-shot) — token remains vs token durably gone but response
  uncertain; neither returns 204 or commits a Release outcome before retry.
- `completed-renew-before-close-claim` (action `crash`) — exits after token
  retirement before the close CAS; fresh candidate retries the same Release to
  204 with one settlement.
- Existing `after-archive` (action `crash`) produces the residual state.

Fault injection remains refused outside install-isolated and disposable
loopback configuration.  A02/A03 use the real Core SMF/UPF/UE data path
(quota fixture GTP-U/URR/PFCP) and never synthesize requests or DB rows for the
Update/Release path.


---

## 30. Long-session exact-owner discovery and Release-first tests (2026-12-24)

These are local isolated qualification suites; they do **not** change the CI
registry denominator (Fast 24 / Full 51).  `run-recon-isolated.sh` supports
`OCS_TEST_RESERVATION_INDEX=deploy` to seed the production unique reservation
identity index; suites exercising the legacy fallback pass it (and the real
SMF script creates the same index in its disposable MongoDB).

| Script / case | Layer | Coverage |
|---|---|---|
| `test-nchf-completed-renew-proof.sh` | DB harness (`ocs-recon-harness`) | 208 assertions: additive locator exact read, immutable target proof, receipt/fence/archive contradictions, legacy fallback isolation, negative owner/scope/amount/Usage/ledger checks |
| `test-nchf-completed-renew-recovery.sh` | real isolated OCS + CHF HTTP/2 | 7 cases: baseline 503, completed-U replay, control, three fault seams, other in-flight token preserved |
| `test-nchf-long-session-discovery.sh` | real isolated OCS API + profiling/Mongo explain | candidate locator at lengths 1/64/65/128/190 (point `_id` read only, zero reservation scan); legacy 65/128 and over-budget 190 with declared paging/budget and IXSCAN plans; 7 baseline window cases (short64 and 65/128 latest/oldest/mid) capturing actual window membership and COLLSCAN plans |
| `test-nchf-long-session-release-first.sh` | real `smfd`/`upfd`/`quota-fixture` + OCS old/baseline/candidate | N65 normal control; three independent locator Release-first cold switches; legacy-token Release-first (canonical token unchanged through old replay, candidate bounded discovery, first Release 204, no Update replay); baseline N65 Release 503 control |

Commands (isolated artifacts only; `./compile-isolated.sh` first):

```bash
OCS_LONG_RF_CASES=l04-control LONG_N=65 \
    misc/tools/ocs/test-nchf-long-session-release-first.sh
OCS_LONG_RF_CASES='l04-long65-release-first-1' LONG_N=65 \
    misc/tools/ocs/test-nchf-long-session-release-first.sh
OCS_LONG_RF_CASES='l04-long65-legacy-release-first-1' LONG_N=65 \
    QFX_UL_INTERVAL_MS=500 misc/tools/ocs/test-nchf-long-session-release-first.sh
OCS_LONG_RF_CASES=l04-baseline LONG_N=65 \
    misc/tools/ocs/test-nchf-long-session-release-first.sh
misc/tools/ocs/test-nchf-long-session-discovery.sh
```

Real long-session evidence: each N65 case produces 65 distinct positive Update
outcomes (used 1000 each), real UPF tail 200, total 65200 against balance 69000
(9800 remaining unused test quota); candidate Release-first is first-request 204
with no 503 retry, while baseline 3af8d0c returns 503 and leaves token/funds
unchanged.  The legacy real case starts from a 3af8d0c crash-produced opaque
token (no locator), old OCS replay keeps the canonical token, and the candidate
finds it through bounded indexed discovery before the original close CAS.

---

## 31. Legacy admission cursor ownership, bounds and re-entry tests (2026-12-25)

These are local isolated qualification suites layered on §30; they do not
change the Fast 24 / Full 51 registry denominator.  All legacy suites seed the
deployed unique reservation index (`OCS_TEST_RESERVATION_INDEX=deploy` inside
the disposable database).  Progress schema, token scope and budget semantics are
in architecture §21.  C01–C09 evidence layers:

| Script / cases | Layer | What is proven |
|---|---|---|
| `test-nchf-legacy-cursor-reentry.sh` (`baseline-c91-ab-releasefail`, `candidate-ab-releasefail`, `candidate-ab-prooffail`, `late-evidence-exhausted`, `scope-token-change`, `progress-write-before-query-fail`, `progress-write-after-query-fail`) | isolated real OCS + CHF HTTP/2 + disposable Mongo with existing fault seams and controlled DB temporary failures | C01 frozen c91c953 baseline with real legacy A(seq1)+B(seq190) advances unscoped cursor to 128/190, retires only B and leaves A stuck at 503; candidate resumes v1 conservatively and finishes 204 without Update replay. C02/C05 candidate persists v2 per-token progress/hint across admission-release or proof failure and cold OCS restart, retiring A+B exactly once; late evidence rechecks exhausted cursor within budget; token-set change preserves A budget and blocks on legal new C; pre-query progress write failure yields no reservation scan; post-query write failure keeps durable pre-query budget charge and converges after repair. |
| `test-nchf-legacy-cursor-cap.sh` (`cap4095`, `cap4096`, `cap4097`, `exhausted65`, `dual190-budget`, `edge63`, `edge64`, `edge65`, `edge127`, `edge128`, `edge129`) | real Mongo profile + production `ocs-recon-harness completed-renew-recover` | C06 strict page/request/cap boundaries: ≤64 rows/page, shared ≤128 rows/request, per-token ≤4096 reserved rows; cap4097 never reads row 4097; cap-reached and exhausted requests issue zero next-page/probe queries and keep token/ledger; 63/64/65/127/128/129 edge results and dual-token shared request budget. |
| `test-nchf-legacy-cursor-release-first.sh` (`l05-control`, `l05-dual190-fault-1..3`) | real frozen `smfd`/`upfd`/`quota-fixture` + old OCS replay/producer + candidate, isolated netns/DB | C07 N190 real session with two genuinely old-format opaque residual tokens A(seq1)/B(seq190) produced by legacy after-archive crash + old OCS Update replay. SMF sends real Release (no completed Update replay) with finite same-identity retry; fault cases inject one `completed-renew-before-admission-release` failure; control and 3 independent recovery runs must reach 204 with positive real UPF tail, two proof-verified/retired tokens, conserved ledger and cleaned progress. |
| Existing `test-nchf-long-session-discovery.sh`, `test-nchf-completed-renew-recovery.sh`, `test-nchf-completed-renew-proof.sh`, `test-nchf-long-session-release-first.sh` | isolated API/DB/real SMF | C08/C09 regression: locator 1/65/128/190 direct `_id` point read and no-token fast path, legacy 65/128 latest/oldest/mid, over-budget 190, bad-proof/index-missing/write-fail negatives, normal Nchf HOLD/FUI/late 503/410/204, proof matrix and other-token preservation unchanged. |

Commands (isolated artifacts only; `./compile-isolated.sh` first):

```bash
misc/tools/ocs/test-nchf-legacy-cursor-reentry.sh
OCS_TEST_CAP_CASES='cap4095 cap4096 cap4097 exhausted65 dual190-budget edge63 edge64 edge65 edge127 edge128 edge129' \
    misc/tools/ocs/test-nchf-legacy-cursor-cap.sh
OCS_LONG_RF_CASES='l05-control l05-dual190-fault-1 l05-dual190-fault-2 l05-dual190-fault-3' \
    misc/tools/ocs/test-nchf-legacy-cursor-release-first.sh
misc/tools/ocs/test-nchf-long-session-discovery.sh
misc/tools/ocs/test-nchf-completed-renew-recovery.sh
misc/tools/ocs/test-nchf-completed-renew-proof.sh
```

The real `l05` script uses the frozen Core binaries and the preserved old OCS
(`TC_OCS_OLD_BIN`, default `install/bin/ocsd`) plus the legacy producer
(`TC_OCS_LONG_BASELINE_BIN`, default `/tmp/xcloud-ocs-long-baseline/...`).
It pauses the fixture with the gate hold barrier across each isolated OCS
restart, gates traffic start through the fixture's ready/go handshake, and
drives the UL sender one packet per gate window (12 ms spacing, 5 ULs per
Update); after each five-UL burst the gate keeps the sender stopped until the
SMF journal records the expected Update sequence as durable PFCP-applied state
5, so a slow fsync or host scheduling delay cannot overrun the SMF grant and
drop ULs.  After Update N-1 the gate holds in `pre_final` until the phase-2
crash barrier resumes it for the final burst and tail.
This keeps all 190 real Updates comfortably inside the 30 s legacy
orphan-admission grace while preserving real SMF-generated Update/Release and
real UPF tail usage.  These are test-harness pacing controls, not production
retry/timeout changes.  On a heavily shared host the four cases were run
under `chrt -f 20` so the pacing gate was not preempted; this is optional
scheduling of the test processes, not a product or suite requirement.
`completed-renew-before-proof` (fail, one-shot) is refused outside
install-isolated + disposable loopback configuration, like the existing
completed-renew seams.  Evidence is local only: Full CI 51 is NOT_RUN for this
candidate until an authorized exact-SHA run; hosted CI cannot be inferred from
local passes.
