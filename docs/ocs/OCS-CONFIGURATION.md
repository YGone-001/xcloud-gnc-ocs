# OCS Configuration Reference

OCS 配置文件字段说明与使用指南。

---

## 相关文档

| 文档 | 说明 |
|------|------|
| [OCS-GY-RO-DEPLOYMENT.md](OCS-GY-RO-DEPLOYMENT.md) | 部署指南 |
| [OCS-TOOLS-TESTING.md](OCS-TOOLS-TESTING.md) | 工具与测试脚本 |
| [OCS-GY-RO-TROUBLESHOOTING.md](OCS-GY-RO-TROUBLESHOOTING.md) | 故障排查 |

---

## 配置文件位置

| 文件 | 路径 | 说明 |
|------|------|------|
| OCS 主配置 | `/etc/xcloud/ocs.yaml` | OCS 进程配置 |
| Diameter 配置 | `/etc/freeDiameter/ocs.conf` | freeDiameter 协议栈配置 |

---

## ocs.yaml 完整字段说明

### 顶层字段

```yaml
db_uri: mongodb://localhost/xcloud
logger:
  file:
    path: /var/log/xcloud/ocs.log
  # level: info   # fatal|error|warn|info(default)|debug|trace

license:
  lic_service_ip: 127.0.0.1
  lic_service_port: 21001
  ne_type: ocs
  auth_plmn: 00101
  timeout: 1000

global:
  max:
    ue: 1024
    # peer: 64

ocs:
  freeDiameter: /etc/freeDiameter/ocs.conf
  session_lifecycle: { ... }
  metrics:
    server: [ ... ]
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `db_uri` | string | `mongodb://localhost/xcloud` | MongoDB 连接 URI |
| `logger.file.path` | string | `/var/log/xcloud/ocs.log` | 日志文件路径 |
| `logger.level` | string | `info` | 日志级别：fatal/error/warn/info/debug/trace |
| `license.*` | — | — | License 授权配置，仅 `-Dlic=true` 构建生效，见下节 |
| `global.max.ue` | int | `1024` | 最大 UE 数量（影响内存分配） |
| `global.max.peer` | int | `64` | 最大 Diameter peer 数量 |
| `ocs.freeDiameter` | string | — | freeDiameter 配置文件路径 |

---

### license

License 授权（`-Dlic=true` 构建时启用）。默认构建（`-Dlic=false`）完全忽略该段。

进程启动时用 `lic_service_ip:lic_service_port` 向 License 服务器做一次授权校验，
携带 `ne_type` 与 `auth_plmn`，超时 `timeout` 毫秒。

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `lic_service_ip` | string | — | License 授权服务器 IP，**必填** |
| `lic_service_port` | int | `21001` | License 授权服务器端口 |
| `ne_type` | string | — | 网元类型，OCS 填 `ocs`，**必填** |
| `auth_plmn` | string | — | 授权 PLMN（如 `00101`），**必填** |
| `timeout` | int | `1000` | 授权超时毫秒数；未配置或 ≤0 时告警并回退为 `1000` |

行为约定：

```text
1. -Dlic=true 且三项必填齐全 → 调用 authorizationDefault() 做授权
2. -Dlic=true 但 lic_service_ip/ne_type/auth_plmn 任一缺失
   → ogs_fatal("license config incomplete: ...") 并返回 OGS_ERROR，进程拒绝启动
3. timeout 缺失或 ≤0 → ogs_warn 并按 1000 ms 执行
4. 授权失败或超时 → liblic_access 打印失败原因后调用 exit，进程终止
   （实测不可达服务器输出：get-authorization-param timeout.. / authorization failed, exit...）
5. -Dlic=false 构建完全不解析该段，配置里留着也不影响启动
```

> 凭据 `xCloud` / `xCloud@123` 目前为编译期固定值，与 xCloud License 服务器约定一致。

---

### ocs.freeDiameter

可以是文件路径（引用 `.conf` 文件），也可以内联配置：

#### 方式 1：引用外部文件

