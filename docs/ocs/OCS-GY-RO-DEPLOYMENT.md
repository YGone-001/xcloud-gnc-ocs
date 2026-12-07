# OCS Gy/Ro 部署手册

xCloud OCS（Online Charging System）部署指南，覆盖 Gy 数据在线计费、Ro IMS 语音在线计费、Ro SMS 事件计费。

---

## 1. 架构概览

```text
┌──────────┐    Gy (CCR/CCA)    ┌──────────┐
│  PGW-C   │◄──────────────────►│   OCS    │
│  / SMF   │   App-Id=4         │  ocsd    │
└──────────┘   Port 3890        └────┬─────┘
                                     │
┌──────────┐    Ro (CCR/CCA)         │
│ S-CSCF   │◄────────────────────────┘
│(Kamailio)│   App-Id=4
└──────────┘   Port 3870
```

### 计费链路

```text
Gy data charging:
  SMF → OCS Gy CCR-I/U/T → data_volume 扣费

Ro voice charging:
  S-CSCF INVITE → ims_charging Ro_CCR → OCS Ro CCR-I/U/T → voice_time 扣费

Ro SMS event charging:
  S-CSCF MESSAGE → ims_charging Ro_CCR_Event → OCS Ro CCR-E → sms_event 扣费
```

### Gy vs Ro vs SMS

| 接口 | 场景 | 计费单元 | 对端 | CC-Request-Type |
|------|------|----------|------|-----------------|
| Gy | 数据业务（internet/ims APN） | data_volume (octets) | SMF/PGW-C | INITIAL/UPDATE/TERMINATION |
| Ro | IMS 语音通话 | voice_time (seconds) | S-CSCF (Kamailio) | INITIAL/UPDATE/TERMINATION |
| Ro | SMS over IMS | sms_event (events) | S-CSCF (Kamailio) | EVENT_REQUEST |

三者共用同一个 Diameter Application-Id=4（Credit-Control），OCS 通过 `Service-Context-Id` 和 `CC-Request-Type` AVP 区分业务类型。

---

## 2. 文件路径

| 文件 | 路径 |
|------|------|
| OCS binary | `/usr/local/src/xcloud/install/bin/ocsd` |
| OCS 配置 | `/usr/local/src/xcloud/install/etc/xcloud/ocs.yaml` |
| freeDiameter 配置 | `/usr/local/src/xcloud/install/etc/freeDiameter/ocs.conf` |
| OCS 日志 | `/usr/local/src/xcloud/install/var/log/xcloud/ocs.log` |
| OCS systemd | `/etc/systemd/system/xcloud-ocsd.service` |
| 项目根目录 | `/usr/local/src/xcloud` |

### 网络地址

| 服务 | 地址 |
|------|------|
| OCS Diameter 监听 | `10.10.0.139:3892` |
| OCS Metrics HTTP | `127.0.0.17:9090` |
| SMF Diameter | `10.10.0.139:3890` |
| S-CSCF Diameter | `10.10.0.139:3870` |
| MongoDB | `mongodb://localhost/xcloud` |

---

## 3. OCS 配置（ocs.yaml）

```yaml
db_uri: mongodb://localhost/xcloud

logger:
  file:
    path: /usr/local/src/xcloud/install/var/log/xcloud/ocs.log

global:
  max:
    ue: 1024

ocs:
  freeDiameter: /usr/local/src/xcloud/install/etc/freeDiameter/ocs.conf

  gy:
    enabled: true
    quota_per_grant: 10485760    # 每次授权 10MB
    validity_time: 300            # 授权有效期 300 秒
    volume_threshold: 8388608     # 触发 CCR-U 阈值 8MB

  metrics:
    server:
      - address: 127.0.0.17
        port: 9090
```

### 参数说明

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `quota_per_grant` | 每次 CCA 授权的数据量（bytes） | 10485760 (10MB) |
| `validity_time` | 授权有效期（秒） | 300 |
| `volume_threshold` | 触发 CCR-U 的已用流量阈值（bytes） | 8388608 (8MB) |

---

## 4. freeDiameter 配置（ocs.conf）

### 关键配置

```text
Identity = "ocs.epc.mnc001.mcc417.3gppnetwork.org"
Realm = "epc.mnc001.mcc417.3gppnetwork.org"
Port = 3892
ListenOn = "10.10.0.139"
NoRelay;

# Dictionary extensions
LoadExtension = "dict_dcca.fdx";
LoadExtension = "dict_dcca_3gpp.fdx";

# Peer: SMF (Gy)
ConnectPeer = "smf.epc.mnc001.mcc417.3gppnetwork.org" {
    ConnectTo = "10.10.0.139"; No_TLS; Port = 3890;
};

# Peer: S-CSCF (Ro)
ConnectPeer = "scscf.ims.mnc001.mcc417.3gppnetwork.org" {
    ConnectTo = "10.10.0.139"; No_TLS; Port = 3870;
};
```

### 注意事项

- `Identity` 必须与对端配置的 FQDN 一致
- OCS 使用非标准端口 3892（标准为 3868），需确保 SMF 和 S-CSCF 的 ConnectPeer 端口匹配
- `dict_dcca.fdx` 和 `dict_dcca_3gpp.fdx` 必须加载，否则无法解析 Credit-Control AVP
- `NoRelay` 表示 OCS 不转发消息，只处理本地请求

---

## 5. SMF Gy Peer 配置

SMF 的 freeDiameter 配置（`smf.conf`）中需添加 OCS peer：

```text
ConnectPeer = "ocs.epc.mnc001.mcc417.3gppnetwork.org" {
    ConnectTo = "10.10.0.139"; No_TLS; Port = 3892;
};
```

SMF 的 `smf.yaml` 中需启用 Gy：

```yaml
smf:
  freeDiameter: /usr/local/src/xcloud/install/etc/freeDiameter/smf.conf
```

SMF 会在 UE attach 时自动向 OCS 发送 Gy CCR-I。

---

## 6. S-CSCF Ro Peer 配置（Kamailio）

### scscf.xml

```xml
<Peer FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org"
      Realm="epc.mnc001.mcc417.3gppnetwork.org"
      port="3892"/>
<DefaultRoute FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org" metric="10"/>
```

