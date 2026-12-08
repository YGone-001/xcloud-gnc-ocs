# OCS Tools & Test Scripts

OCS 运维工具与自动化测试脚本的完整参考。

---

## 相关文档

| 文档 | 说明 |
|------|------|
| [OCS-GY-RO-TESTING.md](OCS-GY-RO-TESTING.md) | Gy/Ro Diameter 协议端到端测试 |
| [OCS-GY-RO-TROUBLESHOOTING.md](OCS-GY-RO-TROUBLESHOOTING.md) | 故障排查手册 |
| [OCS-RECONCILIATION.md](OCS-RECONCILIATION.md) | 对账引擎详解 |
| [OCS-REPAIR.md](OCS-REPAIR.md) | Repair 引擎详解 |
| [OCS-CI.md](OCS-CI.md) | CI 架构、Fast/Full 范围、隔离与失败诊断 |

---

## CI 与本地资格入口

| 入口 | 用途 |
|------|------|
| `./misc/tools/ocs/run-ci-group.sh fast` | Fast 组（push/PR 自动执行的同一范围） |
| `./misc/tools/ocs/run-ci-group.sh full` | Full 组（完整矩阵，与远端 Full CI 一致） |
| `./misc/tools/ocs/run-full-qualification.sh` | 本地权威资格：重建隔离树 + Full 组 + 泄漏/生产二进制校验 |

套件清单、分组与命令只维护在 `misc/tools/ocs/lib/ci-suites.sh`，CI 与本地入口共用。

---

## 工具总览

| 脚本 | 用途 | 风险等级 |
|------|------|----------|
| `ocs-check-billing.js` | 账务一致性检查与修复 | 低（默认只读） |
| `ocs-seed-subscriber.js` | 初始化用户/套餐/余额/索引 | 中（写入） |
| `ocs-reset-cycle.js` | 套餐周期重置 / 月度流量重置 | 高（重置余额） |
| `ocs-adjust-balance.js` | 余额调整/充值/扣减 | 中（修改余额） |
| `ocs-manage-tariff.js` | Tariff plan 管理/规则校验 | 低（默认 dry-run） |
| `ocs-session-cleanup.js` | 单 session 手动安全清理 | 中（plan/apply 两阶段） |
| `ocs-record-manual-reconciliation-audit.js` | Retroactive 审计补录 | 低（只写 event） |
| `ocs-audit-stale-sessions.js` | Stale session 审计 | 低（只读） |
| `ocs-repair-review.sh` | Repair review 辅助 | 低（只读） |

详细使用说明见 `misc/tools/ocs/README-OCS.md`。

---

## 测试脚本总览

44 个测试脚本，16146 行代码，覆盖 Gy/Ro/SMS 计费、对账、repair、并发安全。

| 分类 | 脚本数 | 说明 |
|------|--------|------|
| Gy CCR-I | 6 | CCR-I 幂等、session lock、crash durability |
| Gy CCR-U | 1 | CCR-U failure safety |
| Gy CCR-T | 2 | CCR-T failure safety、settlement |
| Ro Voice CCR-I | 4 | CCR-I 幂等、postfix、safety |
| Ro Voice CCR-U | 4 | CCR-U safety、postfix、prefix、postbarrier |
| Ro Voice CCR-T | 4 | CCR-T settlement、postfix、prefix |
| Ro Voice Multi-Session | 1 | 多 session 并发 |
| SMS | 1 | SMS event safety |
| Concurrency/Fault | 2 | Cross-path、fault matrix |
| Reconciliation | 16 | Gy/Ro/SMS 对账、pagination、stabilization |
| Repair | 4 | Repair engine、concurrent、review |
| Lifecycle | 1 | Scan overlap |
| Ro Fault Matrix | 2 | Fault injection documentation |

---

## 运行前提：隔离数据库（强制）

测试**不得**连接生产 `xcloud` 数据库。旧的"连生产库 + 测试 IMSI 前缀"做法已废弃。

