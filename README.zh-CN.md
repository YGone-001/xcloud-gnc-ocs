<p align="center">
  <img src="assets/xCloud_picture.png" alt="xCloud" width="140">
</p>

# xCloud OCS

[English](README.md) | **简体中文**

xCloud OCS 是 xCloud 4G EPC 与 5G SA 核心网的在线计费系统，通过 Diameter 提供
Gy、Ro、Sy 计费能力。

## 功能

- **Gy**：数据业务计费（CCR-I/U/T、Quota 管理、Final-Unit-Indication、幂等处理）
- **Ro**：IMS 语音计费与 SMS 事件计费
- **对账**：48 种 anomaly 类型、生命周期跟踪、Repair 引擎
- **会话管理**：stale/orphan 检测、可配置自动清理、crash recovery
- **监控**：HTTP 监控端点（15+）与 Prometheus metrics
- **工具**：回归测试脚本与运维工具

## 接口

- 基于 Diameter 的 Gy / Ro / Sy
- 与 SMF/PGW-C（Gy）及 IMS（Ro）对接

## 环境依赖

Ubuntu 24.04，需安装：

```text
build-essential meson ninja-build pkg-config
libsctp-dev libssl-dev libgcrypt20-dev libmongoc-dev libbson-dev
libyaml-dev libmicrohttpd-dev libcurl4-gnutls-dev libnghttp2-dev
libtins-dev libtalloc-dev
```

## 构建

```bash
./compile.sh                 # 开发构建：build/ -> install/
./compile.sh R50V208p1       # 指定版本
./lic_compile.sh R50V208p1   # 交付构建：build-lic/ -> lic_install/（自动 strip）
```

- 第三方依赖已 vendor 到 `subprojects/`，构建无需联网；
- `ocsd -v` 输出产品名与版本（例如 `xcloud-gnc-ocs R50V208p1`）。

## 运行

- 在 `screen` 会话（会话名 `ocs`）中手动启动；
- 二进制：`<前缀>/bin/ocsd`
- 配置：`<前缀>/etc/xcloud/ocs.yaml`
- 日志：`<前缀>/var/log/xcloud/ocs.log`
- Diameter 监听：3892；HTTP 监控：9090
- 数据库：`mongodb://localhost/xcloud`

## 配置

- `configs/xcloud/ocs.yaml.in`：OCS 配置模板
- `configs/freeDiameter/ocs.conf.in`：Diameter 配置模板
- TLS 证书不随仓库提供：首次启动前用 `misc/make-certs.sh` 生成到
  `<前缀>/etc/xcloud/tls`

## 测试

- OCS 回归脚本：`misc/tools/ocs/`

## 文档

- OCS 文档：`docs/ocs/`
- OCS 运维工具说明：`misc/tools/ocs/README-OCS.md`

## 交付打包

交付件由 `lic_compile.sh` 生成到 `lic_install/`，由独立的打包仓完成 deb 打包。