### scscf.cfg

```text
#!define RO_FORCED_PEER "ocs.epc.mnc001.mcc417.3gppnetwork.org"
#!define RO_DESTINATION "ocs.epc.mnc001.mcc417.3gppnetwork.org"
#!define WITH_RO
#!define WITH_RO_TERM
```

| 定义 | 说明 |
|------|------|
| `WITH_RO` | 启用 Ro 接口（CCR-I/U/E） |
| `WITH_RO_TERM` | 启用 Ro 终止（CCR-T） |
| `RO_FORCED_PEER` | 强制指定 Ro Diameter peer |
| `RO_DESTINATION` | Ro 消息目标地址 |

### SMS Event Charging（MESSAGE 路由）

S-CSCF 在 `route[orig]` 中对 SIP MESSAGE 调用 `Ro_CCR_Event()`，在转发 SMSC 前完成计费：

```text
# kamailio_scscf.cfg route[orig]
#!ifdef WITH_RO
    if (is_method("MESSAGE")) {
        $var(cc_ret) = Ro_CCR_Event();
        if ($var(cc_ret) < 0) {
            sl_send_reply("402","Payment Required");
            exit;
        }
    }
#!endif
```

`Ro_CCR_Event()` 是 Kamailio `ims_charging` 模块新增的同步函数，发送 CCR-E（EVENT_REQUEST）到 OCS，匹配 `sms_rg4001_si1` 规则扣费。

---

## 7. MongoDB Collections

| Collection | 用途 | 关键字段 |
|------------|------|----------|
| `ocs_subscribers` | 用户信息 | imsi, msisdn, status, plan_id |
| `ocs_balances` | 余额 | data_total/used/reserved/available, voice_total/used/reserved/available, sms_total/used/available |
| `ocs_tariff_plans` | 套餐计划 | plan_id, rules[] |
| `ocs_sessions` | Diameter 会话 | session_id, imsi, state, interface_type |
| `ocs_usage_records` | 使用记录 | session_id, cc_request_type, used_seconds, total_octets, used_events |
| `ocs_reservations` | quota 预留 | session_id, reserved_octets, state |
| `ocs_events` | 审计事件 | event_type, operator, reason |
| `ocs_reconciliation_anomalies` | 对账异常元数据 | anomaly_id, type, imsi, severity, status, consecutive_detections |

### Balance Invariant

```text
data_total = data_used + data_reserved + data_available
voice_total = voice_used + voice_reserved + voice_available
sms_total = sms_used + sms_available
```

---

## 8. Tariff Plan 结构

默认套餐 `plan_default_10gb` 包含四条规则：

| rule_id | APN | charging_type | Rating-Group | Service-Identifier | quota_per_grant | unit |
|---------|-----|---------------|-------------|-------------------|-----------------|------|
| `internet_rg1001_si1` | internet | data_volume | 1001 | 1 | 10485760 (10MB) | octets |
| `ims_rg2001_si2` | ims | free | 2001 | 2 | 10485760 | octets |
| `voice_rg3001_si1` | ims | voice_time | 3001 | 1 | 60 | seconds |
| `sms_rg4001_si1` | ims | sms_event | 4001 | 1 | 1 | events |

- `data_volume`：按流量扣费，创建 reservation
- `free`：免费，不创建 reservation
- `voice_time`：按通话时长扣费，创建 voice reservation
- `sms_event`：按短信条数扣费，EVENT_REQUEST 一次性扣费，无 reservation

---

## 9. Build / Install

```bash
cd /usr/local/src/xcloud

# 编译
meson setup build --prefix=/usr/local/src/xcloud/install
ninja -C build

# 安装
ninja -C build install

# 验证
/usr/local/src/xcloud/install/bin/ocsd --help
```

---

## 10. 启停管理

### Screen 方式（开发环境）

```bash
# 创建 screen 会话
screen -dmS ocs

# 进入 screen
screen -x ocs

# 启动 OCS
cd /usr/local/src/xcloud/install
./bin/ocsd

# 退出 screen（OCS 继续运行）
# Ctrl+A, D

# 重新进入
screen -x ocs
```

### systemd 方式（生产环境）

```bash
# 启动
sudo systemctl start xcloud-ocsd

# 停止
sudo systemctl stop xcloud-ocsd

# 状态
sudo systemctl status xcloud-ocsd

# 日志
sudo journalctl -u xcloud-ocsd -f
```

---

## 11. 验证部署

```bash
# 1. 检查进程
ps aux | grep ocsd

# 2. 检查端口
ss -lntup | grep -E "3892|9090"

# 3. 检查健康状态
curl -s http://127.0.0.17:9090/ocs-info | jq .

# 4. 检查 Diameter 连接
grep "CONNECTED TO" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log

# 5. 检查 MongoDB
mongosh xcloud --eval 'db.ocs_subscribers.countDocuments()'
```

预期输出：

```text
ocs-info: status=ok, diameter=gy, mongodb=connected
日志: CONNECTED TO 'smf.epc.mnc001.mcc417.3gppnetwork.org'
日志: CONNECTED TO 'scscf.ims.mnc001.mcc417.3gppnetwork.org'
```

---

## 12. Session Lifecycle Manager 配置

OCS 内置一个 session lifecycle scanner，可在启动时扫描 active sessions 和 reservations 的一致性状态。当前版本默认以 dry-run 模式运行，不修改数据库。

### ocs.yaml 配置

#### Canonical Lifecycle Configuration（推荐）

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
    activation_budget:
      mode: limited
      max_cleanup_attempts: 1

  thresholds:
    inactivity: 3600
    very_stale: 86400
    max_lifetime: 86400
    confirmation_scans: 2

  recovery:
    closing_timeout: 300

  scope:
    automatic_imsi_mode: deny_all
    automatic_imsi_allowlist: []

  policies:
    session_only:
      enabled: true
      automatic: false
      apns:
        - internet

    safe:
      enabled: true
      automatic: false
      apns:
        - internet

    orphan_reconcile:
      enabled: false
      automatic: false
      apns:
        - internet