```yaml
ocs:
  freeDiameter: /etc/freeDiameter/ocs.conf
```

#### 方式 2：内联配置

```yaml
ocs:
  freeDiameter:
    identity: ocs.localdomain
    realm: localdomain
    port: 3868
    sec_port: 5868
    listen_on: 127.0.0.1
    no_fwd: true
    load_extension:
      - module: dict_dcca.fdx
      - module: dict_dcca_3gpp.fdx
    connect:
      - identity: smf.localdomain
        address: 127.0.0.4
        port: 3868
    tc_timer: 30
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `identity` | string | 主机 FQDN | Diameter Identity（FQDN） |
| `realm` | string | Identity 域名部分 | Diameter Realm |
| `port` | int | `3868` | Diameter 监听端口（TCP/SCTP） |
| `sec_port` | int | `5868` | Diameter TLS 监听端口 |
| `listen_on` | string | 所有地址 | 绑定的本地地址 |
| `no_fwd` | bool | `false` | 禁用消息转发 |
| `tc_timer` | int | `30` | 重连延迟（秒） |
| `load_extension` | list | — | freeDiameter 扩展模块列表 |
| `connect` | list | — | 预配置的 Diameter peer 列表 |

---

### ocs.session_lifecycle

Session 生命周期管理配置，控制 stale session 检测和自动清理。

```yaml
ocs:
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
          - ims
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

    # advanced:
    #   fui_grace_timeout: 300
    #   cleanup_cooldown: 30
    #   initial_periodic_delay: 300
    #   blocked_backoff: 3600
```

#### enabled

```yaml
enabled: true
```

| 值 | 说明 |
|----|------|
| `true` | 启用生命周期扫描 |
| `false` | 完全禁用生命周期模块 |

禁用后不会扫描任何会话，不会产生任何清理动作。

---

#### scan — 扫描控制

```yaml
scan:
  startup: true
  interval: 0
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `startup` | bool | `true` | OCS 启动后是否立即执行一次扫描。启动扫描为 dry-run（OBSERVE domain），不执行写操作 |
| `interval` | int | `0` | 定期扫描间隔（秒）。`0` 表示由系统默认值控制（通常 600 秒） |

`scan.startup: true` 时，OCS 启动后立即执行一次扫描（不受 `initial_periodic_delay` 影响）。

`scan.interval: 0` 时，不执行周期扫描。需要自动清理时必须设为 > 0。

---

#### execution — 执行控制

```yaml
execution:
  dry_run: true
  manual_enabled: false
  automatic_enabled: false
  max_per_scan: 1
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `dry_run` | bool | `true` | 观察模式。`true` 时只记录会做什么，不实际修改数据库。必须先设为 `false` 才能执行真实清理 |
| `manual_enabled` | bool | `false` | 是否允许通过 JS CLI 手动触发单个会话清理 |
| `automatic_enabled` | bool | `false` | 是否启用自动定期清理。`false` 时定期扫描仅观察不清理 |
| `max_per_scan` | int | `1` | 每次扫描最多清理多少个会话。防止一次性清理过多会话导致 MongoDB 压力过大 |

**自动清理四重门控**：自动清理实际执行需要同时满足：
1. `enabled: true`
2. `dry_run: false`
3. `scan.interval > 0`（周期扫描启用）
4. `execution.automatic_enabled: true`

默认配置下自动清理处于禁用状态。

**安全顺序**：开启自动清理前，应先：
1. `dry_run: true` + `automatic_enabled: true` → 观察几轮
2. 确认扫描结果符合预期
3. `dry_run: false` → 真正执行

---

#### execution.activation_budget — 激活预算

```yaml
activation_budget:
  mode: limited
  max_cleanup_attempts: 1
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `mode` | string | `limited` | 预算模式。`limited` = 受限（需指定 `max_cleanup_attempts`）；`unlimited` = 不限制 |
| `max_cleanup_attempts` | int | `1` | 每次激活窗口内最多尝试清理多少个会话。仅 `mode: limited` 时生效 |

