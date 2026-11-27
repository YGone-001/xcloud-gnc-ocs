# OCS Gy/Ro 排障手册

xCloud OCS 常见故障排查指南，覆盖 Gy 数据计费、Ro IMS 语音计费、Ro SMS 事件计费。

---

## 1. OCS 无法启动

**现象**：`./ocsd` 启动后立即退出或崩溃

**常见原因**：
- 配置文件路径错误
- MongoDB 未启动
- freeDiameter 配置语法错误
- 端口被占用

**检查命令**：

```bash
# 查看日志
tail -50 /usr/local/src/xcloud/install/var/log/xcloud/ocs.log

# 检查 MongoDB
mongosh xcloud --eval 'db.runCommand({ping:1})'

# 检查端口占用
ss -lntup | grep 3892

# 检查配置文件
cat /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml
cat /usr/local/src/xcloud/install/etc/freeDiameter/ocs.conf
```

**修复方向**：
- 确保 MongoDB 运行
- 确保 ocs.yaml 路径正确
- 确保 ocs.conf 语法正确
- 杀掉占用端口的进程

---

## 2. OCS 没有监听 3892

**现象**：`ss -lntup | grep 3892` 无输出

**常见原因**：
- OCS 未启动
- freeDiameter 配置中 Port 不是 3892
- ListenOn 地址错误

**检查命令**：

```bash
ps aux | grep ocsd
ss -lntup | grep ocsd
grep "Port\|ListenOn" /usr/local/src/xcloud/install/etc/freeDiameter/ocs.conf
```

**修复方向**：
- 确认 OCS 进程存活
- 确认 `ocs.conf` 中 `Port = 3892`
- 确认 `ListenOn = "10.10.0.139"`

---

## 3. OCS Metrics 9090 不通

**现象**：`curl http://127.0.0.17:9090/ocs-info` 超时或拒绝连接

**常见原因**：
- OCS 未启动
- metrics 地址/端口配置错误
- 防火墙

**检查命令**：

```bash
ps aux | grep ocsd
ss -lntup | grep 9090
grep -A5 "metrics:" /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml
```

**修复方向**：
- 确认 OCS 进程存活
- 确认 `ocs.yaml` 中 metrics 配置正确
- metrics 默认只监听 `127.0.0.17`，不能从外部访问

---

## 4. SMF Gy Peer 未连接

**现象**：OCS 日志中没有 `CONNECTED TO 'smf...'`

**常见原因**：
- SMF freeDiameter 配置中没有 OCS peer
- SMF 和 OCS 的 Identity/Realm 不匹配
- 网络不通
- 端口不匹配

**检查命令**：

```bash
# OCS 侧
grep "CONNECTED\|peer\|smf" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# SMF 侧
grep "CONNECTED\|ocs\|peer" /usr/local/src/xcloud/install/var/log/xcloud/smf.log | tail -10

# 检查 SMF 配置
grep "ocs\|ConnectPeer" /usr/local/src/xcloud/install/etc/freeDiameter/smf.conf

# 测试网络连通
nc -zv 10.10.0.139 3892
```

**修复方向**：
- 在 `smf.conf` 中添加 `ConnectPeer = "ocs.epc.mnc001.mcc417.3gppnetwork.org" { ConnectTo = "10.10.0.139"; No_TLS; Port = 3892; };`
- 确保 Identity 和 Realm 完全匹配
- 重启 SMF

---

## 5. S-CSCF Ro Peer 未连接

**现象**：OCS 日志中没有 `CONNECTED TO 'scscf...'`

**常见原因**：
- Kamailio scscf.xml 中没有 OCS peer
- Identity/Realm 不匹配
- 端口不匹配
- Kamailio ims_charging 模块未加载

**检查命令**：

```bash
# OCS 侧
grep "CONNECTED\|scscf\|peer" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# Kamailio 侧
grep -i "ocs\|diameter\|ro" /var/log/kamailio/kamailio.log | tail -10

# 检查 Kamailio 配置
grep -E "ocs|3892|WITH_RO" /etc/kamailio_scscf/scscf.cfg
grep -E "ocs|3892" /etc/kamailio_scscf/scscf.xml
```

**修复方向**：
- 在 `scscf.xml` 中添加 `<Peer FQDN="ocs.epc.mnc001.mcc417.3gppnetwork.org" ... port="3892"/>`
- 确保 `scscf.cfg` 中定义了 `WITH_RO`
- 重启 Kamailio

---

## 6. S-CSCF 连接 OCS DNS 解析错误

**现象**：Kamailio 日志中出现 DNS resolution failed 或 Identity mismatch

**常见原因**：
- S-CSCF 使用 FQDN 连接 OCS，但 DNS 无法解析
- Identity 不匹配

**检查命令**：

```bash
# 检查 DNS 解析
nslookup ocs.epc.mnc001.mcc417.3gppnetwork.org

# 检查 /etc/hosts
grep ocs /etc/hosts

# 检查 Kamailio 日志
grep -i "dns\|resolve\|identity\|mismatch" /var/log/kamailio/kamailio.log | tail -10
```

**修复方向**：
- 在 `/etc/hosts` 中添加 `10.10.0.139 ocs.epc.mnc001.mcc417.3gppnetwork.org`
- 或在 Kamailio 配置中使用 IP 地址而非 FQDN

---

## 7. S-CSCF 不发送 Ro CCR

**现象**：OCS 连接正常，但通话时没有 Ro CCR

**常见原因**：
- `WITH_RO` 未定义
- ims_charging 模块未加载或配置错误
- 通话未走 S-CSCF

**检查命令**：

```bash
# 检查 WITH_RO 定义
grep "WITH_RO" /etc/kamailio_scscf/scscf.cfg

# 检查 Kamailio 日志
grep -i "ro\|charging\|ccr\|diameter" /var/log/kamailio/kamailio.log | tail -20

# 检查 OCS 日志
grep "Ro CCR" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**修复方向**：
- 确保 `scscf.cfg` 中有 `#!define WITH_RO`
- 确保 ims_charging 模块已加载
- 确保通话路由经过 S-CSCF

---

## 8. OCS 收到 CCR 但没有识别 Ro

**现象**：OCS 日志中 CCR 没有 `Ro` 前缀，只显示普通 CCR

**常见原因**：
- Service-Context-Id 不匹配
- OCS Ro 初始化失败
- AVP dictionary 缺失

**检查命令**：

```bash
# 检查 Ro 初始化
grep "Ro initialized\|Ro AVP dictionary" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log

# 检查 CCR 内容（tcpdump）
sudo tcpdump -i any -nn -s0 -w ro_debug.pcap 'port 3892'
```

**修复方向**：
- 确保 `dict_dcca.fdx` 和 `dict_dcca_3gpp.fdx` 已加载
- 检查 S-CSCF 发送的 Service-Context-Id 是否包含 `3gpp.org`
- 检查 OCS Ro 初始化日志是否有 WARNING

---

## 9. Ro CCA-I 没有 CC-Time

**现象**：OCS 返回 CCA 但没有 Granted-Service-Unit 中没有 CC-Time

**常见原因**：
- Tariff plan 中没有 voice_time 规则
- voice_available=0 且没有正确拒绝
- 代码逻辑问题

**检查命令**：

```bash
# 检查 tariff rules
curl -s "http://127.0.0.17:9090/tariff-info?charging_type=voice_time" | jq .

# 检查余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0].voice_available'

# 检查日志
grep "Ro CCA-I\|granted_seconds" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**修复方向**：
- 确保 tariff plan 中有 `charging_type=voice_time` 规则
- 确保 `voice_available > 0`
- 检查 OCS 日志中的 tariff rule matched 信息

---

## 10. Ro CCR-U 不触发

**现象**：通话持续但只有 CCR-I 和 CCR-T，没有 CCR-U

**常见原因**：
- Validity-Time 过长
- S-CSCF 未配置 CCR-U 触发条件
- 通话时间过短

**检查命令**：

```bash
# 检查 CCA-I 中的 Validity-Time
grep "CCA-I.*validity" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -3

# 检查通话时长
grep "CCR-T.*used_seconds" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -3
```

**修复方向**：
- tariff plan 中 `validity_time` 设为较小值（如 60 秒）
- 确保通话时长超过 Validity-Time

---

## 11. voice_reserved 不归零

**现象**：通话结束后 `voice_reserved > 0`

**常见原因**：
- CCR-T 未正确处理
- MongoDB 更新失败
- 并发问题

**检查命令**：

```bash
# 查看余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0] | {voice_reserved, voice_available}'

