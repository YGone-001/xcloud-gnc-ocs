# OCS Operations Tools

OCS（Online Charging System）运维工具集，用于账务检查、用户初始化、周期重置和余额调整。

## 相关文档

| 文档 | 路径 | 说明 |
|------|------|------|
| 部署手册 | `docs/ocs/OCS-GY-RO-DEPLOYMENT.md` | OCS 架构、配置、Diameter peer、build/install |
| 测试手册 | `docs/ocs/OCS-GY-RO-TESTING.md` | Gy/Ro 完整测试流程、余额恢复、抓包 |
| 排障手册 | `docs/ocs/OCS-GY-RO-TROUBLESHOOTING.md` | 27 个常见故障场景与修复方法 |
| DB 字段说明 | `docs/ocs/OCS-DB-DESCRIBER.md` | 7 个 MongoDB Collection 完整字段定义 |
| Ro 设计评估 | `docs/ocs/OCS-RO-DESIGN-EVALUATION.md` | Ro 接口设计评估报告（阶段 27.0） |
| Ro 测试指南 | `docs/ocs/OCS-RO-MOCK-TEST.md` | Ro 测试方法与验证流程 |

## 工具总览

| 脚本 | 用途 | 风险等级 |
|------|------|----------|
| `ocs-check-billing.js` | 账务一致性检查与修复 | 低（默认只读） |
| `ocs-seed-subscriber.js` | 初始化用户/套餐/余额/索引 | 中（写入） |
| `ocs-reset-cycle.js` | 套餐周期重置 / 月度流量重置 | 高（重置余额） |
| `ocs-adjust-balance.js` | 余额调整/充值/扣减 | 中（修改余额） |
| `ocs-manage-tariff.js` | Tariff plan 管理/规则校验 | 低（默认 dry-run） |
| `ocs-session-cleanup.js` | 单 session 手动安全清理 | 中（plan/apply 两阶段） |
| `ocsd` periodic lifecycle | 周期自动清理 stale session（内置 C worker） | 低（默认 dry-run） |

## Tariff Rule 匹配规则

OCS 支持按 APN + Rating-Group + Service-Identifier 精细化匹配 tariff rule。

### 匹配优先级

```text
1. apn + rating_group + service_identifier 精确匹配
2. apn + rating_group 匹配（CCR 无 Service-Identifier 时）
3. apn 匹配（CCR 无 Rating-Group 时，最常用）
4. 无匹配：返回 DIAMETER_UNABLE_TO_COMPLY，不默认扣费
```

### 默认规则

| rule_id | APN | Rating-Group | Service-Identifier | charging_type | unit |
|---------|-----|-------------|-------------------|---------------|------|
| `internet_rg1001_si1` | internet | 1001 | 1 | data_volume | octets |
| `ims_rg2001_si2` | ims | 2001 | 2 | free | octets |
| `voice_rg3001_si1` | ims | 3001 | 1 | voice_time | seconds |
| `sms_rg4001_si1` | ims | 4001 | 1 | sms_event | events |

### 注意

- SMF 通常不在 CCR 中发送 Rating-Group AVP，此时 rating_group=0，OCS 按 APN 匹配。
- 未匹配规则时不会默认按 internet 扣费，而是返回 5012 / unable_to_comply。
- sessions、reservations、usage_records 中均保存 `rating_group`、`service_identifier`、`tariff_rule_id`。
- 旧数据（代码更新前创建）这些字段为 0/空，不影响功能。

## 运行前提

```text
运行目录：/usr/local/src/xcloud-5gs
数据库：xcloud
运行方式：mongosh xcloud misc/tools/ocs/<script>.js
测试 IMSI：417010000000003
默认套餐：plan_default_10gb
```

---

## 1. ocs-check-billing.js

账务一致性检查工具。默认只读报告，`OCS_FIX=1` 可自动修复部分问题。

### 检查项

| # | 检查项 | 说明 |
|---|--------|------|
| 1 | balance invariant | `data_total = data_used + data_reserved + data_available` |
| 1b | voice invariant | `voice_total = voice_used + voice_reserved + voice_available`（仅 voice_total>0 时检查） |
| 1c | sms invariant | `sms_total = sms_used + sms_available`（仅 sms_total>0 时检查） |
| 2 | subscriber/balance | 每个 subscriber 有对应 balance 文档 |
| 3 | active reservation → active session | active reservation 必须有对应 active session |
| 4 | closed session → no active reservation | closed session 不应有 active reservation |
| 5 | reservation sum = data_reserved | 所有 active reservation 的 granted_octets 之和 = balance.data_reserved |
| 6 | usage_records 幂等唯一性 | (session_id, cc_request_type, cc_request_number) 唯一 |
| 7 | reservation 幂等唯一性 | (session_id, apn, grant_cc_request_type, grant_cc_request_number) 唯一 |
| 8 | IMS APN charged=false | IMS APN 的 usage_record 和 reservation 应为 free |

### 命令

```bash
# 只读报告
mongosh xcloud misc/tools/ocs/ocs-check-billing.js

# 自动修复（当前仅修复残余 active reservation）
OCS_FIX=1 mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### OCS_FIX 说明

- 当前只修复：closed session 残留的 active reservation → state=closed
- 不自动修复：balance invariant 违规（需人工用 `ocs-adjust-balance.js` 修账）

### 输出格式

```text
[OK]   检查通过
[ERR]  检查失败（errors++）
[WARN] 警告（warnings++）
[INFO] 信息提示
```

---

## 2. ocs-seed-subscriber.js

用户初始化工具。创建/更新 tariff plan、subscriber、balance，并确保所有 MongoDB 索引存在。

### 用途

- 新环境首次初始化
- 恢复丢失的 subscriber/balance 文档
- 重建索引

### 命令

```bash
# 默认初始化（使用默认值）
mongosh xcloud misc/tools/ocs/ocs-seed-subscriber.js

# 指定 IMSI 和套餐
OCS_IMSI=417010000000003 OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-seed-subscriber.js