**激活窗口生命周期**：
- 开始：当 `automatic_enabled` 从 `false` 变为 `true`（且 `dry_run` 为 `false`）
- 结束：当配置变更（mode/max_cleanup_attempts/dry_run/automatic_enabled 变化）或 OCS 退出
- 预算用尽后，本轮激活窗口内不再执行新的清理，直到窗口关闭后重新开始

**配置校验**：
- `mode: limited` 时必须指定 `max_cleanup_attempts >= 1`
- `mode: unlimited` 时忽略 `max_cleanup_attempts`
- 无效 mode 值会导致 OCS FATAL 退出

**进程级语义**：OCS 重启会创建新的激活窗口，计数器重置。这是设计行为 — Activation Budget 是进程级安全预算，不是跨重启的持久预算。

---

#### thresholds — 分类阈值

```yaml
thresholds:
  inactivity: 3600
  very_stale: 86400
  max_lifetime: 86400
  confirmation_scans: 2
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `inactivity` | int | `3600` | 不活跃超时（秒）。会话无活动超过此时间 → 分类为 STALE |
| `very_stale` | int | `86400` | 极度过期超时（秒）。不活跃超过此时间 → 分类为 VERY_STALE |
| `max_lifetime` | int | `86400` | 最大生存时间（秒）。从会话创建至今超过此时间 → 触发 MAX_LIFETIME 关闭 |
| `confirmation_scans` | int | `2` | 连续确认扫描次数。一个候选会话需要连续被标记 STALE 达到此次数才会真正执行清理 |

**会话分类**：
```
FRESH:      inactivity <= 600s (硬编码 MIN_INACTIVITY)
SUSPECT:    600s < inactivity <= inactivity_threshold (3600s)
STALE:      inactivity_threshold (3600s) < inactivity <= very_stale (86400s)
VERY_STALE: inactivity > very_stale (86400s)
```

**阈值约束**：
- `inactivity` >= 300（最小值）
- `very_stale` >= `inactivity`
- `max_lifetime` = 0 或 >= `inactivity`
- `confirmation_scans` >= 1

**连续确认机制**：session 必须连续 `confirmation_scans` 轮被判定为 stale 后才允许清理。FRESH/SUSPECT 或收到新 CCR-U 会清零计数。

---

#### recovery — 崩溃恢复

```yaml
recovery:
  closing_timeout: 300
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `closing_timeout` | int | `300` | 清理恢复超时（秒）。如果一个会话处于 "closing" 状态超过此时间，认为上次清理中断，允许重试 |

清理流程有多个阶段（CLAIMED → RESERVATION_CLOSED → BALANCE_UPDATED → SESSION_CLOSED → EVENT_WRITTEN）。OCS 崩溃后重启时，通过此超时判断是否需要恢复中断的清理。

---

#### scope — 自动清理作用域

