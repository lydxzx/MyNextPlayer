#!/bin/bash
# Linux FFmpeg 与字幕栈统一入口：源码编译到 MNP_DEPS_PREFIX，不再复制发行版库。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
if [ "$(id -u)" -ne 0 ]; then
    exec sudo bash "$ROOT/scripts/build_linux_deps.sh" "$@"
fi
exec bash "$ROOT/scripts/build_linux_deps.sh" "$@"
