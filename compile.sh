#! /bin/bash
# 开发构建（lic=false）：build/ -> install/
# 用法: ./compile.sh [版本号]   例: ./compile.sh R50V208p1
# 不传版本号：-v 取最近 git tag（如 R50V208，不含 hash/dirty 标记）
set -e
cd "$(dirname "$0")"

if [ -n "$1" ]; then
    VERSION_ARG="-Dpackage_version=$1"
else
    # 显式置空，避免沿用上一次配置里注入的交付版本
    VERSION_ARG="-Dpackage_version="
fi

if [ -d build ]; then
    meson setup --reconfigure build --prefix=`pwd`/install $VERSION_ARG
else
    meson setup build --prefix=`pwd`/install $VERSION_ARG
fi
ninja -C build

cd build
ninja install