# 重置余额到初始状态
OCS_IMSI=417010000000003 OCS_RESET_BALANCE=1 mongosh xcloud misc/tools/ocs/ocs-seed-subscriber.js
```

### 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `OCS_IMSI` | `417010000000003` | 目标 IMSI |
| `OCS_PLAN_ID` | `plan_default_10gb` | 套餐 ID |
| `OCS_DATA_TOTAL` | `10737418240` | 总额度（bytes，默认 10GB） |
| `OCS_VOICE_TOTAL` | `3600` | 语音总额度（秒，默认 3600） |
| `OCS_SMS_TOTAL` | `100` | SMS 总条数（默认 100） |
| `OCS_RESET_BALANCE` | (无) | 设为 `1` 重置余额到初始状态 |

### 初始数据

- 套餐 `plan_default_10gb`：10GB 总量，每 grant 10MB；语音 3600 秒，每 grant 60 秒；SMS 100 条
- 规则：internet=data_volume（收费），ims=free（免费），voice=voice_time（语音计费），sms=sms_event（短信计费）
- 索引：8 个 collection 全部创建唯一索引
- `ocs_config`：保存 OCS 运行配置标记（如 `allow_manual_cleanup`），不保存密码或密钥

---

## 3. ocs-reset-cycle.js

套餐周期重置工具。用于月度流量清零或批量重置。

### 用途

- 月度流量周期重置
- 批量清零所有 active subscriber 的流量
- 清理残余 session/reservation

### 命令

```bash
# dry-run 单 IMSI（不修改数据库）
OCS_IMSI=417010000000003 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 真实重置单 IMSI
OCS_IMSI=417010000000003 OCS_CONFIRM_RESET=1 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 清除 active reservation 后重置
OCS_IMSI=417010000000003 OCS_CONFIRM_RESET=1 OCS_CLEAR_RESERVATIONS=1 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 关闭 active session 后重置
OCS_IMSI=417010000000003 OCS_CONFIRM_RESET=1 OCS_CLOSE_ACTIVE_SESSIONS=1 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 全量重置（所有 active subscriber）
OCS_ALL_ACTIVE=1 OCS_CONFIRM_RESET=1 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js
```

### 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `OCS_IMSI` | `417010000000003` | 目标 IMSI |
| `OCS_ALL_ACTIVE` | (无) | 设为 `1` 处理全部 active subscriber |
| `OCS_CONFIRM_RESET` | (无) | 设为 `1` 执行真实重置 |
| `OCS_CLOSE_ACTIVE_SESSIONS` | (无) | 设为 `1` 关闭 active session |
| `OCS_CLEAR_RESERVATIONS` | (无) | 设为 `1` 清除 active reservation |
| `OCS_DATA_TOTAL` | `10737418240` | 新周期总额度（bytes） |

### 安全规则

- **默认 dry-run**：不带 `OCS_CONFIRM_RESET=1` 不修改数据库
- **全量重置双重确认**：`OCS_ALL_ACTIVE=1` 必须同时 `OCS_CONFIRM_RESET=1`
- **active reservation 拦截**：有 active reservation 时默认拒绝，除非 `OCS_CLEAR_RESERVATIONS=1`
- **active session 警告**：有 active session 时输出警告，除非 `OCS_CLOSE_ACTIVE_SESSIONS=1`

### 重置行为

- balance: `data_total` 重置、`data_used=0`、`data_reserved=0`、`data_available=data_total`
- session: 如指定 `OCS_CLOSE_ACTIVE_SESSIONS=1`，state → `closed_by_cycle_reset`
- reservation: 如指定 `OCS_CLEAR_RESERVATIONS=1`，state → `closed_by_cycle_reset`
- event: 写入 `ocs_events`（type=cycle_reset）

---

## 4. ocs-adjust-balance.js

余额调整工具。支持充值、扣减、设置总额、设置可用余额。

### 用途

- 人工充值（topup）
- 人工扣减
- 修正账务（修账）
- 调整总额度

### 命令

```bash
# dry-run：增加 1GB（不修改数据库）
OCS_IMSI=417010000000003 OCS_ADD_DATA=1073741824 OCS_REASON="manual topup" mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 真实执行：增加 1GB
OCS_IMSI=417010000000003 OCS_ADD_DATA=1073741824 OCS_REASON="manual topup" OCS_OPERATOR="admin" OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 设置总额度为 10GB
OCS_IMSI=417010000000003 OCS_SET_TOTAL=10737418240 OCS_REASON="restore quota" OCS_OPERATOR="admin" OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 设置可用余额为 5MB
OCS_IMSI=417010000000003 OCS_SET_AVAILABLE=5242880 OCS_REASON="manual fix" OCS_OPERATOR="admin" OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 允许有 active reservation 时调整
OCS_IMSI=417010000000003 OCS_ADD_DATA=1073741824 OCS_REASON="topup" OCS_OPERATOR="admin" OCS_ALLOW_ACTIVE_RESERVATION=1 OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js
```

### 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `OCS_IMSI` | (无) | 目标 IMSI（必填） |
| `OCS_ADD_DATA` | (无) | 增加额度（bytes） |
| `OCS_SUB_DATA` | (无) | 扣减额度（bytes） |
| `OCS_SET_TOTAL` | (无) | 设置总额度（bytes） |
| `OCS_SET_AVAILABLE` | (无) | 设置可用额度（bytes） |
| `OCS_REASON` | `manual adjustment` | 审计原因 |
| `OCS_OPERATOR` | `unknown` | 操作人 |
| `OCS_CONFIRM_ADJUST` | (无) | 设为 `1` 执行真实调整 |
| `OCS_ALLOW_ACTIVE_RESERVATION` | (无) | 设为 `1` 允许有 active reservation 时调整 |

### 动作语义

| 动作 | 语义 | 约束 |
|------|------|------|
| `OCS_ADD_DATA` | total += delta, available += delta | delta > 0 |
| `OCS_SUB_DATA` | available -= delta, total -= delta | available >= delta |
| `OCS_SET_TOTAL` | 设置 total, available = total - used - reserved | total >= used + reserved |
| `OCS_SET_AVAILABLE` | 设置 available, total = used + reserved + available | available >= 0 |

### 安全规则

- **默认 dry-run**：不带 `OCS_CONFIRM_ADJUST=1` 不修改数据库
- **单动作限制**：每次只能指定一个动作，多动作拒绝执行
- **active reservation 拦截**：有 active reservation 时默认拒绝，除非 `OCS_ALLOW_ACTIVE_RESERVATION=1`
- **非负余额**：不允许出现负数余额
- **invariant 强制**：调整后必须满足 `data_total = data_used + data_reserved + data_available`
- **审计记录**：每次真实调整写入 `ocs_events`（type=balance_adjust），包含 before/after/delta/reason/operator

---

## 5. ocs-manage-tariff.js

Tariff plan 管理工具。支持查看套餐、查看规则、校验规则一致性、新增/更新规则、禁用规则。

### 用途

- 查看 tariff plans 列表
- 查看某个 plan 的 rules
- 校验 tariff rules 完整性、冲突、危险
- 新增或更新 rule
- 禁用 rule

### 命令

```bash
# 列出所有 tariff plans
OCS_ACTION=list_plans mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 列出某个 plan 的 active rules
OCS_ACTION=list_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 列出包含 disabled rules
OCS_ACTION=list_rules OCS_PLAN_ID=plan_default_10gb OCS_INCLUDE_DISABLED=1 mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 校验规则一致性
OCS_ACTION=check_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# dry-run upsert（不写数据库）
OCS_ACTION=upsert_rule \
OCS_PLAN_ID=plan_default_10gb \
OCS_RULE_ID=test_rule \
OCS_APN=internet \
OCS_RATING_GROUP=3001 \
OCS_SERVICE_IDENTIFIER=1 \
OCS_CHARGING_TYPE=data_volume \
OCS_QUOTA_PER_GRANT=10485760 \
OCS_VALIDITY_TIME=300 \
OCS_VOLUME_THRESHOLD=8388608 \
OCS_PRIORITY=90 \
OCS_OPERATOR=admin \
OCS_REASON="test rule" \
mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 真实 upsert
OCS_CONFIRM_TARIFF=1 \
OCS_ACTION=upsert_rule \
OCS_PLAN_ID=plan_default_10gb \
OCS_RULE_ID=test_rule \
OCS_APN=internet \
OCS_RATING_GROUP=3001 \
OCS_SERVICE_IDENTIFIER=1 \
OCS_CHARGING_TYPE=data_volume \
OCS_QUOTA_PER_GRANT=10485760 \
OCS_VALIDITY_TIME=300 \
OCS_VOLUME_THRESHOLD=8388608 \
OCS_PRIORITY=90 \
OCS_OPERATOR=admin \
OCS_REASON="add test rule" \
mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# dry-run disable（不写数据库）
OCS_ACTION=disable_rule \
OCS_PLAN_ID=plan_default_10gb \
OCS_RULE_ID=test_rule \
OCS_OPERATOR=admin \
OCS_REASON="disable test" \
mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 真实 disable
OCS_CONFIRM_TARIFF=1 \
OCS_ACTION=disable_rule \
OCS_PLAN_ID=plan_default_10gb \
OCS_RULE_ID=test_rule \
OCS_OPERATOR=admin \
OCS_REASON="disable test rule" \
mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js
```

### 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `OCS_ACTION` | (无) | 动作：list_plans, list_rules, check_rules, upsert_rule, disable_rule |
| `OCS_PLAN_ID` | (无) | 套餐 ID（list_rules/check_rules/upsert_rule/disable_rule 必填） |
| `OCS_RULE_ID` | (无) | 规则 ID（upsert_rule/disable_rule 必填） |
| `OCS_APN` | (无) | APN 名称（upsert_rule 必填） |
| `OCS_RATING_GROUP` | 0 | Rating Group |
| `OCS_SERVICE_IDENTIFIER` | 0 | Service Identifier |
| `OCS_CHARGING_TYPE` | (无) | 计费类型：data_volume / free / voice_time（upsert_rule 必填） |
| `OCS_UNIT` | `octets` | 单位：octets（数据）/ seconds（语音） |
| `OCS_QUOTA_PER_GRANT` | 10485760 | 每次授权量（bytes 或秒） |
| `OCS_VALIDITY_TIME` | 300 | 授权有效期（秒） |
| `OCS_VOLUME_THRESHOLD` | 8388608 | 触发 CCR-U 的流量阈值 |
| `OCS_PRIORITY` | 100 | 规则优先级 |
| `OCS_INCLUDE_DISABLED` | (无) | 设为 `1` 显示 disabled rules |
| `OCS_CONFIRM_TARIFF` | (无) | 设为 `1` 执行真实写入 |
| `OCS_OPERATOR` | `unknown` | 操作人（审计用） |
| `OCS_REASON` | `tariff management` | 操作原因（审计用） |

### check_rules 检查项

| # | 检查项 | 说明 |
|---|--------|------|
| 1 | rule_id_unique | rule_id 是否唯一 |
| 2 | apn_exists | apn 是否非空 |
| 3 | charging_type_valid | charging_type 是否为 data_volume / free / voice_time / sms_event |
| 4 | data_volume_quota_fields | data_volume 规则是否有 quota_per_grant / validity_time / volume_threshold |
| 4b | voice_time_quota_fields | voice_time 规则是否有 quota_per_grant / validity_time / unit=seconds |
| 4c | sms_event_fields | sms_event 规则是否有 unit=events |
| 5 | free_rule_note | 提示 free 规则不创建 reservation |
| 6 | no_duplicate_match | 是否存在重复匹配规则 |
| 7 | default_internet_rule | internet APN 是否有 active data_volume 规则 |
| 8 | default_ims_rule | ims APN 是否有 active free 规则 |
| 9 | priority_numeric | priority 是否为数字 |
| 10 | disabled_rules_note | 提示 disabled 规则不参与匹配 |

### 安全规则

- **默认 dry-run**：不带 `OCS_CONFIRM_TARIFF=1` 不修改数据库
- **写操作前/后自动 check_rules**：upsert_rule 和 disable_rule 执行前后均运行 check_rules
- **默认规则保护**：禁用默认 internet/ims 规则时，如果禁用后 check_rules errors > 0，拒绝执行
- **审计记录**：所有写操作写入 `ocs_events`（event_type=tariff_rule_upsert 或 tariff_rule_disable），包含 before/after/operator/reason
- **不影响 active session/reservation**：规则变更不会影响已有会话，只影响后续 CCR

### 输出格式

check_rules 输出 JSON：

```json
{
  "tariff_check": {
    "ok": true,
    "errors": 0,
    "warnings": 0,
    "plan_id": "plan_default_10gb",
    "checks": [
      { "name": "rule_id_unique", "status": "ok", "errors": 0 },
      { "name": "default_internet_rule", "status": "ok", "errors": 0 },
      { "name": "default_ims_rule", "status": "ok", "errors": 0 }
    ]
  }
}
```

### 注意

- 不建议在有大量 active session 时频繁调整 tariff rule
- 规则变更只影响后续新建的 session，不影响已有 session
- SMF 通常不在 CCR 中发送 Rating-Group AVP，此时按 APN 匹配

---

## 6. ocs-session-cleanup.js

单 session 手动安全清理工具。采用 plan/apply 两阶段流程，确保操作前充分预览、操作后余额一致。

### 用途

- 手动清理单个卡住的 active session
- 在 CCR-T 未到达时安全释放 session 和 reservation
- 修复 lifecycle scanner 发现的 stale session

### 前提条件

- `ocs.yaml` 中 `session_lifecycle.allow_manual_cleanup` 设为 `true`（默认 `false`）
- Session 的 APN 必须在 `cleanup_apn_allowlist` 中（默认只允许 `internet`）
- 执行时必须带 `OCS_ALLOW_MANUAL_OVERRIDE=1`

### APN 门禁

`cleanup_apn_allowlist` 控制哪些 APN 的 session 可以被清理：
- 默认只允许 `internet`
- `ims` 等其他 APN 会被拒绝（`APN_NOT_ALLOWED_FOR_CLEANUP`）
- APN 规范化：去除首尾空格，转小写，精确比较
- 不支持通配符或子串匹配

### Lifecycle Marker 与 Schema Version

`ocs-session-cleanup.js` **不直接读取 `ocs.yaml`**。它读取 MongoDB `ocs_config` collection 中的 **effective lifecycle marker**。

Marker 由 OCS 进程启动时写入，包含：

| 字段 | 说明 |
|------|------|
| `config_schema` | 配置 schema（`"unified"`） |
| `config_source` | 配置来源（`"v1_legacy"` 或 `"v2"`） |
| `schema_version` | 兼容字段（1=legacy, 2=canonical） |
| `legacy_fields_mapped` | 已废弃 legacy 字段数量 |
| `enabled` | lifecycle 总开关 |
| `dry_run` | 只读模式 |
| `allow_manual_cleanup` | 手动清理开关 |
| `session_only_apn_allowlist` | SESSION_ONLY APN 列表 |
| `safe_cleanup_apn_allowlist` | SAFE APN 列表 |
| `orphan_reconcile_apn_allowlist` | ORPHAN APN 列表 |

**Legacy 和 Canonical 对 JS 工具透明**：无论 `ocs.yaml` 使用 legacy flat 还是 canonical nested schema，marker 中的 effective 值格式相同。

**fail closed**：marker 缺失或 `allow_manual_cleanup=false` 时，JS 工具拒绝执行。

**Canonical 推荐配置**：

```yaml
session_lifecycle:
  enabled: true
  execution:
    manual_enabled: true   # 允许 JS CLI 手动清理
  policies:
    session_only:
      apns: [internet]