```yaml
scope:
  automatic_imsi_mode: deny_all
  automatic_imsi_allowlist: []
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `automatic_imsi_mode` | string | `deny_all` | 自动清理的 IMSI 过滤模式 |
| `automatic_imsi_allowlist` | list | `[]` | IMSI 白名单。仅 `automatic_imsi_mode: allowlist` 时生效 |

**模式说明**：

| 模式 | 行为 |
|------|------|
| `deny_all` | 拒绝所有 IMSI 的自动清理。最安全，但自动清理实际上不会执行任何动作 |
| `allowlist` | 仅白名单中的 IMSI 可被自动清理 |
| `all` | 允许所有 IMSI 的自动清理。最宽松，生产环境慎用 |

**约束**：
- `deny_all` 模式下 `automatic_imsi_allowlist` 必须为空
- `allowlist` 模式下 `automatic_imsi_allowlist` 必须非空
- `all` 模式下 `automatic_imsi_allowlist` 必须为空
- 自动清理启用时必须显式设置 `automatic_imsi_mode`

---

#### policies — 清理策略

三种清理策略，每种独立控制：

##### policies.session_only — 仅关闭会话

| 参数 | 类型 | 说明 |
|------|------|------|
| `enabled` | bool | 是否启用此策略 |
| `automatic` | bool | 是否允许自动执行（需同时满足 `execution.automatic_enabled` 和 IMSI scope） |
| `apns` | list | 此策略适用的 APN 列表 |

适用场景：会话没有活跃预留（reservation），只需关闭 MongoDB 中的会话记录。典型于 IMS 会话。

##### policies.safe — 安全清理（余额修正）

| 参数 | 类型 | 说明 |
|------|------|------|
| `enabled` | bool | 是否启用此策略 |
| `automatic` | bool | 是否允许自动执行 |
| `apns` | list | 此策略适用的 APN 列表 |

适用场景：会话有活跃预留，需要：释放预留 → 修正余额 → 关闭会话 → 写事件记录。涉及余额变更，因此称为 "safe"（需要余额一致性校验）。

##### policies.orphan_reconcile — 孤儿预留对账

| 参数 | 类型 | 说明 |
|------|------|------|
| `enabled` | bool | 是否启用此策略 |
| `automatic` | bool | 是否允许自动执行（**必须为 false**，自动 ORPHAN 不支持） |
| `apns` | list | 此策略适用的 APN 列表 |

适用场景：MongoDB 中有 `ocs_reservations` 记录但对应会话已不存在，需要清理孤立数据。仅做元数据修正，不涉及余额变更。

---

#### advanced — 高级参数

```yaml
# advanced:
#   fui_grace_timeout: 300
#   cleanup_cooldown: 30
#   initial_periodic_delay: 300
#   blocked_backoff: 3600
```

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `fui_grace_timeout` | int | `300` | Final-Unit-Indication 宽限期（秒）。OCS 发送 FUI 后等待此时间再关闭会话 |
| `cleanup_cooldown` | int | `30` | 清理冷却时间（秒）。连续两次清理之间的最小间隔 |
| `initial_periodic_delay` | int | `300` | 启动后首次定期扫描延迟（秒）。防止启动后 Diameter peer 尚未建链时误判 session 为 stale |
| `blocked_backoff` | int | `3600` | BLOCKED 日志退避时间（秒）。同一会话被 BLOCKED 后，多久才再次记录日志。避免日志洪水 |

---

### ocs.chf

Nchf 汇聚计费 SBI 监听器。默认关闭；关闭时不创建 SBI context，也不监听任何端口。
只有显式配置并完成隔离资格后才应对外开放。

```yaml
ocs:
  chf:
    enabled: true
    max_request_bytes: 65536
    max_services: 8
    consumer_allowlist: []
    sbi:
      server:
        - address: 127.0.0.1
          port: 7777
          scheme: http
    nrf:
      enabled: false
      uri: http://127.0.0.1:7777
      heartbeat: 10
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `enabled` | bool | `false` | 是否启动 Nchf SBI 监听器 |
| `max_request_bytes` | int | `65536` | ChargingDataRequest 最大字节数，范围 1024–16 MiB，超限返回 413 |
| `max_services` | int | `8` | 单请求最大 Rating-Group 数，范围 1–8 |
| `nf_instance_id` | string | 派生 | NF 实例标识；省略时按主机名/配置路径/数据库 URI 派生稳定 UUID |
| `consumer_allowlist` | list | `[]` | 允许的 NF consumer 实例 id；空表示接受任何带 `nFName` 的请求 |
| `sbi.server` | list | 无 | 复用标准 SBI server 配置（address/port/scheme/advertise/TLS） |
| `nrf.enabled` | bool | `false` | 是否启用 NRF 注册生命周期，见 OCS-CHF-NRF.md |
| `nrf.mode` | string | `auto` | `direct`（直连 NRF）/ `scp`（经 SCP）/ `auto`（配置 scp.uri 则走 SCP，否则直连） |
| `nrf.scp.uri` | string | 无 | SCP 端点；scp/auto 模式使用，禁止在 direct 模式同时配置 |
| `nrf.uri` | string | 无 | NRF 地址（预留） |
| `nrf.heartbeat` | int | `10` | 心跳间隔秒（预留） |

