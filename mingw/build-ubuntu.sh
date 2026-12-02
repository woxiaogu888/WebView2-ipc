#!/bin/bash
# Ubuntu 一键交叉编译 32 位 WebView2Bridge.dll
# 用法：chmod +x build-ubuntu.sh && ./build-ubuntu.sh

set -e
cd "$(dirname "$0")"

echo "============================================================"
echo " WebView2Bridge - Ubuntu 交叉编译脚本"
echo "============================================================"

# 1. 检查/安装 mingw-w64
if ! command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
    echo "[1/3] 安装 mingw-w64 交叉编译器（需要 sudo 权限）..."
    sudo apt update
    sudo apt install -y mingw-w64 curl unzip make
else
    echo "[1/3] mingw-w64 已安装"
fi

# 2. 下载 SDK
if [ ! -f webview2-sdk/build/native/include/WebView2.h ]; then
    echo "[2/3] 下载 WebView2 SDK..."
    make sdk
else
    echo "[2/3] WebView2 SDK 已就绪"
fi

# 3. 编译
echo "[3/3] 编译 WebView2Bridge.dll..."
make clean
make

echo ""
echo "============================================================"
echo " 编译成功！"
echo " 产物：$(pwd)/WebView2Bridge.dll"
echo " 依赖：$(pwd)/WebView2Loader.dll"
echo ""
echo " 验证 32 位：file WebView2Bridge.dll"
echo " 应显示：PE32 executable (DLL) ... Intel 80386"
echo "============================================================"
