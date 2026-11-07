#!/bin/bash
# FFmpeg 自动下载和安装脚本
# 用法: ./setup_ffmpeg.sh

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FFMPEG_DIR="${SCRIPT_DIR}/third_party/ffmpeg"

echo "========================================="
echo "FFmpeg 自动安装脚本"
echo "========================================="
echo ""

# 检查是否已存在
if [ -d "${FFMPEG_DIR}/include" ] && [ -d "${FFMPEG_DIR}/lib" ]; then
    echo "✓ FFmpeg 已存在于: ${FFMPEG_DIR}"
    echo "  如需重新安装，请先删除该目录"
    exit 0
fi

# 检测系统类型
if [ -f /etc/os-release ]; then
    . /etc/os-release
    OS=$ID
else
    echo "✗ 无法检测操作系统"
    exit 1
fi

echo "检测到操作系统: ${OS}"
echo ""

case $OS in
    ubuntu|debian|deepin)
        echo "正在安装 FFmpeg 开发库..."
        sudo apt-get update
        sudo apt-get install -y libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev
        
        echo ""
        echo "正在复制 FFmpeg 文件到项目目录..."
        
        # 创建目录
        mkdir -p ${FFMPEG_DIR}/include
        mkdir -p ${FFMPEG_DIR}/lib
        
        # 查找头文件路径
        INCLUDE_PATH="/usr/include/x86_64-linux-gnu"
        if [ ! -d "${INCLUDE_PATH}" ]; then
            INCLUDE_PATH="/usr/include"
        fi
        
        # 复制头文件
        cp -r ${INCLUDE_PATH}/libav* ${FFMPEG_DIR}/include/ 2>/dev/null || true
        cp -r ${INCLUDE_PATH}/libsw* ${FFMPEG_DIR}/include/ 2>/dev/null || true
        
        # 复制库文件
        cp /usr/lib/x86_64-linux-gnu/libavcodec.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/x86_64-linux-gnu/libavformat.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/x86_64-linux-gnu/libavutil.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/x86_64-linux-gnu/libswscale.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/x86_64-linux-gnu/libswresample.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        
        echo "✓ FFmpeg 安装完成"
        ;;
        
    fedora|centos|rhel)
        echo "正在安装 FFmpeg 开发库..."
        sudo dnf install -y ffmpeg-devel
        
        echo ""
        echo "正在复制 FFmpeg 文件到项目目录..."
        
        mkdir -p ${FFMPEG_DIR}/include
        mkdir -p ${FFMPEG_DIR}/lib
        
        cp -r /usr/include/ffmpeg/* ${FFMPEG_DIR}/include/ 2>/dev/null || true
        cp /usr/lib64/libavcodec.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib64/libavformat.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib64/libavutil.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib64/libswscale.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib64/libswresample.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        
        echo "✓ FFmpeg 安装完成"
        ;;
        
    arch|manjaro)
        echo "正在安装 FFmpeg 开发库..."
        sudo pacman -S --noconfirm ffmpeg
        
        echo ""
        echo "正在复制 FFmpeg 文件到项目目录..."
        
        mkdir -p ${FFMPEG_DIR}/include
        mkdir -p ${FFMPEG_DIR}/lib
        
        cp -r /usr/include/ffmpeg/* ${FFMPEG_DIR}/include/ 2>/dev/null || true
        cp /usr/lib/libavcodec.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/libavformat.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/libavutil.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/libswscale.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        cp /usr/lib/libswresample.so* ${FFMPEG_DIR}/lib/ 2>/dev/null || true
        
        echo "✓ FFmpeg 安装完成"
        ;;
        
    *)
        echo "✗ 不支持的操作系统: ${OS}"
        echo ""
        echo "请手动安装 FFmpeg："
        echo "  1. 从 https://ffmpeg.org/download.html 下载"
        echo "  2. 解压后将 include 和 lib 目录复制到:"
        echo "     ${FFMPEG_DIR}"
        exit 1
        ;;
esac

echo ""
echo "========================================="
echo "安装完成！"
echo "========================================="
echo ""
echo "FFmpeg 已安装到: ${FFMPEG_DIR}"
echo ""
echo "现在可以构建项目："
echo "  cd build && cmake .. && make"
echo ""