实现路径：`POST /nchf-convergedcharging/v3/chargingdata`（Create）、
`POST .../chargingdata/{ChargingDataRef}`（Update）、
`POST .../chargingdata/{ChargingDataRef}/release`（Release）。
只支持 PDU 会话数据计费的 volume 单位；时间/业务单位、SMS/IMS Nchf、通知、
oneTimeEvent 尚未实现。

`/chf-info` 只读端点返回启用状态、监听地址、限额、计数器与准备好的 NF profile，
不提供任何财务变更操作。

**安全边界**：OCS 不实现 OAuth2/mTLS 客户端认证；监听器默认应只绑定 loopback 或
受信 SCP/TLS 边界，任何对外暴露都需要部署层认证。

---

### ocs.metrics

```yaml
ocs:
  metrics:
    server:
      - address: 127.0.0.17
        port: 9090
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `server[].address` | string | HTTP 指标服务监听地址 |
| `server[].port` | int | HTTP 指标服务监听端口 |

该端口同时提供：
- Prometheus metrics（`/metrics`，43 个指标）
- 只读 JSON 查询接口（`/balance-info`、`/session-info` 等）
- 健康检查（`/ocs-info`）

**安全建议**：默认监听 `127.0.0.17`，不应暴露公网。

---

## ocs.conf 完整字段说明

freeDiameter 配置文件，控制 Diameter 协议栈行为。

### Peer Identity

```text
Identity = "ocs.localdomain";
Realm = "localdomain";
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `Identity` | 主机 FQDN | Diameter Identity（必须是有效 FQDN） |
| `Realm` | Identity 域名部分 | Diameter Realm |

### Transport

```text
Port = 3868;
SecPort = 5868;
No_SCTP;
# No_TCP;
# Prefer_TCP;
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `Port` | `3868` | Diameter 监听端口 |
| `SecPort` | `5868` | Diameter TLS 监听端口 |
| `No_SCTP` | （不设置） | 禁用 SCTP，仅使用 TCP |
| `No_TCP` | （不设置） | 禁用 TCP，仅使用 SCTP |
| `Prefer_TCP` | （不设置） | 优先使用 TCP |

OCS 默认使用 TCP（`No_SCTP`），因为 xCloud 环境通常不支持 SCTP。

### Endpoint

```text
ListenOn = "127.0.0.1";
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `ListenOn` | 所有地址 | 绑定的本地地址 |

### TLS

```text
TLS_Cred = "/etc/xcloud/tls/ocs.crt", "/etc/xcloud/tls/ocs.key";
TLS_CA = "/etc/xcloud/tls/ca.crt";
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `TLS_Cred` | — | TLS 证书和私钥文件路径（PEM 格式） |
| `TLS_CA` | — | CA 证书文件路径 |
| `TLS_CRL` | — | CRL 文件路径 |
| `TLS_Prio` | `"NORMAL"` | GNUTLS 优先级字符串 |
| `TLS_DH_Bits` | `1024` | DH 参数位数 |

### Timers

```text
TcTimer = 30;
TwTimer = 30;
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `TcTimer` | `30` | 重连延迟（秒） |
| `TwTimer` | `30` | Watchdog 消息间隔（秒），>= 6 |

### Applications

```text
NoRelay;
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `NoRelay` | （不设置） | 禁用 Diameter 消息转发 |

OCS 必须设置 `NoRelay`，因为 OCS 不是 relay agent。

### Extensions

```text
LoadExtension = "dict_dcca.fdx";
LoadExtension = "dict_dcca_3gpp.fdx";
```

OCS 必需的扩展：

| 扩展 | 说明 |
|------|------|
| `dict_dcca.fdx` | DCCA（Diameter Credit-Control Application）字典 |
| `dict_dcca_3gpp.fdx` | 3GPP DCCA 扩展字典 |
| `dbg_msg_dumps.fdx` | 消息调试输出（可选） |

### Peers

```text
ConnectPeer = "smf.localdomain" { ConnectTo = "127.0.0.4"; Port = 3868; };
```

| 字段 | 说明 |
|------|------|
| `ConnectPeer` | 预配置的 Diameter peer（Identity 和参数） |
| `ConnectTo` | peer 的 IP 地址 |
| `Port` | peer 的端口 |

---

## 完整配置示例（带注释）

### ocs.yaml

```yaml
# MongoDB 连接
db_uri: mongodb://localhost/xcloud