# 查看 active reservation
curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003&state=active" | jq .

# 检查 billing check
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq '.billing_check.checks[] | select(.name=="reservation_sum")'
```

**修复方向**：
- 手动清理 stale reservation：`mongosh xcloud --eval 'db.ocs_reservations.updateMany({imsi:"...", state:"active"}, {$set:{state:"closed", closed_at:new Date()}})'`
- 使用 `OCS_FIX=1 mongosh xcloud misc/tools/ocs/ocs-check-billing.js` 自动修复
- 检查 OCS 日志中 CCR-T 处理是否有错误

---

## 12. voice_available 变负

**现象**：`voice_available < 0`

**常见原因**：
- 并发 CCR-U 同时扣费
- 余额计算逻辑 bug
- 手动修改余额不当

**检查命令**：

```bash
# 查看余额
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"417010000000003"}, {voice_total:1, voice_used:1, voice_reserved:1, voice_available:1}).pretty()'

# 检查 invariant
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq '.billing_check.checks[] | select(.name=="balance_invariant")'
```

**修复方向**：
- 使用 `ocs-adjust-balance.js` 修正余额
- 确保 `voice_total = voice_used + voice_reserved + voice_available`
- 检查是否有残留 active reservation

---

## 13. billing-check 失败

**现象**：`/billing-check` 返回 `ok=false`

**常见原因**：
- balance invariant 违规
- active reservation 无对应 active session
- reservation sum 与 data_reserved 不匹配

**检查命令**：

```bash
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq '.billing_check.checks[] | select(.status!="ok")'
```

**修复方向**：
- 根据具体失败项修复
- `balance_invariant`：使用 `ocs-adjust-balance.js` 修正
- `reservation_sum`：清理 stale reservation
- `active_reservation_session`：关闭 stale session 或清理 reservation
- 使用 `OCS_FIX=1 mongosh xcloud misc/tools/ocs/ocs-check-billing.js` 自动修复部分问题

---

## 14. tariff-check 失败

**现象**：`/tariff-check` 返回 `ok=false`

**常见原因**：
- 缺少 internet APN data_volume 规则
- 缺少 ims APN free 规则
- 重复规则
- charging_type 无效

**检查命令**：

```bash
curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq '.tariff_check.checks[] | select(.status!="ok")'
```

**修复方向**：
- 使用 `ocs-manage-tariff.js` 修复规则
- 确保有 internet APN 的 data_volume 规则
- 确保有 ims APN 的 free 规则
- 删除重复规则

---

## 15. session-info / usage-info 查询不到 Ro

**现象**：`/session-info?interface_type=ro` 返回空

**常见原因**：
- 没有 Ro 通话记录
- interface_type 字段未写入
- 查询条件错误

**检查命令**：

```bash
# 直接查 MongoDB
mongosh xcloud --eval 'db.ocs_sessions.find({interface_type:"ro"}).count()'

# 不带过滤条件查
curl -s "http://127.0.0.17:9090/session-info" | jq '.session_info[] | select(.calling_party)'
```

**修复方向**：
- 确认有 Ro 通话发生
- 旧数据可能没有 `interface_type` 字段（代码更新前创建）
- 检查查询参数拼写

---

## 16. Ro Metrics 不变化

**现象**：通话后 Ro metrics 值不变

**常见原因**：
- Metrics 缓存（30 秒刷新）
- OCS 重启后计数器归零
- 通话未走 Ro 接口

**检查命令**：

```bash
# 等待 30 秒后再查
sleep 30 && curl -s http://127.0.0.17:9090/metrics | grep '^ocs_ro_'

# 检查日志确认 Ro CCR
grep "Ro CCR" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**修复方向**：
- Metrics gauge 每 30 秒从 DB 同步，等待后重试
- Counter 是进程内累积值，OCS 重启后归零属正常
- 确认通话确实走了 Ro 接口

---

## 17. Kamailio 返回 402 Payment Required

**现象**：IMS 通话被拒，SIP 返回 402

**常见原因**：
- voice_available=0
- OCS 拒绝授权（CREDIT_LIMIT_REACHED）
- OCS 未返回 CCA

**检查命令**：

```bash
# 检查余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0].voice_available'

# 检查 OCS 日志
grep "no voice balance\|CREDIT_LIMIT\|reject" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5

# 检查 Kamailio 日志
grep -i "402\|payment\|ro\|diameter" /var/log/kamailio/kamailio.log | tail -10
```

**修复方向**：
- 充值 voice balance
- 使用 `ocs-adjust-balance.js` 增加 voice 额度
- 检查 OCS 是否正确返回了 CCA

---

## 18. 低余额 FUI 不释放通话

**现象**：OCS 返回 FUI TERMINATE 但通话未被释放

**常见原因**：
- S-CSCF 未处理 FUI
- Kamailio ims_charging 模块不支持 FUI
- Final-Unit-Action AVP 未正确解析

**检查命令**：

```bash
# 检查 OCS 是否返回 FUI
grep "final_unit=true\|FUI\|TERMINATE" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5

# 抓包确认 CCA 中有 Final-Unit-Indication
sudo tcpdump -i any -nn -s0 -w fui_debug.pcap 'port 3892'
```

**修复方向**：
- 确认 OCS CCA 中包含 `Final-Unit-Indication` + `Final-Unit-Action=TERMINATE`
- 检查 Kamailio ims_charging 模块是否处理 FUI
- 可能需要更新 Kamailio 模块

---

## 19. 0 秒余额没有拒绝通话

**现象**：voice_available=0 但通话仍能接通

**常见原因**：
- OCS 没有正确检查 voice_available
- OCS 返回了 CCA-I 但没有拒绝
- S-CSCF 没有检查 CCA 结果码

**检查命令**：

```bash
# 检查 OCS 日志
grep "no voice balance\|CREDIT_LIMIT\|voice_available=0" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5

# 检查 CCA result_code
grep "CCA-I.*result_code" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**修复方向**：
- 确认 OCS 日志中有 `no voice balance` 警告
- 确认 OCS 返回了 `DIAMETER_CREDIT_LIMIT_REACHED` (4012)
- 检查 S-CSCF 是否正确处理拒绝响应

---

## 20. MESSAGE 没有触发 Ro_CCR_Event

**现象**：手机发送短信成功但 OCS 没有收到 CCR-E

**常见原因**：
- `WITH_RO` 未定义
- `Ro_CCR_Event()` 调用在 `isc_match_filter()` 之后（MESSAGE 被 SMSC 拦截）
- ims_charging 模块未加载

**检查命令**：

```bash
# 检查 WITH_RO 定义
grep "WITH_RO" /etc/kamailio_scscf/kamailio_scscf.cfg

# 检查 Ro_CCR_Event 位置（必须在 isc_match_filter 之前）
grep -n "Ro_CCR_Event\|isc_match_filter" /etc/kamailio_scscf/kamailio_scscf.cfg

# 检查 Kamailio 日志
grep -i "SMS Ro EVENT\|Ro_CCR_Event" /var/log/kamailio/kamailio.log | tail -10
```

**修复方向**：
- 确保 `scscf.cfg` 中有 `#!define WITH_RO`
- 确保 `Ro_CCR_Event()` 调用在 `isc_match_filter()` 之前
- 确保 ims_charging 模块已加载

---

## 21. OCS 没收到 CCR-E

**现象**：Kamailio 日志显示 `Ro_CCR_Event` 调用但 OCS 日志无 CCR-E

**常见原因**：
- S-CSCF 与 OCS Diameter peer 未连接
- CDP session 创建失败
- Rating-Group/Service-Identifier 不匹配

**检查命令**：

```bash
# 检查 OCS Diameter 连接
grep "CONNECTED TO 'scscf" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -3

# 检查 Kamailio CDP 日志
grep -i "cdp\|session\|diameter" /var/log/kamailio/kamailio.log | tail -10

# 检查 OCS 日志
grep -i "CCR-E\|EVENT_REQUEST\|sms" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10
```

**修复方向**：
- 确认 Diameter peer 已连接
- 抓包确认 CCR-E 是否到达 OCS
- 检查 OCS 日志是否有 tariff rule 匹配失败

---

## 22. sms_rg4001_si1 匹配失败

**现象**：OCS 收到 CCR-E 但返回 5012 UNABLE_TO_COMPLY

