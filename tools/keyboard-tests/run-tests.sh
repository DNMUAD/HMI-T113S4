#!/usr/bin/env bash
# 软键盘的离线回归：大小写切换 + 「确定」收起后再点输入框能重新弹出。
#
# 用法：
#   bash tools/keyboard-tests/run-tests.sh           # 用 PATH 里的 qmake
#   QMAKE=/path/to/qmake bash tools/keyboard-tests/run-tests.sh
#
# 不需要板子、不需要 X：QT_QPA_PLATFORM=offscreen，鼠标事件用 QTest 真发。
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

"$QMAKE" "$HERE/keyboard-tests.pro" >/dev/null
make -j"$(nproc)" >/dev/null

# 板端没有 X，用 offscreen 保证同样的跑法在开发机和 CI 上都能过
QT_QPA_PLATFORM=offscreen ./keyboard-tests