# 日志
logger:
  file:
    path: /var/log/xcloud/ocs.log
  # level: info   # fatal|error|warn|info(default)|debug|trace

# 全局限制
global:
  max:
    ue: 1024        # 最大 UE 数，影响哈希表大小
    # peer: 64      # 最大 Diameter peer 数

ocs:
  # freeDiameter 配置文件
  freeDiameter: /etc/freeDiameter/ocs.conf

  # 会话生命周期管理
  session_lifecycle:
    enabled: true         # 启用生命周期扫描

    scan:
      startup: true       # 启动时扫描 (dry-run)
      interval: 0         # 扫描间隔 (0=系统默认 600s)

    execution:
      dry_run: true             # 观察模式，不修改数据库
      manual_enabled: false     # 禁用手动清理
      automatic_enabled: false  # 禁用自动清理
      max_per_scan: 1           # 每次扫描最多清理 1 个会话

      activation_budget:
        mode: limited           # 受限模式
        max_cleanup_attempts: 1 # 每次激活最多 1 次清理

    thresholds:
      inactivity: 3600      # 1 小时不活跃 → STALE
      very_stale: 86400     # 24 小时不活跃 → VERY_STALE
      max_lifetime: 86400   # 会话最大存活 24 小时
      confirmation_scans: 2 # 连续 2 次扫描确认后才清理

    recovery:
      closing_timeout: 300  # 清理恢复超时 5 分钟

    scope:
      automatic_imsi_mode: deny_all   # 拒绝所有 IMSI 自动清理
      automatic_imsi_allowlist: []    # 白名单为空

    policies:
      session_only:
        enabled: true
        automatic: false    # 不自动执行
        apns:
          - ims             # 仅 IMS APN

      safe:
        enabled: true
        automatic: false    # 不自动执行
        apns:
          - internet        # 仅 internet APN

      orphan_reconcile:
        enabled: false      # 禁用孤儿对账
        automatic: false
        apns:
          - internet

    # advanced:              # 高级参数 (按需启用)
    #   fui_grace_timeout: 300
    #   cleanup_cooldown: 30
    #   initial_periodic_delay: 300
    #   blocked_backoff: 3600

  # 指标服务
  metrics:
    server:
      - address: 127.0.0.17
        port: 9090
```

### ocs.conf

```text
Identity = "ocs.localdomain";
Realm = "localdomain";
ListenOn = "127.0.0.1";
No_SCTP;
NoRelay;
TLS_Cred = "/etc/xcloud/tls/ocs.crt", "/etc/xcloud/tls/ocs.key";
TLS_CA = "/etc/xcloud/tls/ca.crt";
LoadExtension = "dict_dcca.fdx";
LoadExtension = "dict_dcca_3gpp.fdx";
ConnectPeer = "smf.localdomain" { ConnectTo = "127.0.0.4"; Port = 3868; };
```

---

## 配置场景示例

### 启用手动清理

```yaml
ocs:
  session_lifecycle:
    execution:
      manual_enabled: true   # 允许 JS CLI 手动清理
```

### 启用自动清理（灰度）

```yaml
ocs:
  session_lifecycle:
    scan:
      interval: 600          # 10 分钟扫描一次
    execution:
      dry_run: false         # 关闭只读模式
      automatic_enabled: true
      max_per_scan: 1        # 每次最多清理 1 个
      activation_budget:
        mode: limited
        max_cleanup_attempts: 1  # 一次 Activation 只清理 1 个
    scope:
      automatic_imsi_mode: allowlist
      automatic_imsi_allowlist:
        - "001010000000001"   # 只允许特定 IMSI
    policies:
      session_only:
        automatic: true      # 允许自动 SESSION_ONLY
      safe:
        automatic: false     # SAFE 仍需手动确认