```text
数据库：必须显式提供 OCS_TEST_MONGODB_URI，且指向 loopback 上的可丢弃实例
隔离确认：OCS_TEST_ISOLATION_CONFIRMED=1（由 runner 在核验 dbPath 后设置）
无隐式回退：未设置 URI 时脚本以退出码 3 直接终止
拒绝：数据库名为 xcloud / xcloud_*
```

隔离逻辑集中在 `misc/tools/ocs/lib/ocs-test-env.sh`（`ocs_test_env_require`）。

---

## 运行方式

### 1. C 代码路径（推荐）

`ocs-charging-harness` 链接真实的 `libocs` 静态库，直接调用生产环境使用的计费 DB 函数，
不是 MongoDB shell 模拟。

```bash
./compile.sh
ninja -C build src/ocs/ocs-charging-harness
./misc/tools/ocs/test-charging-integrity.sh      # 自带一次性 mongod
```

覆盖场景：voice-ok / voice-zero / voice-missing / voice-capped、
sms-ok / sms-insufficient / sms-concurrent-last / sms-rollback / sms-rollback-guard /
sms-usage-idempotent、sms-op-charge / sms-op-replay / sms-ab-compensate /
sms-compensate-complete / sms-reject-retry / sms-op-concurrent、
settle-ok / settle-retry / settle-overuse / settle-crash-recovery /
settle-no-reservation / settle-eviction / settle-resume-plan /
settle-no-plan-double、eligibility，
以及数据库不可用故障注入（voice/sms/settle-db-outage）。

### 1.1 跨进程与崩溃恢复

```bash
./misc/tools/ocs/test-charging-cross-process.sh
```

真正的多进程测试：多个独立 harness 进程连同一个一次性数据库。

```text
1. 4 个进程同时提交同一 CCR-E        → 只扣 1 条，只有 1 条 Usage
2. 进程在扣费后退出（sms-phase-debit）→ 重启后续跑，恰好扣 1 条
3. 进程在 Usage 写入后退出           → 重启后幂等重放，不重复扣费
4. 进程在退款后退出                  → 重启后重新计费，仍只扣 1 条
5. 4 个进程同时结算同一 reservation  → 只结算一次
6. 结算期间数据库不可用 → 恢复后重试成功
7. SMS 扣费期间数据库不可用 → 恢复后续跑成功
```

crash 注入方式：harness 的 `sms-phase-*` 子命令执行真实代码的前缀后立即退出，
生产代码中没有任何测试开关。

### 2. 旧脚本（mongosh 模拟）

`test-sms-event-safety.sh`、`test-ccrt-failure-safe.sh`、`test-ccru-failure-safe.sh`、
`test-ccri-crash-durability.sh`、`test-cross-path-concurrency.sh`、`test-ro-fault-matrix.sh`
已改为读取 `OCS_TEST_MONGODB_URI`。用 runner 启动一次性 mongod 后执行：

```bash
./misc/tools/ocs/run-legacy-isolated.sh misc/tools/ocs/test-sms-event-safety.sh
```

runner 会先校验实例 dbPath，再按 `ocs-seed-subscriber.js` 建立唯一索引。

> 其余脚本仍是纯 mongosh 序列模拟，**不能**作为 C 代码正确性的证据；
> 只在与隔离实例配合时才可运行。

所有测试脚本遵循统一输出格式：

```text
[PASS] 测试通过
[FAIL] 测试失败
[INFO] 信息提示
```

---

## 测试脚本详解

### Gy CCR-I 测试

#### test-ccri-c1-c2.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-I 的 C1（正常初始）和 C2（重复初始）场景 |
| 测试方法 | MongoDB 直接插入 session/reservation，验证 OCS 处理逻辑 |
| 验证内容 | C1: 正常 CCR-I 创建 session 和 reservation；C2: 重复 CCR-I 幂等返回 |
| 预期结果 | C1 正常授权，C2 返回相同 grant 不重复扣费 |