#  advanced:
#    fui_grace_timeout: 300
#    cleanup_cooldown: 30
#    blocked_backoff: 3600
```

#### Legacy Configuration（仍然兼容，已废弃）

```yaml
session_lifecycle:
  enabled: true
  dry_run: true
  startup_scan: true
  periodic_scan: false
  scan_interval: 600
  allow_manual_cleanup: false
  auto_cleanup_enabled: false
  auto_cleanup_safe: true
  auto_cleanup_session_only: true
  startup_cleanup: false
  initial_periodic_delay: 300
  inactivity_timeout: 3600
  very_stale_timeout: 86400
  max_lifetime: 86400
  fui_grace_timeout: 300
  max_cleanup_per_scan: 1
  cleanup_cooldown: 30
  blocked_backoff: 3600
  closing_recovery_timeout: 300
  consecutive_stale_scans_required: 2
  allow_orphan_reconciliation: false
  cleanup_apn_allowlist:
    - internet
```

> **注意**：Legacy flat key schema 已废弃，启动时会输出警告。新部署请使用 Canonical 配置格式。
> `schema_version` 字段已废弃，不再需要。系统自动从配置结构检测格式。

### Canonical 配置参数说明

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `enabled` | true | lifecycle 总开关 |
| `scan.startup` | true | OCS 启动时执行一次只读扫描 |
| `scan.interval` | 0 | 周期扫描间隔（秒），0=关闭周期扫描 |
| `execution.dry_run` | true | 只读模式，不写数据库 |
| `execution.manual_enabled` | false | 允许 CLI 手动清理 |
| `execution.automatic_enabled` | false | 允许周期自动清理 |
| `execution.max_per_scan` | 1 | 每次 Periodic invocation 的 Claim/Write 硬上限（全局单轮限制，覆盖所有 IMSI/APN/Decision） |
| `thresholds.inactivity` | 3600 | 无活动超时（秒） |
| `thresholds.very_stale` | 86400 | 极度过期超时（秒） |
| `thresholds.max_lifetime` | 86400 | session 最大生存时间（秒） |
| `thresholds.confirmation_scans` | 2 | 连续 stale 扫描次数要求（仅 Periodic 扫描累积，Startup 不推进） |
| `recovery.closing_timeout` | 300 | closing 状态恢复超时（秒） |
| `policies.*.enabled` | true | 该决策是否允许执行 |
| `policies.*.automatic` | false | 该决策是否允许自动执行 |
| `policies.*.apns` | ["internet"] | 允许的 APN 列表 |

### 自动执行完整门禁

自动 worker 实际写入必须**同时满足**：

```
session_lifecycle.enabled == true
AND scan.interval > 0
AND execution.dry_run == false
AND execution.automatic_enabled == true
AND policy.enabled == true
AND policy.automatic == true
AND APN allowed == true
AND stale confirmation satisfied
AND max_per_scan not exceeded
```

任一条件不满足 → 只扫描或 BLOCKED，数据库零写入。

### max_per_scan 执行预算

`max_per_scan` 是每次 Periodic invocation 的 Claim/Write 硬上限：

- **全局单轮限制**：覆盖所有 IMSI、APN、Decision
- **不是 Confirmation 候选数量限制**：所有候选仍会被评估和跟踪
- **预算消耗时机**：在调用 Claim 之前预占，即使 Claim 失败也不释放
- **Deferred 候选**：已确认但因预算不足被延迟的候选进入 `DEFERRED_MAX_PER_SCAN`
- **Deferred 下一轮**：重新验证 Fingerprint，未变化则保持 confirmed，变化则重置

扫描汇总日志输出：
```
attempted=1 claimed=1 processed=1 failed=0 deferred=5 max_per_scan=1
```

- `attempted`：预算内尝试 Claim 的候选数
- `claimed`：Claim 成功的候选数
- `processed`：完成 Event 写入的候选数
- `failed`：Claim 失败的候选数
- `deferred`：因预算不足被延迟的候选数

Dry-run 模式不受 `max_per_scan` 限制，仍观察和报告所有候选。

### Activation Budget（Activation 级累计上限）

`activation_budget` 限制一次 Automatic EXECUTE Activation 窗口内的总 Claim Attempt 数量。

```yaml
execution:
  activation_budget:
    mode: limited           # limited | unlimited
    max_cleanup_attempts: 1 # 仅 mode=limited 时生效
```

**Activation 生命周期**：

```text
开始条件：OCS 进入 automatic_enabled=true, dry_run=false, scope 有效, 至少一个 policy automatic=true
结束条件：automatic_enabled=false / dry_run=true / scan.interval=0 / 进程退出 / 配置变化
```

**关键语义**：

- `mode=limited`：累计 Claim Attempt 达到 `max_cleanup_attempts` 后，后续候选标记为 `DEFERRED_ACTIVATION_BUDGET_EXHAUSTED`
- `mode=unlimited`：不限制 Activation 内的 Claim Attempt 数量
- **Claim 失败也消耗 Budget**：`activation_attempted++` 在 Claim 之前执行
- **新 Activation 重置计数**：配置变化或 automatic 重新开启时创建新 Activation，计数器清零
- **新 Activation 清除 EXECUTE Confirmation**：所有 EXECUTE domain 的确认计数重置
- **进程生命周期级**：Activation Budget 不持久化跨进程状态。OCS restart 创建新 Activation 并获得新 Budget

**默认值**：`mode=limited`, `max_cleanup_attempts=1`

**与 max_per_scan 的关系**：

```text
max_per_scan: 每次 Periodic invocation 的 Claim/Write 硬上限（单轮限制）
activation_budget: 一次 Activation 窗口的累计 Claim Attempt 上限（跨轮限制）