```

**Legacy 已 deprecated**：启动时输出警告，建议迁移到 canonical 配置。

### 命令

```bash
# Plan 模式（严格只读，零数据库写入，获取 plan_hash 和 plan_token）
OCS_SESSION_ID="pgw.localdomain;123456;789" OCS_PLAN=1 OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# 复制输出的 plan_hash 和 plan_token，然后 Apply
OCS_SESSION_ID="pgw.localdomain;123456;789" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="pgw.localdomain;123456;789" \
  OCS_CONFIRM_PLAN_HASH="<plan 输出的 SHA-256>" \
  OCS_CONFIRM_PLAN_TOKEN="<plan 输出的 token>" \
  OCS_TEST_MODE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

### Plan Token

Plan 模式生成无状态 `plan_token`（Base64URL 编码的 canonical plan JSON + SHA-256 完整性校验）。

- PLAN 严格只读，不写入任何数据库字段
- Token 包含 Plan 时刻的完整快照，用于 Apply 时变化检测
- Token 不存储到数据库，仅由操作员保管
- Token 有效期由数据库状态自然决定：状态变化 → Hash 变化 → Token 自动失效
- Token 仅用于人工 cleanup，C periodic worker 不使用 Token

### Plan Binding

Apply 必须同时携带 `plan_hash` 和 `plan_token`。工具会：
1. 解析 Token，验证格式和完整性
2. 比较 Token 中的 `plan_hash` 与 `OCS_CONFIRM_PLAN_HASH`
3. 从 Token 提取 confirmed_plan 快照
4. 重新计算当前 Plan 并与 confirmed_plan 比较
5. Hash 不一致时零写入，输出 `PLAN_HASH_MISMATCH` 和 `changed_dimensions`

### 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `OCS_SESSION_ID` | (无) | 目标 session_id（必填） |
| `OCS_PLAN` | (无) | 设为 `1` 进入 plan 模式（严格只读） |
| `OCS_APPLY` | (无) | 设为 `1` 进入 apply 模式（执行） |
| `OCS_CONFIRM_SESSION_ID` | (无) | apply 模式时必须与 `OCS_SESSION_ID` 一致 |
| `OCS_CONFIRM_PLAN_HASH` | (无) | apply 模式时必须提供 plan 输出的 SHA-256 Hash |
| `OCS_CONFIRM_PLAN_TOKEN` | (无) | apply 模式时必须提供 plan 输出的 token |
| `OCS_TEST_MODE` | (无) | 设为 `1` 允许 `lifecycle-test-*` 前缀的 session |

### 状态机

```text
session state:  active → closing → closed
cleanup_stage:  CLAIMED → RESERVATION_CLOSED → BALANCE_UPDATED → SESSION_CLOSED → EVENT_WRITTEN
```

- `closing` 是中间状态，CCR-T handler 检测到此状态时跳过重复释放
- `cleanup_token`（UUID）保证原子所有权，防止并发清理
- Plan 有效期 60 秒，超时后 apply 拒绝执行

### 清理行为

| 步骤 | 操作 | 说明 |
|------|------|------|
| CLAIMED | 写入 cleanup_token | 原子抢占清理权 |
| RESERVATION_CLOSED | 关闭 active reservation | 释放 data_reserved/voice_reserved |
| BALANCE_UPDATED | 更新 balance | 确保 invariant 成立 |
| SESSION_CLOSED | session state=closed | 关闭会话 |
| EVENT_WRITTEN | 写入 ocs_events | 审计记录 `session_lifecycle_close` |

### 写入矩阵（database_writes）

三种 Decision 的实际 MongoDB 文档写入：

| Decision | session | reservation | balance | event | usage | total |
|----------|:---:|:---:|:---:|:---:|:---:|:---:|
| SESSION_ONLY | 1 | 0 | 0 | 1 | 0 | **2** |
| SAFE | 1 | 1 | 1 | 1 | 0 | **4** |
| ORPHAN | 1 | 1 | 0 | 1 | 0 | **3** |

`total_writes` = 五个布尔字段之和。SESSION_ONLY 不修改 Reservation 或 Balance。

### Claim 后 Decision 重校验

Resume 路径会重新读取当前条件，重新计算业务 Decision，与冻结 `cleanup_decision` 比较：

- SESSION_ONLY → 新增 active Reservation → `RECOVERY_BLOCKED (CLEANUP_DECISION_CHANGED)`
- SAFE → Reservation 消失 → 降级为 SESSION_ONLY 继续
- 配置变化（APN allowlist 删除）→ 使用冻结策略恢复

### SESSION_CLOSED Event 恢复

`state=closed, cleanup_stage=SESSION_CLOSED` 时，Resume 会：

1. 检查 Event 是否已存在（幂等）
2. 如不存在，使用冻结 Decision 写入 Event
3. 更新 `cleanup_stage` 为 `EVENT_WRITTEN`

### 审计字段对齐

JS 工具与 C Lifecycle Worker 在审计字段上保持一致：

**Session 文档（Claim 时写入）：**
- `cleanup_trigger`: 固定为 `manual`（人工清理）
- `cleanup_decision`: SESSION_ONLY / SAFE / ORPHAN
- `cleanup_stage`: CLAIMED → SESSION_CLOSED → EVENT_WRITTEN
- `cleanup_expected_last_update_at`: 原始 `last_update_at`（冻结）