**常见原因**：
- tariff plan 中没有 `sms_rg4001_si1` 规则
- Rating-Group 或 Service-Identifier 不匹配
- charging_type 不是 `sms_event`

**检查命令**：

```bash
# 检查 tariff 规则
curl -s "http://127.0.0.17:9090/tariff-info?rule_id=sms_rg4001_si1" | jq .

# 检查 tariff 一致性
curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq .
```

**修复方向**：
- 使用 `ocs-manage-tariff.js` 添加 `sms_rg4001_si1` 规则
- 确保 `charging_type=sms_event`, `rating_group=4001`, `service_identifier=1`

---

## 23. 0 余额短信没有被拒绝

**现象**：`sms_available=0` 但短信仍发送成功

**常见原因**：
- OCS 没有检查 sms_available
- OCS 返回了 CCA 但 Result-Code 不是 4012
- S-CSCF 没有检查 CCA 结果码

**检查命令**：

```bash
# 检查 OCS 日志
grep "sms_available=0\|CREDIT_LIMIT\|4012" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5

# 检查余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0].sms_available'
```

**修复方向**：
- 确认 OCS 日志中有 `no sms balance` 警告
- 确认 OCS 返回了 `DIAMETER_CREDIT_LIMIT_REACHED` (4012)
- 确认 S-CSCF 返回了 402 Payment Required

---

## 24. SMS usage-info 查不到

**现象**：`/usage-info?charging_type=sms_event` 返回空

**常见原因**：
- 没有 SMS 事件发生
- charging_type 字段未写入
- 查询参数拼写错误

**检查命令**：

```bash
# 直接查 MongoDB
mongosh xcloud --eval 'db.ocs_usage_records.find({charging_type:"sms_event"}).count()'

# 不带过滤条件查
curl -s "http://127.0.0.17:9090/usage-info?interface_type=ro" | jq '.usage_info[] | select(.charging_type=="sms_event")'
```

**修复方向**：
- 确认有 SMS 事件发生
- 检查查询参数拼写：`charging_type=sms_event`

---

## 25. SMS metrics 不变化

**现象**：`ocs_ro_sms_ccr_event_total` 或 `ocs_ro_sms_events_charged_total` 始终为 0。

**可能原因**：
- 没有 SMS 事件发生
- CCR-E 被 tariff 匹配拒绝（charging_type 不是 sms_event）
- OCS 重启后 counter 归零

**排查步骤**：

```bash
# 检查 SMS metrics
curl -s http://127.0.0.17:9090/metrics | grep '^ocs_ro_sms_'

# 检查 OCS 日志中 CCR-E 处理
grep "CCR-E\|sms debited\|no sms balance\|duplicate" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# 检查 SMS usage records
curl -s "http://127.0.0.17:9090/usage-info?charging_type=sms_event" | jq .

# 检查 SMS 余额
curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq '.balance_info[0].sms_available'
```

**注意**：
- Counter 为进程生命周期累计值，OCS 重启后从 0 开始
- Gauge 由 MongoDB 周期同步（每 10 秒），重启后自动恢复
- `ocs_ro_sms_available` 和 `ocs_ro_sms_used` 不带 IMSI label，为所有 subscriber 聚合值

---

## 26. Session lifecycle scan blocked all sessions

**现象**：OCS 日志中出现 `session lifecycle scan: blocked_total=N`，大量 session 被标记为 BLOCKED。

**常见原因**：
- `BALANCE_INVARIANT_MISMATCH`：balance 不等式不成立（data_total != data_used + data_reserved + data_available）
- `ACTIVE_RESERVATION_NOT_IN_BALANCE`：active reservation 关联的 session 在 balance 中无对应数据
- `BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION`：balance.data_reserved > 0 但找不到任何 active reservation
- `DUPLICATE_ACTIVE_RESERVATION`：同一 session 存在多个 active reservation
- `MISSING_ACTIVITY_TIMESTAMP`：session 缺少 last_update_at 或 started_at 字段

**检查命令**：

```bash
# 查看 lifecycle 扫描结果
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .

# 查看 balance invariant
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq '.billing_check.checks[] | select(.name=="balance_invariant")'

# 查看 active reservation 与 session 对应关系
curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq '.billing_check.checks[] | select(.name=="active_reservation_session")'

# 直接检查 MongoDB balance
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"417010000000003"}).pretty()'

# 检查 active reservations
curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003&state=active" | jq .
```

**修复方向**：
- `BALANCE_INVARIANT_MISMATCH`：使用 `ocs-adjust-balance.js` 修正余额，使 invariant 成立
- `ACTIVE_RESERVATION_NOT_IN_BALANCE`：关闭残留 session 或清理 orphan reservation
- `BALANCE_RESERVED_WITHOUT_ACTIVE_RESERVATION`：修正 balance.data_reserved 或恢复缺失的 reservation
- `DUPLICATE_ACTIVE_RESERVATION`：关闭重复的 active reservation，只保留一个
- `MISSING_ACTIVITY_TIMESTAMP`：旧数据可能缺少时间戳字段，手动补充或忽略

**注意**：当 dry_run=true 时，BLOCKED 标记仅用于日志和 metrics，不会修改数据库。确认问题后可手动修复或关闭 dry_run 启用自动清理。

**PENDING_CONFIRMATION**：session 被判定为 STALE/VERY_STALE 但连续 stale 扫描次数未达到 `consecutive_stale_scans_required` 阈值。这是正常的安全机制，等待下一轮扫描确认。可通过 `/session-lifecycle-info` endpoint 查看 `pending_confirmation` 和 `confirmed_candidates` 计数。

注意：
- Startup Scan 不推进 Confirmation（domain=NONE），因此重启后 counter 清零。
- OBSERVE（Dry-run）和 EXECUTE（Write）使用独立计数，不能互相授权。
- 候选状态变化（classification、decision、APN 等）会重置 counter 为 1。
- 非候选状态（FRESH、SUSPECT、BLOCKED）会清除该 Session 的所有 Confirmation Entry。

---

## 27. 手动 session 清理失败

**现象**：`ocs-session-cleanup.js` 执行报错或拒绝清理。

**常见原因**：
- `allow_manual_cleanup` 未在 ocs.yaml 中启用
- 未设置 `OCS_ALLOW_MANUAL_OVERRIDE=1`
- session 处于 BLOCKED 状态（有 balance/reservation 一致性问题）
- session 已经是 closed 状态（幂等返回 ALREADY_CLOSED）
- `OCS_SESSION_ID` 与 `OCS_CONFIRM_SESSION_ID` 不一致
- Plan 超过 60 秒有效期后才执行 apply

**检查命令**：

```bash
# 检查 session 状态
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<session_id>"}, {state:1, cleanup_token:1, cleanup_stage:1})'

# 检查配置
grep "allow_manual_cleanup" /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml

# 检查 lifecycle 扫描结果（看是否有 BLOCKED）
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .
```

**修复方向**：
- 在 `ocs.yaml` 的 `session_lifecycle` 下添加 `allow_manual_cleanup: true`，重启 OCS
- 执行时必须带 `OCS_ALLOW_MANUAL_OVERRIDE=1`
- BLOCKED session 需先用 `ocs-check-billing.js` 或 `ocs-adjust-balance.js` 修复一致性问题，解除 BLOCKED 后再清理
- Plan 和 Apply 之间的间隔不要超过 60 秒
- 确保 `OCS_SESSION_ID` 和 `OCS_CONFIRM_SESSION_ID` 完全一致

**清理 stage 卡住**：

如果 cleanup_stage 停在中间状态（如 RESERVATION_CLOSED），说明清理中途失败：

```bash
# 查看 stage
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<session_id>"}, {cleanup_stage:1, cleanup_token:1})'

# 重新执行 apply（工具会根据 stage 跳过已完成步骤）
OCS_SESSION_ID="<session_id>" OCS_APPLY=1 OCS_CONFIRM_SESSION_ID="<session_id>" OCS_ALLOW_MANUAL_OVERRIDE=1 \
  mongosh xcloud misc/tools/ocs/ocs-session-cleanup.js
```

工具是幂等的，重复 apply 会根据当前 stage 继续执行剩余步骤。

---

## 28. Auto-cleanup not executing

**现象**：OCS 运行中但 session 不被自动清理，lifecycle scan 日志中 `auto_cleanup_enabled=false` 或没有 cleanup 行为。