两者同时生效：任一预算耗尽 → 候选被 Deferred
```

**配置校验**：

| 配置 | 结果 |
|------|------|
| `mode=limited` + `max_cleanup_attempts >= 1` | 合法 |
| `mode=limited` + `max_cleanup_attempts = 0` | FATAL |
| `mode=limited` + `max_cleanup_attempts < 0` | FATAL |
| `mode=unlimited`（不需要 max_cleanup_attempts） | 合法 |
| `mode=invalid` | FATAL |

**Metrics**：

| Metric | 说明 |
|--------|------|
| `ocs_gy_lifecycle_activation_attempted_total` | Activation 内累计 Claim Attempt |
| `ocs_gy_lifecycle_activation_processed_total` | Activation 内累计成功 Cleanup |
| `ocs_gy_lifecycle_activation_failed_total` | Activation 内累计 Claim 失败 |
| `ocs_gy_lifecycle_activation_budget_exhausted_total` | Activation Budget 耗尽次数 |

**Endpoint 字段**（`/session-lifecycle-info` → `activation`）：

```text
activation_budget_mode
max_cleanup_attempts
activation_id
activation_attempted
activation_claimed
activation_processed
activation_failed
activation_remaining
activation_budget_exhausted
```

### APN 执行门禁（Decision-Level APN Policy）

APN 门禁控制哪些 APN 的 session 可以被 lifecycle cleanup。v2 为每种决策配置独立的 APN 白名单。

**显式空列表**：`apns: []` 表示拒绝所有 APN（不回退）。

**默认行为**：
- 配置缺失时，默认只允许 `internet`。
- 空列表表示拒绝所有 APN（不表示允许全部）。
- 不支持通配符或子串匹配。
- APN 规范化：去除首尾空格，转小写，精确比较。
- `ims` 默认不允许。
- APN 字段缺失或空字符串必须拒绝。

**安全约束**：
- 最多允许 16 个 APN。
- 单个 APN 最长 100 字节。
- 超过限制会导致 OCS 启动失败。
- APN 门禁同时覆盖 C scanner、JS Plan、JS Apply、恢复路径。
- Claim 后保存 frozen policy evidence（cleanup_apn_policy_name, cleanup_apn_policy_version）。
- 恢复路径使用 frozen policy，不随配置变化。
- Manual 和 auto cleanup 使用同一门禁。

### 手动单 Session 清理（allow_manual_cleanup）

当 `allow_manual_cleanup: true` 时，可使用 `misc/tools/ocs/ocs-session-cleanup.js` 对单个 session 执行手动安全清理。该工具采用 plan/apply 两阶段流程：

1. **Plan 阶段**：严格只读（零数据库写入），分析 session 状态，输出 `plan_hash`（SHA-256）和 `plan_token`（无状态快照 Token）。
2. **Apply 阶段**：携带 `plan_hash` 和 `plan_token`，验证数据库状态未变化后执行清理操作（关闭 reservation、更新余额、关闭 session、写审计事件）。

Plan Token 特性：
- Token 包含 Plan 时刻的完整快照（Base64URL 编码），用于 Apply 时变化检测
- Token 不存储到数据库，仅由操作员保管
- Token 有效期由数据库状态自然决定：状态变化 → Hash 变化 → Token 自动失效
- Token 仅用于人工 cleanup，C periodic worker 不使用 Token

工具限制：
- 默认 `allow_manual_cleanup: false`，需显式启用。
- BLOCKED 状态的 session 不可清理（无 `--force` 覆盖）。
- 每次仅处理一个 session。
- 使用 `cleanup_token` 保证原子所有权，`cleanup_stage` 跟踪进度。
- Claim 成功后才写入冻结字段（`cleanup_decision`、`cleanup_apn`、`cleanup_plan_hash` 等）。
- C periodic worker 和 JS CLI 均在 Claim 后写入冻结字段，供恢复时校验。

### Cleanup 写入矩阵

三种 Decision 的实际 MongoDB 文档写入如下：

| Decision | session_modified | reservation_modified | balance_modified | event_inserted | usage_inserted | total_writes |
|----------|:---:|:---:|:---:|:---:|:---:|:---:|
| SESSION_ONLY | 1 | 0 | 0 | 1 | 0 | **2** |
| SAFE | 1 | 1 | 1 | 1 | 0 | **4** |
| ORPHAN_RESERVATION_RECONCILE | 1 | 1 | 0 | 1 | 0 | **3** |

说明：
- `session_modified`：Session 文档发生修改（state、cleanup_stage 等）。同一 Session 多次更新按 1 计。
- `reservation_modified`：至少一个 Reservation 文档被修改。
- `balance_modified`：Balance 文档被修改。
- `event_inserted`：成功插入新的 lifecycle Event。
- `usage_inserted`：成功插入 Usage Record。
- `total_writes` = 以上五个字段之和。

SESSION_ONLY 不修改 Reservation 或 Balance，仅关闭 Session 并写 Event。

### Claim 后 Decision 重校验

Claim 成功后，Resume 路径会重新读取当前 Reservation/Balance 条件，重新计算业务原始 Decision，与冻结 `cleanup_decision` 比较：

- SESSION_ONLY → 新增 active Reservation → `RECOVERY_BLOCKED (CLEANUP_DECISION_CHANGED)`
- SAFE → Reservation 消失 → 降级为 SESSION_ONLY 继续
- 配置变化（如 APN allowlist 删除）→ 使用冻结策略恢复，不阻塞

业务状态变化（Reservation 增减、Balance 变化）必须阻塞。运行配置变化可使用冻结策略恢复。

### SESSION_CLOSED Event 恢复

如果 cleanup 执行到 `SESSION_CLOSED` 阶段后中断（Event 未写入），恢复路径会：

1. 检查 Event 是否已存在（幂等）
2. 如不存在，使用冻结 Decision 写入 Event
3. 更新 `cleanup_stage` 为 `EVENT_WRITTEN`

```text
state=closed, cleanup_stage=SESSION_CLOSED, Event 缺失
→ 写入 Event → cleanup_stage=EVENT_WRITTEN

state=closed, cleanup_stage=SESSION_CLOSED, Event 已存在
→ 仅更新 cleanup_stage → EVENT_WRITTEN

state=closed, cleanup_stage=EVENT_WRITTEN
→ ALREADY_CLOSED, total_writes=0
```

配置示例：

```yaml
ocs:
  gy:
    session_lifecycle:
      enabled: true
      dry_run: true
      startup_scan: true
      allow_manual_cleanup: true   # 启用手动清理 CLI 工具
