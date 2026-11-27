#! /bin/bash
# 带 license 构建：build-lic（-Dlic=true），安装到 lic_install/
# 对应 compile.sh（build，lic=false → install/）的带 lic 版本
# 用法: ./lic_compile.sh [版本号]   例: ./lic_compile.sh R50V208p1
# 不传版本号：-v 取最近 git tag（如 R50V208，不含 hash/dirty 标记）
set -e
cd "$(dirname "$0")"

if [ -n "$1" ]; then
    VERSION_ARG="-Dpackage_version=$1"
else
    # 显式置空，避免沿用上一次配置里注入的交付版本
    VERSION_ARG="-Dpackage_version="
fi

if [ -d build-lic ]; then
    meson setup --reconfigure build-lic -Dlic=true --prefix=`pwd`/lic_install $VERSION_ARG
else
    meson setup build-lic -Dlic=true --prefix=`pwd`/lic_install $VERSION_ARG
fi
ninja -C build-lic
ninja -C build-lic install

# 交付件 strip：去掉调试信息（保留动态符号，readelf -d 判定 lic 依赖不受影响）
strip --strip-debug lic_install/bin/* lic_install/lib/*.so* 2>/dev/null || true