**常见原因**：
- `auto_cleanup_enabled` 未在 `ocs.yaml` 中开启
- `dry_run` 仍为 `true`（日志输出但不执行清理）
- `periodic_scan` 未开启
- Startup grace period 未过期（启动后不立即清理，避免误杀正在建链的 session）
- Cleanup cooldown 未过期（上次清理后有冷却间隔）

**检查命令**：

```bash
# 检查配置四项开关
grep -A10 "session_lifecycle:" /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml

# 检查日志中 periodic scan 是否在执行
grep "periodic lifecycle scan" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# 检查是否有 dry_run 阻止实际清理
grep "dry_run\|auto_cleanup" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**修复方向**：
- 确保 `ocs.yaml` 中以下四项全部正确配置：
  - `session_lifecycle.enabled: true`
  - `session_lifecycle.dry_run: false`
  - `session_lifecycle.periodic_scan: true`
  - `session_lifecycle.auto_cleanup_enabled: true`
- 等待 startup grace period 过期后再观察
- 等待 cleanup cooldown 过期后再观察
- 日志中搜索 `periodic lifecycle scan` 确认扫描是否在执行

---

## 29. Sessions not being auto-cleaned

**现象**：Auto-cleanup 已开启，扫描在执行，但过期 session 未被清理。

**常见原因**：
- Session 未达到 STALE 或 VERY_STALE 状态（inactivity 未超过 `inactivity_timeout`）
- Session 被标记为 BLOCKED（balance invariant 不匹配、duplicate reservation 等）
- 单次扫描清理数量达到 `max_cleanup_per_scan` 上限
- Session 有 recent CCR 活动，未被视为 stale

**检查命令**：

```bash
# 查看 session lifecycle 扫描结果
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .

# 查看 session 最后活动时间
mongosh xcloud --eval 'db.ocs_sessions.find({state:"active"}, {session_id:1, last_update_at:1, started_at:1}).pretty()'

# 查看 BLOCKED session
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.stale_sessions[] | select(.stale_status=="BLOCKED")'

# 检查 max_cleanup_per_scan 配置
grep "max_cleanup_per_scan" /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml
```

**修复方向**：
- 确认 session 的 inactivity 超过 `inactivity_timeout`（默认可能是 300-600 秒）
- BLOCKED session 需先用 `ocs-check-billing.js` 或 `ocs-adjust-balance.js` 修复一致性问题
- 增大 `max_cleanup_per_scan` 或等待下一轮扫描
- 检查 PGW-C/SMF 是否还在发 CCR-U（频繁 CCR-U 会让 session 不被视为 stale）

---

## 30. Interrupted cleanup recovery

**现象**：Session 停留在 `state=closing`，既不回到 active 也不变为 closed。

**常见原因**：
- 清理过程中 OCS 重启或崩溃
- 清理过程中 MongoDB 写入失败
- CCR-T 和 auto-cleanup 并发冲突导致清理中断

**检查命令**：

```bash
# 查看 stuck closing session
mongosh xcloud --eval 'db.ocs_sessions.find({state:"closing"}, {session_id:1, cleanup_token:1, cleanup_stage:1, last_update_at:1}).pretty()'

# 查看 recovery 日志
grep "lifecycle recovery\|recovering\|closing_recovery" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# 查看 closing_recovery_timeout 配置
grep "closing_recovery_timeout" /usr/local/src/xcloud/install/etc/xcloud/ocs.yaml
```

**修复方向**：
- Recovery 自动触发：当 session 处于 `state=closing` 超过 `closing_recovery_timeout`（默认 300 秒），lifecycle scan 会自动尝试恢复清理
- 日志中搜索 `lifecycle recovery` 查看恢复行为
- 如果 recovery 也失败，可使用 `ocs-session-cleanup.js` 手动完成清理
- 检查 `cleanup_token` 和 `cleanup_stage` 字段了解上次清理停在哪个阶段

---

## 31. CCR-T conflict during cleanup

**现象**：UE detach 时 PGW-C/SMF 发来 CCR-T，但 session 已处于 `state=closing`（被 auto-cleanup 占用）。

**常见原因**：
- Auto-cleanup 正在处理该 session，此时 CCR-T 到达
- 两个清理路径并发：auto-cleanup 和 PGW-C CCR-T

**检查命令**：

```bash
# 检查日志中 CCR-T 是否检测到 closing 状态
grep "CCR-T.*closing\|state=closing.*skip" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -10

# 确认 CCA-T 返回码
grep "CCA-T.*2001\|CCA-T.*result" /usr/local/src/xcloud/install/var/log/xcloud/ocs.log | tail -5
```

**行为说明**：
- CCR-T 检测到 `state=closing` 时，会跳过 settlement（不再扣费、不释放 reservation）
- 直接返回 CCA-T with Result-Code 2001 (SUCCESS)
- 最终的 session 关闭、reservation 释放、balance 修正由 auto-cleanup worker 完成
- 这是正常设计行为，不是错误

**修复方向**：
- 通常不需要修复，这是预期的并发安全行为
- 如果 CCA-T 返回非 2001，检查 OCS 日志中是否有其他错误
- 确保 auto-cleanup worker 能正常完成清理（检查后续 session 是否变为 closed）

---

## 32. Balance invariant violation after cleanup

**现象**：Auto-cleanup 完成后 `billing-check` 报告 `balance_invariant` 失败。

**常见原因**：
- Cleanup 释放 reservation 后 balance 未正确更新
- 并发修改导致 data_used + data_reserved + data_available != data_total
- 同一 IMSI 存在多个 active reservation，cleanup 只释放了部分

**检查命令**：

```bash
# 检查 balance invariant
curl -s "http://127.0.0.17:9090/billing-check?imsi=<IMSI>" | jq '.billing_check.checks[] | select(.name=="balance_invariant")'

# 查看 balance 详情
curl -s "http://127.0.0.17:9090/balance-info?imsi=<IMSI>" | jq '.balance_info[0] | {data_total, data_used, data_reserved, data_available}'

# 检查 active reservations
curl -s "http://127.0.0.17:9090/reservation-info?imsi=<IMSI>&state=active" | jq .

# 直接查 MongoDB
mongosh xcloud --eval 'db.ocs_balances.find({imsi:"<IMSI>"}).pretty()'
```

**修复方向**：
- 使用 `ocs-adjust-balance.js` 修正余额，使 `data_used + data_reserved + data_available == data_total`
- 清理残留 active reservation：`ocs-session-cleanup.js` 或手动 MongoDB 更新
- 检查是否有多个 active reservation 指向同一 IMSI（duplicate reservation 问题）
- 修复后重跑 `billing-check` 确认 invariant 恢复

---

## 33. Lifecycle metrics monitoring

**说明**：以下 metrics 可用于监控 auto-cleanup 的运行状况。

**检查命令**：

```bash
# 查看所有 lifecycle metrics
curl -s http://127.0.0.17:9090/metrics | grep '^ocs_gy_lifecycle_'
```

**Metrics 说明**：

| Metric | 含义 |
|--------|------|
| `ocs_gy_lifecycle_scan_total` | 已执行的 lifecycle 扫描总次数 |
| `ocs_gy_lifecycle_cleanup_total` | 成功的 auto-cleanup 次数 |
| `ocs_gy_lifecycle_cleanup_failed_total` | 失败的 auto-cleanup 次数 |
| `ocs_gy_lifecycle_recovered_total` | 恢复的 interrupted cleanup 次数 |
| `ocs_gy_lifecycle_released_bytes_total` | 通过 cleanup 释放的字节总量 |

**排查方向**：
- `cleanup_failed_total` 持续增长：检查日志中 cleanup 失败原因
- `recovered_total` 持续增长：说明 cleanup 经常中断，检查 OCS 稳定性或 MongoDB 连接
- `scan_total` 不增长：periodic_scan 可能未开启或 OCS 已停止
- `released_bytes_total` 为 0：可能没有 stale session 需要清理，或 dry_run=true

---

## 34. Orphan reservation (ACTIVE_RESERVATION_NOT_IN_BALANCE)

**现象**：lifecycle scanner 将 session 标记为 BLOCKED，原因为 `ACTIVE_RESERVATION_NOT_IN_BALANCE`。billing-check 报告 `reservation_sum` 错误：active reservation 的 reserved_octets 与 balance.data_reserved 不匹配。

**常见原因**：
- SMF/PGW-C 异常断开（进程崩溃、网络中断），CCR-T 未到达 OCS
- CCR-T 处理中途失败，reservation 未被正确关闭
- balance.data_reserved 已被清零，但 reservation 仍为 active

**检查命令**：

```bash
# 查看 lifecycle 扫描结果
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq .

# 查看 billing-check 错误
curl -s "http://127.0.0.17:9090/billing-check?imsi=<IMSI>" | jq '.billing_check.checks[] | select(.status!="ok")'

# 查看 active reservations
curl -s "http://127.0.0.17:9090/reservation-info?imsi=<IMSI>&state=active" | jq .

# 查看 balance
curl -s "http://127.0.0.17:9090/balance-info?imsi=<IMSI>" | jq '.balance_info[0] | {data_reserved, data_available, invariant_ok}'
```

**判断是否为 orphan**（精确分区校验）：

```text
条件 1: 目标 session 仅有一个 active reservation
条件 2: subscriber_active_reserved_sum != balance.data_reserved
条件 3: non_target_active_reserved_sum == balance.data_reserved
条件 4: balance invariant 成立
→ 满足全部条件 = orphan reservation

其中：
  subscriber_active_reserved_sum = 同 IMSI 所有 active reservation 总和
  non_target_active_reserved_sum = subscriber_sum - target_reservation_bytes
```

**关键说明**：
- FRESH session 的存在不再自动阻止 orphan reconciliation
- 只要 FRESH session 的 reservation 已反映在 balance 中（non_target_sum == balance_reserved），就允许 reconcile
- 如果存在第二个 orphan（non_target_sum != balance_reserved），会被 `SUBSCRIBER_RESERVATION_PARTITION_MISMATCH` 阻止

**修复方向**：
- 使用 `ocs-session-cleanup.js` 的 ORPHAN_RESERVATION_RECONCILE 决策修复
- 需要临时启用 `allow_orphan_reconciliation: true`
- 修复后 reservation state 变为 `orphaned`，balance 不变
- 恢复 `allow_orphan_reconciliation: false`

**为什么不能使用普通 release**：
普通 release 会从 data_reserved 减去 reserved_octets。但 orphan 的 data_reserved=0，减去后变负数，破坏 invariant。

**为什么不能手工增加 data_available**：
手工增加 data_available 会破坏 invariant（data_total != sum），导致 billing-check 永久报错。

---

## 35. SUBSCRIBER_RESERVATION_PARTITION_MISMATCH

**现象**：lifecycle scanner 将 session 标记为 BLOCKED，原因为 `SUBSCRIBER_RESERVATION_PARTITION_MISMATCH`。

**含义**：目标 session 有 active reservation 未反映在 balance 中，但其他 session 的 reservation 也不完全匹配 balance。可能存在多个 orphan。

**常见原因**：
- 同 IMSI 有多个 stale session，每个都有 orphan reservation
- balance.data_reserved 只记录了部分 session 的 reservation
- 非目标 session 的 reservation 也未反映在 balance 中

**检查命令**：

```bash
# 查看所有 active reservations
mongosh xcloud --eval '
db.ocs_reservations.find({imsi:"<IMSI>", state:"active"},
  {session_id:1, reserved_octets:1, created_at:1}).toArray()
'

# 查看 balance
mongosh xcloud --eval '
db.ocs_balances.findOne({imsi:"<IMSI>"},
  {data_reserved:1, data_available:1})
'

# 计算 non_target_sum
# non_target_sum = subscriber_sum - target_reservation_bytes
# 如果 non_target_sum != balance.data_reserved → BLOCKED
```

**修复方向**：
- 逐个处理 orphan session（每次一个）
- 或者等待 SMF 发送 CCR-T 关闭旧 session
- 不要手工修改 balance

---

## 36. APN_NOT_ALLOWED_FOR_CLEANUP / APN_NOT_ALLOWED_FOR_SESSION_ONLY / APN_NOT_ALLOWED_FOR_SAFE_CLEANUP / APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE

**现象**：lifecycle scanner 将 session 标记为 BLOCKED，原因为 APN 相关的 blocked reason。

**Blocked Reason 说明**（v2 Decision-Level APN Policy）：
- `APN_NOT_ALLOWED_FOR_SESSION_ONLY`：SESSION_ONLY 决策的 APN 不在允许列表中
- `APN_NOT_ALLOWED_FOR_SAFE_CLEANUP`：SAFE 决策的 APN 不在允许列表中
- `APN_NOT_ALLOWED_FOR_ORPHAN_RECONCILE`：ORPHAN_RESERVATION_RECONCILE 决策的 APN 不在允许列表中
- `APN_NOT_ALLOWED_FOR_CLEANUP`：旧版统一 APN 门禁（v1 legacy 回退）

**常见原因**：
- Session 的 APN 不在对应的决策级 allowlist 中
- 未配置决策专用列表时，回退到 `cleanup_apn_allowlist`（默认只允许 `internet`）
- 显式空列表（如 `session_only_apn_allowlist: []`）表示拒绝所有 APN
- APN 规范化后不匹配（如 `Internet` 被规范化为 `internet`）

**检查命令**：

```bash
# 查看当前 APN 策略
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '{cleanup_apn_allowlist, session_only_apn_allowlist, session_only_apn_allowlist_set, safe_cleanup_apn_allowlist, safe_cleanup_apn_allowlist_set, orphan_reconcile_apn_allowlist, orphan_reconcile_apn_allowlist_set, apn_policy_version}'