```

详细用法参见 `misc/tools/ocs/README-OCS.md` 中的 `ocs-session-cleanup.js` 章节。

### Session 新鲜度分类

scanner 根据 session 最后活动时间将 active session 分为四类：

| 分类 | 条件 | 含义 |
|------|------|------|
| fresh | last_activity <= 600s | 正常活跃 session |
| suspect | 600s < last_activity <= 3600s | 可能异常，需关注 |
| stale | 3600s < last_activity <= 86400s | 疑似残留 session |
| very_stale | last_activity > 86400s | 几乎确定是残留 session |

### BLOCKED 原因分类

当 scanner 检测到 session 或 reservation 存在一致性问题时，会标记为 BLOCKED 并记录具体原因：

| BLOCKED 原因 | 说明 |
|--------------|------|
| `BALANCE_INVARIANT_MISMATCH` | balance 不等式不成立 |
| `ACTIVE_RESERVATION_NOT_IN_BALANCE` | active reservation 的 session 在 balance 中找不到对应数据 |
| `BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION` | balance.data_reserved > 0 但没有对应的 active reservation |
| `DUPLICATE_ACTIVE_RESERVATION` | 同一 session 存在多个 active reservation |
| `MISSING_ACTIVITY_TIMESTAMP` | session 缺少 last_update_at 或 started_at 字段 |
| `SUBSCRIBER_RESERVATION_PARTITION_MISMATCH` | 非目标 reservation sum 不等于 balance.data_reserved（可能存在多个 orphan） |

### 干预期望

```text
1. startup_scan=true + dry_run=true 时：OCS 启动扫描一次，结果写入日志，不修改 DB
2. 通过 /session-lifecycle-info endpoint 查看扫描结果
3. 确认无误后，可将 dry_run 设为 false 启用自动清理（谨慎操作）
4. periodic_scan=true 时按 scan_interval 周期扫描（当前建议保持 false）
```

### 周期扫描与自动清理

在原有 session lifecycle scanner 基础上新增周期扫描（periodic scan）和自动清理（auto-cleanup）能力。默认全部关闭，需显式启用。

#### 新增配置字段

在 `session_lifecycle` 段下新增以下字段：

```yaml
ocs:
  gy:
    session_lifecycle:
      # --- 原有字段 ---
      enabled: true
      dry_run: true
      startup_scan: true
      periodic_scan: false
      inactivity_timeout: 3600
      very_stale_timeout: 86400
      max_lifetime: 86400
      fui_grace_timeout: 300
      scan_interval: 600

      # --- 周期扫描与自动清理字段 ---
      auto_cleanup_enabled: false        # 启用周期自动清理
      auto_cleanup_safe: true            # 允许 SAFE 级别自动清理
      auto_cleanup_session_only: true    # 允许 SESSION_ONLY 级别自动清理
      startup_cleanup: false             # 启动时执行清理（而非仅扫描）
      initial_periodic_delay: 300          # 启动后等待秒数再执行首次清理
      max_cleanup_per_scan: 1            # 每次扫描周期最多清理 session 数
      cleanup_cooldown: 30               # 两次清理周期之间的冷却秒数
      blocked_backoff: 3600              # BLOCKED session 日志重复间隔（秒）
      closing_recovery_timeout: 300      # 中断清理恢复超时（秒）
```

#### 参数说明

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `auto_cleanup_enabled` | false | 是否启用周期自动清理。关闭时 periodic_scan 仅记录不清理 |
| `auto_cleanup_safe` | true | 是否允许清理 SAFE 级别 session（balance 一致、无 active reservation） |
| `auto_cleanup_session_only` | true | 是否允许清理 SESSION_ONLY 级别 session（仅关闭 session，不动 reservation/balance） |
| `startup_cleanup` | false | OCS 启动时是否执行清理（与 startup_scan 独立，startup_scan 仅扫描） |
| `initial_periodic_delay` | 300 | 启动后等待秒数，避免 Diameter peer 尚未建链时误判 session 为 stale |
| `max_cleanup_per_scan` | 1 | 每次扫描周期最多清理的 session 数量，防止批量清理引发连锁问题 |
| `cleanup_cooldown` | 30 | 两次清理操作之间的最小间隔（秒） |
| `blocked_backoff` | 3600 | BLOCKED session 日志的重复打印间隔（秒），避免日志洪泛 |
| `closing_recovery_timeout` | 300 | 上次清理中断后（OCS 重启），等待此秒数后才恢复清理该 session |
| `consecutive_stale_scans_required` | 2 | session 必须连续被判定为 stale 的扫描次数，才允许成为自动清理候选 |

#### 连续 Stale 确认机制

为防止因网络抖动或临时延迟导致正常 session 被误清理，lifecycle scanner 要求 session 必须连续多轮被判定为 STALE/VERY_STALE 后，才允许成为自动清理候选。

**工作原理：**

```text
每轮扫描：
  STALE/VERY_STALE → consecutive_count += 1
  FRESH/SUSPECT    → consecutive_count = 0（session 恢复活跃）

判定：
  consecutive_count >= required → 允许清理（SAFE/SESSION_ONLY）
  consecutive_count < required  → PENDING_CONFIRMATION（不清理）
```

**关键特性：**

- 计数为进程内状态，保存在内存中，不写入 MongoDB
- OCS 重启后计数全部清零，重新开始
- FRESH/SUSPECT 分类或收到新 CCR-U 会清零计数
- BLOCKED 状态不受连续确认影响，始终 BLOCKED
- MAX_LIFETIME 也需要连续确认达标后才能清理
- 进程退出时自动释放内存
- 最大跟踪容量为 256 个 session（`MAX_CONSECUTIVE_STALE_TRACKED`）
- 容量满时，新 session 无法跟踪，保持 PENDING_CONFIRMATION 状态（fail-safe）
- 容量满时会打印 WARNING 日志

**配置：**

```yaml
session_lifecycle:
  consecutive_stale_scans_required: 2   # 默认值，建议范围 1-10
```

**默认值说明：**

- 默认 2 表示 session 至少连续 2 轮（约 20 分钟，scan_interval=600）被判定为 stale 才允许清理
- 设置为 1 等同于旧行为（单轮判定即可清理）
- 建议生产环境保持 2 或更高

#### 自动清理执行的四道门控

自动清理必须同时满足以下四个条件才会真正执行清理操作：

```text
条件 1: enabled = true              （lifecycle scanner 总开关）
条件 2: dry_run = false             （非 dry-run 模式）
条件 3: periodic_scan = true        （周期扫描已启用）
条件 4: auto_cleanup_enabled = true （自动清理已启用）

