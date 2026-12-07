#! /bin/bash
# 隔离构建（测试专用）：build-isolated/ -> install-isolated/
#
# 与 compile.sh 的区别：compile.sh 安装到 install/（生产启动目录，重启即生效）；
# 本脚本只写 install-isolated/，隔离套件从那里取 ocsd，因此任何构建/测试都不会
# 触碰生产启动二进制。用法: ./compile-isolated.sh
set -e
cd "$(dirname "$0")"

BUILD="build-isolated"
PREFIX="$(pwd)/install-isolated"

if [ -d "$BUILD" ]; then
    meson setup --reconfigure "$BUILD" --prefix="$PREFIX" -Dpackage_version=
else
    meson setup "$BUILD" --prefix="$PREFIX" -Dpackage_version=
fi
ninja -C "$BUILD"
# Harness 与合成对端不在默认目标里，必须显式构建，否则测试会用旧链接。
ninja -C "$BUILD" src/ocs/ocs-diameter-peer \
    src/ocs/ocs-charging-harness src/ocs/ocs-recon-harness
( cd "$BUILD" && ninja install )

echo "isolated binary: $PREFIX/bin/ocsd"
sha256sum "$PREFIX/bin/ocsd"