#### test-ccri-session-lock.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-I session lock 防止并发 double-reserve |
| 测试方法 | 模拟两个并发 CCR-I 请求同一 IMSI |
| 验证内容 | 第一个请求获得 lock 并创建 reservation，第二个请求等待后检测到已存在并 replay |
| 预期结果 | 无重复 reservation，余额正确 |

#### test-ccri-crash-durability.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-I 过程中进程崩溃的 durability 保证 |
| 测试方法 | 模拟 reservation 插入后、session 插入前的崩溃场景 |
| 验证内容 | 重启后 orphan reservation 被正确识别和处理 |
| 预期结果 | 对账引擎检测到 orphan reservation，不产生余额不一致 |

#### test-ccri-r2-barrier.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-I R2 barrier（并发等待者重检查） |
| 测试方法 | A 和 B 同时 MISS fast-check，A 先获得 lock 并插入，B 等待后重检查 |
| 验证内容 | B 重检查时发现 A 已插入，返回 replay 而非重复创建 |
| 预期结果 | 无重复 reservation，B 返回 A 的授权结果 |

#### test-ccri-race-reproducer.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-I race condition 复现 |
| 测试方法 | 时序控制模拟并发 CCR-I |
| 验证内容 | session lock 有效防止 race condition |
| 预期结果 | 最终状态一致，无脏数据 |

---

### Gy CCR-U 测试

#### test-ccru-failure-safe.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-U 处理失败时的安全性 |
| 测试方法 | 模拟 CCR-U 过程中的各种失败场景 |
| 验证内容 | 失败后 session/reservation/balance 状态一致 |
| 预期结果 | 失败不导致余额泄漏或 session 状态异常 |

---

### Gy CCR-T 测试

#### test-ccrt-failure-safe.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-T 处理失败时的安全性 |
| 测试方法 | 模拟 CCR-T 过程中的各种失败场景 |
| 验证内容 | 失败后 session/reservation/balance 状态一致 |
| 预期结果 | 失败不导致余额泄漏或 session 状态异常 |

#### test-ro-ccrt-settlement.sh / test-ro-ccrt-settlement-v2.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | CCR-T 结算（settlement）逻辑 |
| 测试方法 | 模拟正常 CCR-T 流程，验证 used/reserved/available 计算 |
| 验证内容 | 结算后余额 invariant 成立，reservation 正确释放 |
| 预期结果 | data_used + data_reserved + data_available = data_total |

---

### Ro Voice CCR-I 测试

#### test-ro-ccri-idempotency.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-I 幂等性 |
| 测试方法 | 发送重复 CCR-I，验证不重复扣费 |
| 验证内容 | 相同 session_id 的重复 CCR-I 返回相同 grant |
| 预期结果 | voice_reserved 不重复累加 |

#### test-ro-ccri-postfix.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-I postfix（后置处理） |
| 测试方法 | 验证 CCR-I 后置处理逻辑 |
| 验证内容 | session/reservation/balance 创建顺序和一致性 |
| 预期结果 | 所有文档正确创建，invariant 成立 |

#### test-ro-ccri-safety.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-I 安全性（R2 并发、E1/E2 插入失败） |
| 测试方法 | 模拟并发 CCR-I 和 MongoDB 插入失败 |
| 验证内容 | R2: 并发等待者重检查；E1/E2: 插入失败回滚 |
| 预期结果 | 无脏数据，失败场景正确回滚 |

---

### Ro Voice CCR-U 测试

#### test-ro-ccru-safety.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-U 安全性 |
| 测试方法 | 模拟 CCR-U 过程中的失败场景 |
| 验证内容 | 失败后 voice_used/voice_reserved/voice_available 一致 |
| 预期结果 | 余额 invariant 成立 |

#### test-ro-ccru-postfix.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-U postfix |
| 测试方法 | 验证 CCR-U 后置处理逻辑 |
| 验证内容 | used 更新、reservation 调整、available 计算 |
| 预期结果 | 余额正确更新 |