四道门全部通过 → 执行自动清理
任一道门关闭 → periodic_scan 仅记录扫描结果，不执行清理
```

#### 清理级别

自动清理按 session 状态分为两个级别，由配置独立控制：

| 级别 | 配置字段 | 说明 |
|------|----------|------|
| SAFE | `auto_cleanup_safe` | session balance 一致、无 active reservation，可安全关闭 |
| SESSION_ONLY | `auto_cleanup_session_only` | 仅关闭 session 文档，不动 reservation 和 balance |

BLOCKED 状态的 session 永远不会被自动清理，需人工介入。

#### 生产启用步骤

逐步启用，每步确认无误后再进入下一步：

**第一步：dry-run 扫描确认**

```yaml
session_lifecycle:
  enabled: true
  dry_run: true
  startup_scan: true
  periodic_scan: true
```

检查日志和 `/session-lifecycle-info` endpoint，确认扫描结果无异常。

**第二步：启用自动清理**

```yaml
session_lifecycle:
  enabled: true
  dry_run: false
  periodic_scan: true
  auto_cleanup_enabled: true
  initial_periodic_delay: 300
  max_cleanup_per_scan: 1
  cleanup_cooldown: 30
```

**第三步：根据需要调整清理级别**

```yaml
session_lifecycle:
  auto_cleanup_safe: true
  auto_cleanup_session_only: true
```

#### 回滚步骤

关闭自动清理，保留周期扫描（仅记录不清理）：

```yaml
session_lifecycle:
  auto_cleanup_enabled: false
```

完全关闭周期扫描：

```yaml
session_lifecycle:
  periodic_scan: false
  auto_cleanup_enabled: false
```

#### 安全默认值

生产部署模板中所有自动清理相关字段默认关闭：

```yaml
session_lifecycle:
  enabled: false
  dry_run: true
  periodic_scan: false
  auto_cleanup_enabled: false
  startup_cleanup: false
  auto_cleanup_safe: true
  auto_cleanup_session_only: true
  initial_periodic_delay: 300
  max_cleanup_per_scan: 1
  cleanup_cooldown: 30
  blocked_backoff: 3600
  closing_recovery_timeout: 300
```

即使 `auto_cleanup_safe` 和 `auto_cleanup_session_only` 默认为 true，由于 `auto_cleanup_enabled` 和 `periodic_scan` 默认为 false，自动清理不会执行。启用前必须显式打开四道门控。

### Orphan Reservation Reconciliation

当 SMF/PGW-C 异常断开（进程崩溃、网络中断）时，OCS 可能残留一个 active reservation，但 balance.data_reserved 已被 CCR-T 流程清零（reservation 未反映在 balance 中）。这种 reservation 称为 **orphan reservation**。

Orphan reservation 的特征：
- `state=active`
- balance.data_reserved=0（balance 认为没有预留）
- balance invariant 成立（data_total = data_used + data_reserved + data_available）
- 仅有一个 active reservation，且其 reserved_octets 与 balance.data_reserved 不匹配

#### 为什么不能使用普通 release

普通 reservation release 会从 data_reserved 减去 reserved_octets 并加回 data_available。但 orphan reservation 的 balance.data_reserved=0，普通 release 会导致 data_reserved 变为负数，破坏 balance invariant。

#### 为什么不能手工增加 data_available

手工增加 data_available 会破坏 balance invariant（data_total != data_used + data_reserved + data_available），导致 billing-check 永久报错。

#### Orphan Reconciliation 行为

Orphan reconciliation 是一个**元数据修复**操作，不修改 balance：

| 操作 | 说明 |
|------|------|
| reservation state | active → orphaned |
| balance | 完全不变 |
| session | 关闭（state=closed） |
| event | 写入一条 `session_lifecycle_orphan_reconcile` |
| usage | 不新增 |
| released_bytes_total | 不增加（非余额释放） |

#### 新增配置字段

```yaml
ocs:
  gy:
    session_lifecycle:
      allow_orphan_reconciliation: false   # 默认关闭
```

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `allow_orphan_reconciliation` | false | 是否允许 orphan reservation reconciliation |

#### 安全约束

1. **默认关闭**：`allow_orphan_reconciliation: false`
2. **不自动执行**：periodic worker 永远不自动执行 ORPHAN 决策，仅手动 CLI 可触发
3. **单 session 限制**：每次仅处理一个 session
4. **前提检查**：
   - balance invariant 成立
   - 目标 session 仅有一个 active reservation
   - reservation 未反映在 balance 中（`subscriber_sum != balance.data_reserved`）
   - 精确分区校验：`non_target_active_reserved_sum == balance.data_reserved`
     - 证明所有其他 active reservation 已完整反映在 balance 中
     - 仅目标 session 的 reservation 是 orphan
   - `allow_orphan_reconciliation=true`
5. **幂等**：重复 apply 返回 ALREADY_CLOSED，不修改数据库
6. **并发安全**：cleanup_token 原子抢占，仅一个 apply 成功
7. **Apply 后重新校验**：claim 成功后重新查询 reservation 和 balance，确保分区关系未被并发 CCR-U 打破

#### IMSI Scope 三态模式

Automatic cleanup 支持三种 IMSI 范围模式：

| 模式 | 配置 | 行为 |
|------|------|------|
| `deny_all` | `scope.automatic_imsi_mode: deny_all` | 拒绝所有 Automatic Cleanup（默认，最安全） |
| `allowlist` | `scope.automatic_imsi_mode: allowlist` + `scope.automatic_imsi_allowlist: [...]` | 仅允许列表中的 IMSI |
| `all` | `scope.automatic_imsi_mode: all` | 所有满足其他门禁的用户均可进入 |

**完整门禁**：

```
Automatic cleanup write allowed =
  lifecycle enabled
  AND scan.interval > 0
  AND execution.dry_run == false
  AND execution.automatic_enabled == true
  AND automatic_scope_allows(session.imsi)
  AND decision policy.enabled == true
  AND decision policy.automatic == true
  AND normalized APN is allowed
  AND stale confirmation is satisfied
  AND max_per_scan is not exceeded