**Event 文档（Apply 时写入）：**
- `trigger`: 与 `Session.cleanup_trigger` 一致（`manual` / `periodic`）
- `operator_name`: `manual-cli`（工具标识，不替代 trigger）
- `last_activity_at`: 原始最后活动时间（非关闭时间）
- `stale_age_seconds`: `cleanup_timestamp - last_activity_at`（整数秒，>0）
- `classification`: `stale` / `very_stale`

**关键约束：**
- `Session.cleanup_trigger == Event.trigger`（必须一致）
- Lifecycle close 不得覆盖 `last_update_at`
- Resume 路径保留原始 `cleanup_trigger`（不改为 `recovery`）

### 幂等性

- 已 closed 的 session 重复 apply 返回 `ALREADY_CLOSED`，不修改数据库
- cleanup_stage 卡在中间状态时，重新 apply 会从断点继续
- Event 写入使用 session_id + cleanup_token 幂等检查，不产生重复 Event

### 安全规则

- **BLOCKED session 不可清理**：有 balance/reservation 一致性问题的 session 被拒绝，无 `--force` 覆盖
- **单 session 限制**：每次仅处理一个 session
- **allow_manual_override 必须启用**：`allow_manual_cleanup` 默认 false，需显式开启
- **session_id 双重确认**：apply 模式要求 `OCS_SESSION_ID` 和 `OCS_CONFIRM_SESSION_ID` 完全一致
- **余额 invariant 强制**：每步操作后检查 invariant，失败则中止
- **审计记录**：成功清理后写入 `ocs_events`（event_type=session_lifecycle_close）

### Confirmation Domain 隔离

C Lifecycle Worker 使用 Domain 隔离的 Confirmation 机制：

- **Startup Scan**：`domain=NONE`，不推进 Confirmation，不创建 Entry
- **Periodic Dry-run**：`domain=OBSERVE`，累积观察计数，不执行
- **Periodic Write**：`domain=EXECUTE`，累积执行计数，达到阈值后执行

OBSERVE 和 EXECUTE 独立计数，不能互相授权。Fingerprint 使用 Decision-specific SHA-256：SESSION_ONLY 不绑定无关 Balance/Internet Reservation；SAFE 绑定实际写入前置状态；ORPHAN 绑定 Reservation partition。任何字段变化 → counter 重置为 1。Policy enabled=false 或 automatic=false → 清除对应 Domain Entry。

非候选状态（FRESH、SUSPECT、BLOCKED、APN_NOT_ALLOWED 等）清除该 Session 所有 Domain 的 Entry。

OCS 重启后所有 Counter 清零（进程内存，不持久化）。

### 输出格式

Plan 模式输出：

```text
=== PLAN ===
session_id:  pgw.localdomain;123456;789
state:       active
imis:        417010000000003
apn:         internet
reservations: 1 active
cleanup_steps:
  1. close reservation (reserved=10485760)
  2. update balance (release reserved -> available)
  3. close session
  4. write lifecycle event
plan expires in 60 seconds
```

Apply 模式输出：

```text
=== APPLY ===
[1/4] CLAIMED -> RESERVATION_CLOSED: reservation closed
[2/4] RESERVATION_CLOSED -> BALANCE_UPDATED: balance invariant ok
[3/4] BALANCE_UPDATED -> SESSION_CLOSED: session closed
[4/4] SESSION_CLOSED -> EVENT_WRITTEN: event written
DONE: session cleaned up successfully
```

### 注意

- 该工具绕过 Diameter CCR-T 流程，仅用于运维紧急场景
- 正常情况下 session 应由 SMF/PGW-C 发送 CCR-T 关闭
- 清理后如果 UE 仍在使用，SMF 可能会重新发送 CCR-I 建立新 session
- 建议在 plan 模式确认无误后再执行 apply

---

### Orphan Reservation Reconciliation

当 SMF/PGW-C 异常断开时，OCS 可能残留一个 active reservation 未反映在 balance.data_reserved 中。这种 reservation 称为 orphan reservation。

`ocs-session-cleanup.js` 在 plan 阶段会自动检测 orphan reservation 并输出 `ORPHAN_RESERVATION_RECONCILE` 决策。检测基于精确的 reservation 分区校验：`non_target_active_reserved_sum == balance.data_reserved`（其他 session 的 reservation 已完整反映在 balance 中）。

#### 前提条件

- `ocs.yaml` 中 `session_lifecycle.allow_orphan_reconciliation` 设为 `true`（默认 `false`）
- `session_lifecycle.allow_manual_cleanup` 设为 `true`
- 执行时必须带 `OCS_ALLOW_MANUAL_OVERRIDE=1`

#### 命令

```bash
# Plan 模式（只读，检测 orphan reservation）
OCS_SESSION_ID="lifecycle-test-orphan-1" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# Apply 模式（执行 orphan reconciliation）
OCS_SESSION_ID="lifecycle-test-orphan-1" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="lifecycle-test-orphan-1" \
  OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

#### Orphan 清理行为

| 步骤 | 操作 | 说明 |
|------|------|------|
| CLAIMED | 写入 cleanup_token | 原子抢占清理权 |
| ORPHAN_RESERVATION_INVALIDATED | reservation state=orphaned | 元数据修复，不改 balance |
| SESSION_CLOSED | session state=closed | 关闭会话 |
| EVENT_WRITTEN | 写入 ocs_events | 审计记录 `session_lifecycle_orphan_reconcile` |

**关键区别**：
- **不修改 balance**：balance_adjustment=0，released_bytes=0
- **不创建 usage record**：无新 usage 写入
- **reservation state=orphaned**（非 settled/released/closed）
- **保留 original_reserved_octets**：用于审计追溯

#### 安全规则

- **默认关闭**：`allow_orphan_reconciliation: false`，需显式开启
- **不自动执行**：periodic worker 永远不自动执行 ORPHAN 决策
- **单 session 限制**：每次仅处理一个 session
- **balance invariant 强制**：balance invariant 不成立时拒绝执行
- **分区校验**：`non_target_active_reserved_sum == balance.data_reserved` 时才允许（其他 session 的 reservation 已完整反映在 balance 中）
- **FRESH session 不自动阻断**：FRESH session 的 reservation 如果已反映在 balance 中，不影响 orphan reconcile
- **多 reservation 阻断**：同 session 有多个 active reservation 时拒绝执行
- **幂等**：重复 apply 返回 ALREADY_CLOSED
- **并发安全**：cleanup_token 原子抢占

#### 恢复安全配置

执行完成后，**必须**恢复安全配置：

```yaml
session_lifecycle:
  allow_orphan_reconciliation: false
  allow_manual_cleanup: false
```

---

## 7. Periodic Lifecycle Auto-Cleanup（ocsd 内置周期清理）

OCS 内置周期性 lifecycle scanner worker，可在 `ocsd` 进程运行期间自动批量清理 stale session。与 `ocs-session-cleanup.js`（手动单 session 清理）互补：JS CLI 工具用于运维手动处理个别卡住的 session，C 周期 worker 用于自动发现和批量清理。

### 与手动清理工具的关系

| 方式 | 实现 | 场景 | 范围 |
|------|------|------|------|
| `ocs-session-cleanup.js` | JS CLI（mongosh） | 运维手动处理单个 session | 单 session |
| `ocsd` periodic worker | C（内置进程） | 自动周期扫描并清理 | 批量扫描 |

两者共享相同的安全机制：`cleanup_token`（UUID 原子抢占）、`cleanup_stage`（分步状态机）、余额 invariant 检查。

### 配置（ocs.yaml）

```yaml
session_lifecycle:
  enabled: false              # 总开关，default false
  dry_run: true               # dry-run 模式，default true
  startup_scan: false         # 启动时扫描，default false
  periodic_scan: false        # 周期扫描，default false
  periodic_interval: 600      # 周期间隔（秒），default 600
```

Auto-cleanup 需要同时满足以下四个配置条件才会真正执行清理：

1. `enabled: true`
2. `dry_run: false`
3. `periodic_scan: true`
4. `allow_manual_cleanup: true`（在 ocs_config collection 中）

默认配置下 auto-cleanup 处于禁用状态。

### 查看扫描结果

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .
```

返回字段中的 `periodic_scan`、`last_scan_at`、`candidates` 等反映周期扫描状态。Prometheus 指标 `ocs_gy_lifecycle_candidates` 也可用于监控。

### 连续 Stale 确认机制

为防止网络抖动导致正常 session 被误清理，lifecycle scanner 要求 session 必须连续多轮被判定为 stale 后才允许清理：

```yaml
session_lifecycle:
  consecutive_stale_scans_required: 2   # 默认 2，建议范围 1-10
```