#### test-ro-ccru-prefix.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-U prefix |
| 测试方法 | 验证 CCR-U 前置处理逻辑 |
| 验证内容 | 前置校验和状态检查 |
| 预期结果 | 无效请求被正确拒绝 |

#### test-ro-ccru-postbarrier.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-U postbarrier |
| 测试方法 | 验证 CCR-U 后置 barrier 逻辑 |
| 验证内容 | barrier 后状态一致性 |
| 预期结果 | 所有更新原子完成 |

---

### Ro Voice CCR-T 测试

#### test-ro-ccrt-settlement.sh / test-ro-ccrt-settlement-v2.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-T 结算逻辑 |
| 测试方法 | 模拟正常 CCR-T 流程 |
| 验证内容 | 结算后 voice_used 正确累加，voice_reserved 正确释放 |
| 预期结果 | voice_used + voice_reserved + voice_available = voice_total |

#### test-ro-ccrt-postfix.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-T postfix |
| 测试方法 | 验证 CCR-T 后置处理逻辑 |
| 验证内容 | session 关闭、reservation 释放、余额更新 |
| 预期结果 | session state=closed，余额 invariant 成立 |

#### test-ro-ccrt-prefix.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice CCR-T prefix |
| 测试方法 | 验证 CCR-T 前置处理逻辑 |
| 验证内容 | 前置校验和状态检查 |
| 预期结果 | 无效请求被正确拒绝 |

---

### Ro Voice Multi-Session 测试

#### test-ro-multi-session.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 多 session 并发场景 |
| 测试方法 | 同一 IMSI 创建多个 Ro Voice session |
| 验证内容 | 每个 session 独立 reservation，aggregate 计算正确 |
| 预期结果 | voice_reserved = SUM(各 session current_reservation) |

---

### SMS 测试

#### test-sms-event-safety.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | SMS event charging 安全性 |
| 测试方法 | 模拟 SMS CCR-E 请求，验证扣费和幂等 |
| 验证内容 | 正常扣费、重复请求幂等、余额不足拒绝 |
| 预期结果 | sms_used 正确累加，sms_total = sms_used + sms_available |

---

### Concurrency/Fault 测试

#### test-cross-path-concurrency.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 跨路径并发（Gy data + Ro voice 同时操作同一 IMSI） |
| 测试方法 | 并发发送 Gy CCR-U 和 Ro Voice CCR-U |
| 验证内容 | data_reserved 和 voice_reserved 独立计算，互不干扰 |
| 预期结果 | 两个维度的 invariant 同时成立 |

#### test-ro-fault-matrix.sh / test-ro-fault-matrix-r.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro 故障注入矩阵 |
| 测试方法 | 系统化注入各种故障场景 |
| 验证内容 | 每种故障的检测和恢复能力 |
| 预期结果 | 所有故障场景有明确的检测和处理路径 |

---

### Reconciliation 测试

#### test-reconciliation.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 基础对账功能 |
| 测试方法 | 通过 HTTP `/reconciliation` 端点查询测试 IMSI |
| 验证内容 | anomaly 检测、anomaly 类型、summary 统计 |
| 预期结果 | 正确检测预设的异常，返回正确的 anomaly count |

#### test-reconciliation-gy-ccri.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy CCR-I 相关对账规则 |
| 测试方法 | 构造 CCR-I 场景的异常数据，验证对账检测 |
| 验证内容 | reservation/session/balance 不一致检测 |
| 预期结果 | 正确识别 CCR-I 相关 anomaly |

#### test-reconciliation-gy-ccru.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy CCR-U 相关对账规则 |
| 测试方法 | 构造 CCR-U 场景的异常数据 |
| 验证内容 | usage/reservation/balance 不一致检测 |
| 预期结果 | 正确识别 CCR-U 相关 anomaly |

#### test-reconciliation-gy-ccrt.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy CCR-T 相关对账规则 |
| 测试方法 | 构造 CCR-T 场景的异常数据 |
| 验证内容 | session 关闭后 reservation 残留检测 |
| 预期结果 | 正确识别 CCR-T 相关 anomaly |

