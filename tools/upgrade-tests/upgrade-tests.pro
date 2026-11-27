# U 盘升级模块的离线自检。
#
# 为什么要单独一个工程：这两个用例验证的是「挂载点识别」和「热插拔状态机」，
# 它们最容易出错、又最难在开发机上用真 U 盘复现。把被测逻辑喂成纯文本
# （/proc/mounts 内容）或临时目录，就能在桌面上跑，不必上板。
#
# 用法见同目录 run-tests.sh。
QT += core widgets multimedia network serialport
CONFIG += c++11 console
CONFIG -= app_bundle
TEMPLATE = app
DEFINES += HMI_DESKTOP

# 被测代码就在上两层，直接引用源文件而不是链接库：
# 这样改一行服务代码，测试立刻跟着变，不存在「测的是旧产物」。
P = $$PWD/../..

INCLUDEPATH += $$P/core $$P/services $$P/widgets $$P/pages $$P/models

TARGET = upgrade-tests
SOURCES += main.cpp \
    $$P/services/upgradeservice.cpp \
    $$P/services/upgradeworker.cpp \
    $$P/core/appsettings.cpp \
    $$P/core/deviceservice.cpp \
    $$P/core/devicestatus.cpp \
    $$P/core/serviceregistry.cpp \
    $$P/core/statusbus.cpp \
    $$P/core/statetable.cpp \
    $$P/widgets/logpanel.cpp

HEADERS += \
    $$P/services/upgradeservice.h \
    $$P/services/upgradeworker.h \
    $$P/core/appsettings.h \
    $$P/core/deviceservice.h \
    $$P/core/devicestatus.h \
    $$P/core/serviceregistry.h \
    $$P/core/statusbus.h \
    $$P/widgets/logpanel.h