- `consecutive_count >= required` → 允许清理（SAFE/SESSION_ONLY）
- `consecutive_count < required` → PENDING_CONFIRMATION（不清理）
- FRESH/SUSPECT 或收到新 CCR-U 会清零计数
- 计数为进程内状态，OCS 重启后清零
- BLOCKED 不受连续确认影响
- 最大跟踪容量 256 个 session，满时新 session 保持 PENDING_CONFIRMATION（fail-safe）

### 注意

- 默认全部禁用，不会自动清理任何 session
- 启用前建议先用 `dry_run: true` 观察扫描结果
- 周期间隔通过 `periodic_interval` 配置，默认 600 秒
- 手动单 session 清理仍使用 `ocs-session-cleanup.js`

---

## 推荐运维流程

### 新环境初始化

```bash
# 1. 初始化用户和套餐
mongosh xcloud misc/tools/ocs/ocs-seed-subscriber.js

# 2. 验证数据一致性
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### 月度流量重置

```bash
# 1. dry-run 查看影响范围
OCS_IMSI=417010000000003 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 2. 确认后真实重置
OCS_IMSI=417010000000003 OCS_CONFIRM_RESET=1 OCS_CLEAR_RESERVATIONS=1 OCS_CLOSE_ACTIVE_SESSIONS=1 mongosh xcloud misc/tools/ocs/ocs-reset-cycle.js

# 3. 验证账务一致性
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### 人工充值

```bash
# 1. dry-run 查看变化
OCS_IMSI=417010000000003 OCS_ADD_DATA=1073741824 OCS_REASON="monthly topup" mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 2. 确认后真实充值
OCS_IMSI=417010000000003 OCS_ADD_DATA=1073741824 OCS_REASON="monthly topup" OCS_OPERATOR="admin" OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 3. 验证
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### 人工修账

```bash
# 1. 查看当前余额
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"417010000000003"}).pretty()'

# 2. dry-run 设置可用余额
OCS_IMSI=417010000000003 OCS_SET_AVAILABLE=10737418240 OCS_REASON="fix account" OCS_ALLOW_ACTIVE_RESERVATION=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 3. 确认后执行
OCS_IMSI=417010000000003 OCS_SET_AVAILABLE=10737418240 OCS_REASON="fix account" OCS_OPERATOR="admin" OCS_ALLOW_ACTIVE_RESERVATION=1 OCS_CONFIRM_ADJUST=1 mongosh xcloud misc/tools/ocs/ocs-adjust-balance.js

# 4. 验证
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### 手动 Session 清理

```bash
# 1. 查看 active sessions
curl -s "http://127.0.0.17:9090/session-info?state=active" | jq .

# 2. Plan（只读预览）
OCS_SESSION_ID="<session_id>" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# 3. 确认后 apply
OCS_SESSION_ID="<session_id>" OCS_APPLY=1 OCS_CONFIRM_SESSION_ID="<session_id>" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# 4. 验证
mongosh xcloud misc/tools/ocs/ocs-check-billing.js
```

### Retroactive 审计补录

当历史余额修正通过 `mongosh` 直接执行 `$set` 而未写入 `ocs_events` 时，使用此工具补录审计记录。工具**只写 `ocs_events`，不修改余额、session、reservation 或 usage**。

```bash
# 1. Plan（只读预览）
OCS_IMSI="417010000000001" \
OCS_RESOURCE="data_volume" \
OCS_REASON_CODE="DATA_AVAILABLE_INVARIANT_CORRECTION" \
OCS_REASON="Correct historical data_available exceeding data_total by 10MB" \
OCS_BEFORE='{"data_available":137449172921}' \
OCS_AFTER='{"data_available":137438687161}' \
OCS_SOURCE="mongosh_direct_update" \
OCS_REFERENCE="phase-33.10-manual-reconciliation" \
OCS_ORIGINAL_OPERATION_TIME_KNOWN="false" \
OCS_IDEMPOTENCY_KEY="manual-reconciliation-audit:417010000000001:phase-33.10" \
OCS_METADATA_GAP="true" \
OCS_METADATA_GAP_FIELDS='["version"]' \
OCS_COMMIT_CONTEXT="cf9e42b9b" \
OCS_PLAN=1 \
mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js

# 2. Apply（写入审计 event）
OCS_IMSI="417010000000001" \
OCS_CONFIRM_IMSI="417010000000001" \
OCS_RESOURCE="data_volume" \
OCS_REASON_CODE="DATA_AVAILABLE_INVARIANT_CORRECTION" \
OCS_REASON="Correct historical data_available exceeding data_total by 10MB" \
OCS_BEFORE='{"data_available":137449172921}' \
OCS_AFTER='{"data_available":137438687161}' \
OCS_SOURCE="mongosh_direct_update" \
OCS_REFERENCE="phase-33.10-manual-reconciliation" \
OCS_ORIGINAL_OPERATION_TIME_KNOWN="false" \
OCS_IDEMPOTENCY_KEY="manual-reconciliation-audit:417010000000001:phase-33.10" \
OCS_METADATA_GAP="true" \
OCS_METADATA_GAP_FIELDS='["version"]' \
OCS_COMMIT_CONTEXT="cf9e42b9b" \
OCS_APPLY=1 \
mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js

# 3. 幂等验证（重复执行应返回 already_recorded=true, database_writes=0）
# 重复上述 Apply 命令
```

**关键约束**：
- 幂等键 `idempotency_key` 保证重复执行不产生重复 event
- `$setOnInsert` 保证只有首次插入时写入
- `audit_mode: retroactive` 标记为事后补录
- `event_effect: audit_only` 标记此 event 不代表实时操作
- `original_operation_at: null` 当原操作时间未知时不伪造
- `metadata_gap: true` 当原操作未更新 `version` 时如实记录
- **禁止**：直接使用 `mongosh` 修改余额（必须使用 `ocs-adjust-balance.js`）

### Tariff 规则管理

```bash
# 1. 查看当前规则
OCS_ACTION=list_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 2. 校验规则一致性
OCS_ACTION=check_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 3. dry-run 新增规则
OCS_ACTION=upsert_rule OCS_PLAN_ID=plan_default_10gb OCS_RULE_ID=new_rule OCS_APN=internet OCS_CHARGING_TYPE=data_volume OCS_OPERATOR=admin OCS_REASON="add new rule" mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 4. 确认后真实新增
OCS_CONFIRM_TARIFF=1 OCS_ACTION=upsert_rule OCS_PLAN_ID=plan_default_10gb OCS_RULE_ID=new_rule OCS_APN=internet OCS_CHARGING_TYPE=data_volume OCS_OPERATOR=admin OCS_REASON="add new rule" mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js

# 5. 验证规则一致性
OCS_ACTION=check_rules OCS_PLAN_ID=plan_default_10gb mongosh xcloud misc/tools/ocs/ocs-manage-tariff.js
```

---

## 安全注意事项

1. **不要在 active reservation 存在时随意 reset 或 adjust** — 可能导致账务不一致
2. **真实执行前先 dry-run** — 所有工具默认 dry-run，确认无误再加 `OCS_CONFIRM_*=1`
3. **真实执行后必须运行 `ocs-check-billing.js`** — 验证 invariant 未被破坏
4. **不要手动改 `data_used`/`data_reserved`/`data_available` 或 `voice_used`/`voice_reserved`/`voice_available` 或 `sms_used`/`sms_available`** — 除非理解 invariant：`total = used + reserved + available`（SMS 无 reserved）
5. **生产环境建议先备份 MongoDB** — `mongodump --db xcloud --out /backup/`
6. **审计记录** — 所有真实调整都写入 `ocs_events`，可用于追溯
7. **禁止直接 `mongosh $set` 修改余额** — 必须使用 `ocs-adjust-balance.js` 或 `ocs-reset-cycle.js`，确保审计 event 与余额变更原子一致。如已发生直接修改，使用 `ocs-record-manual-reconciliation-audit.js` 补录 retroactive 审计 event

---

## OCS Metrics / Custom Endpoint 查询接口

OCS 内置 Prometheus HTTP server，除暴露 metrics 指标外，还提供一组只读 JSON 查询接口。

### 服务地址

```text
http://127.0.0.17:9090
```

该接口由 `ocsd` 进程内置的 xCloud metrics/custom endpoint 框架提供。
**只用于只读查询与健康检查。写操作仍使用上方 mongosh 运维脚本。**

### Prometheus 指标

```bash
curl -s http://127.0.0.17:9090/metrics | head -50
```

当前 OCS 指标：

