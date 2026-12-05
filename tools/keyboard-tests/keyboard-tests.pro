# 软键盘的离线自检。
#
# 为什么要单独一个工程：这两条用例都是「事件序列」问题，读代码看不出来 ——
#   · 大小写切换只改前两排、第三排写死小写；
#   · 用「确定」收起键盘后输入框仍持焦点，再点它时不再发 FocusIn，
#     于是 KeyboardPress 那条分支里一个 isVisible() 判断就把弹出挡死了。
# 两者都必须在真实控件树上、用真实鼠标事件跑一遍才算验过。
#
# 用法见同目录 run-tests.sh。
QT += core gui widgets testlib
CONFIG += c++11 console
CONFIG -= app_bundle
TEMPLATE = app
DEFINES += HMI_DESKTOP

# 被测代码就在上两层，直接引用源文件而不是链接库：
# 这样改一行键盘代码，测试立刻跟着变，不存在「测的是旧产物」。
P = $$PWD/../..

INCLUDEPATH += $$P/widgets

TARGET = keyboard-tests
SOURCES += main.cpp \
    $$P/widgets/softkeyboard.cpp

HEADERS += \
    $$P/widgets/softkeyboard.h