#### test-reconciliation-gy-timeline.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy 对账时间线 |
| 测试方法 | 构造不同时间点的状态变化 |
| 验证内容 | 时间线上的状态一致性 |
| 预期结果 | 正确识别时间线上的异常 |

#### test-reconciliation-gy-concurrency.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy 对账并发安全 |
| 测试方法 | 并发查询同一 IMSI 的对账结果 |
| 验证内容 | 并发查询结果一致性 |
| 预期结果 | 所有查询返回相同结果 |

#### test-reconciliation-gy-race.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy 对账 race condition |
| 测试方法 | 对账查询和计费操作同时进行 |
| 验证内容 | 对账结果不因并发操作而错误 |
| 预期结果 | 对账结果反映查询时刻的真实状态 |

#### test-reconciliation-gy-recovery.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy 对账恢复场景 |
| 测试方法 | 构造异常后验证恢复 |
| 验证内容 | 异常修复后对账结果更新 |
| 预期结果 | 修复后 anomaly 消失 |

#### test-reconciliation-gy-session-lock.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Gy 对账与 session lock 交互 |
| 测试方法 | session lock 期间查询对账 |
| 验证内容 | lock 不影响对账只读查询 |
| 预期结果 | 对账查询正常返回 |

#### test-reconciliation-ro-voice.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Ro Voice 对账规则（RV1-RV9） |
| 测试方法 | 构造 voice_used/voice_reserved 不一致场景 |
| 验证内容 | RV1-RV9 各规则的检测能力 |
| 预期结果 | 正确识别 voice 维度的 anomaly |

#### test-reconciliation-sms.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | SMS 对账规则（SR1-SR2） |
| 测试方法 | 构造 sms_used/sms_available 不一致场景 |
| 验证内容 | SR1-SR2 各规则的检测能力 |
| 预期结果 | 正确识别 SMS 维度的 anomaly |

#### test-reconciliation-history.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Anomaly 历史跟踪 |
| 测试方法 | 多次查询同一 anomaly，验证生命周期 |
| 验证内容 | NEW → OPEN → PERSISTING → RESOLVED 状态转换 |
| 预期结果 | 状态转换正确，历史记录完整 |

#### test-reconciliation-pagination.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 对账结果分页 |
| 测试方法 | 构造大量 anomaly，验证分页参数 |
| 验证内容 | page/page_size 参数正确性 |
| 预期结果 | 分页结果正确，总数统计准确 |

#### test-reconciliation-stabilization.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 对账结果稳定性 |
| 测试方法 | 多次查询相同条件，验证结果一致 |
| 验证内容 | 相同数据多次查询结果相同 |
| 预期结果 | 无随机性，结果可复现 |

#### test-reconciliation-deferred.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Deferred anomaly 处理 |
| 测试方法 | 构造需要延迟处理的 anomaly |
| 验证内容 | deferred 状态正确设置和处理 |
| 预期结果 | deferred anomaly 在条件满足后正确处理 |

#### test-reconciliation-global.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | 全局对账摘要 |
| 测试方法 | 查询 `/reconciliation`（无 IMSI 参数） |
| 验证内容 | 全局 summary 统计正确 |
| 预期结果 | 总 anomaly 数、各状态计数正确 |

---

### Repair 测试

#### test-repair-engine.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Repair engine 核心逻辑 |
| 测试方法 | 构造可修复的 anomaly，执行 repair |
| 验证内容 | CAS 单文档 apply、余额 invariant 保持 |
| 预期结果 | 修复后 anomaly 状态更新，余额正确 |

#### test-repair-concurrent.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Repair 并发安全 |
| 测试方法 | 并发执行同一 anomaly 的 repair |
| 验证内容 | CAS 保证只有一个 repair 成功 |
| 预期结果 | 无重复修复，余额一致 |