| 指标名 | 类型 | 说明 |
|--------|------|------|
| `ocs_sessions_active` | gauge | 活跃 session 数 |
| `ocs_reservations_active` | gauge | 活跃 reservation 数 |
| `ocs_subscribers_active` | gauge | 活跃签约用户数 |
| `ocs_ccr_initial_total` | counter | CCR-Initial 请求总数 |
| `ocs_ccr_update_total` | counter | CCR-Update 请求总数 |
| `ocs_ccr_terminate_total` | counter | CCR-Terminate 请求总数 |
| `ocs_fui_returned_total` | counter | FUI 返回总数 |
| `ocs_idempotent_replay_total` | counter | 幂等重放总数 |
| `ocs_ro_ccr_initial_total` | counter | Ro CCR-Initial 请求总数 |
| `ocs_ro_ccr_update_total` | counter | Ro CCR-Update 请求总数 |
| `ocs_ro_ccr_terminate_total` | counter | Ro CCR-Terminate 请求总数 |
| `ocs_ro_fui_returned_total` | counter | Ro FUI TERMINATE 返回总数 |
| `ocs_ro_credit_limit_reached_total` | counter | Ro 0 秒余额拒绝总数 |
| `ocs_ro_voice_seconds_granted_total` | counter | Ro 授权语音秒数累计 |
| `ocs_ro_voice_seconds_used_total` | counter | Ro 使用语音秒数累计 |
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

Session Lifecycle metrics 列表：

| 指标 | 类型 | 说明 |
|------|------|------|
| `ocs_gy_lifecycle_safe_total` | counter | lifecycle 扫描 safe session 总数 |
| `ocs_gy_lifecycle_session_only_total` | counter | lifecycle 扫描仅 session 无 reservation 总数 |
| `ocs_gy_lifecycle_blocked_total` | counter | lifecycle 扫描 BLOCKED session 总数 |
| `ocs_gy_lifecycle_candidates` | gauge | lifecycle 可清理候选 session 数 |
| `ocs_gy_lifecycle_orphan_reconcile_total` | counter | orphan reservation reconciliation 成功总数（仅 C lifecycle worker，不含 mongosh CLI） |
| `ocs_gy_lifecycle_orphan_reconcile_failed_total` | counter | orphan reservation reconciliation 失败总数（仅 C lifecycle worker，不含 mongosh CLI） |
| `ocs_gy_lifecycle_orphan_reserved_bytes_total` | counter | orphaned reservation 的字节总量（审计用，非余额释放；仅 C lifecycle worker） |

**Orphan Metrics 说明**：上述 3 个 orphan Counter 仅由 OCS 进程内的 C lifecycle worker 执行 orphan reconciliation 时递增。mongosh CLI (`ocs-session-cleanup.js`) 执行 orphan reconciliation 时不会递增这些 Counter。CLI 的审计依据是：`ocs_events` 中的 `session_lifecycle_orphan_reconcile` event、reservation `state=orphaned`、以及 CLI 输出。`orphan_reserved_bytes_total` 是审计指标，不代表返还余额的字节数。`released_bytes_total` 不因 orphan reconciliation 增加。

**SMS Metrics 说明**：SMS event charging 已纳入 usage/billing/balance/tariff endpoint 和 Prometheus metrics。Counter 为进程生命周期累计值（重启归零），Gauge 由 MongoDB 周期同步（每 10 秒）。Gauge 为所有 subscriber 聚合值，不带 IMSI label。SMS 扣费数据可通过以下方式查询：
- `/metrics` → `ocs_ro_sms_*` 指标
- `/balance-info` → `sms_total/sms_used/sms_available`
- `/usage-info?charging_type=sms_event` → SMS usage records
- `/billing-check` → sms invariant 检查

可用于 Prometheus/Grafana 接入。

### Session Lifecycle 查询

查看 session lifecycle scanner 的扫描结果（只读，不修改数据库）。

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .
```

返回字段：`enabled`、`dry_run`、`startup_scan`、`periodic_scan`、`last_scan_at`、`sessions_scanned`、`reservations_scanned`、`safe_total`、`session_only_total`、`blocked_total`、`candidates`

**注意**：当 dry_run=true 时，scanner 仅记录扫描结果，不修改数据库。启用 auto-cleanup 需同时满足 `enabled`、`dry_run=false`、`periodic_scan` 和 `allow_manual_cleanup` 四个配置条件，详见上方"Periodic Lifecycle Auto-Cleanup"章节。

### 健康检查

```bash
curl -s http://127.0.0.17:9090/ocs-info | jq .
```

返回示例：

```json
{
  "ocs_info": {
    "status": "ok",
    "service": "ocsd",
    "diameter": "gy",
    "mongodb": "connected"
  }
}
```

### Subscriber 查询

查询 OCS subscriber 信息（IMSI、status、plan_id）。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/subscriber-info?imsi=417010000000003" | jq .

# 分页列表
curl -s "http://127.0.0.17:9090/subscriber-info?page=0&page_size=20" | jq .
```

### Balance 查询

查询余额信息。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq .

# 分页列表
curl -s "http://127.0.0.17:9090/balance-info?page=0&page_size=20" | jq .
```

重点字段：

| 字段 | 说明 |
|------|------|
| `data_total` | 总额度（bytes） |
| `data_used` | 已使用（bytes） |
| `data_reserved` | 已预留（bytes，active reservation） |
| `data_available` | 可用额度（bytes） |
| `voice_total` | 语音总额度（秒） |
| `voice_used` | 语音已使用（秒） |
| `voice_reserved` | 语音已预留（秒） |
| `voice_available` | 语音可用额度（秒） |
| `sms_total` | SMS 总条数 |
| `sms_used` | SMS 已使用条数 |
| `sms_available` | SMS 可用条数 |
| `invariant_ok` | data + voice + sms invariant 均通过 |

### Session 查询

查询 Diameter Gy session 状态。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003" | jq .

# 按状态过滤
curl -s "http://127.0.0.17:9090/session-info?state=active" | jq .

# 组合过滤
curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003&state=active" | jq .

# 按 APN 过滤
curl -s "http://127.0.0.17:9090/session-info?apn=internet&page=0&page_size=20" | jq .

# 按 interface_type 过滤（Ro IMS 语音 session）
curl -s "http://127.0.0.17:9090/session-info?interface_type=ro" | jq .
```

可过滤字段：`imsi`、`state`、`apn`、`interface_type`、`page`、`page_size`

Ro session 输出额外字段：`interface_type`、`calling_party`、`called_party`、`service_context_id`、`granted_seconds`、`used_seconds`、`charging_type`

### Reservation 查询

查看 quota reservation 状态（active、settled、closed），排查 `data_reserved` 残留。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003" | jq .

# 按状态过滤
curl -s "http://127.0.0.17:9090/reservation-info?state=active" | jq .

# 组合过滤
curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003&state=active" | jq .

# 按 APN 和 session_id 过滤
curl -s "http://127.0.0.17:9090/reservation-info?apn=internet&page=0&page_size=20" | jq .
```

可过滤字段：`imsi`、`state`、`apn`、`session_id`、`page`、`page_size`

### Usage 查询

查看 CCR-I/U/T/E usage record、扣费记录、IMS free usage、SMS event usage。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/usage-info?imsi=417010000000003" | jq .

# 按 APN 过滤
curl -s "http://127.0.0.17:9090/usage-info?imsi=417010000000003&apn=internet" | jq .

# 按 cc_request_type 过滤
curl -s "http://127.0.0.17:9090/usage-info?cc_request_type=UPDATE&page=0&page_size=20" | jq .

# 按 charged 过滤
curl -s "http://127.0.0.17:9090/usage-info?charged=true&page=0&page_size=20" | jq .

# 按 interface_type 过滤（Ro IMS 语音 usage）
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro" | jq .

# Ro CCR-U usage 过滤
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro&cc_request_type=UPDATE" | jq .

# SMS event usage 过滤
curl -s "http://127.0.0.17:9090/usage-info?charging_type=sms_event" | jq .

# SMS event usage 按 interface_type 过滤
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro&charging_type=sms_event" | jq .
```

可过滤字段：`imsi`、`apn`、`session_id`、`cc_request_type`、`charged`、`interface_type`、`page`、`page_size`

Ro usage 输出额外字段：`interface_type`、`service_context_id`、`granted_seconds`、`used_seconds`

### Event 查询

查看余额调整、周期重置等运维审计事件。

```bash
# 按 IMSI 查询
curl -s "http://127.0.0.17:9090/event-info?imsi=417010000000003" | jq .

# 按事件类型过滤
curl -s "http://127.0.0.17:9090/event-info?type=cycle_reset" | jq .
curl -s "http://127.0.0.17:9090/event-info?type=balance_adjust" | jq .

# 按操作人过滤
curl -s "http://127.0.0.17:9090/event-info?operator=admin&page=0&page_size=20" | jq .
```

可过滤字段：`imsi`、`type`、`action`、`operator`、`page`、`page_size`

### Billing Check 查询

账务一致性检查（只读，不修复数据库）。

```bash
# 全量检查
curl -s "http://127.0.0.17:9090/billing-check" | jq .

# 按 IMSI 检查
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq .
```

检查项（与 `ocs-check-billing.js` 一致）：

| 检查项 | 说明 |
|--------|------|
| `balance_invariant` | `data_total == data_used + data_reserved + data_available` + voice invariant + sms invariant |
| `subscriber_balance` | subscriber/balance 对应关系 |
| `active_reservation_session` | active reservation 必须有 active session |
| `closed_session_no_active_reservation` | closed session 不应有 active reservation |
| `reservation_sum` | active reservation sum == balance.data_reserved |
| `usage_idempotency` | usage_records 幂等唯一性 |
| `reservation_idempotency` | reservation 幂等唯一性 |
| `ims_apn_free` | IMS APN charged=false |

