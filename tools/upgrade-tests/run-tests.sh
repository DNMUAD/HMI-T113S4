#!/usr/bin/env bash
# U 盘升级模块的离线自检：挂载点识别 + 热插拔状态机。
#
# 用法：
#   bash tools/upgrade-tests/run-tests.sh              # 用 PATH 里的 qmake
#   QMAKE=/path/to/qmake bash tools/upgrade-tests/run-tests.sh
#
# 不需要板子、不需要真 U 盘；被测代码直接引用源码编译，改一行服务代码立刻生效。
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
QMAKE="${QMAKE:-qmake}"
BUILD="${BUILD_DIR:-$HERE/.build}"

command -v "$QMAKE" >/dev/null 2>&1 || {
    echo "找不到 qmake（可用 QMAKE=/path/to/qmake 指定）" >&2
    exit 1
}

mkdir -p "$BUILD"
cd "$BUILD"

"$QMAKE" "$HERE/upgrade-tests.pro" >/dev/null
make -j"$(nproc)" >/dev/null

# 板端没有 X，用 offscreen 保证同样的跑法在开发机和 CI 上都能过
QT_QPA_PLATFORM=offscreen ./upgrade-tests