#### test-repair-review.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Repair review 流程 |
| 测试方法 | 构造待 review 的 repair 候选 |
| 验证内容 | review 状态正确设置和处理 |
| 预期结果 | review 通过后才能执行 repair |

#### test-repair-review-closure.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Repair review closure |
| 测试方法 | 构造 review closure 场景 |
| 验证内容 | closure 后状态正确更新 |
| 预期结果 | anomaly 状态正确转换 |

---

### Lifecycle 测试

#### test-scan-overlap.sh

| 项目 | 说明 |
|------|------|
| 测试目标 | Lifecycle scanner 扫描重叠 |
| 测试方法 | 模拟并发扫描场景 |
| 验证内容 | 扫描不遗漏、不重复处理 |
| 预期结果 | 所有 stale session 被正确识别和处理 |

---

## 测试 IMSI 隔离

所有测试脚本使用专用测试 IMSI，与生产 IMSI 隔离：

| 测试脚本分类 | IMSI 前缀/模式 | 说明 |
|--------------|---------------|------|
| Reconciliation | `99999000000200*` | 对账测试专用 |
| CCR-I safety | `00101000099*` | CCR-I 测试专用 |
| Ro Voice | `00101000099*`、`99999000000700*` | Ro 测试专用 |
| SMS | `00101000099*`、`99999000000500*`、`99999000000800*` | SMS 测试专用 |

所有测试脚本在 EXIT trap 中清理测试数据：

```bash
trap cleanup EXIT
```

---

## 测试结果判断

### 通过标准

```text
PASS = 0 FAIL = 所有断言通过
```

### 失败处理

```text
1. 检查 OCS 进程是否运行：curl -s http://127.0.0.17:9090/ocs-info
2. 检查 MongoDB 连接：mongosh xcloud --eval "db.ocs_balances.countDocuments()"
3. 检查测试 IMSI 是否被占用：mongosh xcloud --eval "db.ocs_balances.find({imsi:/^999990/}).count()"
4. 手动清理残留数据后重试
```

---

## 与运维工具的对应关系

| 运维工具 | 对应测试脚本 | 测试内容 |
|----------|-------------|----------|
| `ocs-check-billing.js` | `test-reconciliation*.sh` | 账务一致性检查逻辑 |
| `ocs-session-cleanup.js` | `test-scan-overlap.sh` | Session 清理安全性 |
| `ocs-adjust-balance.js` | 无独立测试 | 通过 `test-reconciliation*.sh` 间接验证 |
| `ocs-reset-cycle.js` | 无独立测试 | 通过 `test-reconciliation*.sh` 间接验证 |
| `ocs-seed-subscriber.js` | 无独立测试 | 初始化逻辑简单，无需独立测试 |
| `ocs-manage-tariff.js` | 无独立测试 | Tariff 规则管理逻辑简单 |

---

## CI 集成建议

```bash
# 推荐运行顺序（从基础到复杂）
1. test-ccri-*.sh          — CCR-I 基础
2. test-ccru-*.sh          — CCR-U 基础
3. test-ccrt-*.sh          — CCR-T 基础
4. test-ro-ccri-*.sh       — Ro CCR-I
5. test-ro-ccru-*.sh       — Ro CCR-U
6. test-ro-ccrt-*.sh       — Ro CCR-T
7. test-sms-*.sh           — SMS
8. test-reconciliation-*.sh — 对账
9. test-repair-*.sh        — Repair
10. test-cross-path-*.sh   — 并发
```

---

## 注意事项

1. **使用生产数据库**：测试脚本直接操作 `xcloud` 数据库，通过 IMSI 隔离
2. **需要 OCS 运行**：大部分测试需要 `ocsd` 进程运行（HTTP endpoint）
3. **自动清理**：所有测试脚本有 EXIT trap 清理测试数据
4. **不要在生产 IMSI 上运行**：测试脚本不检查 IMSI 是否为生产用户
5. **并发测试可能影响性能**：并发测试会短暂增加 MongoDB 负载