返回字段：`ok`（true/false）、`errors`、`warnings`、`checks[]`、`generated_at`

**注意**：`/billing-check` 只做检查，不会修复数据库。需要修复时仍使用 `ocs-check-billing.js` 的 `OCS_FIX=1` 或人工处理。

### Reconciliation Engine

只读 Reconciliation Engine，比 `/billing-check` 更全面的账务一致性检查。

```bash
# 单用户详细检查
curl -s "http://127.0.0.17:9090/reconciliation?imsi=417010000000003" | jq .

# 全局摘要
curl -s "http://127.0.0.17:9090/reconciliation" | jq .
```

与 `/billing-check` 的区别：

| 特性 | /billing-check | /reconciliation |
|------|-----------------|-----------------|
| Balance invariant | ✅ | ✅ |
| Reservation sum | ✅ | ✅ |
| Session state合法性 | ❌ | ✅ |
| Lifecycle Event完整性 | ❌ | ✅ |
| SAFE/SESSION_ONLY Event检查 | ❌ | ✅ |
| Usage idempotency | ✅ | ✅ |
| Usage值合法性 | ❌ | ✅ |
| Gy/Ro/SMS特定检查 | 部分 | ✅ |
| Anomaly ID稳定性 | ❌ | ✅（SHA-256） |
| 全局摘要 | ❌ | ✅ |

**注意**：`/reconciliation` 只做检查，不修复数据库。

### Tariff Info 查询

查看 tariff plans 与 tariff rules（只读，不修改 tariff plan）。

```bash
# 查看所有 tariff rules
curl -s "http://127.0.0.17:9090/tariff-info" | jq .

# 按 plan_id 查询
curl -s "http://127.0.0.17:9090/tariff-info?plan_id=plan_default_10gb" | jq .

# 按 rule_id 查询
curl -s "http://127.0.0.17:9090/tariff-info?rule_id=internet_rg1001_si1" | jq .

# 按 APN 查询
curl -s "http://127.0.0.17:9090/tariff-info?apn=internet" | jq .
curl -s "http://127.0.0.17:9090/tariff-info?apn=ims" | jq .

# 按 charging_type 查询
curl -s "http://127.0.0.17:9090/tariff-info?charging_type=data_volume" | jq .
curl -s "http://127.0.0.17:9090/tariff-info?charging_type=free" | jq .

# 按 rating_group / service_identifier 查询
curl -s "http://127.0.0.17:9090/tariff-info?rating_group=1001" | jq .
curl -s "http://127.0.0.17:9090/tariff-info?service_identifier=2" | jq .

# 分页
curl -s "http://127.0.0.17:9090/tariff-info?page=0&page_size=1" | jq .
curl -s "http://127.0.0.17:9090/tariff-info?page=1&page_size=1" | jq .
```

可过滤字段：`plan_id`、`rule_id`、`apn`、`charging_type`、`rating_group`、`service_identifier`、`page`、`page_size`

返回字段：`plan_id`、`plan_status`、`rule_id`、`apn`、`rating_group`、`service_identifier`、`charging_type`、`quota_per_grant`、`validity_time`、`volume_threshold`、`priority`、`rule_status`、`created_at`、`updated_at`

**注意**：该接口只读，不修改 tariff plan。规则变更请使用 `ocs-manage-tariff.js`。

### Tariff Check 一致性检查

检查 tariff plan / tariff rules 一致性（只读，不修改 tariff plan）。

与 `ocs-manage-tariff.js` 的 `check_rules` 检查项对齐，但通过 HTTP 访问，无需 mongosh。

```bash
# 检查所有 tariff plans
curl -s "http://127.0.0.17:9090/tariff-check" | jq .

# 检查单个 plan
curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq .
```

返回格式：

```json
{
  "tariff_check": {
    "ok": true,
    "errors": 0,
    "warnings": 0,
    "scope": { "plan_id": "plan_default_10gb" },
    "checks": [
      { "name": "plan_exists", "status": "ok", "errors": 0, "warnings": 0 },
      { "name": "rule_id_unique", "status": "ok", "errors": 0, "warnings": 0 },
      { "name": "default_internet_rule", "status": "ok", "errors": 0, "warnings": 0 },
      ...
    ],
    "generated_at": "2026-07-14T00:00:00Z"
  }
}
```

检查项：

| 检查项 | 说明 |
|--------|------|
| `plan_exists` | plan_id 存在 |
| `rule_id_unique` | rule_id 无重复 |
| `apn_exists` | apn 不为空 |
| `charging_type_valid` | charging_type 为 data_volume 或 free 或 voice_time 或 sms_event |
| `data_volume_fields` | data_volume 规则 quota_per_grant>0, validity_time>0, volume_threshold>=0 |
| `rating_group` | rating_group >= 0 |
| `service_identifier` | service_identifier >= 0 |
| `priority_numeric` | priority 为数字 |
| `default_internet_rule` | 存在 active internet data_volume 规则 |
| `default_ims_rule` | 存在 active ims free 规则 |
| `no_duplicate_match` | 无重复 (apn+rating_group+service_identifier) |
| `disabled_rules` | disabled 规则 warning |

`ok=false` 表示存在 error 级别问题。warning 不影响 ok。

**注意**：该接口只读，不修改 tariff plan。与 `ocs-manage-tariff.js check_rules` 结果一致。

### 分页参数

所有 list endpoint 支持分页：

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `page` | 0 | 页码（从 0 开始） |
| `page_size` | 100 | 每页数量（最大建议 500） |

```bash
curl -s "http://127.0.0.17:9090/usage-info?page=0&page_size=20" | jq .
```

### 只读接口与写操作边界

| 操作类型 | 方式 | 说明 |
|----------|------|------|
| 只读查询 | `curl http://127.0.0.17:9090/...` | 不修改数据库 |
| 用户初始化 | `mongosh ... ocs-seed-subscriber.js` | 写入 subscriber/balance/plan |
| 周期重置 | `mongosh ... ocs-reset-cycle.js` | 重置余额，需 `OCS_CONFIRM_RESET=1` |
| 余额调整 | `mongosh ... ocs-adjust-balance.js` | 充值/扣减，需 `OCS_CONFIRM_ADJUST=1` |
| 账务检查/修复 | `mongosh ... ocs-check-billing.js` | 默认只读，`OCS_FIX=1` 修复 |
| Tariff 管理 | `mongosh ... ocs-manage-tariff.js` | 查看/校验/新增/禁用规则，需 `OCS_CONFIRM_TARIFF=1` |
| Session 清理 | `mongosh ... ocs-session-cleanup.js` | 单 session plan/apply 清理，需 `allow_manual_cleanup=true` |
| 审计补录 | `mongosh ... ocs-record-manual-reconciliation-audit.js` | retroactive audit-only event，不修改余额 |

**不要通过 metrics endpoint 直接修改数据库。**

### 推荐排障流程

```text
1. curl /ocs-info                              — 确认 ocsd 健康
2. curl /metrics                                — 确认 metrics server 正常
3. curl /balance-info?imsi=...                  — 查看余额与 invariant_ok
4. curl /reservation-info?imsi=...&state=active — 查看 data_reserved 来源
5. curl /session-info?imsi=...&state=active     — 查看 active session
6. curl /usage-info?imsi=...                    — 查看扣费记录
7. curl /event-info?imsi=...                    — 查看运维审计
8. curl /tariff-info                            — 查看 tariff rules
9. curl /tariff-check?plan_id=...               — 检查 tariff 规则一致性
10. curl /billing-check?imsi=...                — 做账务一致性检查
10. 如需修复，再使用 mongosh 运维脚本
```

### 安全注意事项

1. metrics endpoint 默认只监听 `127.0.0.17`，不应暴露公网
2. 该接口没有设计为公网管理 API
3. 写操作必须走带审计的 mongosh 脚本
4. 执行 reset/adjust 前先确认 active reservation
5. 执行真实写操作后必须运行 `/billing-check` 或 `ocs-check-billing.js`

---

## 相关 MongoDB Collection

| Collection | 用途 |
|------------|------|
| `ocs_subscribers` | 用户信息 |
| `ocs_balances` | 余额（流量额度） |
| `ocs_tariff_plans` | 套餐计划 |
| `ocs_sessions` | Diameter Gy 会话 |
| `ocs_usage_records` | 流量使用记录 |
| `ocs_reservations` | quota 预留记录 |
| `ocs_events` | 审计事件（cycle_reset, balance_adjust, session_lifecycle_close, manual_balance_reconciliation_audit） |

---

## Session Lifecycle IMSI Scope

Automatic cleanup 支持三种 IMSI 范围模式：