# 查看 session APN
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<SESSION_ID>"},{apn:1})'
```

**修复方向**：
- 如果需要清理该 APN 的 session，将其添加到对应的决策级 allowlist 或 `cleanup_apn_allowlist`
- 如果不需要清理，保持 BLOCKED 状态即可
- 不要使用通配符或子串匹配

---

## 37. MISSING_SESSION_APN

**现象**：lifecycle scanner 将 session 标记为 BLOCKED，原因为 `MISSING_SESSION_APN`。

**常见原因**：
- Session 的 APN 字段为空或缺失
- 数据库数据异常

**检查命令**：

```bash
# 查看 session APN
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<SESSION_ID>"},{apn:1})'
```

**修复方向**：
- 检查数据库中 session 的 APN 字段
- 如果是历史数据问题，可手动修复 APN 字段
- 如果是代码问题，需要排查 Gy CCR 处理逻辑

---

## 38. SUBSCRIBER_HAS_ACTIVE_FRESH_SESSION

**现象**：lifecycle scanner 拒绝清理 session，原因包含 `SUBSCRIBER_HAS_ACTIVE_FRESH_SESSION`。

**常见原因**：
- 同 IMSI 存在最近有活动的 session（last_activity <= 600s）
- UE 仍在使用数据业务

**检查命令**：

```bash
# 查看同 IMSI 的所有 active session
curl -s "http://127.0.0.17:9090/session-info?imsi=<IMSI>&state=active" | jq .
```

**修复方向**：
- 等待 FRESH session 自然关闭（UE detach）
- 确认 UE 确实已离线后再重试清理

---

## 36. DUPLICATE_ACTIVE_RESERVATION

**现象**：lifecycle scanner 将 session 标记为 BLOCKED，原因为 `DUPLICATE_ACTIVE_RESERVATION`。

**常见原因**：
- 同一 session 存在多个 active reservation（数据不一致）
- CCR-U 处理异常导致旧 reservation 未关闭

**检查命令**：

```bash
# 查看 session 的所有 reservations
curl -s "http://127.0.0.17:9090/reservation-info?session_id=<SESSION_ID>" | jq .
```

**修复方向**：
- 手动关闭多余的 active reservation（保留最新的一个）
- 使用 `mongosh` 直接更新：`db.ocs_reservations.updateOne({_id:...}, {$set:{state:"closed", closed_at:new Date()}})`
- 修复后重跑 billing-check 确认

---

## 37. ABORTED_PRECONDITION_CHANGED

**现象**：`ocs-session-cleanup.js` apply 返回 `ABORTED_PRECONDITION_CHANGED`。

**常见原因**：
- 并发操作：另一个 apply 或 CCR-T 正在处理同一 session
- Plan 和 Apply 之间 session 状态已变化
- `PLAN_HASH_MISMATCH`：数据库状态自 Plan 后发生变化

**修复方向**：
- 重新执行 plan 确认当前状态
- 等待并发操作完成后重试
- 检查是否有 CCR-T 正在处理
- 如果是 `PLAN_HASH_MISMATCH`，检查 `changed_dimensions` 输出

---

## 38. RECOVERY_BLOCKED

**现象**：session 停留在 `cleanup_stage=RECOVERY_BLOCKED`。

**常见原因**：
- 清理恢复过程中发现 balance 不一致
- 恢复操作无法安全继续
- `SESSION_APN_CHANGED`：Claim 后 session APN 发生变化
- `CLEANUP_DECISION_CHANGED`：Claim 后业务条件变化导致 Decision 改变
  - 例：Claim 时 SESSION_ONLY（无 Reservation），恢复时新增了 active Reservation → 当前应为 SAFE
  - 例：Claim 时 SAFE，恢复时 Reservation 消失 → 降级为 SESSION_ONLY

**修复方向**：
- 检查 balance invariant
- 使用 `ocs-adjust-balance.js` 修正余额
- 重新执行 apply 尝试恢复
- 如果是 `SESSION_APN_CHANGED`，APN 在 Claim 后不可变，必须人工干预
- 如果是 `CLEANUP_DECISION_CHANGED`，说明 Claim 后有新的业务活动（CCR-U/CCR-T 或外部操作）
- 重新运行 Plan 获取新 Token，再执行 Apply

**注意**：
- 运行配置变化（如 APN allowlist 删除）可使用冻结策略恢复，不触发 RECOVERY_BLOCKED
- 业务状态变化（Reservation 增减、Balance 变化）必须阻塞

---

## 39. MISSING_PLAN_TOKEN

**现象**：`ocs-session-cleanup.js` apply 返回 `CONFIRMATION_REQUIRED` / `MISSING_PLAN_TOKEN`。

**原因**：Apply 模式未提供 `OCS_CONFIRM_PLAN_TOKEN`。

**修复方向**：
- 先执行 `OCS_PLAN=1` 获取 `plan_hash` 和 `plan_token`
- 将 `plan_token` 传入 `OCS_CONFIRM_PLAN_TOKEN`

---

## 40. MISSING_PLAN_HASH

**现象**：`ocs-session-cleanup.js` apply 返回 `CONFIRMATION_REQUIRED` / `MISSING_PLAN_HASH`。

**原因**：Apply 模式未提供 `OCS_CONFIRM_PLAN_HASH`。

**修复方向**：
- 先执行 `OCS_PLAN=1` 获取 `plan_hash`
- 将 `plan_hash` 传入 `OCS_CONFIRM_PLAN_HASH`

---

## 41. PLAN_HASH_MISMATCH

**现象**：`ocs-session-cleanup.js` apply 返回 `PLAN_HASH_MISMATCH`。

**原因**：数据库状态自 Plan 后发生变化（APN、decision、reservation、balance、policy 等）。

**修复方向**：
- 检查 `changed_dimensions` 输出确定变化原因
- 重新执行 `OCS_PLAN=1` 获取新 Hash 和 Token
- 使用新 Hash 和 Token 重新 Apply

---

## 39. 历史直接 MongoDB 余额修正的审计补录

**场景**：余额曾通过 `mongosh` 直接 `$set` 修正，未写入 `ocs_events`。

**处理方式**：使用 `ocs-record-manual-reconciliation-audit.js` 补录 retroactive 审计 event。

**关键约束**：
- 工具**只写 `ocs_events`**，不修改余额、session、reservation 或 usage
- `audit_mode: retroactive` 标记为事后补录
- `event_effect: audit_only` 标记此 event 不代表实时操作
- `original_operation_at: null` 当原操作时间未知时不伪造
- `metadata_gap: true` 当原操作未更新 `version` 时如实记录
- 幂等键 `idempotency_key` 保证重复执行不产生重复 event

**示例**：

```bash
# Plan（只读）
OCS_IMSI="417010000000001" OCS_PLAN=1 \
  OCS_RESOURCE="data_volume" \
  OCS_REASON_CODE="DATA_AVAILABLE_INVARIANT_CORRECTION" \
  OCS_REASON="..." \
  OCS_BEFORE='{"data_available":137449172921}' \
  OCS_AFTER='{"data_available":137438687161}' \
  OCS_SOURCE="mongosh_direct_update" \
  OCS_IDEMPOTENCY_KEY="manual-reconciliation-audit:417010000000001" \
  mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js

# Apply（写入审计 event）
OCS_IMSI="417010000000001" OCS_CONFIRM_IMSI="417010000000001" OCS_APPLY=1 \
  ... (同上) \
  mongosh xcloud misc/tools/ocs/ocs-record-manual-reconciliation-audit.js
```

**预防**：禁止直接使用 `mongosh $set` 修改余额。标准余额调整必须使用 `ocs-adjust-balance.js` 或 `ocs-reset-cycle.js`，确保审计 event 与余额变更原子一致。

---

## 通用排障流程

```text
1. curl /ocs-info                              — 确认 ocsd 健康
2. curl /metrics | grep '^ocs_'               — 确认所有 metrics（Gy 12 + Ro 17 = 29）
3. curl /balance-info?imsi=...                 — 查看余额与 invariant_ok
4. curl /session-info?interface_type=ro        — 查看 Ro session
5. curl /usage-info?interface_type=ro          — 查看 Ro usage
6. curl /usage-info?charging_type=sms_event    — 查看 SMS usage
7. curl /billing-check?imsi=...               — 账务一致性检查
8. curl /tariff-check?plan_id=...             — tariff 规则检查
9. curl /session-lifecycle-info                — 查看 lifecycle 扫描结果
10. grep "Ro CCR\|Ro CCA\|CCR-E" ocs.log       — 查看 Ro/SMS CCR 处理
11. tcpdump port 3892                          — 抓包分析
12. mongosh 直接查 DB                          — 底层数据验证
13. ocs-session-cleanup.js --plan              — 手动清理卡住的 session（需 allow_manual_cleanup=true）
14. ocs-record-manual-reconciliation-audit.js  — retroactive 审计补录（不修改余额）
```

---

## 40. Session 1621 审计缺口

**问题描述：**

Session `smf.epc.mnc001.mcc417.3gppnetwork.org;1784278571;1621;app_gy`（IMSI 417010000000003, APN ims）被旧版 JS 工具关闭。

旧版 JS 工具在 Apply 时覆盖了 `last_update_at` 为关闭时间（Bug #5 JS 版本），导致原始最后活动时间丢失。

**当前状态：**

```json
{
  "state": "closed",
  "last_update_at": "2026-07-28T10:12:14Z",
  "closed_at": "2026-07-28T10:12:14Z",
  "cleanup_expected_last_update_at": "2026-07-28T05:58:31Z"
}
```

- `last_update_at` 被覆盖为关闭时间（10:12:14Z）
- `cleanup_expected_last_update_at` 保留了原始值（05:58:31Z）
- `cleanup_trigger` 字段未写入（旧版 JS 工具不写此字段）

**修复状态：**

JS 工具已修复：
- 移除 close 时覆盖 `last_update_at` 的逻辑
- 新增 `cleanup_trigger: "manual"` 写入
- Event 新增 `trigger`、`last_activity_at`、`stale_age_seconds`、`classification`

**建议：**

不建议手工回填 Session 1621 的审计字段。`cleanup_expected_last_update_at` 已保留原始值，可用于审计追溯。

---

## 41. Lifecycle Schema v2 配置问题

### 41.1 Unsupported Schema Version

**日志：**

```
ERROR: unsupported schema_version: 3
FATAL: unsupported session_lifecycle schema_version
```

**原因：** `schema_version` 只支持 `1`（或省略）和 `2`。其他值（如 3）会导致启动失败。

**处理：** 删除 `schema_version` 字段，使用 canonical nested 结构。`schema_version` 已废弃。

### 41.2 Mixed Schema

**日志：**

```
ERROR: mixed session_lifecycle v1 and v2 configuration is not allowed
FATAL: mixed v1/v2 session_lifecycle config
```

**原因：** 不能同时出现 legacy flat key（如 `dry_run`、`startup_scan`）和 canonical nested block（如 `execution`、`scan`）。

**示例错误配置：**

```yaml
session_lifecycle:
  schema_version: 2
  dry_run: true          # ← legacy key, 不允许
  execution:
    dry_run: true
```

**处理：** 删除所有 legacy flat key，只保留 canonical nested 结构。

### 41.3 Unknown Key

**日志：**

```
ERROR: unknown execution key 'automatic_enable'
FATAL: unknown execution key
```

**原因：** v2 parser 对每个 block 的 key 进行严格校验。拼写错误会被检测。

**处理：** 检查 key 拼写。例如 `automatic_enable` 应为 `automatic_enabled`。

### 41.4 Periodic Scanner 未运行

**检查：**

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | grep scan_enabled
```

