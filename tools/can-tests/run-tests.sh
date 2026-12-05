#!/usr/bin/env bash
# CAN 模块的 vcan 端到端回归，两组：
#
#   1) vcan-e2e.cpp       —— CanService/CanWorker 层：打开能收帧、过滤器语义。
#   2) filter-ui-e2e.cpp  —— 页面层：改过滤器 → 软键盘点「确定」→ 规则真的下发。
#   3) iface-select-ui-e2e.cpp —— 页面层：选 awlink1 点应用配置，只碰 awlink1。
#   4) config-then-send-ui-e2e.cpp —— 页面层：「接口就绪」不等于「套接字已打开」，
#      发送按钮不能被前者点亮（否则点下去撞「CAN 未打开」）。
#
# 为什么分成两组：worker 的过滤逻辑可以在没有界面的情况下测通，但「规则有没有
# 从界面送下去」是另一条链路，坏了两者症状完全一样（都是「过滤器不生效」）。
# 本轮实测就踩在第二条上：applyFilter() 只接了 returnPressed，而板端唯一的
# 输入设备是软键盘、它的「确定」发的是 editingFinished —— 过滤逻辑一条没错，
# 实机上却从来没执行过。
#
# 历史坑（第一组覆盖）：用 setsockopt(CAN_RAW_FILTER, nullptr, 0) 表示「全收」，
# 内核那边净效果是**清空接收规则**，于是打开了接口却一帧都收不到，
# 而 setsockopt 返回 0、不打任何日志。这种错误静态检查抓不到，
# 必须在真的 CAN 接口上跑一遍收发。
#
# 依赖：vcan 内核模块。普通用户可用 user namespace 自建 netns，
# 所以不需要 root（unshare -Ur -n）。若系统禁用了 user namespace，
# 需要 root 手工 `modprobe vcan && ip link add dev vcan0 type vcan && ip link set vcan0 up`。
set -uo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD="${BUILD:-$REPO/../build-HMI-T113S4-Desktop-Debug}"
QTBIN="${QTBIN:-/home/ubuntu/Qt/5.15.2}"

if [[ ! -f "$BUILD/Makefile" ]]; then
    echo "找不到构建目录 $BUILD，请先在 Qt Creator / qmake 里编一次桌面 Kit" >&2
    exit 1
fi

INC=(-I"$REPO" -I"$REPO/services" -I"$REPO/core" -I"$REPO/widgets"
     -I"$REPO/pages" -I"$REPO/models"
     -I"$QTBIN/include" -I"$QTBIN/include/QtCore" -I"$QTBIN/include/QtGui"
     -I"$QTBIN/include/QtWidgets")
LIBS=(-L"$QTBIN/lib" -lQt5Widgets -lQt5Gui -lQt5Core)

# 服务层测试：只要 core/services 的目标文件
OBJS_SVC="appsettings.o devicestatus.o statetable.o statusbus.o navigationbus.o \
deviceservice.o serviceregistry.o commandspec.o commandrunner.o processcommandrunner.o \
loggingcommandrunner.o simulatedcommandrunner.o command.o commandinvoker.o \
canservice.o canworker.o moc_canservice.o moc_canworker.o moc_appsettings.o \
moc_statusbus.o moc_navigationbus.o moc_deviceservice.o moc_serviceregistry.o \
moc_commandrunner.o moc_processcommandrunner.o moc_loggingcommandrunner.o \
moc_simulatedcommandrunner.o moc_command.o moc_commandinvoker.o \
logpanel.o moc_logpanel.o processrunner.o moc_processrunner.o"

# 页面层测试：再加页面基类与 CanPage 自身
OBJS_UI="$OBJS_SVC canpage.o basepage.o cardbutton.o pagefactory.o navicons.o \
moc_canpage.o moc_basepage.o moc_cardbutton.o"

# 单测在 vcan 上跑：自建 netns，两次调用共用一个 can0 名字不影响，各自建各自销毁。
run_one() {
    local name="$1" src="$2" objs="$3"
    local out="/tmp/can-$name"
    echo "== $name =="
    echo "编译 $out ..."
    ( cd "$BUILD" && g++ -fPIC -std=gnu++11 -o "$out" "$src" $objs \
        "${INC[@]}" -I. "${LIBS[@]}" ) || { echo "编译失败"; return 1; }

    unshare -Ur -n bash -c "
        ip link add dev vcan0 type vcan 2>/dev/null
        ip link set vcan0 up
        LD_LIBRARY_PATH=$QTBIN/lib QT_QPA_PLATFORM=offscreen $out
    " 2>&1 | grep -v '^\['
    local rc=${PIPESTATUS[0]}
    if [[ $rc -eq 0 ]]; then echo "-- $name 通过"; else echo "-- $name 失败（退出码 $rc）"; fi
    return $rc
}

fails=0
run_one "vcan-e2e"      "$REPO/tools/can-tests/vcan-e2e.cpp"      "$OBJS_SVC" || ((fails++))
run_one "filter-ui-e2e" "$REPO/tools/can-tests/filter-ui-e2e.cpp" "$OBJS_UI"  || ((fails++))
run_one "iface-select-ui-e2e" "$REPO/tools/can-tests/iface-select-ui-e2e.cpp" "$OBJS_UI" || ((fails++))
run_one "config-then-send-ui-e2e" "$REPO/tools/can-tests/config-then-send-ui-e2e.cpp" "$OBJS_UI" || ((fails++))

echo "===="
if [[ $fails -eq 0 ]]; then
    echo "全部通过"
else
    echo "失败 $fails 组"
fi
exit $fails
