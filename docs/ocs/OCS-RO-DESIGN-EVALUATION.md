# OCS Ro 接口设计评估报告

> 阶段：27.0
> 日期：2026-07-13
> 状态：**已完成**（阶段 27.1~27.6 全部实现，Ro IMS 语音计费已上线）
>
> 本报告为设计评估文档。实际实现请参考：
> - `src/ocs/ocs-ro-path.c` — Ro Diameter 处理
> - `docs/ocs/OCS-GY-RO-DEPLOYMENT.md` — 部署手册
> - `docs/ocs/OCS-GY-RO-TESTING.md` — 测试手册
> - `docs/ocs/OCS-GY-RO-TROUBLESHOOTING.md` — 排障手册

---

## 目录

- [一、Ro 与 Gy 在 Diameter 协议层的关系](#一ro-与-gy-在-diameter-协议层的关系)
- [二、当前 freeDiameter 架构是否可同时承载 Gy 和 Ro](#二当前-freediameter-架构是否可同时承载-gy-和-ro)
- [三、Ro 是否应复用现有 CCR-I/U/T 处理框架](#三ro-是否应复用现有-ccriut-处理框架)
- [四、Ro 是否应使用独立监听端口](#四ro-是否应使用独立监听端口)
- [五、Ro session 是否复用 ocs_sessions](#五ro-session-是否复用-ocs_sessions)
- [六、Ro usage 是否复用 ocs_usage_records](#六ro-usage-是否复用-ocs_usage_records)
- [七、IMS 语音计费单位](#七ims-语音计费单位)
- [八、MongoDB tariff plan 如何表达 voice rule](#八mongodb-tariff-plan-如何表达-voice-rule)
- [九、Kamailio IMS 侧如何触发 Ro CCR](#九kamailio-ims-侧如何触发-ro-ccr)
- [十、AVP 支持评估](#十avp-支持评估)
- [十一、代码组织方案对比](#十一代码组织方案对比)
- [十二、数据库模型评估](#十二数据库模型评估)
- [十三、Ro 最小可行实现范围（阶段 27.1）](#十三ro-最小可行实现范围阶段-271)
- [十四、风险点与规避方式](#十四风险点与规避方式)
- [十五、设计评估报告汇总](#十五设计评估报告汇总)
- [附录：Kamailio S-CSCF Ro 配置现状](#附录kamailio-s-cscf-ro-配置现状)

---

## 一、Ro 与 Gy 在 Diameter 协议层的关系

### 关键发现：Ro 和 Gy 是同一个 Diameter Application

```
Application-Id = 4          (Credit-Control)
Command-Code   = 272        (CCR/CCA)
```

3GPP 规范中：

- **Gy**：在线计费接口，用于数据业务（PS域），OCS ↔ PGW-C/SMF
- **Ro**：在线计费接口，用于IMS语音/视频（IMS域），OCS ↔ S-CSCF

两者共用同一个 Diameter Application-Id（4）和同一个 Command-Code（272），区别仅在于 CCR 携带的 AVP 内容不同：

| 维度 | Gy (PS数据) | Ro (IMS语音) |
|------|-------------|--------------|
| Service-Context-Id | `32251@3gpp.org` | `32260@3gpp.org` |
| Service-Information | PS-Information | IMS-Information |
| 计费单位 | octets (字节) | seconds (秒) / events |
| Called-Station-Id | APN | SIP URI |
| 来源网元 | PGW-C / SMF | S-CSCF |

### 结论

OCS 的 freeDiameter 实例**无需新增第二个 Application**。当前已注册的 `Auth-Application-Id=4` 同时覆盖 Gy 和 Ro。只需在 CCR 回调中根据 AVP 内容分支处理。

---

## 二、当前 freeDiameter 架构是否可同时承载 Gy 和 Ro

**完全可以。**

当前架构：

```
ocs-fd-path.c
├── ocs_gy_init()          ← 注册 Application-Id=4, Command=272
│   ├── ocs_gy_ccr_cb()    ← CCR 主回调
│   └── ocs_gy_fb_cb()     ← fallback
├── ocs_gy_send_cca_initial()
├── ocs_gy_send_cca_update()
├── ocs_gy_send_cca_terminate()
└── ocs_gy_send_error_cca()
```

freeDiameter 对同一 Application-Id 只允许注册一个 CCR callback。因此 Ro 的 CCR 必须进入同一个 `ocs_gy_ccr_cb()`，在内部根据 AVP 分支。

已在 Gy library 中预定义的 Ro 可复用 AVP：

```
ogs_diam_gy_cc_time            ← CC-Time (AVP 420)，Ro 语音秒数
ogs_diam_gy_service_information ← Service-Information (AVP 873)
ogs_diam_gy_multiple_services_cc ← Multiple-Services-Credit-Control
ogs_diam_gy_requested_service_unit
ogs_diam_gy_used_service_unit
```

**`CC-Time` 已在 `lib/diameter/gy/message.h` 中定义**（AVP Code 420），无需新增字典即可处理 Ro 的语音秒数授权。

---

## 三、Ro 是否应复用现有 CCR-I/U/T 处理框架

**推荐：复用框架，分支处理。**

当前 `ocs_gy_ccr_cb()` 的处理流程：

```
CCR → parse Session-Id, CC-Request-Type, CC-Request-Number
     → parse Subscription-Id (IMSI/MSISDN)
     → parse Service-Information → PS-Information → Called-Station-Id (APN)
     → parse Multiple-Services-Credit-Control → Rating-Group, Service-Identifier
     → dispatch by cc_request_type: CCR-I / CCR-U / CCR-T
```

Ro 分支只需在 parse 阶段增加：

```
if (Service-Information 包含 IMS-Information) {
    → Ro 路径：parse Calling-Party-Address, Called-Party-Address
    → 用 voice_time (CC-Time) 而非 data_volume (CC-Total-Octets)
} else {
    → Gy 路径：原有逻辑不变
}
```

---

## 四、Ro 是否应使用独立监听端口

**不需要。**

理由：

1. Gy 和 Ro 共用 Application-Id=4，freeDiameter 不可能对同一 Application 监听两个端口。
2. 当前 `10.10.0.139:3892` 已注册 `Auth-Application-Id=4`，天然支持 Ro。
3. Kamailio S-CSCF 的 `scscf.xml` 配置 `<Auth id="4" vendor="10415"/>` 正是连接到同一端口。

只需在 S-CSCF 的 `scscf.xml` 中添加 OCS 作为 peer：

```xml
<Peer FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org"
      Realm="epc.mnc001.mcc417.3gppnetwork.org"
      port="3892"/>
```

---

## 五、Ro session 是否复用 ocs_sessions

**推荐方案 C：复用 sessions + interface_type 字段。**

### 方案对比

| 方案 | 描述 | 优点 | 缺点 |
|------|------|------|------|
| A: 复用 sessions | 直接复用 ocs_sessions | 无新 collection | 字段混杂，voice 字段无意义 |
| B: 新增 ro_sessions | 完全独立 | 干净分离 | 查询需跨两表，tariff/metrics 需双写 |
| **C: 复用 + interface_type** | 一个 collection，加 `interface_type` 字段 | 统一查询、统一生命周期管理 | 部分字段为 null（如 apn 对 Ro 无意义） |

### 推荐 C 的理由

1. **统一生命周期管理**：`ocs_sessions` 的 state 机 (active → closed) 对 Gy/Ro 完全一致。
2. **统一幂等机制**：`(session_id, cc_request_type, cc_request_number)` 对 Gy/Ro 一致。
3. **统一余额查询**：余额模型最终会合并（data + voice 从同一账户扣）。
4. **减少代码重复**：session CRUD、幂等 replay、event logging 可共享。
5. **interface_type 区分足够**：`interface_type: "gy"` / `"ro"` 简单明确。

### 扩展字段

在现有 `ocs_sessions` 中新增：

```javascript
{
  // 现有字段保持不变
  session_id: "...",
  imsi: "...",
  state: "active",
  cc_request_number: 0,

  // 新增字段
  interface_type: "ro",              // "gy" | "ro"
  msisdn: "963932000001",
  calling_party: "sip:963932000001@ims...",
  called_party: "sip:963932000002@ims...",
  service_context_id: "32260@3gpp.org",

  // apn 对 Ro 保持空字符串
  apn: "",

  // Ro 专用：granted/used seconds
  granted_seconds: 0,
  used_seconds: 0
}
```

同理，`ocs_usage_records` 和 `ocs_reservations` 也加 `interface_type` 字段。

---

## 六、Ro usage 是否复用 ocs_usage_records

**复用，加 `interface_type` 字段。**

```javascript
{
  session_id: "...",
  interface_type: "ro",          // 新增
  imsi: "...",
  cc_request_type: "UPDATE",
  cc_request_number: 1,

  // Gy 字段（Ro 时为 0）
  input_octets: 0,
  output_octets: 0,
  total_octets: 0,
  granted_octets: 0,

  // Ro 新增字段
  granted_seconds: 60,
  used_seconds: 30,

  charging_type: "voice_time",
  created_at: ISODate()
}
```

---

## 七、IMS 语音计费单位

**推荐：seconds（秒）为主，events 为辅。**

| 计费单位 | 用途 | 3GPP 依据 |
|----------|------|-----------|
| **CC-Time (seconds)** | 语音/视频通话时长 | TS 32.299, AVP 420 |
| CC-Service-Specific-Units | 短消息条数 | TS 32.299, AVP 417 |
| CC-Total-Octets | 数据流量（Ro 中不用于语音） | TS 32.299, AVP 421 |

第一版只做 `CC-Time`（语音秒数）。短消息计费（events）留到后续阶段。

### 具体流程

```
CCR-I (Ro):
  Requested-Service-Unit → CC-Time = 60
  → OCS 授权 60 秒
  → CCA-I → Granted-Service-Unit → CC-Time = 60

CCR-U (Ro):
  Used-Service-Unit → CC-Time = 45
  → OCS 扣减 45 秒，授权下一段 60 秒
  → CCA-U → Granted-Service-Unit → CC-Time = 60

CCR-T (Ro):
  Used-Service-Unit → CC-Time = 120
  → OCS 结算 120 秒，关闭 session
```

---

## 八、MongoDB tariff plan 如何表达 voice rule

当前 tariff rule 结构（`ocs_tariff_plans.rules[]`）：

```javascript
{
  rule_id: "...",
  apn: "internet",
  rating_group: 100,
  service_identifier: 0,
  unit: "bytes",              // 当前只有 bytes
  quota_per_grant: 10485760,  // 10MB
  charging_type: "data_volume",
  // ...
}
```

**扩展方案：复用现有结构，新增 voice_time 类型。**

```javascript
// Ro voice rule
{
  rule_id: "voice_rg3001_si1",
  apn: "",                         // Ro 不用 APN
  rating_group: 3001,
  service_identifier: 1,
  unit: "seconds",                 // ← 新值
  quota_per_grant: 60,             // 60 秒
  validity_time: 60,
  volume_threshold: 0,             // Ro 不用
  charging_type: "voice_time",     // ← 新值
  priority: 100,
  status: "active"
}
```

### 匹配逻辑扩展

当前 `ocs_db_find_tariff_rule()` 的 3 级匹配优先级：

```
1. apn + rating_group + service_identifier (精确匹配)
2. apn + rating_group
3. apn only
```

Ro 匹配改为：

```
1. rating_group + service_identifier (精确匹配)
2. rating_group only
3. 默认 voice rule
```

因为 Ro 没有 APN，匹配维度从 `apn+rg+si` 变为 `rg+si`。可通过 `interface_type` 字段区分匹配逻辑。

**对现有 Gy rule 零影响**：Gy rule 有 `apn` 字段，Ro rule 的 `apn` 为空字符串，匹配逻辑按 `interface_type` 分支。

---

## 九、Kamailio IMS 侧如何触发 Ro CCR

### 当前状态

**S-CSCF 已有完整的 Ro 配置框架，但 `WITH_RO` 未启用。**

```bash
# /etc/kamailio_scscf/scscf.cfg
#!define RO_ROOT "32260@3gpp.org"
#!define RO_EXT "ext"
#!define RO_MNC "001"
#!define RO_MCC "417"
#!define RO_RELEASE "8"
##!define WITH_RO          ← 当前注释掉
##!define WITH_RO_TERM     ← 当前注释掉
```

```bash
# /etc/kamailio_scscf/kamailio_scscf.cfg
loadmodule "ims_charging.so"
modparam("ims_charging", "origin_host", HOSTNAME);
modparam("ims_charging", "origin_realm", NETWORKNAME);
modparam("ims_charging", "ro_forced_peer", RO_FORCED_PEER);
modparam("ims_charging", "destination_host", RO_DESTINATION);
modparam("ims_charging", "destination_realm", NETWORKNAME);
modparam("ims_charging","service_context_id_root", RO_ROOT);
modparam("ims_charging","interim_update_credits", 30);
modparam("ims_charging","timer_buffer", 5);
```

### S-CSCF Ro 触发流程

```
INVITE (MO Call)
    ↓
S-CSCF route[ORIG]
    ↓
#!ifdef WITH_RO
  if (is_method("INVITE")) {
      $var(cc_ret) = Ro_CCR("CHARGING_CCR_ORIG_REPLY", "orig", 30, "0", "0");
      // 参数: 回复路由, 方向, 超时秒数, ...
      if ($var(cc_ret) < 0) {
          sl_send_reply("402","Payment required");
          exit;
      }
  }
#!endif
```

### 启用 Ro 需要的改动

1. **S-CSCF**：取消注释 `WITH_RO` / `WITH_RO_TERM`
2. **S-CSCF**：设置 `RO_FORCED_PEER` 指向 OCS 的 Diameter Identity
3. **S-CSCF**：`scscf.xml` 添加 OCS 作为 Peer
4. **S-CSCF**：设置 `RO_DESTINATION` 指向 OCS

### 建议

**Kamailio 接入应放在阶段 27.5。** 阶段 27.1~27.4 用 mock Ro client 验证 OCS Ro 功能，不依赖 Kamailio。

---

## 十、AVP 支持评估

### 当前 OCS 已支持的 AVP（可直接用于 Ro）

| AVP | Code | 当前用途 | Ro 用途 |
|-----|------|----------|---------|
| Session-Id | 263 | ✅ 已有 | 相同 |
| Origin-Host | 296 | ✅ 已有 | 相同 |
| Origin-Realm | 296 | ✅ 已有 | 相同 |
| Auth-Application-Id | 258 | ✅ 已有 (4) | 相同 |
| CC-Request-Type | 416 | ✅ 已有 | 相同 |
| CC-Request-Number | 415 | ✅ 已有 | 相同 |
| Subscription-Id | 443 | ✅ 已有 | 相同 |
| Multiple-Services-Credit-Control | 456 | ✅ 已有 | 相同 |
| Requested-Service-Unit | 437 | ✅ 已有 | 相同 |
| Used-Service-Unit | 446 | ✅ 已有 | 相同 |
| Granted-Service-Unit | 431 | ✅ 已有 | 相同 |
| CC-Total-Octets | 421 | ✅ 已有 | Ro 不用 |
| **CC-Time** | **420** | ✅ 已定义但未使用 | **Ro 语音秒数** |
| Final-Unit-Indication | 430 | ✅ 已有 | 相同 |
| Validity-Time | 448 | ✅ 已有 | 相同 |
| Service-Context-Id | 461 | ✅ common 已有 | 需读取 |
| Result-Code | 268 | ✅ 已有 | 相同 |
| Rating-Group | 1004 | ✅ 已有 | 相同 |
| Service-Identifier | 439 | ✅ 已有 | 相同 |

### 需要新增解析的 AVP

| AVP | Code | 优先级 | 说明 |
|-----|------|--------|------|
| Service-Information | 873 | P0 | 已在 Gy dict 定义，需增加 IMS-Information 子分支 |
| IMS-Information | 876 | P0 | 3GPP vendor (10415)，需在 dict 中新增 |
| Calling-Party-Address | 897 | P0 | SIP URI，需新增 |
| Called-Party-Address | 898 | P0 | SIP URI，需新增 |
| Event-Type | 823 | P1 | 事件类型（voice/video） |
| Time-Stamps | 833 | P1 | SIP 时间戳 |

### 第一版可先忽略的 AVP

| AVP | 说明 |
|-----|------|
| SDP-* | SDP 媒体描述，第一版不解析 |
| Inter-Operator-Identifier | 运营商间标识 |
| Cause-Code | SIP cause code |
| Access-Network-Information | 接入网信息 |
| Early-Media-Description | 早期媒体 |

---

## 十一、代码组织方案对比

### 方案 A：在现有 ocs-fd-path.c 中直接分支

```
ocs-fd-path.c
├── ocs_gy_ccr_cb()     ← 修改：增加 Ro 分支
│   ├── if IMS-Information → ocs_ro_handle_*()
│   └── else → ocs_gy_handle_*() (原有逻辑)
├── ocs_gy_send_cca_*() ← 修改：支持 CC-Time
└── ocs_gy_init()       ← 不变
```

| 维度 | 评估 |
|------|------|
| 改动范围 | 最小，只修改一个文件 |
| 对现有 Gy 风险 | 中等，需在回调中加分支 |
| 可维护性 | 差，ocs-fd-path.c 会膨胀到 2000+ 行 |
| tariff 兼容 | ✅ |
| metrics 兼容 | ✅ |

### 方案 B：新增 ocs-ro-path.c 专门处理 Ro（推荐）

```
ocs-fd-path.c (Gy)         ocs-ro-path.c (Ro)
├── ocs_gy_ccr_cb()        ├── ocs_ro_handle_ccr_i()
├── ocs_gy_send_cca_*()    ├── ocs_ro_handle_ccr_u()
└── ocs_gy_init()          ├── ocs_ro_handle_ccr_t()
                           ├── ocs_ro_send_cca_*()
                           └── ocs_ro_init()
                                    ↑
                        共用 ocs-fd-path.c 中的 CCR callback
                        通过 AVP 分派到 Gy 或 Ro handler
```

| 维度 | 评估 |
|------|------|
| 改动范围 | 中等，新增一个文件 + 修改分派逻辑 |
| 对现有 Gy 风险 | 低，Gy handler 不变 |
| 可维护性 | 好，Gy/Ro 各自独立 |
| tariff 兼容 | ✅ |
| metrics 兼容 | ✅ |

### 方案 C：抽象 common CCR/CCA helper

```
ocs-fd-common.c (shared)
├── ocs_parse_ccr_common()
├── ocs_build_cca_common()
└── ocs_send_error_cca()

ocs-gy-path.c (Gy specific)
ocs-ro-path.c (Ro specific)
```

| 维度 | 评估 |
|------|------|
| 改动范围 | 大，需重构现有代码 |
| 对现有 Gy 风险 | 高，大量重写 |
| 可维护性 | 最好 |
| tariff 兼容 | ✅ |
| metrics 兼容 | ✅ |

### **推荐方案 B**

理由：

1. Gy 代码零改动（只在 CCR callback 头部加分派判断）。
2. Ro 独立文件，便于单独测试。
3. 不需要重构现有代码。
4. 与 `lib/diameter/gy` 的依赖关系清晰。

---

## 十二、数据库模型评估

### 推荐：方案 C — 复用通用 collection + interface_type 字段

需要修改的 collection：

| Collection | 新增字段 | 说明 |
|------------|----------|------|
| `ocs_sessions` | `interface_type`, `calling_party`, `called_party`, `service_context_id`, `granted_seconds`, `used_seconds`, `msisdn` | 区分 Gy/Ro，存储 IMS 信息 |
| `ocs_reservations` | `interface_type`, `granted_seconds`, `used_seconds` | 区分计费单位 |
| `ocs_usage_records` | `interface_type`, `granted_seconds`, `used_seconds` | 区分用量记录 |
| `ocs_balances` | `voice_total`, `voice_used`, `voice_reserved`, `voice_available` | 语音余额（第二阶段） |

**第一版不需要新增 collection。** 只在现有 collection 中加字段。

**第二阶段再考虑 `ocs_balances` 语音余额。** 第一版 Ro 用 data_available 统一扣减（按秒折算），后续再分离。

---

## 十三、Ro 最小可行实现范围（阶段 27.1）

### 27.1 范围定义

```
✅ 做：
1. OCS 能识别 Ro CCR（通过 IMS-Information AVP 判断）
2. 能解析 Session-Id, Subscription-Id (IMSI), CC-Request-Type, CC-Request-Number
3. 能解析 Service-Context-Id 并记录
4. 能解析 Calling-Party-Address, Called-Party-Address
5. 能返回 CCA-I with Result-Code=2001 (SUCCESS)
6. 能授权 CC-Time=60 秒
7. 能记录 ro session (interface_type="ro")
8. 能处理 CCR-T 并关闭 ro session
9. 能写 usage record

❌ 不做：
1. 不做复杂语音扣费（voice_time balance deduction）
2. 不接入 Kamailio 生产流程
3. 不新增 voice balance 字段
4. 不新增 Ro endpoint
5. 不新增 Ro metrics
```

### 阶段拆分

| 阶段 | 目标 | 关键交付 | 状态 |
|------|------|----------|------|
| **27.1** | Ro skeleton / Diameter path | `ocs-ro-path.c`，CCR-I/T mock 测试通过 | ✅ 完成 |
| **27.2** | Ro CCR-U + voice_time quota | 完整 CCR-I/U/T 流程，CC-Time 授权/扣减 | ✅ 完成 |
| **27.3** | Ro voice balance + tariff | voice_time tariff rule，voice balance 模型 | ✅ 完成 |
| **27.4** | Ro FUI + 0 秒余额拒绝 | FUI TERMINATE + CREDIT_LIMIT_REACHED | ✅ 完成 |
| **27.5** | Ro metrics + endpoint | 11 个 Ro metrics，session/usage interface_type 过滤 | ✅ 完成 |
| **27.6** | Ro 全量回归收口 | Gy+Ro 全链路验证通过 | ✅ 完成 |

---

## 十四、风险点与规避方式

| # | 风险 | 严重度 | 规避方式 |
|---|------|--------|----------|
| 1 | Ro AVP 字典不完整（IMS-Information 未在 freeDiameter dict 中定义） | **高** | 27.1 先用 `fd_dict_new()` 在运行时创建缺失 AVP 定义，或从 Kamailio 的 `dict_3gpp_ro.fdx` 移植 |
| 2 | Kamailio ims_charging Ro 配置复杂 | 中 | 27.1~27.4 用 mock Ro client 测试，不依赖 Kamailio |
| 3 | SIP 会话状态与 Ro session 生命周期对应 | 中 | S-CSCF 的 `ims_charging` 模块已处理 SIP dialog → Ro CCR 映射 |
| 4 | CCR-U 定时更新间隔与 voice 通话时长 | 低 | `interim_update_credits=30` 已配置，每 30 秒一次 CCR-U |
| 5 | 余额模型从 octets 扩展到 seconds | 中 | 27.1 不做 voice balance，27.3 再扩展 |
| 6 | 与 Gy 现有 data_volume 逻辑混淆 | 低 | `interface_type` 字段 + `charging_type` 字段明确区分 |
| 7 | Gy dict 中 `Service-Context-Id` 被注释 | 低 | 该 AVP 在 common dict 中已有定义 `ogs_diam_service_context_id` |

### 风险 #1 详细分析

当前 `lib/diameter/gy/dict.c` 中：

```c
//{  { .avp_name = "Service-Context-Id" }, RULE_REQUIRED, -1, 1 },
// /* freeDiameter: Conflicting rule position */
```

`Service-Context-Id` 在 common dict 中已定义（`ogs_diam_service_context_id`），但 Gy dict 的 CCR rule 中注释掉了它（freeDiameter 报 position 冲突）。

**Ro 的情况**：`dict_dcca_3gpp.fdx` 扩展已包含大量 3GPP AVP 定义（包括 Service-Information, IMS-Information 等），但可能不完整。需要在运行时验证哪些 AVP 需要手动 `fd_dict_new()`。

---

## 十五、设计评估报告汇总

### 1. 是否建议现在进入 Ro

**是。** OCS Gy 已稳定，当前是扩展 Ro 的合适时机。Kamailio S-CSCF 侧 Ro 框架已就绪（`ims_charging.so` 已加载），只需启用配置。

### 2. 推荐代码组织方案

**方案 B**：新增 `src/ocs/ocs-ro-path.c`，在 CCR callback 中根据 AVP 分派。

### 3. 推荐数据库模型

**方案 C**：复用 `ocs_sessions`/`ocs_reservations`/`ocs_usage_records`，加 `interface_type` 字段。不新增 collection。

### 4. 推荐 tariff rule 扩展

在现有 `ocs_tariff_plans.rules[]` 中支持 `charging_type="voice_time"`, `unit="seconds"`。匹配逻辑按 `interface_type` 分支。

### 5. 推荐 Diameter/Ro 监听方式

**复用当前 `10.10.0.139:3892`**。不新增端口，不新增 Application-Id。

### 6. 推荐最小可行阶段 27.1 范围

Ro skeleton + CCR-I/T mock 测试。不做 voice balance、不接入 Kamailio。

### 7. 是否需要新增 collection

**不需要。** 复用现有 7 个 collection，加字段即可。

### 8. 是否需要新增 endpoint

27.1 不需要。27.4 新增 `/ro-session-info`, `/ro-usage-info`。

### 9. 是否需要新增 metrics

27.1 不需要。27.4 新增 `ro_ccr_initial_total`, `ro_ccr_update_total`, `ro_ccr_terminate_total`, `ro_voice_seconds_granted_total`。

### 10. 是否需要修改 Kamailio

27.1 不需要。27.5 启用 `WITH_RO` + 配置 OCS peer。

### 11. 是否建议先做 mock Ro client

**是。** 阶段 27.1~27.4 用 mock Ro client（diameter 协议工具或自写脚本）发送 CCR，验证 OCS Ro 功能。

### 12. 阶段 27.1 允许修改文件

```
src/ocs/ocs-ro-path.c          ← 新增
src/ocs/ocs-ro-path.h          ← 新增
src/ocs/ocs-fd-path.c          ← 修改（加分派逻辑）
src/ocs/ocs-fd-path.h          ← 修改（声明 ocs_ro_init）
src/ocs/ocs-db.c               ← 修改（加 interface_type 字段写入）
src/ocs/ocs-db.h               ← 修改（session/reservation/usage struct 加字段）
src/ocs/meson.build            ← 修改（加 ocs-ro-path.c）
```

### 13. 阶段 27.1 禁止修改文件

```
src/smf/*
src/pcrf/*
src/mme/*
src/hss/*
src/amf/*
lib/diameter/gy/*              ← 不修改 Gy 字典
lib/diameter/common/*          ← 不修改 common 字典
configs/freeDiameter/ocs.conf.in  ← 不修改（复用现有端口）
configs/xcloud/ocs.yaml.in    ← 不修改
misc/systemd/*                 ← 不修改
```

### 14. 阶段 27.1 验收标准

```
1. ninja 编译通过
2. ocsd 启动无崩溃
3. mock Ro client 发送 CCR-I (含 IMS-Information AVP)
   → OCS 返回 CCA-I with Result-Code=2001
   → Granted-Service-Unit → CC-Time=60
4. mock Ro client 发送 CCR-T
   → OCS 返回 CCA-T with Result-Code=2001
   → ocs_sessions.state = "closed", interface_type = "ro"
5. MongoDB ocs_usage_records 出现 Ro 用量记录
6. 现有 Gy CCR-I/U/T 测试不受影响（回归测试）
```

### 15. 阶段 27.2~27.5 路线图

```
27.2 Ro CCR-U + voice_time quota
├── 解析 Used-Service-Unit → CC-Time
├── 扣减 used_seconds
├── 授权下一段 CC-Time
└── 验收：CCR-U 流程完整

27.3 Ro voice balance + tariff
├── voice_time tariff rule 匹配
├── voice balance 模型（voice_total/used/reserved/available）
├── 余额不足时 FUI
└── 验收：voice balance 扣减正确

27.4 Ro metrics + endpoint
├── prometheus: ro_ccr_*, ro_voice_seconds_*
├── /ro-session-info, /ro-usage-info
└── 验收：metrics 和 endpoint 可访问

27.5 Kamailio Ro 集成
├── S-CSCF: WITH_RO 启用
├── S-CSCF: RO_FORCED_PEER → OCS
├── S-CSCF: scscf.xml 添加 OCS peer
├── FreeSWITCH → INVITE → S-CSCF → Ro CCR → OCS
└── 验收：端到端语音通话，OCS 授权/扣费正确
```

### 16. 风险点与规避方式

见[第十四节](#十四风险点与规避方式)。

### 17. 是否建议提交本阶段

**本阶段为纯评估，不提交 commit。** 评估报告仅供规划参考。

---

## 附录：Kamailio S-CSCF Ro 配置现状

### 已加载模块

```bash
loadmodule "ims_charging.so"
```

### 已配置参数

```bash
modparam("ims_charging", "origin_host", "scscf.ims.mnc001.mcc417.3gppnetwork.org")
modparam("ims_charging", "origin_realm", "ims.mnc001.mcc417.3gppnetwork.org")
modparam("ims_charging", "ro_forced_peer", RO_FORCED_PEER)         # 需设置
modparam("ims_charging", "destination_host", RO_DESTINATION)       # 需设置
modparam("ims_charging", "destination_realm", "ims.mnc001.mcc417.3gppnetwork.org")
modparam("ims_charging", "service_context_id_root", "32260@3gpp.org")
modparam("ims_charging", "service_context_id_ext", "ext")
modparam("ims_charging", "service_context_id_mnc", "001")
modparam("ims_charging", "service_context_id_mcc", "417")
modparam("ims_charging", "service_context_id_release", "8")
modparam("ims_charging", "interim_update_credits", 30)   # 每 30 秒 CCR-U
modparam("ims_charging", "timer_buffer", 5)
```

### scscf.xml 已注册 Ro Application

```xml
<Auth id="4" vendor="10415"/>   <!-- 3GPP Ro -->
<Acct id="4" vendor="10415"/>
```

### 需要的改动（27.5 阶段）

```bash
# /etc/kamailio_scscf/scscf.cfg
# 1. 取消注释以下两行：
#!define WITH_RO
#!define WITH_RO_TERM

# 2. 设置 Ro peer 指向 OCS：
#!define RO_FORCED_PEER "ocs.epc.mnc001.mcc417.3gppnetwork.org"
#!define RO_DESTINATION "ocs.epc.mnc001.mcc417.3gppnetwork.org"
```

```xml
<!-- /etc/kamailio_scscf/scscf.xml 添加 OCS peer -->
<Peer FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org"
      Realm="epc.mnc001.mcc417.3gppnetwork.org"
      port="3892"/>
```

---

## 结论

~~建议进入 Ro 开发，从阶段 27.1 开始~~ → **已全部完成（27.1~27.6）**

- **代码组织**：方案 B（新增 `ocs-ro-path.c`） ✅ 已采用
- **数据库模型**：方案 C（复用 collection + `interface_type`） ✅ 已采用
- **测试策略**：先用 mock client 验证，再逐步集成 Kamailio ✅ 已完成
- **当前 OCS 端口 `10.10.0.139:3892` 天然支持 Ro**，无需新增 Diameter 监听 ✅ 已验证