```

### 启用 ORPHAN 手动清理

```yaml
ocs:
  session_lifecycle:
    execution:
      manual_enabled: true
    policies:
      orphan_reconcile:
        enabled: true        # 启用 ORPHAN
        automatic: false     # 必须为 false
```

---

## 配置校验规则

OCS 启动时会校验配置，以下情况会导致启动失败（FATAL）：

| 规则 | 说明 |
|------|------|
| `enabled` 必须为 `true` | lifecycle 总开关必须显式启用 |
| `inactivity` >= 300 | 最小 stale 阈值 300 秒 |
| `very_stale` >= `inactivity` | very_stale 必须大于等于 inactivity |
| `max_lifetime` = 0 或 >= `inactivity` | max_lifetime 必须大于等于 inactivity |
| `confirmation_scans` >= 1 | 连续确认次数至少 1 |
| `closing_timeout` > 0 | closing 超时必须大于 0 |
| `max_per_scan` >= 1 | 每次扫描最大清理数至少 1 |
| `orphan_reconcile.automatic` = false | ORPHAN 自动清理不支持 |
| IMSI scope 模式一致性 | deny_all 不能有 allowlist，allowlist 必须有 allowlist |
| 自动清理需要显式 scope | automatic_enabled + !dry_run + periodic_scan → 必须设置 automatic_imsi_mode |
| activation_budget 模式 | mode 必须为 limited 或 unlimited |
| limited 模式需要 max_cleanup_attempts >= 1 | 否则 FATAL |

---

## 配置变更安全说明

| 变更项 | 影响 | 风险等级 |
|--------|------|----------|
| `enabled: false` | 停止所有扫描，不影响已有会话 | 低 |
| `dry_run: true/false` | 切换观察/执行模式 | 中 |
| `automatic_enabled: true/false` | 开关自动清理 | 高 |
| `mode: limited → unlimited` | 移除激活预算限制 | 高 |
| `max_cleanup_attempts` 调整 | 改变每次激活的清理上限 | 中 |
| `thresholds.inactivity` 调整 | 改变 STALE 判定标准 | 中 |
| `policies.*.automatic` | 开关具体策略的自动执行 | 高 |
| `scope.automatic_imsi_mode` | 改变 IMSI 过滤范围 | 高 |

配置变更会触发新的激活窗口（如果变更涉及 activation 相关字段）。Activation Budget 的配置哈希检测确保配置变更后重新开始计数。

---

## 配置热更新

OCS 不支持配置热更新。修改配置后需要重启 OCS 进程：

```bash
# 重启 OCS
screen -x ocs
# Ctrl+C 停止
./install/bin/ocsd
```

---

## 配置与 MongoDB ocs_config

OCS 启动时会将 effective lifecycle 配置写入 MongoDB `ocs_config` collection。JS CLI 工具（如 `ocs-session-cleanup.js`）读取此 collection 获取配置，而非直接读取 `ocs.yaml`。

```javascript
// 查看 OCS 写入的 lifecycle marker
mongosh xcloud --eval "db.ocs_config.findOne({key: 'lifecycle_marker'})"
```

Marker 包含：

| 字段 | 说明 |
|------|------|
| `config_schema` | `"unified"`（canonical schema） |
| `config_source` | `"v2"`（canonical）或 `"v1_legacy"`（deprecated） |
| `schema_version` | 兼容字段（1=legacy, 2=canonical） |
| `enabled` | lifecycle 总开关 |
| `dry_run` | 只读模式 |
| `allow_manual_cleanup` | 手动清理开关 |

**Legacy 和 Canonical 对 JS 工具透明**：无论 `ocs.yaml` 使用 legacy flat 还是 canonical nested schema，marker 中的 effective 值格式相同。