- `scan_enabled: false` → `scan.interval=0`，按设计关闭
- `scan_enabled: true` → 周期扫描已启用

`interval=0` 表示按设计关闭，不是错误。

### 41.5 Automatic Cleanup 不执行

按顺序检查：

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | python3 -m json.tool
```

| 检查项 | 预期 | 说明 |
|--------|------|------|
| `enabled` | true | lifecycle 总开关 |
| `scan_enabled` | true | `interval > 0` |
| `dry_run` | false | 只读模式关闭 |
| `auto_cleanup_enabled` | true | 全局自动开关 |
| `automatic_cleanup_effective` | true | 上述四项均满足 |
| `*_automatic_effective` | true | 对应 policy 的自动开关 |

任一条件不满足 → 只扫描或 BLOCKED，数据库零写入。

### 41.6 Marker 与 YAML 看起来不同

**原因：** MongoDB marker 保存的是 **effective config**，不是原始 YAML 树。

**示例：** v1 配置 `periodic_scan: false, scan_interval: 600` → marker 中 `scan_interval: 0`（因为 periodic_scan=false 时 effective interval=0）。

**处理：** 这是正常行为。以 marker 中的 effective 值为准。

### 41.7 Legacy Warning

**日志：**

```
WARNING: deprecated legacy configuration detected (schema_version=1 config_source=v1_legacy) ...
```

**原因：** Legacy flat schema 仍然可用，但已废弃。

**处理：** 建议迁移到 canonical nested schema。`schema_version` 字段已废弃，删除即可。

### 41.8 Startup Cleanup 错误

**日志：**

```
ERROR: startup_cleanup=true is no longer supported; startup scan is permanently read-only
FATAL: startup_cleanup is disabled
```

**原因：** startup cleanup 已永久禁用。startup scan 永远只读。

**处理：** 删除 `startup_cleanup: true` 或设置为 `false`。

### 41.9 deny_all + 非空 allowlist 错误

**日志：**

```
ERROR: deny_all mode cannot have non-empty automatic_imsi_allowlist
FATAL: xCloud initialization failed. Aborted
```

**原因：** `automatic_imsi_mode: deny_all` 与非空 `automatic_imsi_allowlist` 冲突。

**处理：** 清空 allowlist 或改用 `allowlist` 模式。

### 41.10 allowlist + 空列表错误

**日志：**

```
ERROR: allowlist mode requires at least one IMSI in automatic_imsi_allowlist
FATAL: xCloud initialization failed. Aborted
```

**原因：** `automatic_imsi_mode: allowlist` 要求至少一个 IMSI。

**处理：** 添加 IMSI 到 allowlist 或改用 `deny_all` 模式。

### 41.11 ORPHAN automatic 不支持

**日志：**

```
ERROR: orphan_reconcile automatic=true is not supported — use automatic=false
FATAL: xCloud initialization failed. Aborted
```

**原因：** ORPHAN automatic cleanup 尚未实现。

**处理：** 设置 `orphan_reconcile.automatic: false`。

### 41.12 Legacy Automatic 不支持

**日志：**

```
ERROR: legacy automatic cleanup requires schema_version: 2 and automatic_imsi_mode
FATAL: xCloud initialization failed. Aborted
```

**原因：** Legacy schema 不支持 automatic cleanup。

**处理：** 迁移到 canonical nested schema 并配置 `scope.automatic_imsi_mode`。

### 41.13 inactivity_timeout 低于最小值

**日志：**

```
ERROR: inactivity_timeout (599) must be >= 600 seconds
FATAL: xCloud initialization failed. Aborted
```

**原因：** `inactivity_timeout` 不能低于 600 秒。

**处理：** 设置 `thresholds.inactivity: 600` 或更高。

### 41.14 all 模式 + 非空 allowlist

**日志：**

```
ERROR: all mode cannot have non-empty automatic_imsi_allowlist
FATAL: xCloud initialization failed. Aborted
```

**原因：** `automatic_imsi_mode: all` 表示不限制 IMSI 范围，不能同时指定 allowlist。

**处理：** 清空 allowlist 或改用 `allowlist` 模式。

### 41.15 active + SESSION_CLOSED 状态不一致

**日志：**

```
[ocs] periodic scan BLOCKED: session=<id> imsi=<imsi> reason=SESSION_STATE_STAGE_MISMATCH
```

**原因：** Session 的 `state=active` 但 `cleanup_stage=SESSION_CLOSED`，表示数据库状态不一致。

**处理：** 这是诊断信息，不会自动修复。需要手动检查数据库状态。

### 41.16 POLICY_DISABLED

**日志：**

```
[ocs] lifecycle plan: session=<id> decision=BLOCKED reason=POLICY_DISABLED
```

**原因：** `session_only.enabled=false`（或 `safe.enabled=false`、`orphan_reconcile.enabled=false`），
对应的 Cleanup Decision 被降级为 BLOCKED。

**处理：** 这是预期行为。如果需要启用该 Decision 类型的自动清理，设置 `enabled: true`。

### 41.17 POLICY_AUTOMATIC_DISABLED

**日志：**

```
[ocs] lifecycle plan: session=<id> decision=BLOCKED reason=POLICY_AUTOMATIC_DISABLED
```

**原因：** `session_only.enabled=true` 但 `session_only.automatic=false`，
EXECUTE domain 的 Cleanup Decision 被降级为 BLOCKED。

**处理：** 这是预期行为。OBSERVE domain（dry-run）不受影响。如果需要启用自动清理，
设置 `automatic: true`。

### 41.18 DEFERRED_MAX_PER_SCAN

**日志：**

```
[ocs] DEFERRED_MAX_PER_SCAN session=<id> imsi=<imsi> decision=<decision> fingerprint=<fp> domain=EXECUTE
```

**原因：** 候选已满足 Confirmation 条件（consecutive >= required），但本轮执行预算已用完
（`cleanup_attempted >= max_per_scan`）。

**处理：** 这是预期行为。Deferred 候选会在后续轮次中重新评估：
- Fingerprint 未变化 → 保持 confirmed，获得预算后可执行
- Fingerprint 变化 → CONFIRMATION_RESET，重新开始计数
- 不再符合 Gate → 清除 Confirmation Entry

### 41.19 Billing-check 数据不一致

**现象：** `billing-check` 报告 `ok=false`，但 `data_invariant=true`。

**原因：** `data_reserved != active_reservation_sum`。常见原因是 billing-check 查询未过滤
Reservation 状态，将 settled/closed/released 的 Reservation 也计入了总和。

**正确查询：** 必须使用 `state:"active"` 过滤：
```javascript
db.ocs_reservations.find({imsi:<imsi>, state:"active", reserved_octets:{$gt:0}})
```

**处理：** 修正查询后重新检查。如果修正后仍不满足 `ok=true`，不得开始 Automatic 灰度。

---

## 42. DEFERRED_ACTIVATION_BUDGET_EXHAUSTED

**日志：**

```
[ocs] DEFERRED_ACTIVATION_BUDGET_EXHAUSTED session=<id> imsi=<imsi> decision=<decision> fingerprint=<fp> domain=EXECUTE activation_id=<id> activation_attempted=<n>
```

**原因：** 候选已满足 Confirmation 条件，但 Activation Budget 已耗尽（`activation_attempted >= max_cleanup_attempts`）。

**行为：**
- 候选被延迟，不执行 Cleanup
- `ocs_gy_lifecycle_activation_budget_exhausted_total` counter 增加
- 后续扫描继续检查 Budget，但不会执行新的 Claim

**处理：** 这是预期行为。Activation Budget 限制了单次 Automatic EXECUTE 窗口的总 Cleanup 数量。以下事件会产生新 Activation 并重置 Budget：
- OCS 进程重启
- Automatic 重新开启
- 配置变化（activation-relevant config hash 变化）

**注意：** Activation Budget 不持久化跨进程状态。OCS restart 创建新 Activation 并获得新 Budget。`max_cleanup_attempts=1` 不表示"配置文件没变就永远只清一次"，而是"每次新的 Activation 最多尝试一次"。

**验证：**

```bash
curl -s http://127.0.0.17:9090/session-lifecycle-info | jq '.session_lifecycle.activation'
```

预期 `activation_remaining=0`, `activation_budget_exhausted=true`。

---

## 43. RO_SMS_BALANCE_USAGE_MISMATCH

**现象**：Reconciliation 报告 `RO_SMS_BALANCE_USAGE_MISMATCH` 异常。

**含义**：SMS Balance 中的 `sms_used` 与 `SUM(ocs_usage_records)` 中 SMS Event 的 `used_bytes` 不一致。

**可能原因**：
1. SMS Event 扣费成功但 usage_record 写入失败（补偿未完成）。
2. 手动修改了 `ocs_balances.sms_used`。
3. 重复 usage_record 导致 SUM 偏高。
4. 进程崩溃发生在 reserve 之后、usage_record 写入之前。

**检查命令**：
```bash
# 查看 balance sms_used
mongosh xcloud --eval 'db.ocs_balances.findOne({imsi:"<IMSI>"}, {sms_used:1, sms_available:1, sms_total:1})'