| 模式 | 配置 | 行为 |
|------|------|------|
| `deny_all` | `scope.automatic_imsi_mode: deny_all` | 拒绝所有 Automatic Cleanup |
| `allowlist` | `scope.automatic_imsi_mode: allowlist` + `scope.automatic_imsi_allowlist: [...]` | 仅允许列表中的 IMSI |
| `all` | `scope.automatic_imsi_mode: all` | 所有满足其他门禁的用户均可进入 |

默认值：`deny_all`（最安全）

Manual Cleanup 不受 Scope 影响。

---

## POLICY_DISABLED / POLICY_AUTOMATIC_DISABLED

当 Policy 被禁用时，对应的 Cleanup Decision 会被降级为 `BLOCKED`：

| 场景 | blocked_reason | 说明 |
|------|---------------|------|
| `session_only.enabled=false` | `POLICY_DISABLED` | SESSION_ONLY 决策被禁用 |
| `safe.enabled=false` | `POLICY_DISABLED` | SAFE 决策被禁用 |
| `orphan_reconcile.enabled=false` | `POLICY_DISABLED` | ORPHAN 决策被禁用 |
| `session_only.automatic=false` | `POLICY_AUTOMATIC_DISABLED` | SESSION_ONLY 自动清理被禁用（仅 EXECUTE domain） |

**OBSERVE/EXECUTE 隔离：**
- POLICY_AUTOMATIC_DISABLED 只影响 EXECUTE domain。
- OBSERVE domain（dry-run）不需要 `automatic=true`，可以继续跟踪 Confirmation。

**Confirmation 语义：**
- POLICY_DISABLED / POLICY_AUTOMATIC_DISABLED 会清除对应的 Confirmation Entry。
- 重新启用后，Confirmation 从 1 开始重新计数。

---

## initial_periodic_delay

`advanced.initial_periodic_delay` 控制 OCS 启动后第一次 Periodic scan 的延迟时间（秒）。

**目的：** 避免 OCS 启动后 Diameter peer 尚未建链时，误判 session 为 stale。

**默认值：** 300 秒

**配置路径：** `session_lifecycle.advanced.initial_periodic_delay`

**语义：**
- Startup scan（domain=NONE）立即执行，不受此参数影响。
- 第一次 Periodic scan 延迟 `initial_periodic_delay` 秒后执行。
- 后续 Periodic scan 按 `scan.interval` 间隔执行。
- 此参数只控制调度时间，不改变 Confirmation 语义。

---

## max_per_scan 执行预算

**配置路径：** `session_lifecycle.execution.max_per_scan`

**默认值：** 1

**语义：** 每次 Periodic invocation 的 Claim/Write 硬上限。

**关键行为：**
- 全局单轮限制，覆盖所有 IMSI、APN、Decision
- 不是 Confirmation 候选数量限制（所有候选仍会被评估和跟踪）
- 已确认但预算不足的候选进入 `DEFERRED_MAX_PER_SCAN`
- Deferred 候选下一轮重新验证 Fingerprint，未变化则保持 confirmed
- Dry-run 模式不受限制，仍观察和报告所有候选

**扫描汇总日志：**
```
attempted=1 claimed=1 processed=1 failed=0 deferred=5 max_per_scan=1
```

| 字段 | 含义 |
|------|------|
| `attempted` | 预算内尝试 Claim 的候选数 |
| `claimed` | Claim 成功的候选数 |
| `processed` | 完成 Event 写入的候选数 |
| `failed` | Claim 失败的候选数 |
| `deferred` | 因预算不足被延迟的候选数 |

**Billing 灰度前置条件：** 任何生产 Automatic 灰度开始前必须满足 `billing-check ok=true`（`data_reserved == active_reservation_sum` 且 `data_invariant=true`），使用 `state:"active"` 过滤 Reservation。

## Activation Budget（Activation 级累计上限）

**配置路径：** `session_lifecycle.execution.activation_budget`

**默认值：** `mode=limited`, `max_cleanup_attempts=1`

**语义：** 一次 Automatic EXECUTE Activation 窗口内的总 Claim Attempt 上限。

**配置：**
```yaml
execution:
  activation_budget:
    mode: limited           # limited | unlimited
    max_cleanup_attempts: 1 # 仅 mode=limited 时生效
```

**关键行为：**
- `mode=limited`：累计 Claim Attempt 达到上限后，后续候选标记为 `DEFERRED_ACTIVATION_BUDGET_EXHAUSTED`
- `mode=unlimited`：不限制 Activation 内的 Claim Attempt 数量
- Claim 失败也消耗 Budget（`activation_attempted++` 在 Claim 之前执行）
- 新 Activation 重置计数器并清除 EXECUTE Confirmation
- 进程生命周期级：不持久化跨进程状态，OCS restart 创建新 Activation

**Activation 生命周期：**
- 开始：OCS 进入 automatic EXECUTE 模式
- 结束：automatic 关闭 / dry_run 开启 / scan.interval=0 / 进程退出 / 配置变化

**与 max_per_scan 的关系：**
```text
max_per_scan:     每次 Periodic invocation 的 Claim/Write 硬上限（单轮限制）
activation_budget: 一次 Activation 窗口的累计 Claim Attempt 上限（跨轮限制）
两者同时生效：任一预算耗尽 → 候选被 Deferred
```

**配置校验：**
| 配置 | 结果 |
|------|------|
| `mode=limited` + `max_cleanup_attempts >= 1` | 合法 |
| `mode=limited` + `max_cleanup_attempts = 0` | FATAL |
| `mode=limited` + `max_cleanup_attempts < 0` | FATAL |
| `mode=unlimited` | 合法 |
| `mode=invalid` | FATAL |

**Metrics：**
| Metric | 说明 |
|--------|------|
| `ocs_gy_lifecycle_activation_attempted_total` | Activation 内累计 Claim Attempt |
| `ocs_gy_lifecycle_activation_processed_total` | Activation 内累计成功 Cleanup |
| `ocs_gy_lifecycle_activation_failed_total` | Activation 内累计 Claim 失败 |
| `ocs_gy_lifecycle_activation_budget_exhausted_total` | Activation Budget 耗尽次数 |

---

## 22. Deterministic Candidate Ordering

### Sort Contract

Lifecycle candidates are sorted **before** `max_per_scan` and Activation Budget are applied:

| Priority | Key | Direction | Rationale |
|----------|-----|-----------|-----------|
| Primary | Classification severity | VERY_STALE → STALE | Most urgent first |
| Secondary | `last_activity_at` | ASC (oldest first) | Longest idle first |
| Tertiary | `Session-Id` | ASC | Deterministic tie-breaker |

### Implementation

- `session-lifecycle.c`: `candidate_compare()` comparator via `qsort()`
- Two-pass architecture: Pass 1 builds all plans → `qsort()` → Pass 2 executes
- Sorting happens **before** budget consumption
- Does **not** depend on MongoDB natural order or insertion order

### Canonical Activity Field

`last_update_at` is the canonical "last activity" field. Falls back to `started_at` if absent.

---

## 23. Production Support Levels

### SAFE Automatic

| Aspect | Status |
|--------|--------|
| SAFE + IMSI allowlist + max_per_scan + limited budget | **Supported** |
| SAFE unlimited unattended | **Not Supported** |
| SAFE `all` mode | **Not Supported** |
| SAFE persistent budget across restart | **Not Supported** |

Restart creates new Activation with new budget (process-lifecycle scoped).

### SESSION_ONLY Automatic

| Aspect | Status |
|--------|--------|
| SESSION_ONLY + allowlist + max_per_scan | **Supported** |
| SESSION_ONLY long-running automatic | **Supported** |
| SESSION_ONLY `all` mode | **Not Supported** |

SESSION_ONLY does not modify Reservation/Balance/Usage — safe for long-running automatic.

### ORPHAN Reconcile

| Aspect | Status |
|--------|--------|
| ORPHAN manual/recovery | **Supported** |
| ORPHAN automatic | **Not Supported** (config validation rejects `automatic: true`) |

```yaml
orphan_reconcile:
  enabled: false
  automatic: false    # must be false — automatic=true is FATAL
```

---

## 24. Metrics: Family vs Series

| Metric | Meaning |
|--------|---------|
| `metric_family_count` | Registered metric families (fixed per build) |
| `active_series_count` | Active time series (dynamic, varies with label cardinality) |

Baseline: `metric_family_count = 43`

`active_series_count` varies based on active label combinations (IMSI, APN, decision type, etc.).

---

## 25. Recovery Stage Model

Cleanup pipeline uses stage-based recovery:

| Stage | Recovery Behavior |
|-------|-------------------|
| CLAIMED | Resume from reservation release |
| RESERVATION_CLOSED | Skip reservation release, proceed to balance update |
| BALANCE_UPDATED | Skip balance update, proceed to session close |
| SESSION_CLOSED | Skip session close, proceed to event write |
| EVENT_WRITTEN | Terminal — no further action |

Each step is idempotent. Crash at any stage → re-scan detects `cleanup_stage` → resumes from correct point.