```

**兼容性**：如果配置存在 `automatic_imsi_allowlist` 但没有 `automatic_imsi_mode`：
- 非空列表 → effective mode=allowlist
- 空列表 → effective mode=deny_all
- 输出一次 deprecation warning

**Manual Cleanup 不受 Scope 影响**。

**配置冲突**：以下组合启动失败：
- `deny_all` + 非空 allowlist
- `all` + 非空 allowlist
- `allowlist` + 空 allowlist

#### Reservation 分区公式

Orphan reconciliation 的核心判定基于精确的 reservation 分区对账：

```text
subscriber_active_reserved_sum
  = non_target_active_reserved_sum + target_orphan_reserved_octets

只有当 non_target_active_reserved_sum == balance.data_reserved 时才允许 reconcile
```

- `subscriber_active_reserved_sum`：同 IMSI 所有 active reservation 的总和
- `target_orphan_reserved_octets`：目标 session 的 active reservation 字节数
- `non_target_active_reserved_sum`：其他 session 的 active reservation 总和
- `balance.data_reserved`：balance 中记录的 reserved 字节数

不允许的场景：
- `non_target_active_reserved_sum != balance.data_reserved`（其他 reservation 也有 mismatch）
- 存在第二个 orphan reservation（会导致 non_target_sum 偏大）

#### 启用步骤

```bash
# 1. 临时启用（单次操作后恢复 false）
# 修改 ocs.yaml: allow_orphan_reconciliation: true
# 重启 OCS

# 2. 执行 Plan（只读预览）
OCS_SESSION_ID="<session_id>" OCS_PLAN=1 OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# 3. 确认后执行 Apply
OCS_SESSION_ID="<session_id>" OCS_APPLY=1 \
  OCS_CONFIRM_SESSION_ID="<session_id>" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js

# 4. 恢复安全配置
# 修改 ocs.yaml: allow_orphan_reconciliation: false
# 重启 OCS
```

#### 真实执行前的检查

执行 orphan reconciliation 前，必须确认：

1. UE 已离线（无活跃数据业务）
2. 同 IMSI 无 FRESH/SUSPECT session
3. billing-check 确认唯一错误为 RESERVATION_MISMATCH
4. balance invariant 成立

---

## 9. Retroactive 审计补录

当历史余额修正通过 `mongosh` 直接执行 `$set` 而未写入 `ocs_events` 时，使用 `ocs-record-manual-reconciliation-audit.js` 补录 retroactive 审计 event。

### 用途

- 为历史直接 MongoDB 余额修正建立标准化审计追溯
- **只写 `ocs_events`**，不修改余额、session、reservation 或 usage
- 幂等：重复执行不产生重复 event

### Event Schema

| 字段 | 说明 |
|------|------|
| `event_type` | `manual_balance_reconciliation_audit` |
| `audit_mode` | `retroactive`（事后补录） |
| `event_effect` | `audit_only`（不代表实时操作） |
| `imsi` | 目标 IMSI |
| `resource` | 资源类型（如 `data_volume`） |
| `reason_code` | 修正原因代码 |
| `reason` | 修正原因描述 |
| `before` | 修正前值 |
| `after` | 修正后值 |
| `delta` | 变化量 |
| `source` | 原操作来源（如 `mongosh_direct_update`） |
| `original_operation_at` | 原操作时间（null 表示未知） |
| `original_operation_time_known` | 原操作时间是否已知 |
| `recorded_at` | 补录时间（当前真实时间） |
| `metadata_gap` | 原操作是否未正确更新 version |
| `metadata_gap_fields` | 未更新的字段列表 |
| `idempotency_key` | 幂等键（保证不重复） |

### 使用方法

详见 `misc/tools/ocs/README-OCS.md` 的 "Retroactive 审计补录" 章节。

### 约束

- **禁止**直接使用 `mongosh $set` 修改余额
- 标准余额调整必须使用 `ocs-adjust-balance.js` 或 `ocs-reset-cycle.js`
- 如已发生直接修改，使用此工具补录 retroactive 审计 event
- `original_operation_at` 未知时必须为 null，不得伪造
- `recorded_at` 是补录时间，不是原操作时间

---

## 24. Deterministic Candidate Ordering

Session Lifecycle cleanup candidates are sorted deterministically before `max_per_scan` and Activation Budget are applied.

### Sort Contract

| Priority | Key | Direction | Rationale |
|----------|-----|-----------|-----------|
| Primary | Classification severity | VERY_STALE → STALE | Most urgent first |
| Secondary | `last_activity_at` | ASC (oldest first) | Longest idle first |
| Tertiary | `Session-Id` | ASC | Deterministic tie-breaker |

### Implementation

Sorting occurs in `session-lifecycle.c` via `qsort()` with `candidate_compare()` comparator, **after** all plans are built (Pass 1) and **before** cleanup execution (Pass 2).

The sort does **not** depend on:
- MongoDB natural order (`_id` insertion order)
- Allowlist order
- ObjectId ordering

### Canonical Activity Field

The canonical "last activity" field is `last_update_at`. If absent, falls back to `started_at`. This is the same field used for classification (inactivity calculation).

---

## 25. SAFE Production Support Level

### Supported

- SAFE Automatic with explicit IMSI allowlist
- Decision-level APN allowlist
- `max_per_scan` limit
- Limited Activation Budget (`mode: limited`)
- Operator-controlled activation window (process-lifecycle scoped)

### Not Supported

- SAFE unlimited unattended operation (restart resets budget)
- SAFE `all` mode
- SAFE persistent automatic quota across restart

### Restart Semantics

OCS restart creates a new Activation with a new budget. This is by design — the activation budget is process-lifecycle scoped. After restart:
- New `activation_id` generated
- `attempted`, `processed`, `failed` counters reset to 0
- EXECUTE confirmation entries cleared
- New confirmation cycle begins

### Recommended Config for Controlled Batch

```yaml
session_lifecycle:
  execution:
    dry_run: false
    automatic_enabled: true
    max_per_scan: 1
    activation_budget:
      mode: limited
      max_cleanup_attempts: 1
  scope:
    automatic_imsi_mode: allow_list
    automatic_imsi_allowlist:
      - "417010000000002"