# 查看实际 SMS usage sum
mongosh xcloud --eval '
  db.ocs_usage_records.aggregate([
    {$match: {imsi:"<IMSI>", charging_type:"sms_event", cc_request_type:"EVENT"}},
    {$group: {_id:null, total:{$sum:"$used_bytes"}}}
  ])
'
```

**修复方向**：
- 手动对齐 `sms_used` 或清理重复 usage_record。
- 以 `SUM(used_events)` 为准修正 `sms_used`。

---

## 44. RO_SMS_BALANCE_INVARIANT_VIOLATION

**现象**：Reconciliation 报告 `RO_SMS_BALANCE_INVARIANT_VIOLATION` 异常。

**含义**：`sms_used + sms_available ≠ sms_total`。

**可能原因**：
1. 补偿操作中断（reserve 成功但 settle 未完成）。
2. 手动修改了 balance 字段之一。
3. MongoDB 写入原子性问题（不应发生，使用 `$inc`）。

**检查命令**：
```bash
mongosh xcloud --eval '
  var b = db.ocs_balances.findOne({imsi:"<IMSI>"});
  var sum = b.sms_used.toNumber() + b.sms_available.toNumber();
  print("sms_used=" + b.sms_used.toNumber() + " sms_available=" + b.sms_available.toNumber() + " sum=" + sum + " sms_total=" + b.sms_total.toNumber());
  print("violation=" + (sum !== b.sms_total.toNumber()));
'
```

**修复方向**：
- 以 `sms_total` 为基准，重新计算 `sms_available = sms_total - sms_used`。
- 不要修改 `sms_total`（这是套餐总量）。

---

## 45. RECONCILIATION_REQUIRED

**现象**：OCS 日志中出现 `RECONCILIATION_REQUIRED`。

**含义**：OCS 检测到需要人工分析的 durable state gap，但无法自动修复。

**触发场景**：
- Ro CCR-I unattributed reservation gap (I-CRASH1)
- CCR-U compensation incomplete
- CCR-T compensation incomplete
- SMS compensation incomplete

**处理方式**：
- 执行 reconciliation 扫描定位具体异常
- 分析异常根因
- **不要自动修复** — 除非后续 Repair 明确证明安全

---

## 46. Ro Voice Anomaly Troubleshooting

### RO_VOICE_RESERVED_AGGREGATE_MISMATCH (RV1)

**现象**：`balance.voice_reserved ≠ SUM(active Ro Voice reservations.current_reservation)`

**检查命令**：
```bash
# 查看 balance voice_reserved
mongosh xcloud --eval 'db.ocs_balances.findOne({imsi:"<IMSI>"}, {voice_reserved:1})'

# 查看 active Ro Voice reservations
mongosh xcloud --eval '
  db.ocs_reservations.aggregate([
    {$match: {imsi:"<IMSI>", interface_type:"ro", charging_type:"voice_time", state:"active"}},
    {$group: {_id:null, total:{$sum:"$current_reservation"}}}
  ])
'
```

**修复方向**：DO NOT AUTO-REPAIR。分析 reservation 缺失或多余原因。

### RO_VOICE_BALANCE_USAGE_MISMATCH (RV2)

**现象**：`balance.voice_used ≠ SUM(voice_time usage.used_seconds)`

**检查命令**：
```bash
# 查看 balance voice_used
mongosh xcloud --eval 'db.ocs_balances.findOne({imsi:"<IMSI>"}, {voice_used:1})'

# 查看 committed voice usage
mongosh xcloud --eval '
  db.ocs_usage_records.aggregate([
    {$match: {imsi:"<IMSI>", charging_type:"voice_time", cc_request_type:"TERMINATION"}},
    {$group: {_id:null, total:{$sum:"$used_seconds"}}}
  ])
'
```

**修复方向**：DO NOT AUTO-REPAIR。分析 usage 记录缺失或 balance 错误原因。

### RO_VOICE_SESSION_USAGE_MISMATCH (RV3)

**现象**：`Session.used_seconds ≠ SUM(exact-session committed Usage)`

**检查命令**：
```bash
# 查看 session used_seconds
mongosh xcloud --eval 'db.ocs_sessions.findOne({session_id:"<SESSION_ID>"}, {used_seconds:1})'

# 查看该 session 的 usage sum
mongosh xcloud --eval '
  db.ocs_usage_records.aggregate([
    {$match: {session_id:"<SESSION_ID>", charging_type:"voice_time"}},
    {$group: {_id:null, total:{$sum:"$used_seconds"}}}
  ])
'
```

### RO_VOICE_RESERVATION_WITHOUT_SESSION (RV4)

**现象**：Active Ro Voice reservation 存在但无匹配 session。

**含义**：I-CRASH2 场景 — reservation durable 但 session 创建失败。

**修复方向**：可安全重试 session 创建（幂等）。

### RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION (RV5)

**现象**：Active Ro Voice session 存在但无 INITIAL reservation。

**修复方向**：DO NOT AUTO-REPAIR。分析 session 创建流程异常。

### RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION (RV7)

**现象**：Active session 存在但已有 TERMINATION usage record。

**含义**：CCR-T usage durable 但 session close 未完成。

**修复方向**：DO NOT AUTO-REPAIR。可安全重试 session close。

### RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE (RV8)

**现象**：Closed session 无 TERMINATION usage record。

**修复方向**：WARNING 级别。分析 CCR-T 处理流程。

### RO_VOICE_BALANCE_INVARIANT_VIOLATION (RV9)

**现象**：`voice_used + voice_reserved + voice_available ≠ voice_total`

**检查命令**：
```bash
mongosh xcloud --eval '
  var b = db.ocs_balances.findOne({imsi:"<IMSI>"});
  var sum = b.voice_used.toNumber() + b.voice_reserved.toNumber() + b.voice_available.toNumber();
  print("voice_used=" + b.voice_used.toNumber() + " voice_reserved=" + b.voice_reserved.toNumber() + " voice_available=" + b.voice_available.toNumber());
  print("sum=" + sum + " voice_total=" + b.voice_total.toNumber());
  print("violation=" + (sum !== b.voice_total.toNumber()));
'
```

**修复方向**：DO NOT AUTO-REPAIR。CRITICAL 级别，需要人工分析。

---

## 47. Known Durability Windows

### Ro Voice

| 场景 | 检测规则 | 处理方式 |
|------|----------|----------|
| CCR-I I-CRASH1: unattributed reservation gap | RV1 | FAIL_CLOSED → RECONCILIATION_REQUIRED |
| CCR-I I-CRASH2: Reservation durable + Session missing | RV4 | retry can resume Session creation |
| CCR-U pre-durable process death | RV1/RV2/RV3 | KNOWN NON_ATOMIC DURABILITY WINDOW |
| CCR-T pre-TERM | RV1/RV7/RV8 | KNOWN NON_ATOMIC DURABILITY WINDOW |
| TERM Usage durable + Session close missing | RV7 | SAFE_RESUME |

### SMS

| 场景 | 检测规则 | 处理方式 |
|------|----------|----------|
| debit_sms committed → process death → Usage insert missing | SR1 | KNOWN NON_ATOMIC DURABILITY WINDOW |
| SR1 can detect aggregate mismatch | SR1 | automatic event attribution: NOT SUPPORTED |

---

## 48. System Limitations

| 限制 | 说明 |
|------|------|
| Fully transactional | NOT SUPPORTED |
| Fully crash atomic | NOT SUPPORTED |
| Multiple ocsd sharing same MongoDB | NOT SUPPORTED / NOT PROVEN |
