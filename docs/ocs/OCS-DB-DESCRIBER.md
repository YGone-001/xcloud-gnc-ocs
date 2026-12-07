# OCS MongoDB Collections 完整说明

> 本文档描述 xCloud OCS（Online Charging System）使用的全部 7 个 MongoDB Collection，
> 包括每个字段的 BSON 类型、含义、读写时机、生命周期和 Collection 间关系。
>
> **当前版本**：覆盖 Gy 数据计费 + Ro IMS 语音计费 + Ro SMS 事件计费 + 周期自动清理（阶段 33.3 完成）。

---

## 目录

1. [Collection 总览](#1-collection-总览)
   - [运维人员必须预置的数据](#11-运维人员必须预置的数据)
2. [ocs_subscribers — 用户签约信息](#2-ocs_subscribers)
3. [ocs_balances — 用户余额](#3-ocs_balances)
4. [ocs_sessions — Diameter 会话](#4-ocs_sessions)
5. [ocs_reservations — Quota 预留记录](#5-ocs_reservations)
6. [ocs_usage_records — 流量用量记录](#6-ocs_usage_records)
7. [ocs_tariff_plans — 资费计划与规则](#7-ocs_tariff_plans)
8. [ocs_events — 审计事件](#8-ocs_events)
9. [ocs_config — OCS 运行时配置](#9-ocs_config)
   - [ocs_charging_operations](#91-ocs_charging_operations--sms-计费操作台账)
10. [Collection 关系图](#10-collection-关系图)
11. [余额不变量（Invariant）](#11-余额不变量)
12. [幂等机制](#12-幂等机制)
13. [已知字段命名不一致](#13-已知字段命名不一致)

---

## 1. Collection 总览

| Collection | 用途 | 数据来源 | 典型文档数 |
|---|---|---|---|
| `ocs_tariff_plans` | 资费计划与内嵌规则 | ⚠️ **运维预置** | = 计划数 |
| `ocs_subscribers` | 用户签约信息 | ⚠️ **运维预置** | = UE 数 |
| `ocs_balances` | 用户余额（流量/金额） | ⚠️ **运维预置** + OCS 运行时更新 | = UE 数 |
| `ocs_sessions` | Diameter Gy 会话 | OCS 运行时自动创建 | = 活跃会话数 |
| `ocs_reservations` | Quota 预留记录 | OCS 运行时自动创建 | = 活跃预留数 |
| `ocs_usage_records` | 流量用量快照 | OCS 运行时自动创建 | = CCR-U/T 总数 |
| `ocs_events` | 审计事件日志 | 运维工具 / OCS 运行时写入 | 持续增长 |
| `ocs_config` | OCS 运行时配置快照 | OCS 启动时写入 | = 1 |
| `ocs_repair_operations` | Repair engine 操作记录 | Repair engine 写入 | = repair 操作数 |
| `ocs_charging_operations` | Ro SMS 计费操作台账 | OCS 运行时自动创建 | 持续增长（可归档） |

---

## 1.1 运维人员必须预置的数据

> **重要**：OCS 启动后不会自动创建任何用户数据。如果 `ocs_subscribers`、`ocs_balances`、`ocs_tariff_plans`
> 三个 Collection 为空，OCS 收到 CCR-I 时会因找不到用户/余额/资费规则而直接拒绝授权。

以下 3 个 Collection 必须在 UE 开始计费会话**之前**由运维人员写入数据：

### 必须预置的 Collection 及顺序

```
第 1 步：ocs_tariff_plans     ← 先定义资费计划和规则
第 2 步：ocs_subscribers       ← 再创建用户签约，关联 plan_id
第 3 步：ocs_balances          ← 最后为用户分配流量余额
```

**为什么是这个顺序？**

- `ocs_subscribers.plan_id` 引用 `ocs_tariff_plans.plan_id`，如果计划不存在，用户签约无意义
- `ocs_balances.imsi` 与 `ocs_subscribers.imsi` 一一对应，没有签约的用户不应有余额
- OCS 处理 CCR-I 时的查找链路：`subscribers(plan_id)` → `tariff_plans(rules)` → `balances(available)`

### 快速预置示例（mongosh）

```javascript
// ========== 第 1 步：创建资费计划 ==========
db.ocs_tariff_plans.insertOne({
    plan_id: "plan_default",
    status: "active",
    quota_per_grant: NumberLong("10485760"),   // 默认每次授权 10MB
    validity_time: 300,                         // 默认授权有效期 300 秒
    volume_threshold: NumberLong("8388608"),    // 默认 8MB 时触发 CCR-U
    rules: [
        {
            rule_id: "internet_rg1001_si1",
            apn: "internet",
            rating_group: NumberLong("1001"),
            service_identifier: NumberLong("1"),
            charging_type: "data_volume",
            unit: "bytes",
            quota_per_grant: NumberLong("10485760"),
            validity_time: 300,
            volume_threshold: NumberLong("8388608"),
            priority: 100,
            status: "active"
        },
        {
            rule_id: "ims_default",
            apn: "ims",
            rating_group: NumberLong("0"),
            service_identifier: NumberLong("0"),
            charging_type: "free",
            unit: "bytes",
            quota_per_grant: NumberLong("0"),
            validity_time: 0,
            volume_threshold: NumberLong("0"),
            priority: 200,
            status: "active"
        },
        {
            rule_id: "voice_rg3001_si1",
            apn: "ims",
            rating_group: NumberLong("3001"),
            service_identifier: NumberLong("1"),
            charging_type: "voice_time",
            unit: "seconds",
            quota_per_grant: NumberLong("60"),
            validity_time: 300,
            volume_threshold: NumberLong("0"),
            priority: 90,
            status: "active"
        },
        {
            rule_id: "sms_rg4001_si1",
            apn: "ims",
            rating_group: NumberLong("4001"),
            service_identifier: NumberLong("1"),
            charging_type: "sms_event",
            unit: "events",
            quota_per_grant: NumberLong("1"),
            validity_time: 0,
            volume_threshold: NumberLong("0"),
            priority: 100,
            status: "active"
        }
    ],
    created_at: new Date(),
    updated_at: new Date()
});

// ========== 第 2 步：创建用户签约 ==========
db.ocs_subscribers.insertOne({
    imsi: "001010000000001",
    msisdn: "963932000001",
    status: "active",
    plan_id: "plan_default",
    created_at: new Date(),
    updated_at: new Date()
});

// ========== 第 3 步：分配流量余额 ==========
db.ocs_balances.insertOne({
    imsi: "001010000000001",
    data_total: NumberLong("10737418240"),    // 10GB 套餐总量
    data_used: NumberLong("0"),
    data_reserved: NumberLong("0"),
    data_available: NumberLong("10737418240"), // 初始可用 = 总量
    voice_total: NumberLong("3600"),           // 1小时语音
    voice_used: NumberLong("0"),
    voice_reserved: NumberLong("0"),
    voice_available: NumberLong("3600"),       // 初始可用 = 总量
    sms_total: NumberLong("100"),              // 100条短信
    sms_used: NumberLong("0"),
    sms_available: NumberLong("100"),          // 初始可用 = 总量
    version: NumberLong("1"),
    updated_at: new Date()
});
```

### 预置后验证

```javascript
// 验证 3 个 Collection 都有数据
print("tariff_plans:", db.ocs_tariff_plans.count());
print("subscribers: ", db.ocs_subscribers.count());
print("balances:    ", db.ocs_balances.count());

// 验证用户关联正确
var sub = db.ocs_subscribers.findOne({ imsi: "001010000000001" });
var plan = db.ocs_tariff_plans.findOne({ plan_id: sub.plan_id });
print("user plan:", sub.plan_id, "→ rules:", plan.rules.length);

// 验证余额不变量
var bal = db.ocs_balances.findOne({ imsi: "001010000000001" });
print("data_invariant:", bal.data_total == bal.data_used + bal.data_reserved + bal.data_available);
print("voice_invariant:", bal.voice_total == bal.voice_used + bal.voice_reserved + bal.voice_available);
print("sms_invariant:", bal.sms_total == bal.sms_used + bal.sms_available);
```

### 不需要运维预置的 Collection

以下 4 个 Collection 由 OCS 在处理 Diameter CCR 消息时**自动创建和维护**，运维人员无需手动写入：

| Collection | 自动生成时机 | 运维可做的操作 |
|---|---|---|
| `ocs_sessions` | CCR-I 到达时自动插入 | 可查询、不可手动修改 |
| `ocs_reservations` | CCR-I/U 授权时自动插入 | 可查询、不可手动修改 |
| `ocs_usage_records` | 每次 CCR-U/T 自动插入 | 可查询、不可手动修改 |
| `ocs_events` | 运维工具操作时自动写入 | 只读审计日志 |
| `ocs_config` | OCS 启动时自动写入 | 只读配置快照 |

> **警告**：手动修改 `ocs_sessions` / `ocs_reservations` / `ocs_usage_records` 可能导致余额不变量破坏、
> 幂等机制失效、或会话状态不一致。这些数据只应由 OCS 进程管理。
>
> **Session Lifecycle Scanner 读取说明**：OCS 内置的 session lifecycle scanner 在启动扫描（startup_scan）
> 期间会以只读模式读取 `ocs_sessions`、`ocs_reservations` 和 `ocs_balances` 三个 collection，
> 用于检测 stale session、orphan reservation 和 balance invariant 问题。当 dry_run=true 时，
> scanner 不写入任何数据；仅在 dry_run=false 时才会对检测到的问题 session/reservation 执行清理操作。

---

## 2. ocs_subscribers — ⚠️ 运维预置

**用途**：存储用户签约信息，将 IMSI 关联到资费计划。

**数据来源**：运维人员在 UE 接入前预置。OCS 不会自动创建。

**写入时机**：运维工具预置（`ocs-adjust-balance.js`、手动 mongosh）。

**读取时机**：CCR-I 时查找用户 plan_id → 决定使用哪套 tariff rules。

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `imsi` | string | ✓ | 用户唯一标识（IMSI） | `"001010000000001"` |
| `msisdn` | string | | 用户电话号码（MSISDN） | `"963932000001"` |
| `status` | string | ✓ | 用户状态 | `"active"` / `"suspended"` |
| `plan_id` | string | ✓ | 关联的资费计划 ID，指向 `ocs_tariff_plans.plan_id` | `"plan_default"` |
| `created_at` | string | | 创建时间（ISO 8601） | `"2026-07-12T10:00:00Z"` |
| `updated_at` | string | | 最后更新时间 | `"2026-07-12T10:00:00Z"` |

### Mongosh 查询示例

```javascript
// 查找单个用户
db.ocs_subscribers.findOne({ imsi: "001010000000001" })

// 列出所有活跃用户
db.ocs_subscribers.find({ status: "active" })
```

---

## 3. ocs_balances — ⚠️ 运维预置 + OCS 运行时更新

**用途**：存储用户的流量余额，是 OCS 计费的核心数据。

**数据来源**：运维人员在 UE 接入前预置初始余额。OCS 运行时通过 CCR 自动更新。

**写入时机**：
- 初始预置（运维工具）
- CCR-U：`settle_active_reservation` 扣减已用流量
- CCR-T：最终结算
- CCR-I/U：`reserve_quota` 将流量从 available 移到 reserved
- 运维工具：`ocs-adjust-balance.js` 直接调整

**读取时机**：每次 CCR 到达时读取余额判断可授权量。

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `imsi` | string | ✓ | 用户唯一标识 | `"001010000000001"` |
| `data_total` | int64 | ✓ | 套餐总流量（字节） | `10737418240`（10GB） |
| `data_used` | int64 | ✓ | 已消耗流量（字节） | `5242880` |
| `data_reserved` | int64 | ✓ | 已预留但未使用的流量（字节） | `10485760` |
| `data_available` | int64 | ✓ | 剩余可用流量（字节） | `10726932480` |
| `voice_total` | int64 | | 语音总额度（秒） | `3600`（1小时） |
| `voice_used` | int64 | | 语音已使用（秒） | `120` |
| `voice_reserved` | int64 | | 语音已预留（秒） | `60` |
| `voice_available` | int64 | | 语音可用额度（秒） | `3420` |
| `sms_total` | int64 | | SMS 总条数 | `100` |
| `sms_used` | int64 | | SMS 已使用条数 | `5` |
| `sms_available` | int64 | | SMS 可用条数 | `95` |
| `version` | int64 | | 乐观锁版本号，每次更新 +1 | `5` |
| `updated_at` | string | | 最后更新时间 | `"2026-07-12T10:30:00Z"` |
| `settle_tokens` | array<string> | | Gy 结算进行中标记（见下文） | `["64b7f0c2a1d3e4f5a6b7c8d9"]` |
| `sms_pending_debits` | array<string> | | Ro SMS 已扣费但未关闭的操作 ID（见下文） | `["a1b2…"]` |

#### 结算进行中标记 `settle_tokens`

Gy 结算（`ocs_db_settle_active_reservation`）把余额增量写入与 reservation 状态更新拆成
两次单文档写。为消除"余额已扣、reservation 仍是 active"时的重复扣费，余额文档记录**正在
结算中**的 reservation `_id`：

```
$inc  { data_used: debit, data_reserved: -reserved, data_available: +released }
$push { settle_tokens: <reservation_id> }
查询条件：{ imsi: <imsi>, settle_tokens: { $ne: <reservation_id> } }
结算完成后：$pull { settle_tokens: <reservation_id> }
```

- 该数组**不是**历史记录，没有容量上限：条目只存在于"已扣余额、尚未把 reservation 置为
  settled"的窗口内，窗口结束即删除，因此不会被后续结算挤出。
- 同一次结算重试时 token 不变，更新匹配 0 条 → 不会二次扣费；无论之后发生过多少次其它
  reservation 的结算，最早那笔仍受保护（有专门回归测试）。
- 只有崩溃发生在"置 settled"与"$pull"之间才会残留一条无效果条目：reservation 已是
  settled，任何路径都不会再查询它；可由运维工具安全清理。
- 该字段只由 OCS 写入，运维工具无需维护，可安全缺席。

#### SMS 扣费标记 `sms_pending_debits`

Ro SMS 事件计费采用"操作台账 + 余额标记"两段式，见 `ocs_charging_operations`：

```
扣费：{ imsi, sms_available >= n, sms_pending_debits != op_id }
      $inc { sms_used: +n, sms_available: -n }
      $push { sms_pending_debits: op_id }
完成：$pull { sms_pending_debits: op_id }
退款：{ imsi, sms_pending_debits: op_id }
      $inc { sms_used: -n, sms_available: +n }
      $pull { sms_pending_debits: op_id }
```

- 扣费"最多一次"：标记已存在时条件更新匹配 0 条，重试不会二次扣费。
- 退款绑定原始扣费：条件要求**本操作**的标记存在，`$pull` 消费掉标记，因此同一笔扣费
  最多退一次，不可能退到别人的消费。
- 标记生命周期 = 操作未终结期间；完成后删除，不会无界增长。

### 核心不变量

```
data_total = data_used + data_reserved + data_available
voice_total = voice_used + voice_reserved + voice_available
sms_total = sms_used + sms_available
```

这三个等式在任何时刻都必须成立。可通过 `/balance-info` 端点验证（`invariant_ok` 字段）。

### 流量流转过程

```
┌─────────────┐
│ data_total  │  ← 套餐总量（固定）
└──────┬──────┘
       │
       ├── data_used      ← 已消费（只增不减，除非周期重置）
       ├── data_reserved  ← 当前活跃会话预留（CCR-I/U 增加，CCR-T 减少）
       └── data_available ← 真正可分配的余额
```

**CCR-I 流程**：
1. 读取 `data_available`
2. `grant = min(quota_per_grant, data_available)`
3. `data_available -= grant`, `data_reserved += grant`
4. 插入 `ocs_reservations` 文档

**CCR-U 流程**：
1. 结算上一次 reservation：`data_reserved -= reserved`, `data_used += used`, `data_available += (reserved - used)`
2. 预留新 grant（同 CCR-I）

**CCR-T 流程**：
1. 最终结算：同 CCR-U 结算
2. 关闭 reservation 文档

### Mongosh 查询示例

```javascript
// 查找用户余额
db.ocs_balances.findOne({ imsi: "001010000000001" })

// 验证不变量
var b = db.ocs_balances.findOne({ imsi: "001010000000001" });
var sum = b.data_used + b.data_reserved + b.data_available;
print("invariant_ok:", sum == b.data_total);
```

---

## 4. ocs_sessions — OCS 运行时自动创建

**用途**：记录 Diameter Gy 会话的生命周期，从 CCR-I 到 CCR-T。

**数据来源**：OCS 处理 CCR-I 时自动创建，运维人员无需预置。

**写入时机**：
- CCR-I：插入新文档（state=active）
- CCR-U：更新 `cc_request_number`、`used_total`、`last_update_at`
- CCR-T：设置 state=closed，增加 final used_total

**读取时机**：
- `/session-info` 端点
- CCR-U/T：查找已有会话
- `billing-check` 端点

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `session_id` | string | ✓ | Diameter Session-Id，全局唯一 | `"pgw.localdomain;123456;789"` |
| `imsi` | string | ✓ | 用户 IMSI | `"001010000000001"` |
| `apn` | string | ✓ | 接入点名称 | `"internet"` |
| `state` | string | ✓ | 会话状态 | `"active"` / `"closing"` / `"closed"` |
| `cc_request_number` | int32 | ✓ | 最后处理的 CC-Request-Number | `2` |
| `granted_total` | int64 | ✓ | 累计授权流量（字节） | `31457280` |
| `used_total` | int64 | ✓ | 累计已用流量（字节） | `20971520` |
| `rating_group` | int64 | | Rating-Group ID | `1001` |
| `service_identifier` | int64 | | Service-Identifier | `1` |
| `tariff_rule_id` | string | | 匹配到的资费规则 ID | `"internet_rg1001_si1"` |
| `interface_type` | string | | 接口类型 | `"gy"` / `"ro"` |
| `calling_party` | string | | Ro: 主叫 SIP URI | `"sip:963932000003@ims..."` |
| `called_party` | string | | Ro: 被叫 SIP URI | `"sip:963932000002@ims..."` |
| `service_context_id` | string | | Ro: Service-Context-Id | `"ext.001.417.8.32260@3gpp.org"` |
| `granted_seconds` | int64 | | Ro: 累计授权秒数 | `180` |
| `used_seconds` | int64 | | Ro: 累计使用秒数 | `123` |
| `charging_type` | string | | 计费类型 | `"data_volume"` / `"free"` / `"voice_time"` / `"sms_event"` |
| `started_at` | string | ✓ | 会话开始时间（ISO 8601） | `"2026-07-12T10:00:00Z"` |
| `last_update_at` | string | ✓ | 最后更新时间 | `"2026-07-12T10:05:00Z"` |
| `closed_at` | string | | 会话关闭时间（仅 state=closed） | `"2026-07-12T10:30:00Z"` |
| `cleanup_token` | string | | 原子所有权令牌（手动 `ocs-session-cleanup.js` 或自动清理写入）。Set when session transitions from `"active"` to `"closing"`. Used as concurrency guard on all subsequent cleanup operations. | `"uuid-..."` |
| `cleanup_stage` | string | | 清理进度，用于崩溃恢复。Values: `"CLAIMED"` / `"RESERVATION_CLOSED"` / `"BALANCE_UPDATED"` / `"SESSION_CLOSED"` / `"EVENT_WRITTEN"` / `"RECOVERY_BLOCKED"` / `"ORPHAN_RESERVATION_INVALIDATED"` | `"CLAIMED"` |
| `cleanup_updated_at` | string | | `cleanup_stage` 最后更新时间（ISO-8601）。Used to detect stale closing sessions for recovery. | `"2026-07-13T10:05:00Z"` |
| `close_reason` | string | | 生命周期关闭原因。Values: `"INACTIVITY_TIMEOUT"` / `"MAX_LIFETIME"` / `"FUI_GRACE_TIMEOUT"` / `"ORPHAN_RESERVATION_RECONCILE"` | `"INACTIVITY_TIMEOUT"` |
| `cleanup_decision` | string | | 冻结的清理决策（Claim 时写入）。Resume 时使用此值而非重新计算。 | `"SESSION_ONLY"` / `"SAFE"` / `"ORPHAN_RESERVATION_RECONCILE"` |
| `cleanup_apn` | string | | 冻结的规范化 APN（Claim 时写入）。Resume 时验证当前 APN 必须与此一致。 | `"internet"` |
| `cleanup_apn_policy_name` | string | | 冻结的 APN 策略名（Claim 时写入）。 | `"session_only_apn_allowlist"` |
| `cleanup_apn_policy_version` | int32 | | 冻结的 APN 策略版本（Claim 时写入）。 | `2` |
| `cleanup_apn_allowed` | bool | | 冻结的 APN 允许状态（Claim 时写入）。 | `true` |
| `cleanup_plan_hash` | string | | 冻结的 Plan SHA-256 Hash（Claim 时写入）。用于 Resume 时验证。 | `"a400a313..."` |
| `cleanup_plan_version` | int32 | | 冻结的 Plan 版本号（Claim 时写入）。 | `1` |
| `cleanup_expected_last_update_at` | string | | 冻结的预期 last_update_at（Claim 时写入）。 | `"2026-07-25T00:00:00Z"` |
| `cleanup_expected_reservation_count` | int32 | | 冻结的预期 active reservation 数量（Claim 时写入）。 | `0` |
| `cleanup_expected_reserved_octets` | int64 | | 冻结的预期 reserved_octets（Claim 时写入）。 | `0` |
| `cleanup_expected_balance_version` | int64 | | 冻结的预期 balance version（Claim 时写入）。 | `1` |

注：C periodic worker 和 JS CLI 均在 Claim 成功后写入上述冻结字段。恢复路径使用 `cleanup_decision` 而非重新计算。

### 生命周期

```
CCR-I → insert (state=active)
CCR-U → update (cc_request_number++, used_total+=)
CCR-T → update (state=closed, closed_at)
手动清理 / 自动清理 → active → closing → closed
```

### 状态机

```
active ──→ closing    （原子 claim with cleanup_token）
closing ──→ closed    （after all cleanup steps complete）
closing ──→ closed    （via CCR-T, skips settlement, returns 2001）
```

**清理字段说明**：当 session 从 `active` 转入 `closing` 时，OCS 写入 `cleanup_token`（UUID，保证原子所有权）、`cleanup_stage`（跟踪清理进度）和 `cleanup_updated_at`（最后 stage 更新时间）。`close_reason` 记录生命周期关闭原因。

`cleanup_stage` 依次经过：`CLAIMED → RESERVATION_CLOSED → BALANCE_UPDATED → SESSION_CLOSED → EVENT_WRITTEN`。如果清理过程被中断，OCS 重启时根据 `cleanup_stage` 和 `cleanup_updated_at` 判断哪些步骤需要重做，并可能设置 `RECOVERY_BLOCKED` 状态。

CCR-T handler 检测到 `closing` 状态时会跳过重复释放，直接返回 2001，避免 double-release。

### Mongosh 查询示例

```javascript
// 查找活跃会话
db.ocs_sessions.find({ state: "active" })

// 查找正在清理中的会话
db.ocs_sessions.find({ state: "closing" })

// 查找 stale closing 会话（可能需要恢复）
db.ocs_sessions.find({ state: "closing", cleanup_updated_at: { $lt: new Date(Date.now() - 600000) } })

// 查找某用户所有会话
db.ocs_sessions.find({ imsi: "001010000000001" }).sort({ started_at: -1 })
```

---

## 5. ocs_reservations — OCS 运行时自动创建

**用途**：记录每次 Quota 预留的详细信息，支持预留→结算→关闭的完整生命周期。

**数据来源**：OCS 处理 CCR-I/U 时自动创建，运维人员无需预置。

**写入时机**：
- CCR-I / CCR-U：`reserve_quota()` 创建新文档（state=active）
- CCR-U：`settle_active_reservation()` 将上一个 active → settled
- CCR-T：`settle_active_reservation()` + `close_reservations_by_session()`

**读取时机**：
- `/reservation-info` 端点
- CCR-U：查找当前 active reservation 用于结算
- CCR-I 幂等检查：查找已存在的 reservation

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `session_id` | string | ✓ | 关联的 Diameter Session-Id | `"pgw.localdomain;123456;789"` |
| `imsi` | string | ✓ | 用户 IMSI | `"001010000000001"` |
| `apn` | string | ✓ | 接入点名称 | `"internet"` |
| `charging_type` | string | ✓ | 计费类型 | `"data_volume"` / `"voice_time"` |
| `interface_type` | string | | 接口类型 | `"gy"` / `"ro"` |
| `grant_cc_request_type` | string | ✓ | 本次授权对应的 CCR 类型 | `"INITIAL"` / `"UPDATE"` |
| `grant_cc_request_number` | int32 | ✓ | 本次授权对应的 CC-Request-Number | `0` |
| `reserved_octets` | int64 | | Gy: 预留的字节数 | `10485760` |
| `used_octets` | int64 | | Gy: 实际使用的字节数（结算时更新） | `8388608` |
| `granted_seconds` | int64 | | Ro: 授权秒数 | `60` |
| `settle_token` | string | | 结算身份（= 本 reservation `_id` 的十六进制），结算开始后写入 | `"64b7f0c2a1d3e4f5a6b7c8d9"` |
| `settle_state` | string | | 结算进度：`pending` / `applied` / `settled` / `recovery_required` | `"applied"` |
| `settle_used` | int64 | | 结算时记录的用量（重试复用，不再重算） | `150` |
| `settle_debit` | int64 | | 结算时记录的扣减量 | `150` |
| `settle_reserved` | int64 | | 结算时记录的预留量 | `200` |
| `settle_released` | int64 | | 结算时记录的释放量（负数表示超额补扣） | `50` |
| `settle_overuse` | int64 | | 超额使用量 | `0` |
| `used_seconds` | int64 | | Ro: 使用秒数 | `45` |
| `released_octets` | int64 | ✓ | 结算后释放回 available 的字节数 | `2097152` |
| `overuse_octets` | int64 | ✓ | 超出预留的使用量 | `0` |
| `result_code` | int32 | ✓ | Diameter Result-Code | `2001` |
| `granted_octets` | int64 | ✓ | 实际授权字节数（可能 < 请求量） | `10485760` |
| `validity_time` | int32 | | 授权有效期（秒） | `300` |
| `final_unit` | bool | | 是否为最后授权（余额不足时 true） | `false` |
| `final_unit_action` | int32 | | FUI 动作（0=TERMINATE） | `0` |
| `rating_group` | int64 | | Rating-Group ID | `1001` |
| `service_identifier` | int64 | | Service-Identifier | `1` |
| `tariff_rule_id` | string | | 匹配到的资费规则 ID | `"internet_rg1001_si1"` |
| `state` | string | ✓ | 预留状态 | `"active"` / `"settled"` / `"released"` / `"closed"` / `"orphaned"` |
| `created_at` | string | ✓ | 创建时间 | `"2026-07-12T10:00:00Z"` |
| `updated_at` | string | ✓ | 最后更新时间 | `"2026-07-12T10:05:00Z"` |
| `settled_at` | string | | 结算时间（state→settled 时写入） | `"2026-07-12T10:05:00Z"` |
| `closed_at` | string | | 关闭时间 | `"2026-07-12T10:30:00Z"` |
| `orphaned_at` | string | | 孤儿标记时间（state→orphaned 时写入） | `"2026-07-19T10:30:00Z"` |
| `orphan_reason` | string | | 孤儿原因 | `"NOT_REFLECTED_IN_BALANCE"` |
| `cleanup_token` | string | | orphan reconciliation 的 UUID 标识 | `"uuid-..."` |
| `original_reserved_octets` | int64 | | 孤儿标记前的原始 reserved_octets（审计用） | `10485760` |
| `balance_adjustment` | int64 | | orphan reconciliation 的 balance 调整量（始终为 0） | `0` |

### 状态机

```
active ──→ settled   （CCR-U/T 正常结算）
active ──→ released  （余额释放，未结算直接归还）
active ──→ closed    （CCR-T 关闭残留预留）
active ──→ orphaned  （orphan reservation reconciliation，元数据修复，不改 balance）
```

**orphaned 说明**：`orphaned` 表示该 reservation 是一个孤儿——未反映在 balance.data_reserved 中。balance.data_reserved 可能为 0（无 reservation 记录）或非零（其他 session 的 reservation 已记录，但本 session 的是 orphan）。orphan reconciliation 将 state 设为 orphaned，保留 `original_reserved_octets` 用于审计，`balance_adjustment=0`（不修改 balance）。orphaned reservation 不计入 active reservation sum（billing-check 和 lifecycle scanner 均按 `state="active"` 过滤）。

**分区校验**：orphan reconciliation 要求 `non_target_active_reserved_sum == balance.data_reserved`，即所有其他 session 的 active reservation 总和必须精确等于 balance 中记录的 reserved 值。这确保只有目标 session 的 reservation 是 orphan，其他 session 的 reservation 已正确记账。

### Mongosh 查询示例

```javascript
// 查找活跃预留
db.ocs_reservations.find({ state: "active" })

// 查找某会话的所有预留
db.ocs_reservations.find({ session_id: "pgw.localdomain;123456;789" })

// 查找有 overuse 的预留
db.ocs_reservations.find({ overuse_octets: { $gt: 0 } })
```

---

## 6. ocs_usage_records — OCS 运行时自动创建

**用途**：每次 CCR-U / CCR-T 都会写入一条用量快照，同时缓存 CCA 响应用于幂等重放。

**数据来源**：OCS 处理 CCR-U/T 时自动创建，运维人员无需预置。

**写入时机**：
- CCR-U：`insert_usage_with_cca()` 记录用量 + CCA 结果
- CCR-T：`insert_usage_with_cca()` 记录最终用量

**读取时机**：
- `/usage-info` 端点
- 幂等检查：`usage_exists()` 判断是否已处理过
- CCA 重放：`find_cached_cca()` 读取上次 CCA 结果
- `billing-check` 端点

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `session_id` | string | ✓ | Diameter Session-Id | `"pgw.localdomain;123456;789"` |
| `imsi` | string | ✓ | 用户 IMSI | `"001010000000001"` |
| `apn` | string | ✓ | 接入点名称 | `"internet"` |
| `cc_request_type` | string | ✓ | CCR 类型 | `"UPDATE"` / `"TERMINATION"` |
| `cc_request_number` | int32 | ✓ | CC-Request-Number | `1` |
| `input_octets` | int64 | ✓ | 下行流量（字节） | `123456` |
| `output_octets` | int64 | ✓ | 上行流量（字节） | `654321` |
| `total_octets` | int64 | ✓ | 总流量 = input + output | `777777` |
| `charging_type` | string | | 计费类型 | `"data_volume"` / `"free"` / `"voice_time"` / `"sms_event"` |
| `interface_type` | string | | 接口类型 | `"gy"` / `"ro"` |
| `charged` | bool | ✓ | 是否实际扣费（free 类型为 false） | `true` |
| `result_code` | int32 | | Diameter Result-Code | `2001` |
| `granted_octets` | int64 | | Gy: 本次授权字节数 | `10485760` |
| `granted_seconds` | int64 | | Ro: 本次授权秒数 | `60` |
| `used_seconds` | int64 | | Ro: 本次使用秒数 | `45` |
| `used_events` | int64 | | SMS: 本次使用事件数 | `1` |
| `granted_events` | int64 | | SMS: 本次授权事件数 | `1` |
| `service_context_id` | string | | Ro: Service-Context-Id | `"ext.001.417.8.32260@3gpp.org"` |
| `validity_time` | int32 | | 授权有效期（秒） | `300` |
| `final_unit` | bool | | 是否为最后授权 | `false` |
| `final_unit_action` | int32 | | FUI 动作 | `0` |
| `rating_group` | int64 | | Rating-Group ID | `1001` |
| `service_identifier` | int64 | | Service-Identifier | `1` |
| `tariff_rule_id` | string | | 匹配到的资费规则 ID | `"internet_rg1001_si1"` |
| `created_at` | string | ✓ | 记录创建时间 | `"2026-07-12T10:05:00Z"` |

### 幂等用途

CCR-U/T 重传检测使用 `(session_id, cc_request_type, cc_request_number)` 三元组：

```javascript
// 幂等检查
db.ocs_usage_records.findOne({
    session_id: "pgw.localdomain;123456;789",
    cc_request_type: "UPDATE",
    cc_request_number: 1
})
```

如果找到记录，说明该请求已处理过，直接返回缓存的 CCA 结果。

### Mongosh 查询示例

```javascript
// 查找某用户所有用量记录
db.ocs_usage_records.find({ imsi: "001010000000001" }).sort({ created_at: -1 })

// 查找已扣费的记录
db.ocs_usage_records.find({ charged: true })

// 查找某会话的最终记录
db.ocs_usage_records.find({ session_id: "xxx", cc_request_type: "TERMINATION" })
```

---

## 7. ocs_tariff_plans — ⚠️ 运维预置

**用途**：存储资费计划及其内嵌的资费规则（rules[] 数组）。采用文档嵌套模式，一个 plan 文档包含多条 rule。

**数据来源**：运维人员在 OCS 启动前预置。OCS 不会自动创建资费计划。

**写入时机**：运维工具预置（`ocs-manage-tariff.js`、手动 mongosh）。

**读取时机**：
- CCR-I/U/T：查找匹配的 tariff rule
- `/tariff-info` 端点
- `/tariff-check` 端点

### 顶层字段（Plan 级别）

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `plan_id` | string | ✓ | 资费计划唯一 ID | `"plan_default"` |
| `status` | string | | 计划状态 | `"active"` / `"disabled"` |
| `quota_per_grant` | int64 | | 默认每次授权字节数（可被 rule 覆盖） | `10485760` |
| `validity_time` | int32 | | 默认授权有效期秒数（可被 rule 覆盖） | `300` |
| `volume_threshold` | int64 | | 触发 CCR-U 的用量阈值（可被 rule 覆盖） | `8388608` |
| `rules` | array | ✓ | 资费规则数组（内嵌文档） | 见下文 |
| `created_at` | string/Date | | 创建时间 | `"2026-07-01T00:00:00Z"` |
| `updated_at` | string/Date | | 最后更新时间 | `"2026-07-12T10:00:00Z"` |

### 内嵌 rules[] 字段（Rule 级别）

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `rule_id` | string | ✓ | 规则唯一 ID | `"internet_rg1001_si1"` |
| `apn` | string | ✓ | 匹配的 APN | `"internet"` |
| `rating_group` | int64 | | Rating-Group ID（0=通配） | `1001` |
| `service_identifier` | int64 | | Service-Identifier（0=通配） | `1` |
| `charging_type` | string | ✓ | 计费类型 | `"data_volume"` / `"free"` / `"voice_time"` / `"sms_event"` |
| `unit` | string | | 计量单位 | `"bytes"` / `"seconds"` / `"events"` |
| `quota_per_grant` | int64 | | 每次授权字节数（覆盖 plan 级别） | `10485760` |
| `validity_time` | int32/int64 | | 授权有效期秒数 | `300` |
| `volume_threshold` | int64 | | 触发 CCR-U 的阈值 | `8388608` |
| `priority` | int32/int64 | | 规则优先级（数值越小越优先） | `100` |
| `status` | string | | 规则状态 | `"active"` / `"disabled"` |

### 规则匹配优先级

OCS 收到 CCR 时，按以下优先级匹配规则：

```
1. apn + rating_group + service_identifier 完全匹配  → 最精确
2. apn + rating_group 匹配（service_identifier=0）   → 次精确
3. apn 匹配（rating_group=0, service_identifier=0）  → 最宽松
4. 无匹配 → 返回错误
```

### 完整文档示例

```javascript
{
    plan_id: "plan_default",
    status: "active",
    quota_per_grant: NumberLong("10485760"),
    validity_time: 300,
    volume_threshold: NumberLong("8388608"),
    rules: [
        {
            rule_id: "internet_rg1001_si1",
            apn: "internet",
            rating_group: NumberLong("1001"),
            service_identifier: NumberLong("1"),
            charging_type: "data_volume",
            unit: "bytes",
            quota_per_grant: NumberLong("10485760"),
            validity_time: 300,
            volume_threshold: NumberLong("8388608"),
            priority: 100,
            status: "active"
        },
        {
            rule_id: "ims_default",
            apn: "ims",
            rating_group: NumberLong("0"),
            service_identifier: NumberLong("0"),
            charging_type: "free",
            unit: "bytes",
            quota_per_grant: NumberLong("0"),
            validity_time: 0,
            volume_threshold: NumberLong("0"),
            priority: 200,
            status: "active"
        }
    ],
    created_at: "2026-07-01T00:00:00Z",
    updated_at: "2026-07-12T10:00:00Z"
}
```

### Mongosh 查询示例

```javascript
// 查找资费计划
db.ocs_tariff_plans.findOne({ plan_id: "plan_default" })

// 查找所有计划的规则（展开 rules 数组）
db.ocs_tariff_plans.aggregate([
    { $unwind: "$rules" },
    { $match: { "rules.status": "active" } },
    { $project: { plan_id: 1, rules: 1 } }
])
```

---

## 8. ocs_events — 运维工具 + OCS 运行时写入（只读审计）

**用途**：审计事件日志，记录所有余额变更和资费变更操作，用于追溯和合规。

**数据来源**：运维工具操作时自动写入（不可手动插入，仅供审计查询）。

**写入时机**：
- 余额调整：`ocs-adjust-balance.js`（field name: `type`，⚠️ 与其他工具不一致）
- 周期重置：`ocs-reset-cycle.js`（field name: `event_type`）
- 资费规则变更：`ocs-manage-tariff.js`（field name: `event_type`）

**读取时机**：`/event-info` 端点。

### 通用字段

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `imsi` | string | | 操作目标用户（资费变更时可为空） | `"001010000000001"` |
| `event_type` | string | | 事件类型 | `"cycle_reset"` / `"tariff_rule_upsert"` / `"tariff_rule_disable"` / `"session_lifecycle_close"` / `"session_lifecycle_orphan_reconcile"` / `"manual_balance_reconciliation_audit"` |
| `type` | string | | 事件类型（`ocs-adjust-balance.js` 使用此字段名） | `"balance_adjust"` |
| `action` | string | | 具体动作 | `"set"` / `"add"` / `"subtract"` |
| `delta` | int64 | | 变更量（字节） | `1073741824` |
| `reason` | string | | 操作原因 | `"Monthly topup"` |
| `operator` | string | | 操作人 | `"admin"` |
| `source` | string | | 操作来源 | `"mongosh"` / `"cli-tool"` |
| `created_at` | string/Date | ✓ | 事件时间 | `"2026-07-12T10:00:00Z"` |

### 余额快照字段（balance_adjust 事件）

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `before.data_total` | int64 | 操作前套餐总量 |
| `before.data_used` | int64 | 操作前已用量 |
| `before.data_reserved` | int64 | 操作前预留量 |
| `before.data_available` | int64 | 操作前可用量 |
| `after.data_total` | int64 | 操作后套餐总量 |
| `after.data_used` | int64 | 操作后已用量 |
| `after.data_reserved` | int64 | 操作后预留量 |
| `after.data_available` | int64 | 操作后可用量 |

### 周期重置字段（cycle_reset 事件）

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `data_total` | int64 | 重置后的新套餐总量 |
| `previous_used` | int64 | 重置前的已用量 |
| `previous_reserved` | int64 | 重置前的预留量 |
| `closed_sessions` | int32 | 本次重置关闭的会话数 |
| `closed_reservations` | int32 | 本次重置关闭的预留数 |

### 资费变更字段（tariff_rule_upsert / tariff_rule_disable 事件）

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `plan_id` | string | 操作的资费计划 ID |
| `rule_id` | string | 操作的资费规则 ID |
| `before` | document | 变更前的规则内容（disable 时为原规则） |
| `after` | document | 变更后的规则内容 |

### Session Lifecycle Close 字段（session_lifecycle_close 事件）

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `cleanup_token` | string | 清理操作的 UUID 标识 |
| `cleanup_stage` | string | 最终 stage（`EVENT_WRITTEN`） |
| `session_state` | string | session 最终状态（`closed`） |
| `reservations_closed` | int32 | 本次关闭的 reservation 数量 |
| `balance_released` | int64 | 释放回 available 的字节数 |
| `session_apn` | string | Session 的 APN（规范化前） |
| `cleanup_apn_allowed` | bool | APN 是否在 allowlist 中 |
| `cleanup_apn_policy_name` | string | 命中的 APN 策略名（`session_only_apn_allowlist` / `safe_cleanup_apn_allowlist` / `orphan_reconcile_apn_allowlist` / `legacy_cleanup_apn_allowlist`） |
| `cleanup_apn_policy_version` | int32 | APN 策略版本（1=legacy unified, 2=decision-level） |
| `plan_version` | int32 | Plan 版本号（当前为 1） |
| `plan_hash` | string | Plan 的 SHA-256 Hash（64 字符十六进制） |
| `cleanup_decision` | string | 最终清理决策（`SESSION_ONLY` / `SAFE` / `ORPHAN_RESERVATION_RECONCILE`） |
| `session_updated` | bool | 是否修改了 session 状态 |
| `reservation_updated` | bool | 是否修改了 reservation |
| `balance_update_performed` | bool | 是否执行了 balance 更新 |
| `usage_created` | bool | 是否创建 usage record（始终为 false） |
| `released_bytes` | int64 | 释放回 available 的字节数 |
| `balance_adjustment` | int64 | balance 调整量 |
| `classification` | string | 候选分类（`STALE` / `VERY_STALE`） |
| `last_activity_at` | string | 原始最后活动时间（ISO-8601） |
| `stale_age_seconds` | int64 | `now - last_activity_at`（秒） |
| `close_reason` | string | 关闭原因（`INACTIVITY_TIMEOUT` / `MAX_LIFETIME`） |

### Session Lifecycle Orphan Reconcile 字段（session_lifecycle_orphan_reconcile 事件）

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `cleanup_token` | string | 清理操作的 UUID 标识 |
| `cleanup_stage` | string | 最终 stage（`EVENT_WRITTEN`） |
| `session_state` | string | session 最终状态（`closed`） |
| `orphan_reserved_octets` | int64 | 原 reservation 的 reserved_octets（审计用） |
| `balance_adjustment` | int64 | balance 调整量（始终为 0） |
| `released_bytes` | int64 | 释放回 available 的字节数（始终为 0） |
| `usage_created` | bool | 是否创建 usage record（始终为 false） |
| `balance_update_performed` | bool | 是否执行了 balance 更新（始终为 false） |
| `balance_reserved_at_plan` | int64 | Plan 时 balance.data_reserved 快照 |
| `non_target_active_reserved_sum_at_plan` | int64 | Plan 时非目标 reservation 总和 |
| `target_orphan_reserved_octets` | int64 | Plan 时目标 orphan reservation 字节数 |
| `subscriber_active_reserved_sum_at_plan` | int64 | Plan 时 subscriber 全部 reservation 总和 |

### Manual Balance Reconciliation Audit 字段（manual_balance_reconciliation_audit 事件）

retroactive 审计 event，用于为历史直接 MongoDB 余额修正建立标准化审计追溯。

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `audit_mode` | string | 始终为 `"retroactive"`（事后补录） |
| `event_effect` | string | 始终为 `"audit_only"`（不代表实时操作） |
| `resource` | string | 资源类型（如 `"data_volume"`） |
| `reason_code` | string | 修正原因代码 |
| `reason` | string | 修正原因描述 |
| `before` | document | 修正前值（如 `{data_available: 137449172921}`） |
| `after` | document | 修正后值（如 `{data_available: 137438687161}`） |
| `delta` | document | 变化量（如 `{data_available: -10485760}`） |
| `documented_operation` | document | `{balance_update_performed: true, performed_by_this_event: false}` |
| `original_operation_at` | string/null | 原操作时间（null 表示未知） |
| `original_operation_time_known` | bool | 原操作时间是否已知 |
| `recorded_at` | string | 补录时间（当前真实时间） |
| `recorded_by` | string | 补录工具标识 |
| `metadata_gap` | bool | 原操作是否未正确更新 version |
| `metadata_gap_fields` | array | 未更新的字段列表（如 `["version"]`） |
| `reference` | string | 阶段引用 |
| `commit_context` | string | 关联 commit hash |
| `idempotency_key` | string | 幂等键（保证不重复） |

**关键约束**：
- 幂等：`$setOnInsert` + `idempotency_key` 保证重复执行不产生重复 event
- 不修改余额：`performed_by_this_event: false`
- 不伪造时间：`original_operation_at` 未知时为 null
- `recorded_at` 是补录时间，不是原操作时间

### Lifecycle 实际数据库写入

`database_writes` 字段反映实际数据库操作，而非逻辑处理阶段：

| 决策 | session_modified | reservation_modified | balance_modified | event_inserted | total_writes |
|------|------------------|---------------------|------------------|----------------|--------------|
| SESSION_ONLY | 1 | 0 | 0 | 1 | 2 |
| SAFE | 1 | 1 | 1 | 1 | 4 |
| ORPHAN_RESERVATION_RECONCILE | 1 | 1 | 0 | 1 | 3 |
| 重复 Apply (ALREADY_CLOSED) | 0 | 0 | 0 | 0 | 0 |

### Mongosh 查询示例

```javascript
// 查找某用户的所有事件
db.ocs_events.find({ imsi: "001010000000001" }).sort({ created_at: -1 })

// 查找所有周期重置事件
db.ocs_events.find({ event_type: "cycle_reset" })

// 查找所有资费变更
db.ocs_events.find({ event_type: { $in: ["tariff_rule_upsert", "tariff_rule_disable"] } })

// 查找手动 session 清理事件
db.ocs_events.find({ event_type: "session_lifecycle_close" })

// 查找 retroactive 审计补录事件
db.ocs_events.find({ event_type: "manual_balance_reconciliation_audit" })
```

---

## 9. ocs_reconciliation_anomalies — Reconciliation 异常跟踪

**用途**：跟踪 reconciliation 扫描发现的异常生命周期。每次扫描检测到的异常与此集合比对，更新状态（NEW→OPEN→PERSISTING→RESOLVED）。

**数据来源**：Reconciliation scanner 自动写入。仅写元数据，不修改业务集合。

**写入时机**：每次 reconciliation 扫描完成后。

**读取时机**：reconciliation API 返回、全局汇总、运维排查。

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `anomaly_id` | string | ✓ | 稳定 SHA-256 标识（type+imsi+session_id+reservation_id+extra_key） | `"a1b2c3..."` |
| `type` | string | ✓ | 异常类型枚举名 | `"RO_SMS_BALANCE_USAGE_MISMATCH"` |
| `imsi` | string | ✓ | 订户 IMSI | `"417010000000003"` |
| `session_id` | string | | 关联会话 ID | `"smf.epc..."` |
| `reservation_id` | string | | 关联预留 ID | — |
| `severity` | string | ✓ | 严重级别 | `"ERROR"` / `"CRITICAL"` / `"WARNING"` |
| `status` | string | ✓ | 生命周期状态 | `"NEW"` / `"OPEN"` / `"PERSISTING"` / `"RESOLVED"` |
| `expected` | string | | 预期值描述 | `"sms_used=10"` |
| `actual` | string | | 实际值描述 | `"sms_used=27"` |
| `explanation` | string | | 人类可读解释 | `"Balance.sms_used(27) != SUM(used_events)(10)"` |
| `first_seen_at` | datetime | ✓ | 首次检测时间 | `ISODate("2026-08-07T...")` |
| `last_seen_at` | datetime | ✓ | 最近检测时间 | `ISODate("2026-08-07T...")` |
| `resolved_at` | datetime | | 标记为 RESOLVED 的时间 | `ISODate("2026-08-07T...")` |
| `consecutive_detections` | int32 | ✓ | 连续检测次数（用于 PERSISTING 判定） | `3` |
| `extra_key` | string | | 额外标识键（用于区分同类异常） | — |
| `severity_base` | string | ✓ | 首次检测时的严重级别 | `"ERROR"` |
| `severity_effective` | string | ✓ | 年龄调整后的有效严重级别 | `"ERROR"` |
| `stabilization_state` | string | ✓ | 稳定状态 | `"TRANSIENT"` / `"CONFIRMED"` / `"LONG_LIVED"` |
| `observation_count` | int32 | ✓ | 总观察次数 | `5` |
| `resolution_missing_scans` | int32 | ✓ | 连续完整扫描未检测到的次数 | `0` |
| `reopened_count` | int32 | ✓ | RESOLVED 后重新打开的次数 | `0` |
| `first_scan_id` | string | ✓ | 首次检测的扫描 ID | `"scan-..."` |
| `last_scan_id` | string | ✓ | 最近检测的扫描 ID | `"scan-..."` |

### 生命周期

```
NEW ──→ OPEN ──→ PERSISTING ──→ RESOLVED
 ▲                                │
 └────────── reopened ────────────┘
```

- **NEW**：首次检测
- **OPEN**：后续扫描再次检测到（相同 anomaly_id）
- **PERSISTING**：连续 3+ 次扫描检测到
- **RESOLVED**：连续 2 次完整扫描未检测到
- **reopened**：已 RESOLVED 的异常再次出现 → 回到 OPEN

### Stabilization State

| 状态 | 条件 | 说明 |
|------|------|------|
| TRANSIENT | age ≤ 300s | 可能是瞬态问题 |
| CONFIRMED | age > 300s | 超过 grace period |
| LONG_LIVED | age > 3600s | 长期存在的异常，可能是系统性问题 |

**年龄调整规则：**
- 对于 age-escalated 类型（当前仅 `GY_ACTIVE_SESSION_WITHOUT_RESERVATION`）：
  - age ≤ 300s → effective=WARNING, state=TRANSIENT
  - age > 300s → effective=WARNING, state=CONFIRMED
  - age > 3600s → effective=ERROR, state=LONG_LIVED
- 其他类型：effective = base severity, state = TRANSIENT

### 索引

当前无显式索引定义。查询性能依赖 MongoDB 默认 `_id` 索引。

### Mongosh 查询示例

```javascript
// 查询所有 OPEN 异常
db.ocs_reconciliation_anomalies.find({status: "OPEN"}).pretty()

// 查询某 IMSI 的异常
db.ocs_reconciliation_anomalies.find({imsi: "417010000000003"}).sort({last_seen_at: -1})

// 按类型统计
db.ocs_reconciliation_anomalies.aggregate([{$group: {_id: "$type", count: {$sum: 1}}}])

// 查询长期存在的异常
db.ocs_reconciliation_anomalies.find({stabilization_state: "LONG_LIVED"}).pretty()

// 查询 RESOLVED 后重新打开的异常
db.ocs_reconciliation_anomalies.find({reopened_count: {$gt: 0}}).pretty()
```

---

## 10. ocs_config — OCS 运行时配置

**用途**：存储 OCS 进程启动时写入的运行时配置快照，记录自动清理相关参数。

**数据来源**：OCS 启动时自动写入（upsert），运维人员无需预置。

**写入时机**：OCS 进程启动初始化阶段。

**读取时机**：运维排查时查询当前 OCS 配置。

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | ObjectId | 自动 | MongoDB 默认主键 | — |
| `key` | string | ✓ | 固定值 `"session_lifecycle"` | `"session_lifecycle"` |
| `schema_version` | int32 | ✓ | 配置 schema 版本（0=v1 legacy, 2=v2 nested） | `2` |
| `config_source` | string | ✓ | 配置来源（`"v1_legacy"` 或 `"v2"`） | `"v2"` |
| `enabled` | bool | ✓ | lifecycle 总开关 | `true` |
| `dry_run` | bool | ✓ | 是否只读模式（不写数据库） | `true` |
| `periodic_scan` | bool | ✓ | 是否启用周期扫描 | `false` |
| `scan_interval` | int32 | ✓ | 周期扫描间隔（秒），0=关闭 | `0` |
| `allow_manual_cleanup` | bool | ✓ | 是否允许手动 CLI 清理 | `false` |
| `auto_cleanup_enabled` | bool | ✓ | 是否启用周期自动清理 | `false` |
| `allow_orphan_reconciliation` | bool | ✓ | 是否允许 orphan reservation reconciliation | `false` |
| `cleanup_apn_allowlist` | array | | 旧版统一 APN 白名单（所有决策共用） | `["internet"]` |
| `session_only_apn_allowlist` | array | | SESSION_ONLY 决策专用 APN 白名单 | `["internet"]` |
| `session_only_apn_allowlist_set` | bool | | SESSION_ONLY 列表是否显式配置（空列表=true 表示拒绝所有） | `true` |
| `safe_cleanup_apn_allowlist` | array | | SAFE 决策专用 APN 白名单 | `["internet"]` |
| `safe_cleanup_apn_allowlist_set` | bool | | SAFE 列表是否显式配置 | `true` |
| `orphan_reconcile_apn_allowlist` | array | | ORPHAN 决策专用 APN 白名单 | `["internet"]` |
| `orphan_reconcile_apn_allowlist_set` | bool | | ORPHAN 列表是否显式配置 | `true` |
| `apn_policy_version` | int32 | | APN 策略版本（1=legacy unified, 2=decision-level） | `2` |
| `automatic_imsi_mode` | string | v2 | IMSI 范围模式：`deny_all`/`allowlist`/`all` | `"deny_all"` |
| `automatic_imsi_allowlist` | array | v2 | IMSI 精确匹配列表（allowlist 模式） | `["417010000000003"]` |
| `automatic_imsi_scope_count` | int32 | v2 | allowlist 中的 IMSI 数量 | `1` |
| `updated_at` | string | | 最后更新时间（ISO 8601） | `"2026-07-29T03:36:44Z"` |

### Mongosh 查询示例

```javascript
// 查看当前 OCS 配置
db.ocs_config.findOne()

// 检查 schema 版本和来源
var cfg = db.ocs_config.findOne();
print("schema_version:", cfg.schema_version);
print("config_source:", cfg.config_source);
print("dry_run:", cfg.dry_run);
print("periodic_scan:", cfg.periodic_scan);
print("auto_cleanup:", cfg.auto_cleanup_enabled);
```

---

## 9.1 ocs_charging_operations — SMS 计费操作台账

**用途**：为每一笔 Ro SMS 事件建立稳定的操作身份与持久化状态，使扣费、Usage 写入和补偿
都能在崩溃、重试和多进程并发下判定真实进度。

**数据来源**：OCS 处理 CCR-E 时自动创建，运维人员无需预置。

### 字段说明

| 字段 | BSON 类型 | 必填 | 含义 | 示例 |
|---|---|---|---|---|
| `_id` | string | ✓ | 操作身份 = SHA-256(`sms\|imsi\|session_id\|cc_request_type\|cc_request_number`) | 64 位十六进制 |
| `op_type` | string | ✓ | 操作类型 | `"sms_event"` |
| `imsi` | string | ✓ | 用户 IMSI | `"001010000000001"` |
| `session_id` | string | ✓ | Diameter Session-Id | — |
| `cc_request_type` | string | ✓ | CCR 类型 | `"EVENT"` |
| `cc_request_number` | int32 | ✓ | CC-Request-Number | `1` |
| `count` | int64 | ✓ | 本次扣费条数 | `1` |
| `state` | string | ✓ | 操作状态，见下 | `"COMPLETE"` |
| `attempts` | int64 | ✓ | 同一事件的重试次数 | `1` |
| `last_result` / `last_reason` | string | | 最近一次结果与原因 | `"compensated"` |
| `created_at` / `updated_at` | string | | 时间戳 | — |

### 状态机

```
REGISTERED   已登记，尚未取得扣费所有权
DEBITING     某个 worker 已通过 CAS 取得扣费所有权（带租约，可接管）
DEBITED      余额已扣（余额文档中存在本代标记）
COMPLETING   某个 worker 已取得 Usage 写入所有权
COMPLETE     Usage 已持久化，计费完成（终态）
COMPENSATING 退款进行中
COMPENSATED  退款完成（终态，可被同一事件的下一次重试重新登记）
REJECTED     额度不足，从未扣费（终态，可重试）
RECOVERY_REQUIRED  持久化状态自相矛盾，需人工审查（终态，拒绝继续自动处理）
```

- `_id` 作为唯一键由 MongoDB 自身保证，无需额外唯一索引，跨进程登记天然互斥。
- **所有权栅栏**：只有把状态从 `REGISTERED`（携带生成号 `attempts`）CAS 到 `DEBITING` 成功的
  worker 才能改余额；持有过期快照的 worker 的 CAS 必然失配，因此无论它暂停多久都无法重复扣费。
- **生成号**：每次"补偿/拒绝后重试"都会让 `attempts` +1；余额标记为 `"<op_id>:<生成号>"`，
  所以旧生成号的退款条件永远匹配不到新生成号的标记。
- **Usage 所有权**：写 Usage 前先 CAS 到 `COMPLETING`，与退款互斥，避免"有 Usage 却被退款"。
- 进程在两段之间崩溃：下一个进程按状态与标记续跑（补扣费 / 补 Usage / 补终态）。
- 写结果不明确（超时但可能已提交）：先按身份核验权威 Usage 记录；记录存在且载荷一致才置
  COMPLETE，确认不存在才允许退款，无法判定时置 `RECOVERY_REQUIRED`。
- 保留与清理：`COMPLETE` 记录是计费证据，建议长期保留；可按 `created_at` 归档。
  非终态记录超过阈值由对账/人工审查处理，不自动删除。

---

## 10. Collection 关系图

```
ocs_subscribers                   ocs_tariff_plans
      │                                 │
      │ plan_id ─────────────────→ plan_id
      │                                 │
      ▼                                 │ rules[]
ocs_balances                          │
      │                                │
      │ imsi                            │
      │                                 │
      ├───── CCR-I/U/T ─────→ ocs_sessions
      │                              │
      │                              │ session_id
      │                              │
      ├───── reserve/settle ──→ ocs_reservations
      │                              │
      │                              │ session_id + cc_request_type + cc_request_number
      │                              │
      └───── debit ──────────→ ocs_usage_records
                                     │
                                     │ (idempotency key)
                                     ▼
                               ocs_events            ocs_reconciliation_anomalies
                              (audit log)            (anomaly lifecycle tracking)
```

### 关键关联

| 关系 | 说明 |
|---|---|
| `ocs_subscribers.plan_id` → `ocs_tariff_plans.plan_id` | 用户关联资费计划 |
| `ocs_sessions.tariff_rule_id` → `ocs_tariff_plans.rules[].rule_id` | 会话关联匹配的规则 |
| `ocs_reservations.session_id` → `ocs_sessions.session_id` | 预留关联会话 |
| `ocs_usage_records.session_id` → `ocs_sessions.session_id` | 用量记录关联会话 |
| `ocs_balances.imsi` = `ocs_subscribers.imsi` = `ocs_sessions.imsi` | 通过 IMSI 关联 |

---

## 11. 余额不变量

### 核心公式

```
data_total = data_used + data_reserved + data_available
```

### 各操作对余额的影响

| 操作 | data_used | data_reserved | data_available | data_total |
|---|---|---|---|---|
| CCR-I 预留 | 不变 | +grant | -grant | 不变 |
| CCR-U 结算 | +used | -reserved | +(reserved-used) | 不变 |
| CCR-U 预留 | 不变 | +grant | -grant | 不变 |
| CCR-T 结算 | +used | -reserved | +(reserved-used) | 不变 |
| 周期重置 | → 0 | → 0 | → data_total | 不变 |
| 余额调整(add) | 不变 | 不变 | +delta | +delta |
| 余额调整(set) | 不变 | 不变 | = new_val | 重新计算 |

### 验证命令

```javascript
// mongosh 验证
var b = db.ocs_balances.findOne({ imsi: "001010000000001" });
var sum = b.data_used + b.data_reserved + b.data_available;
print("data_total:", b.data_total.toString());
print("sum:       ", sum.toString());
print("invariant_ok:", sum == b.data_total);
```

```
# HTTP 端点验证
curl -s http://127.0.0.17:9090/balance-info | python3 -m json.tool
```

---

## 12. 幂等机制

OCS 使用 `(session_id, cc_request_type, cc_request_number)` 三元组确保 CCR 重传不会重复扣费。

### 实现流程

```
收到 CCR-U (session_id=X, type=UPDATE, number=1)
    │
    ▼
查 ocs_usage_records: {session_id=X, cc_request_type="UPDATE", cc_request_number=1}
    │
    ├── 已存在 → 读取缓存的 CCA 结果，直接返回（不扣费）
    │
    └── 不存在 → 正常处理：扣费 + 授权 + 写入 usage record（含 CCA 结果）
```

### CCA 缓存字段

usage record 中缓存的 CCA 字段：
- `result_code`：Diameter Result-Code
- `granted_octets`：授权字节数
- `validity_time`：授权有效期
- `charging_type`：计费类型
- `charged`：是否扣费
- `final_unit`：是否为最后授权
- `final_unit_action`：FUI 动作

---

## 13. 已知字段命名不一致

### `ocs_events` 的 `type` vs `event_type`

| 工具 | 写入字段名 | 事件类型值 |
|---|---|---|
| `ocs-adjust-balance.js` | `type` | `"balance_adjust"` |
| `ocs-reset-cycle.js` | `event_type` | `"cycle_reset"` |
| `ocs-manage-tariff.js` | `event_type` | `"tariff_rule_upsert"` / `"tariff_rule_disable"` |
| `ocs-session-cleanup.js` | `event_type` | `"session_lifecycle_close"` / `"session_lifecycle_orphan_reconcile"` |
| `ocs-record-manual-reconciliation-audit.js` | `event_type` | `"manual_balance_reconciliation_audit"` |

**影响**：`/event-info` 端点和 `ocs_db_list_events()` 函数读取 `event_type` 字段进行过滤。因此：
- `ocs-adjust-balance.js` 写入的 `balance_adjust` 事件**无法通过 `?type=balance_adjust` 过滤**（因为字段名是 `type` 不是 `event_type`）
- 但仍可通过 `?imsi=xxx` 看到这些事件（不过滤 type 时返回全部）

**建议**：统一使用 `event_type` 作为字段名，或在查询端点中同时检查两个字段。

### `validity_time` 的 int32 vs int64

MongoDB 中 `validity_time` 可能以 int32 或 int64 存储（取决于写入工具）。OCS 代码在读取时同时处理两种类型：

```c
else if (!strcmp(key, "validity_time") &&
    BSON_ITER_HOLDS_INT32(&child_iter))
    rule->validity_time = bson_iter_int32(&child_iter);
else if (!strcmp(key, "validity_time") &&
    BSON_ITER_HOLDS_INT64(&child_iter))
    rule->validity_time = bson_iter_int64(&child_iter);
```

---

## Lifecycle 审计字段对齐

JS Manual Cleanup 工具（`ocs-session-cleanup.js`）与 C Lifecycle Worker 在以下审计字段上保持一致：

| 字段 | Session 文档 | Event 文档 | 说明 |
|------|-------------|-----------|------|
| `cleanup_trigger` | ✅ | `trigger` | 人工清理固定为 `manual`；周期清理为 `periodic` |
| `cleanup_decision` | ✅ | `decision` | SESSION_ONLY / SAFE / ORPHAN |
| `cleanup_stage` | ✅ | — | CLAIMED → SESSION_CLOSED → EVENT_WRITTEN |
| `last_activity_at` | `cleanup_expected_last_update_at` | ✅ | 原始最后活动时间，非关闭时间 |
| `stale_age_seconds` | — | ✅ | `cleanup_timestamp - last_activity_at` |
| `classification` | — | ✅ | stale / very_stale |

**关键约束：**
- `Session.cleanup_trigger == Event.trigger`（必须一致）
- JS 工具 `operator_name=manual-cli` 仅标识执行工具，不替代 `trigger`
- Lifecycle close 不得覆盖 `last_update_at`
- `closed_at` 记录关闭时间，`last_update_at` 保留原始业务活动时间

**历史 Session 1621 审计缺口：**
Session `smf.epc.mnc001.mcc417.3gppnetwork.org;1784278571;1621;app_gy` 被旧版 JS 工具关闭，`last_update_at` 被覆盖为关闭时间。`cleanup_expected_last_update_at=2026-07-28T05:58:31Z` 保留了原始值。不建议手工回填。

---

## 12. ocs_repair_operations — Repair Engine 操作记录

> **用途**：跟踪 CAS-safe repair engine 的操作状态，实现幂等性和 crash recovery。
>
> **数据来源**：`src/ocs/repair-engine.c`
>
> **写入时机**：Repair apply 时创建
>
> **只读场景**：dry-run 不写入此 collection

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `_id` | ObjectId | auto | MongoDB 默认主键 |
| `repair_operation_id` | string | ✅ | SHA-256 确定性哈希，**唯一索引** |
| `anomaly_id` | string | ✅ | 关联的 anomaly ID |
| `imsi` | string | ✅ | 用户 IMSI |
| `anomaly_type` | int32 | ✅ | Anomaly 类型枚举 |
| `action_type` | int32 | ✅ | Repair action 枚举 |
| `app_mode` | int32 | ✅ | Application mode（0=CAS_SINGLE） |
| `target_collection` | string | ✅ | 目标 collection 名 |
| `target_document_id` | string | ✅ | 目标文档 ID |
| `confidence` | int32 | ✅ | Evidence confidence（0=PROVEN） |
| `exec_safety` | int32 | ✅ | Execution safety（0=SAFE_AUTO） |
| `automatic_allowed` | bool | ✅ | 是否允许自动执行 |
| `manual_allowed` | bool | ✅ | 是否允许手动执行 |
| `state` | int32 | ✅ | 操作状态（见下表） |
| `expected_before` | string | ✅ | CAS expected state（JSON） |
| `desired_after` | string | ✅ | CAS desired state（JSON） |
| `created_at` | string | ✅ | ISO-8601 创建时间 |
| `updated_at` | string | | ISO-8601 最后更新时间 |
| `applied_at` | string | | ISO-8601 apply 完成时间 |
| `verified_at` | string | | ISO-8601 verify 完成时间 |
| `attempt_count` | int32 | | 尝试次数 |
| `last_error` | string | | 最后错误信息 |
| `before_evidence` | string | | Apply 前 target 状态快照 |
| `after_evidence` | string | | Apply 后 target 状态快照 |

### 操作状态枚举

| 值 | 名称 | 说明 |
|----|------|------|
| 0 | PLANNED | 计划生成 |
| 1 | APPLYING | 正在执行（已 claim） |
| 2 | APPLIED | CAS 成功 |
| 3 | VERIFIED | 验证通过（target == desired_after） |
| 4 | FAILED | 失败 |
| 5 | PRECONDITION_FAILED | 前置条件不满足 |

### 唯一索引

```javascript
db.ocs_repair_operations.createIndex({repair_operation_id: 1}, {unique: true})
```

### 查询示例

```javascript
// 查找所有操作
db.ocs_repair_operations.find().pretty()

// 查找特定 IMSI 的操作
db.ocs_repair_operations.find({imsi: "999000000000001"}).pretty()

// 查找未完成的操作
db.ocs_repair_operations.find({state: {$in: [0, 1]}}).pretty()

// 查找失败的操作
db.ocs_repair_operations.find({state: {$in: [4, 5]}}).pretty()
```

---

*文档生成时间：2026-07-13*
*最后更新：2026-08-21（添加 ocs_repair_operations collection）*
*基于源码版本：`src/ocs/ocs-db.c` / `src/ocs/repair-engine.c`*

---

## Unsigned32 标识与 presence 语义（2026-12）

Rating-Group（431）与 Service-Identifier（443）在 Diameter 中是 Unsigned32。
OCS 自 2026-12 起在所有 Gy 文档中按无符号 32 位处理，并显式记录"是否出现"：

| 文档 | 标识字段 | presence 字段 | 说明 |
|---|---|---|---|
| `ocs_sessions` | `rating_group`, `service_identifier` (int64) | `rating_group_present`, `service_identifier_present` (bool) | INITIAL 请求的会话级快照 |
| `ocs_reservations` | 同上 | 同上 | `service_key` 是权威服务身份 |
| `ocs_usage_records` | 同上 | 同上 | U/T 用量记录 |
| `ocs_gy_request_outcomes` | `groups[].rating_group`, `service_identifier` (int64) | `groups[].rg_present`, `si_present` (bool) | 整请求结果 |

规则：

```text
1. 数值以 BSON int64 存储（0..4294967295 无损），禁止 int32 截断或回绕
2. 缺失标识 = presence=false，数值为 0；显式编码 0 = presence=true 但属于非法计费组，整请求拒绝
3. service_key 形如 "apn:<hex>|rg:<x|n>|si:<x|n>"，缺失记为 x0，用于区分缺失与显式 0
4. 2026-12 之前写入的文档没有 presence 字段：读取时按"数值非 0 视为出现"解释（兼容边界），
   不得把负数历史值当作合法 Unsigned32
5. 结算、对账、HTTP 查询全部按 int64 数值读取，高位标识（如 2147483649）不得变成负数或不可查
```

无 MSCC 的会话级请求使用 `(APN, RG 缺失, SI 缺失)` 的身份，既不读取也不合成 RG/SI；
用量来自报文级 Requested-/Used-Service-Unit，并与其他请求共用同一结算与 outcome 引擎。



### ocs_gy_operation_archive

已退休财务操作的**无损历史证据**。gy_fence / gy_receipts 是热态（只保留在途操作），
终态操作在收据退役后由 gy_retire_locked 先写入本集合，再从余额文档删除栅栏键。

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| `_id` | string | 操作身份 = 预留 `_id` 的十六进制（唯一） |
| `imsi` | string | 订阅者 |
| `operation_id` / `reservation_id` | string | 同上，便于按语义查询 |
| `session_id` / `apn` / `service_key` | string | 操作归属 |
| `kind` | string | `settle` / `release` |
| `fence` | int64 | 退休前余额文档中的栅栏号 |
| `terminal_state` | string | `settled` / `released` |
| `used_octets`, `debit_octets`, `released_octets` | int64 | 该操作的精确财务结果 |
| `protocol` | int32 | 变更协议版本（3） |
| `archived_at` | string | 首次归档时间（$setOnInsert，不覆盖） |
| `last_retire_attempt_at` | string | 最近一次退休尝试（幂等重试） |

约束与运维：

```text
1. _id 唯一（MongoDB 默认索引）；按 imsi 查询建议建立 {imsi:1, archived_at:1} 索引
2. 写入使用 upsert + $setOnInsert，重复退休不会改写历史结果
3. 归档先于热态删除；归档失败绝不删除 fence（宁可保留热态）
4. 准入查询到归档身份直接返回 ALREADY_SETTLED，禁止重建热态
5. 本集合只增不删；生产删除/归档策略未授权，需要单独批准
```

### ocs_gy_allocations

配额分配意图与恢复台账。余额 CAS 与预留插入是两次持久写，本集合使两者可恢复。

| 字段 | BSON 类型 | 含义 |
|---|---|---|
| ```_id``` | string | 分配身份 = sha256(imsi|session|service_key|type|number)[0:24]，同时是预留 _id |
| ```imsi```, ```session_id```, ```apn```, ```service_key``` | string | 归属 |
| ```grant_cc_request_type```, ```grant_cc_request_number``` | string / int32 | 授权请求身份 |
| ```requested_octets``` | int64 | 请求额度 |
| ```actual_octets``` | int64 | 实际授予（可被可用额度截断） |
| ```state``` | string | ```intent``` / ```pending_allocation``` / ```allocating``` / ```committed``` / ```abandoned``` / ```recovery_required``` |
| 其余 | — | 重建预留所需的计费字段快照（规则、单位、有效期、RG/SI、FUI） |

```text
1. 意图先于任何余额变更写入；_id 确定性，重试不会产生第二个意图
2. 余额文档 gy_alloc_receipts.<id> = 实际增量，与 $inc 同一条更新写入；标记存在 = 增量已应用
3. 预留状态 pending_allocation → allocating（CAS）→ active；active 即“已应用且可计费”
4. 恢复：有标记按标记金额完成/重建；无标记无额度 → abandoned；缺身份 → recovery_required
5. 已 committed/abandoned/recovery_required 的意图不再自动改写；不允许删除证据
6. 启动扫描 ocs_db_gy_recover_allocations(NULL)；本集合随分配增长，保留策略未授权
```