```

---

## 26. ORPHAN Policy

ORPHAN reconcile is **manual/recovery only** in production.

### Config

```yaml
policies:
  orphan_reconcile:
    enabled: false      # no automatic processing
    automatic: false    # must be false
```

- `automatic: true` is **rejected** by config validation (FATAL)
- `enabled: true` allows manual/recovery paths only
- Production automatic ORPHAN processing is **NOT SUPPORTED**

---

## 27. Metrics: Family vs Series

| Metric | Meaning |
|--------|---------|
| `metric_family_count` | Number of registered metric families (fixed per build) |
| `active_series_count` | Number of active time series (dynamic, varies with label cardinality) |

Baseline (current build): `metric_family_count = 43`

`active_series_count` varies based on active label combinations (IMSI, APN, decision type, etc.).

---

## 28. Recovery Fault Tolerance

The cleanup pipeline uses a stage-based recovery model:

| Stage | Crash Recovery Behavior |
|-------|------------------------|
| CLAIMED | Re-scan detects `cleanup_stage=CLAIMED`, resumes from reservation release |
| RESERVATION_CLOSED | Re-scan detects stage, skips reservation release, proceeds to balance update |
| BALANCE_UPDATED | Re-scan detects stage, skips balance update, proceeds to session close |
| SESSION_CLOSED | Re-scan detects stage, skips session close, proceeds to event write |
| EVENT_WRITTEN | Terminal state — no further action |

Each step is idempotent:
- Reservation release: checks state before releasing
- Balance update: uses version-based optimistic concurrency
- Session close: checks current state before closing
- Event write: uses idempotency key to prevent duplicates

---

## 29. Billing Reconciliation Engine

只读 Reconciliation Engine，对 subscriber / balance / reservation / session / usage / event 进行一致性检查。

### HTTP API

```bash
# 单用户详细检查
curl -s "http://127.0.0.17:9090/reconciliation?imsi=417010000000003" | jq .

# 全局摘要
curl -s "http://127.0.0.17:9090/reconciliation" | jq .
```

### 核心保证

| 保证 | 说明 |
|------|------|
| READ ONLY | 不修改任何 MongoDB 文档 |
| DETERMINISTIC | 相同数据快照 → 相同结果 |
| IDEMPOTENT | 重复扫描产生相同 anomaly ID |
| EXPLAINABLE | 每个异常包含人类可读解释 |

### Anomaly Severity

| 级别 | 含义 |
|------|------|
| INFO | 合法但值得观察 |
| WARNING | 可能是瞬态或历史数据问题 |
| ERROR | 明确数据不一致 |
| CRITICAL | 明确账务错误（balance invariant / double charge） |

### 主要 Anomaly 类型

| 类型 | 严重性 | 说明 |
|------|--------|------|
| BALANCE_ACCOUNTING_MISMATCH | CRITICAL | balance 等式不成立 |
| BALANCE_RESERVED_MISMATCH | CRITICAL | reservation sum != balance.data_reserved |
| ACTIVE_RESERVATION_WITHOUT_SESSION | ERROR | orphan reservation |
| CLOSED_SESSION_WITH_ACTIVE_RESERVATION | ERROR | 状态不一致 |
| STUCK_CLOSING_SESSION | WARNING | closing session 超时 |
| MISSING_LIFECYCLE_EVENT | ERROR | 期望的 event 未找到 |
| SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE | CRITICAL | SESSION_ONLY 修改了 balance |
| DUPLICATE_USAGE_RECORD | ERROR | 重复 usage |

详细文档见 `docs/ocs/OCS-RECONCILIATION.md`。

### Reconciliation 执行策略

| 能力 | 状态 |
|------|------|
| Periodic reconciliation | SUPPORTED（能力存在） |
| Production periodic execution | OFF（默认关闭） |
| Manual read-only reconciliation | SUPPORTED |
| Automatic repair/remediation | NOT SUPPORTED（只读设计） |

**生产写入策略：**
- 业务集合（`ocs_balances`、`ocs_sessions`、`ocs_reservations`、`ocs_usage_records`）：reconciliation 期间只读
- 元数据集合（`ocs_reconciliation_anomalies`）：允许写入（anomaly 生命周期跟踪）

### 运行时限制

| 限制 | 说明 |
|------|------|
| Single ocsd process | 支持的并发模型 |
| Multiple ocsd sharing same MongoDB | NOT SUPPORTED / NOT PROVEN |
| `ccri_lock` / `db_lock` | 可能序列化跨 subscriber 路径（性能限制，非正确性问题） |

## 10. 受控部署与精确 SHA CI 流程（2026-12 修订）

```text
1. 候选构建：./compile-isolated.sh 生成 build-isolated/ 与 install-isolated/，用于回归；
   生产安装树 install/ 只在确定部署时由 ./compile.sh 写入
2. 本地回归：完整矩阵（含 Diameter 报文级、fence、allocation、cleanup）全绿；
   缺失 harness 必须显式失败，禁止回退到旧构建
3. 提交并 push origin/develop；核对远端 HEAD 等于候选 SHA
4. 查询该精确 SHA 的 CI run，逐 job/step 核对；QUEUED/IN_PROGRESS/CANCELLED/SKIPPED 均不算通过
5. 部署前 preflight：记录当前 PID、/proc/<pid>/exe 路径与 SHA-256、启动命令、配置、
   活跃会话/预留、未完成分配意图、索引、Diameter 对端；备份回滚可执行文件
6. 安装：保留旧二进制副本，复制候选到 install/bin/ocsd，校验 SHA-256 与源 SHA 对应
7. 重启：screen -x ocs 内 Ctrl+C 退出，在同一会话执行原启动命令；禁止 killall/pkill、禁止另开会话
8. 校验：新 PID、exe 哈希、3892/9090 监听、MongoDB 连通、Diameter 对端、单实例、日志无新错误
9. 回滚边界：若候选已写入旧构建无法解释的持久状态（未完成分配意图），先禁止回滚，
   由新构建完成恢复后再评估；回滚后必须重新走 CI 与真机验证
```

### 绝对禁止

```text
- 未通过精确 SHA CI 的候选不得部署
- 不得删除会话、清余额或删除预留证据来让部署“看起来干净”
- 不得把隔离构建产物当作生产安装产物，除非显式复制并记录哈希
```
