#include "appsettings.h"
#include "canpage.h"
#include "cardbutton.h"
#include "canservice.h"
#include "statusbus.h"
#include "commandinvoker.h"
#include "gpadcservice.h"
#include "logpanel.h"
#include "loggingcommandrunner.h"
#include "mainwindow.h"
#include "navigationbus.h"
#include "processrunner.h"
#include "simulatedcommandrunner.h"
#include "upgradeservice.h"
#include "webshareservice.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFont>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLocale>
#include <QPalette>
#include <QTranslator>
#include <QThread>
#include <QTimer>

#include <cstdio>
#include <functional>

namespace {

const char *kInstanceServer = "HMI-T113S4.single";

// 已有实例时通过本地 socket 唤醒它，本进程直接退出。
bool tryActivateExistingInstance()
{
    QLocalSocket sock;
    sock.connectToServer(QString::fromLatin1(kInstanceServer));
    if (!sock.waitForConnected(200))
        return false;
    sock.write("activate");
    sock.flush();
    sock.waitForBytesWritten(200);
    sock.disconnectFromServer();
    return true;
}

void installTranslators(QApplication &app)
{
    const QString base = QStringLiteral("HMI-T113S4_");
    const QStringList dirs = QStringList()
        << QStringLiteral(":/i18n")
        << QStringLiteral("/usr/share/hmi/i18n")
        << QCoreApplication::applicationDirPath() + QStringLiteral("/i18n");

    QStringList locales = QLocale::system().uiLanguages();
    locales << QLocale::system().name() << QStringLiteral("zh_CN");
    locales.removeDuplicates();

    for (const QString &dir : dirs) {
        for (const QString &loc : locales) {
            QTranslator *t = new QTranslator(&app);
            if (t->load(base + QLocale(loc).name(), dir) || t->load(base + loc, dir)) {
                app.installTranslator(t);
                return;
            }
            delete t;
        }
    }
    // 中文由 rootfs 的 wqy-zenhei + fontconfig 提供；无 .qm 时源码内 tr() 中文照常可用。
}

void applyStyleSheet(QApplication &app)
{
    // 输入框占位符（"SSID" / "密码 ≥8 位"）走调色板而不是 QSS：
    // Qt5 的 QSS 没有 placeholder 颜色属性，只能在调色板里给。
    // 不设的话默认值在浅色底上偏灰，17px 字号下几乎读不出「这是提示不是输入」。
    QPalette pal = app.palette();
    pal.setColor(QPalette::PlaceholderText, QColor(QStringLiteral("#96A2B2")));
    app.setPalette(pal);

    QFile f(QStringLiteral(":/qss/style.qss"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning("style.qss not found in resources");
        return;
    }
    app.setStyleSheet(QString::fromUtf8(f.readAll()));
}

// 等升级服务进入某个状态，或超时。返回是否在超时前命中。
bool waitUpgradeState(UpgradeService *svc,
                      const std::function<bool (UpgradeService::State)> &pred,
                      int timeoutMs)
{
    if (pred(svc->state()))
        return true;

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool hit = false;
    QObject::connect(svc, &UpgradeService::stateChanged, &loop,
                     [&](UpgradeService::State s) {
        if (pred(s)) {
            hit = true;
            loop.quit();
        }
    });
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    return hit;
}

// --upgrade-selftest：无人值守跑 扫描 → 校验 → 安装 → 回滚，用于验收与现场排查。
// 安装后立刻回滚，不改变设备最终状态；退出码 0 表示全链路通过。
int runUpgradeSelfTest()
{
    UpgradeService *svc = UpgradeService::instance();

    // 先打印「探测到什么介质」再打印「有没有包」：
    // 现场最常见的失败是「盘插着但没放包」，两者混在一起会误判成挂载点错误。
    qInfo("[selftest] media   %s", qPrintable(UpgradeService::mediaRoots().join(QStringLiteral(", "))));
    // 落点也打出来：写错位置时升级会「成功但重启后没变」，光看状态看不出来。
    qInfo("[selftest] bin     %s", qPrintable(UpgradeService::binInstallPath()));
    svc->scan();
    qInfo("[selftest] scan    state=%d media=%s pkg=%d",
          int(svc->state()), qPrintable(svc->mediaPath()), int(svc->hasPackage()));
    if (!svc->hasPackage()) {
        qInfo("[selftest] 没有可用升级包：%s", qPrintable(svc->message()));
        return 3;
    }

    svc->verify();
    waitUpgradeState(svc, [](UpgradeService::State s) {
        return s == UpgradeService::Verified || s == UpgradeService::VerifyFailed;
    }, 20000);
    const bool verified = (svc->state() == UpgradeService::Verified);
    qInfo("[selftest] verify  %s  %s", verified ? "OK  " : "FAIL", qPrintable(svc->message()));
    if (!verified)
        return 4;

    svc->install();
    waitUpgradeState(svc, [](UpgradeService::State s) {
        return s == UpgradeService::Installed || s == UpgradeService::InstallFailed;
    }, 30000);
    const bool installed = (svc->state() == UpgradeService::Installed);
    qInfo("[selftest] install %s  %s", installed ? "OK  " : "FAIL", qPrintable(svc->message()));
    if (!installed)
        return 5;

    svc->rollback();
    // 回滚是异步逐文件的（文件 IO 在 worker 线程），必须等它真的结束再读
    // message()：以前这里是同步循环，调用返回即完成；现在若立刻读，
    // 拿到的是 RollingBack 的「正在回滚…」，自检会误报成没做完。
    waitUpgradeState(svc, [](UpgradeService::State s) {
        return s == UpgradeService::RolledBack;
    }, 30000);
    qInfo("[selftest] rollback %s", qPrintable(svc->message()));
    return 0;
}

// --gpadc-selftest：无人值守跑通「按键 → 动作 → 切页」整条链路。
//
// 为什么要它：GPADC 的真机验证需要板子连着按键，桌面 Kit 没有 /dev/input/eventN，
// 每次改派发逻辑都只能上板点按钮。这里用 simulateKey() 注入与硬件完全相同的事件，
// 走同一段 handleCode()/dispatch() 代码，因此可以在 PC 上验证：
//   · 动作表里确实有切页动作；
//   · 绑定写入/读回正确；
//   · 按键按下确实派发到了对应动作，动作确实发出了切页请求。
// 退出码 0 = 全部通过。
int runGpadcSelfTest(MainWindow *window)
{
    GpadcService *svc = GpadcService::instance();
    NavigationBus *nav = NavigationBus::instance();

    int failures = 0;
    const auto expect = [&failures](bool ok, const char *what) {
        qInfo("[gpadc] %s  %s", ok ? "OK  " : "FAIL", what);
        if (!ok)
            ++failures;
    };

    // 自检会改写绑定并落盘。先把原值存下来，结束时无条件恢复——
    // 自检是「取证」工具，不该改变设备状态（与 --upgrade-selftest 装完即回滚同一原则）。
    const QList<GpadcService::KeyInfo> keys = GpadcService::keys();
    QHash<int, QString> original;
    for (const GpadcService::KeyInfo &k : keys)
        original.insert(k.code, svc->binding(k.code));

    // 1) 动作表：内置两项 + 切页示例五项
    const QList<GpadcService::Action> actions = svc->actions();
    QStringList ids;
    for (const GpadcService::Action &a : actions)
        ids << a.id;
    qInfo("[gpadc] 动作表：%s", qPrintable(ids.join(QStringLiteral(", "))));
    expect(ids.contains(QStringLiteral("none")), "内置动作 none 存在");
    expect(ids.contains(QStringLiteral("echo")), "内置动作 echo 存在");
    expect(ids.contains(QStringLiteral("gpadc.nav-prev")), "示例动作 nav-prev 存在");
    expect(ids.contains(QStringLiteral("gpadc.nav-next")), "示例动作 nav-next 存在");
    expect(ids.contains(QStringLiteral("gpadc.nav-home")), "示例动作 nav-home 存在");
    expect(ids.contains(QStringLiteral("gpadc.goto-wifi")), "示例动作 goto-wifi 存在");
    expect(ids.contains(QStringLiteral("gpadc.goto-bt")), "示例动作 goto-bt 存在");

    // 2) 绑定写读：改成 nav-next 再读回
    svc->setBinding(GpadcService::KeyK2, QStringLiteral("gpadc.nav-next"));
    expect(svc->binding(GpadcService::KeyK2) == QStringLiteral("gpadc.nav-next"),
           "K2 绑定写读一致");

    // 3) 派发：按一下 K2，应当发出「下一页」，当前页随之变化
    const QString before = nav->currentPageId();
    svc->simulateKey(GpadcService::KeyK2, 1);
    svc->simulateKey(GpadcService::KeyK2, 0);
    const QString after = nav->currentPageId();
    qInfo("[gpadc] 按 K2：页 %s → %s", qPrintable(before), qPrintable(after));
    expect(before != after, "K2 按一下确实切到了另一页");
    expect(svc->pressCount(GpadcService::KeyK2) >= 1, "K2 按下计数已累加");

    // 4) 绝对跳转：goto-wifi 应落到 wifi 页（按 id 而不是下标）
    svc->setBinding(GpadcService::KeyK3, QStringLiteral("gpadc.goto-wifi"));
    svc->simulateKey(GpadcService::KeyK3, 1);
    expect(nav->currentPageId() == QStringLiteral("wifi"),
           "K3 绑 goto-wifi 后按下落到 wifi 页");
    svc->setBinding(GpadcService::KeyK3, QStringLiteral("gpadc.nav-home"));
    svc->simulateKey(GpadcService::KeyK3, 1);
    expect(nav->currentPageId() == QStringLiteral("home"), "K3 绑 nav-home 后按下回到总览");

    // 5) 无动作：绑 none 时不应切页
    svc->setBinding(GpadcService::KeyK1, QStringLiteral("none"));
    const QString beforeNone = nav->currentPageId();
    svc->simulateKey(GpadcService::KeyK1, 1);
    expect(nav->currentPageId() == beforeNone, "绑 none 时按下不切页");

    // 6) 恢复原有绑定（不覆盖用户的配置）
    for (const GpadcService::KeyInfo &k : keys) {
        const QString saved = original.value(k.code);
        if (!saved.isEmpty())
            svc->setBinding(k.code, saved);
    }
    qInfo("[gpadc] 绑定已恢复：%s", qPrintable(svc->bindingSummary()));

    Q_UNUSED(window)
    qInfo("[gpadc] 自检结束，失败 %d 项", failures);
    return failures == 0 ? 0 : 6;
}

// --can-selftest：离线验证 CAN 的三段纯函数。
//
// 为什么值得单独一个自检：CAN 的真机验证要么有第二路 CAN 对端（不是随时都有），
// 要么得靠回环模式（驱动侧 SELF_RCV_REQ，只有板子上才成立）。
// 但这三件事完全可以在 PC 上回归，而且正是最容易悄悄写错、错了又不报错的地方：
//   1) 帧 ID / 数据文本 → CanFrame —— 标准帧与扩展帧的位宽上限、
//      四种分隔符写法、DLC 上限、非法输入的拒绝理由；
//   2) `ip -d link show` 输出 → CanInterface —— 位速率那行只在配过之后才出现，
//      flags 里的 LOWER_UP 不能当成 UP，berr-counter 与 state 都要抓到；
//   3) CanFrame → cansend 文本 —— 页面上「这一帧发的是什么」要和命令行工具
//      对得上，否则现场用 candump 对照时会怀疑发错了。
// 下面前两段用的是板端真实输出片段（T113-S4 + sunxi-awlink，见 docs/CAN.md
// 的上板验证一节），不是编造的样例。
// 退出码 0 = 全部通过。
int runCanSelfTest()
{
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *what) {
        qInfo("[can] %s  %s", ok ? "OK  " : "FAIL", what);
        if (!ok)
            ++failures;
    };

    // ---- 1) 帧 ID 解析 ----
    quint32 id = 0;
    QString error;
    expect(CanService::parseFrameId(QStringLiteral("123"), false, &id, &error) && id == 0x123,
           "标准帧 ID 123 → 0x123");
    expect(CanService::parseFrameId(QStringLiteral("7FF"), false, &id, &error) && id == 0x7FF,
           "标准帧 ID 上限 7FF 可用");
    expect(CanService::parseFrameId(QStringLiteral("0x123"), false, &id, &error) && id == 0x123,
           "带 0x 前缀的 ID 也能解析");
    expect(!CanService::parseFrameId(QStringLiteral("800"), false, &id, &error),
           "标准帧 ID 800 超限被拒绝");
    expect(error.contains(QStringLiteral("扩展帧")),
           "超限拒绝时给出「改用扩展帧」的理由");
    expect(CanService::parseFrameId(QStringLiteral("800"), true, &id, &error) && id == 0x800,
           "同一 ID 按扩展帧发送时成立");
    expect(CanService::parseFrameId(QStringLiteral("1FFFFFFF"), true, &id, &error)
               && id == 0x1FFFFFFFU,
           "扩展帧 ID 上限 1FFFFFFF 可用");
    expect(!CanService::parseFrameId(QStringLiteral("20000000"), true, &id, &error),
           "扩展帧 ID 超限被拒绝");
    expect(!CanService::parseFrameId(QStringLiteral("XYZ"), false, &id, &error),
           "非十六进制 ID 被拒绝");
    expect(!CanService::parseFrameId(QString(), false, &id, &error), "空 ID 被拒绝");

    // ---- 2) 数据解析（四种分隔符 + 边界）----
    QByteArray data;
    expect(CanService::parseFrameData(QStringLiteral("1122334455667788"), &data, &error)
               && data.size() == 8,
           "连续 16 位十六进制 → 8 字节");
    expect(CanService::parseFrameData(QStringLiteral("11.22.33"), &data, &error)
               && data == QByteArray::fromHex("112233"),
           "can-utils 的点分隔写法");
    expect(CanService::parseFrameData(QStringLiteral("11 22 33"), &data, &error)
               && data == QByteArray::fromHex("112233"),
           "candump 的空格分隔写法");
    expect(CanService::parseFrameData(QStringLiteral("11,22,33"), &data, &error)
               && data == QByteArray::fromHex("112233"),
           "逗号分隔写法");
    expect(CanService::parseFrameData(QString(), &data, &error) && data.isEmpty(),
           "空数据是合法的 0 字节帧");
    expect(!CanService::parseFrameData(QStringLiteral("112233445566778899"), &data, &error),
           "超过 8 字节被拒绝");
    expect(!CanService::parseFrameData(QStringLiteral("112"), &data, &error),
           "奇数个十六进制位被拒绝");
    expect(!CanService::parseFrameData(QStringLiteral("11GG"), &data, &error),
           "非十六进制字符被拒绝");

    // ---- 3) `ip -d link show` 解析 ----
    // 板端实测形态：位速率配过（bitrate 那两行出现）+ ctrlmode + berr-counter。
    // 缩进是 iproute2 iplink_can.c 的 "\n\t  bitrate %d sample-point %.3f"。
    const QString configured =
        QStringLiteral(
            "1: lo: <LOOPBACK,UP,LOWER_UP> mtu 65536 qdisc noqueue state UNKNOWN mode DEFAULT\n"
            "    link/loopback 00:00:00:00:00:00 brd 00:00:00:00:00:00\n"
            "3: awlink0: <NOARP,UP,LOWER_UP> mtu 16 qdisc pfifo_fast state UNKNOWN mode DEFAULT\n"
            "    link/can 00:00:00:00:00:00 brd 00:00:00:00:00:00\n"
            "    can <BERR-REPORTING> state ERROR-ACTIVE (berr-counter tx 0 rx 0)\n"
            "    \t  bitrate 500000 sample-point 0.875\n"
            "    \t  tq 83 prop-seg 6 phase-seg1 7 phase-seg2 3 sjw 1\n"
            "    \t  sunxi-awlink: tseg1 1..16 tseg2 2..8 sjw 1..4 brp 2..1024 brp-inc 1\n"
            "4: awlink1: <NOARP,UP,LOWER_UP> mtu 16 qdisc pfifo_fast state UNKNOWN mode DEFAULT\n"
            "    link/can 00:00:00:00:00:00 brd 00:00:00:00:00:00\n"
            "    can <LOOPBACK,BERR-REPORTING> state ERROR-WARNING (berr-counter tx 3 rx 9)\n"
            "    \t  bitrate 250000 sample-point 0.875\n");

    const CanInterface a0 = CanService::parseLinkDetail(QStringLiteral("awlink0"), configured);
    qInfo("[can] awlink0 → %s", qPrintable(a0.summary()));
    expect(a0.isValid(), "awlink0 能被切段切出来");
    expect(a0.up, "awlink0 的 UP 位为真");
    expect(a0.bitrate == 500000, "awlink0 位速率 500000");
    expect(!a0.loopback, "awlink0 不是回环（ctrlmode 里没有 LOOPBACK）");
    expect(a0.state == QStringLiteral("ERROR-ACTIVE"), "awlink0 状态 ERROR-ACTIVE");

    const CanInterface a1 = CanService::parseLinkDetail(QStringLiteral("awlink1"), configured);
    qInfo("[can] awlink1 → %s", qPrintable(a1.summary()));
    expect(a1.bitrate == 250000, "awlink1 位速率与 awlink0 互不串台（250000）");
    expect(a1.loopback, "awlink1 的 LOOPBACK 被识别");
    expect(a1.state == QStringLiteral("ERROR-WARNING"), "awlink1 状态 ERROR-WARNING");
    expect(a1.txErrorCounter == 3 && a1.rxErrorCounter == 9,
           "awlink1 的 berr-counter tx3 rx9 被解析");

    // 还没配位速率：整段没有 bitrate 行（内核 can_fill_info 只在 bitrate 非 0 时才填），
    // 同时接口是 DOWN —— 这正是板子刚开机、什么都没设时的真实形态。
    // 两个坑都在这里：bitrate 必须显示成「未设」而不是 0；
    // DOWN 的接口不能被 LOWER_UP 骗成 UP（实际上没 LOWER_UP，但要确认按逗号切分）。
    const QString unconfigured =
        QStringLiteral(
            "3: awlink0: <NOARP> mtu 16 qdisc noop state DOWN mode DEFAULT group default qlen 10\n"
            "    link/can 00:00:00:00:00:00 brd 00:00:00:00:00:00\n"
            "    can <BERR-REPORTING> state STOPPED (berr-counter tx 0 rx 0)\n");
    const CanInterface fresh = CanService::parseLinkDetail(QStringLiteral("awlink0"), unconfigured);
    expect(fresh.isValid() && !fresh.up, "未配置的 awlink0 是 DOWN");
    expect(fresh.bitrate == 0, "未配置时位速率解析为 0（页面据此说「未设位速率」）");
    expect(!fresh.loopback, "未配置时不带回环");

    // 名字不在输出里（驱动没加载）：只留名字、其余默认，不能假装读到了什么
    const CanInterface absent = CanService::parseLinkDetail(QStringLiteral("can9"), configured);
    expect(!absent.up && absent.bitrate == 0, "不存在的接口不产生假的读数");

    // ---- 4) CanFrame 文本化（要与 cansend / candump 对得上）----
    const CanFrame std8(0x123, false, QByteArray::fromHex("1122334455667788"));
    expect(std8.idText() == QStringLiteral("123"), "标准帧 ID 显示 3 位十六进制");
    expect(std8.dataText() == QStringLiteral("11 22 33 44 55 66 77 88"),
           "数据按空格分组显示");
    expect(std8.toCanSendText() == QStringLiteral("123#1122334455667788"),
           "cansend 文本与 can-utils 一致（标准帧）");

    const CanFrame ext(0x18FEF100, true, QByteArray::fromHex("22"));
    expect(ext.idText() == QStringLiteral("18FEF100"), "扩展帧 ID 显示 8 位十六进制");
    expect(ext.toCanSendText() == QStringLiteral("18FEF100#22"), "cansend 文本（扩展帧）");

    const CanFrame rtr(0x321, false, QByteArray(), true);
    expect(rtr.toCanSendText() == QStringLiteral("321#R"), "远程帧用 #R 表示");
    expect(rtr.dataText().isEmpty(), "远程帧没有数据段");
    expect(rtr.isValid(), "远程帧本身合法");

    expect(!CanFrame(0x800, false, QByteArray()).isValid(), "标准帧 ID 超限的帧非法");
    expect(!CanFrame(0x1, false, QByteArray(9, '\0')).isValid(), "9 字节的帧非法");
    expect(CanFrame(0x1, false, QByteArray(8, '\0')).isValid(), "8 字节的帧合法");

    // ---- 5) 位速率候选表 ----
    const QStringList rates = CanService::bitRates();
    expect(rates.contains(QStringLiteral("500000")),
           "位速率候选含文章验证过的 500000");

    // ---- 6) 过滤器规则解析 ----
    // 过滤器是 CAN 的重点概念，判据是 (收到ID & mask) == (规则ID & mask)。
    // 这里把三种写法与边界都钉住：写错了不会报错，只会「收不到帧」，
    // 现场极难定位，所以必须离线回归。
    CanFilterRule rule;
    expect(CanFilterRule::parse(QString(), false, &rule, &error) && rule.isMatchAll(),
           "空过滤器 = 全收（mask 0）");
    expect(rule.text() == QStringLiteral("全收"), "全收的显示文案");

    expect(CanFilterRule::parse(QStringLiteral("123"), false, &rule, &error)
               && rule.id == 0x123 && rule.mask == 0x7FF,
           "只写 ID → 自动取满 mask（精确匹配这一帧）");
    expect(rule.text() == QStringLiteral("123/7FF"), "精确规则的显示 123/7FF");

    // 通配写法：'1xx' 等价 id=0x100 mask=0x700（低 8 位不在乎）
    expect(CanFilterRule::parse(QStringLiteral("1xx"), false, &rule, &error)
               && rule.id == 0x100 && rule.mask == 0x700,
           "'1xx' 通配 → 0x100/0x700");
    expect(CanFilterRule::parse(QStringLiteral("1XX"), false, &rule, &error)
               && rule.mask == 0x700,
           "通配 x 大小写都认");

    // 显式 mask
    expect(CanFilterRule::parse(QStringLiteral("123/700"), false, &rule, &error)
               && rule.id == (0x123 & 0x700) && rule.mask == 0x700,
           "显式 mask 以它为准，且 ID 与 mask 对齐（去掉被掩掉的位）");

    // 位宽边界
    expect(!CanFilterRule::parse(QStringLiteral("800"), false, &rule, &error),
           "标准帧过滤器 ID 超 7FF 被拒绝");
    expect(error.contains(QStringLiteral("扩展帧")), "超限时提示改用扩展帧");
    expect(CanFilterRule::parse(QStringLiteral("800"), true, &rule, &error)
               && rule.id == 0x800 && rule.mask == 0x1FFFFFFF,
           "扩展帧同 ID 成立，mask 自动取 29 位满宽");
    expect(!CanFilterRule::parse(QStringLiteral("20000000"), true, &rule, &error),
           "扩展帧过滤器 ID 超 1FFFFFFF 被拒绝");
    expect(!CanFilterRule::parse(QStringLiteral("1GG"), false, &rule, &error),
           "过滤器含非法十六进制字符被拒绝");

    // 命中判定的一致性：用规则自身的 mask 反算，确认「通配位真的不影响命中」
    CanFilterRule wide;
    CanFilterRule::parse(QStringLiteral("1xx"), false, &wide, &error);
    const quint32 hitId = 0x1AB;
    const quint32 missId = 0x2AB;
    expect((hitId & wide.mask) == (wide.id & wide.mask), "0x1AB 命中 1xx 规则");
    expect((missId & wide.mask) != (wide.id & wide.mask), "0x2AB 不命中 1xx 规则");

    // ---- 6.5) 过滤器编码：全收必须是一条 {0,0}，不是「什么都不传」----
    //
    // 这一条是上了板才暴露的真实 bug，值得单独钉住：
    // 上一版 applyFilters() 用 setsockopt(CAN_RAW_FILTER, nullptr, 0) 表示「全收」，
    // 而内核 net/can/raw.c 的 CAN_RAW_FILTER 分支里，optlen=0 得到 count=0，
    // 结果是「不注册任何新规则，却把原有规则全注销」——
    // 于是 socket 上一条件都不剩，raw_rcv() 再也不被调用，一帧都收不到。
    // 而 setsockopt 返回 0、内核不打任何日志，表现就是「打开了接口但接收区永远空的」。
    //
    // 正确写法：下发一条 mask=0 的规则，can_rcv_list_find() 会把它放进
    // RX_ALL 队列（`if (!(*mask)) return &dev_rcv_lists->rx[RX_ALL];`），
    // 接收时不做任何 ID 判断。
    {
        // 空规则列表 → 一条 {0,0}
        const QList<CanFilterWire> all = CanFilterRule::encode(QList<CanFilterRule>());
        expect(all.size() == 1, "空过滤器编码为 1 条规则（不是 0 条）");
        expect(all.size() == 1 && all.first().canId == 0 && all.first().canMask == 0,
               "全收编码为 {id=0, mask=0}（RX_ALL）");

        // 显式一条「全收」也走同一路径
        CanFilterRule matchAll(0, 0, false);
        expect(matchAll.toWire().canMask == 0, "isMatchAll 的规则 toWire 后 mask=0");

        // 精确规则：帧格式位必须进 mask
        CanFilterRule exact;
        CanFilterRule::parse(QStringLiteral("123"), false, &exact, &error);
        const CanFilterWire w = exact.toWire();
        expect(w.canMask == (0x7FFu | 0x80000000u),
               "标准帧精确规则的 mask 含 CAN_EFF_FLAG（否则无法区分帧格式）");
        expect((w.canId & 0x80000000u) == 0, "标准帧规则的 can_id 不置 CAN_EFF_FLAG");

        // 扩展帧：id 与 mask 都要带 CAN_EFF_FLAG
        CanFilterRule extRule;
        CanFilterRule::parse(QStringLiteral("18FEF100"), true, &extRule, &error);
        const CanFilterWire ew = extRule.toWire();
        expect((ew.canId & 0x80000000u) != 0, "扩展帧规则的 can_id 置 CAN_EFF_FLAG");
        expect((ew.canMask & 0x80000000u) != 0, "扩展帧规则的 can_mask 置 CAN_EFF_FLAG");

        // 一条全收混在精确规则里 → 整组退化为全收
        QList<CanFilterRule> mixed;
        mixed << exact << CanFilterRule(0, 0, false);
        const QList<CanFilterWire> mixes = CanFilterRule::encode(mixed);
        expect(mixes.size() == 1 && mixes.first().canMask == 0,
               "含全收规则的组合退化为单条全收");

        // 「填 888 没反应」这个真实误用场景：888 超出标准帧 7FF，解析失败。
        // 解析失败意味着过滤器没下发、保持全收 —— 用户会误以为「过滤器不生效」。
        // 所以这条必须在自检里钉住：解析**必须失败**且**给出可读原因**，
        // 不能静默当成合法 ID。
        {
            CanFilterRule bad;
            QString badErr;
            const bool ok = CanFilterRule::parse(QStringLiteral("888"), false,
                                                 &bad, &badErr);
            expect(!ok, "标准帧过滤器填 888 被拒绝（888 > 7FF）");
            expect(badErr.contains(QStringLiteral("7FF")),
                   "拒绝时提示里带出上限 7FF");
            expect(badErr.contains(QStringLiteral("扩展帧")),
                   "拒绝时提示可以改用扩展帧");
            // 同一串在扩展帧下合法
            CanFilterRule okExt;
            QString extErr;
            expect(CanFilterRule::parse(QStringLiteral("888"), true, &okExt, &extErr),
                   "同样的 888 在扩展帧下合法");
        }

        // 「1xx 是否包含 123」—— 用户实测时最容易误判的一条。
        // 1xx 的 mask=0x700，只比高 3 位，所以 0x123 确实命中。
        {
            CanFilterRule r100;
            CanFilterRule::parse(QStringLiteral("1xx"), false, &r100, &error);
            const quint32 m = r100.mask;
            expect((0x123u & m) == (r100.id & m), "1xx 包含 0x123（高 3 位相同）");
            expect((0x1ABu & m) == (r100.id & m), "1xx 包含 0x1AB");
            expect((0x5ABu & m) != (r100.id & m), "1xx 不包含 0x5AB");
        }

        // 两条精确规则 → 原样两条
        CanFilterRule r2;
        CanFilterRule::parse(QStringLiteral("456"), false, &r2, &error);
        QList<CanFilterRule> two;
        two << exact << r2;
        expect(CanFilterRule::encode(two).size() == 2, "两条精确规则编码为 2 条");
    }

    // ---- 7) 线程模型自证 ----
    // 线程化最怕两件事，而且都不会报错：
    //   a) worker 没真的跑在别的线程上 —— 那「不卡界面」就是假的；
    //   b) 跨线程类型没 qRegisterMetaType —— Qt 会打印一行警告后**静默丢弃**
    //      整个 queued 调用，表现为收不到帧且没有任何报错指向原因。
    // 下面三条把这两件事钉住。
    {
        CanService *svc = CanService::instance();

        // a) worker 所在线程必须不是当前（GUI）线程
        QThread *workerThread = svc->workerThread();
        expect(workerThread != nullptr, "CAN 工作线程已创建");
        expect(workerThread != QThread::currentThread(),
               "工作线程不是 GUI 线程（fd 的读写都在那边）");
        if (workerThread) {
            qInfo("[can] 线程：GUI=[%s] worker=[%s] running=%d",
                  qPrintable(QThread::currentThread()->objectName()),
                  qPrintable(workerThread->objectName()),
                  int(workerThread->isRunning()));
            expect(workerThread->isRunning(), "工作线程已在运行");
        }

        // b) 打开/发送/设过滤器都必须「立即返回」：只是 emit 一次请求。
        //    判据用 10ms —— 真做系统调用不会稳定低于这个数量级，
        //    而纯 emit + 内存分配远小于它。这是对「不卡界面」的可回归断言。
        QElapsedTimer timer;

        timer.start();
        svc->open(QStringLiteral("__can_selftest_speed__"));
        const qint64 openUs = timer.nsecsElapsed() / 1000;
        qInfo("[can] open() 返回耗时 %lld us", (long long)openUs);
        expect(openUs < 10000, "open() 从 GUI 线程立即返回（<10ms，不阻塞）");

        CanFrame probe(0x123, false, QByteArray::fromHex("1122"));
        timer.start();
        svc->sendFrame(probe);
        const qint64 sendUs = timer.nsecsElapsed() / 1000;
        qInfo("[can] sendFrame() 返回耗时 %lld us", (long long)sendUs);
        expect(sendUs < 10000, "sendFrame() 从 GUI 线程立即返回（<10ms，不阻塞）");

        CanFilterRule fr;
        CanFilterRule::parse(QStringLiteral("1xx"), false, &fr, &error);
        QList<CanFilterRule> fl;
        fl << fr;
        timer.start();
        svc->setFilters(fl);
        const qint64 filterUs = timer.nsecsElapsed() / 1000;
        qInfo("[can] setFilters() 返回耗时 %lld us", (long long)filterUs);
        expect(filterUs < 10000, "setFilters() 从 GUI 线程立即返回（<10ms，不阻塞）");
    }

    // ---- 8) 工作线程真的接住了请求 ----
    // 打开一个不存在的接口：请求要能走到工作线程、在那里失败、再把结果带回来。
    // 这条路径打通，说明 requestOpen / opened 两侧的信号接线与类型注册都正确。
    {
        CanService *svc = CanService::instance();
        bool openedSignalSeen = false;
        bool okFlag = true;
        QEventLoop loop;
        const QMetaObject::Connection conn =
            QObject::connect(svc, &CanService::opened, &loop,
                             [&](const QString &, bool ok, const QString &) {
            openedSignalSeen = true;
            okFlag = ok;
            loop.quit();
        });
        QTimer::singleShot(3000, &loop, &QEventLoop::quit);

        svc->open(QStringLiteral("__can_selftest_missing__"));
        loop.exec();
        QObject::disconnect(conn);

        expect(openedSignalSeen, "open() 请求走到工作线程并带回了 opened 信号");
        expect(!okFlag, "打开不存在的接口返回失败（不是静默成功）");
        expect(!svc->isOpen(), "失败后 isOpen() 为 false");
    }

    // ---- 9) 页面上的过滤器提交入口 ----
    //
    // 这一段是本轮「填了 5AB 还能收到 123」的根因回归。
    // 过滤逻辑本身没错（前面章节已验），错在**页面把 applyFilter() 接在了
    // returnPressed 上**，而板端没有物理键盘，唯一的输入设备是软键盘，
    // 它的「确定」发的是 editingFinished（widgets/softkeyboard.cpp 的 finish()）。
    // 于是实机上这条链路从未执行过：规则没下发，socket 一直是全收。
    //
    // 判据不用去数信号连接（QObject::receivers 是 protected），直接看结果：
    // 敲完内容、发一个 editingFinished，CanService 里挂的规则就该变。
    {
        CanPage page;
        page.initialize();      // 建控件 + 接信号

        QLineEdit *edit = page.findChild<QLineEdit *>(QStringLiteral("filterEdit"));
        expect(edit != nullptr, "过滤器输入框有 objectName（UI 测试靠它定位）");
        CanService *svc = CanService::instance();

        if (edit) {
            // 5AB 是合法标准帧（≤7FF），发编辑完成信号后规则应当生效
            edit->setText(QStringLiteral("5AB"));
            emit edit->editingFinished();

            const QList<CanFilterRule> applied = svc->filters();
            const bool gotRule = !applied.isEmpty()
                    && applied.first().id == 0x5AB
                    && !applied.first().isMatchAll();
            qInfo("[can] editingFinished 后规则数=%d, 首条 id=%x",
                  applied.size(), applied.isEmpty() ? 0u : applied.first().id);
            expect(gotRule, "editingFinished（软键盘「确定」）能让过滤器真正生效");
            expect(!edit->styleSheet().contains(QStringLiteral("C62828")),
                   "合法过滤器不标红");

            // 888 超标准帧上限（7FF）：必须标红且不下发新规则
            edit->setText(QStringLiteral("888"));
            emit edit->editingFinished();
            expect(edit->styleSheet().contains(QStringLiteral("C62828")),
                   "超限的 888 让输入框标红（可见的失败反馈）");
            const QList<CanFilterRule> after = svc->filters();
            expect(!after.isEmpty() && after.first().id == 0x5AB,
                   "非法输入不下发、原规则 5AB 保持不变");

            // 清空 = 全收，规则表应当被清掉
            edit->setText(QString());
            emit edit->editingFinished();
            expect(svc->filters().isEmpty(), "清空过滤器后规则表为空（等价全收）");
            expect(!edit->styleSheet().contains(QStringLiteral("C62828")),
                   "清空后红框消失");
        }
    }

    // ---- 10) 控件创建顺序 ----
    // 本轮还修了一处：m_remote 的 toggled 连接写在了 m_remote 创建之前，
    // Qt 只打一行 "invalid nullptr parameter" 就跳过，功能静默失效。
    // 判据是「勾 RTR 后数据框被禁用」这个可观察行为。
    {
        CanPage page;
        page.initialize();
        QCheckBox *rtr = nullptr;
        const QList<QCheckBox *> boxes = page.findChildren<QCheckBox *>();
        for (int i = 0; i < boxes.size(); ++i) {
            if (boxes.at(i)->text().contains(QStringLiteral("RTR")))
                rtr = boxes.at(i);
        }
        expect(rtr != nullptr, "RTR 勾选框存在");
        if (rtr) {
            // 用 objectName 精确定位。不能用「除 filterEdit 外的那个 QLineEdit」：
            // QSpinBox 内部也带一个 QLineEdit，findChildren 会把它一并算进来，
            // 取到的就可能不是数据框（本轮自检第一版就是这么误判的）。
            QLineEdit *dataEdit = page.findChild<QLineEdit *>(QStringLiteral("dataEdit"));
            expect(dataEdit != nullptr, "数据输入框存在（objectName=dataEdit）");
            if (dataEdit) {
                rtr->setChecked(true);
                expect(!dataEdit->isEnabled(), "勾上 RTR 后数据框被禁用（连接确实生效）");
                rtr->setChecked(false);
                expect(dataEdit->isEnabled(), "取消 RTR 后数据框恢复可用");
            }
        }
    }

    // ---- 11) 「选哪一路就只配哪一路」----
    //
    // 用户实测：首次进页、选 awlink1、点应用配置，状态行却报
    // 「awlink0 尚未设置位速率」，看着像配置没生效。
    //
    // 根因是 applyConfig() 收到的 name 从没被存下来，状态行用的 m_iface
    // 只在 open() 里赋值 —— 首次使用还没开套接字，它就退回列表第一个 awlink0。
    // 这里盯两件事：服务认下的接口等于页面选的那个；状态行结论指向它。
    {
        CanPage page;
        page.initialize();          // 构造期就会同步一次默认接口

        CanService *svc = CanService::instance();
        QComboBox *iface = page.findChild<QComboBox *>(QStringLiteral("ifaceCombo"));
        expect(iface != nullptr, "接口下拉框有 objectName（UI 测试靠它定位）");

        if (iface) {
            // 默认选中 awlink1，服务必须已经认下它 —— 而不是等用户去动下拉框。
            // 这是一处真实漏点：默认值在 connect 之前就设好了，信号不会发，
            // 于是「不碰下拉框直接点应用配置」时服务仍是空的（实测漏过）。
            expect(iface->currentText() == QStringLiteral("awlink1"),
                   "默认选中 awlink1（CAN1 不影响触摸）");
            expect(svc->configInterface() == QStringLiteral("awlink1"),
                   "进页后服务已认下 awlink1（不必等用户动下拉框）");

            // 手动改成 awlink0，服务要跟着换
            iface->setCurrentText(QStringLiteral("awlink0"));
            expect(svc->configInterface() == QStringLiteral("awlink0"),
                   "切到 awlink0 后服务跟着换");

            // 切回 awlink1
            iface->setCurrentText(QStringLiteral("awlink1"));
            expect(svc->configInterface() == QStringLiteral("awlink1"),
                   "切回 awlink1 后服务跟着换回");
        }

        // 两路各有自己的读数：位速率/回环不能互相覆盖。
        // 空名字必须拿到 isValid()==false 的空快照，而不是别人那份。
        expect(!svc->interfaceInfo(QStringLiteral("__no_such_iface__")).isValid(),
               "不存在的接口返回空快照（不会串到别人的读数）");
    }

    // ---- 12) 「接口就绪」不等于「套接字已打开」----
    //
    // 用户实测：点「应用配置」后接口自动启动、看着一切正常，点「发送一帧」
    // 却提示「CAN 未打开，发送取消」，必须「关闭」再「打开接口」才行。
    //
    // 根因是两个层面的概念被同一个状态码顶替：
    //   · 接口 UP      = `ip link set up` 成功（内核开始处理总线电平）
    //   · 套接字已打开 = socket(PF_CAN)+bind 成功（程序才能收发）
    // 页面曾用 `status.state == DeviceReady` 反推「能发送」，而配置完成
    // 时发出去的正是 DeviceReady —— 于是按钮亮着、按下去被拦。
    //
    // 判据：页面「能不能发送」必须与 CanService::isOpen() 一致，
    // 不能因为收到一个 DeviceReady 就变。这一段直接投状态来验证。
    {
        CanPage page;
        page.initialize();

        CanService *svc = CanService::instance();
        if (svc->isOpen()) {
            // 前一段自检可能开过接口（打开不存在的接口会失败，正常不会开成）。
            // 真开着就跳过这一段，避免误判 —— 但不能静默跳过，要打出来。
            qInfo("[can] 跳过「就绪≠已打开」检查：当前 isOpen() 为真");
        } else {
            // 找发送按钮
            CardButton *sendBtn = nullptr;
            const QList<CardButton *> btns = page.findChildren<CardButton *>();
            for (int i = 0; i < btns.size(); ++i) {
                if (btns.at(i)->text().contains(QStringLiteral("发送一帧")))
                    sendBtn = btns.at(i);
            }
            expect(sendBtn != nullptr, "发送按钮存在");

            if (sendBtn) {
                const bool before = sendBtn->isEnabled();

                // 投一个 DeviceReady：模拟「配置完成」时旧代码发的状态。
                // 这一步**不应**让发送按钮变成可用 —— 套接字根本没开。
                StatusBus::instance()->publish(
                    DeviceStatus(QStringLiteral("can"), DeviceReady,
                                 QStringLiteral("selftest 模拟：接口已就绪")));
                QCoreApplication::processEvents();

                const bool after = sendBtn->isEnabled();
                qInfo("[can] 发送按钮：投 DeviceReady 前=%d 后=%d，isOpen()=%d",
                      int(before), int(after), int(svc->isOpen()));
                expect(after == svc->isOpen(),
                       "发送按钮的可用性跟着 isOpen() 走，不跟状态码走");
                expect(!after, "服务未打开时，一个 DeviceReady 不会点亮发送按钮");
            }
        }
    }

    qInfo("[can] 自检结束，失败 %d 项", failures);
    return failures == 0 ? 0 : 7;
}

void hmiMessageHandler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    const QByteArray line = msg.toLocal8Bit();
    std::fprintf(stderr, "%s\n", line.constData());
    std::fflush(stderr);

    if (!QCoreApplication::instance())
        return;

    LogPanel::Level level = LogPanel::Info;
    switch (type) {
    case QtDebugMsg:    level = LogPanel::Debug; break;
    case QtWarningMsg:  level = LogPanel::Warn;  break;
    case QtCriticalMsg:
    case QtFatalMsg:    level = LogPanel::Error; break;
    default:            level = LogPanel::Info;  break;
    }
    LogPanel::post(QStringLiteral("[Qt] ") + msg, level);
}

} // namespace

int main(int argc, char *argv[])
{
    // 板端是固定分辨率的嵌入式屏（800x480），界面按物理像素 1:1 排版。
    // 不能开 AA_EnableHighDpiScaling：eglfs 上报的 DPI 约 130-190，
    // 开启后 Qt 按 round(dpi/96) 取整放大整窗（常见 ×2），800x480 的屏
    // 会被排成 1600x960 的逻辑尺寸，控件全被撑出屏幕——实机「挤在一起、字体很大」即此。
    // 字号统一改用像素（见 UiMetrics），不再受 DPI 影响。
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("HMI-T113S4"));
    app.setApplicationVersion(QStringLiteral("1.8.10"));
    app.setOrganizationName(QStringLiteral("DNMUAD"));

    qInstallMessageHandler(hmiMessageHandler);

    // 单实例：root + init.d 拉起，避免重复占用 /dev 与 QLocalServer
    if (tryActivateExistingInstance())
        return 0;

    QLocalServer server;
    QLocalServer::removeServer(QString::fromLatin1(kInstanceServer));
    if (!server.listen(QString::fromLatin1(kInstanceServer)))
        qWarning("single-instance server: %s", qPrintable(server.errorString()));

    // 全局配置：板端 /etc/hmi.ini，Windows 桌面版读程序目录下的 hmi.ini（不存在则全走平台默认值）
    // 单例 + 外观：键名、默认值、钳制范围都收在 AppSettings 里
    AppSettings *settings = AppSettings::instance();
    settings->load(AppSettings::platformConfigPath());

    const QStringList args = app.arguments();
    const bool windowed = args.contains(QStringLiteral("--windowed"));
    const bool simulate = args.contains(QStringLiteral("--simulate")) || settings->simulated();

    // 全局字体只设字号，字体族交给 rootfs 的 fontconfig（wqy-zenhei）。
    // 用像素而非 pt：pt 会随屏幕物理 DPI 换算，板端 7 寸屏上会放大到撑破控件。
    QFont font = app.font();
    font.setPixelSize(settings->fontPixelSize());
    app.setFont(font);

    installTranslators(app);
    applyStyleSheet(app);

    LogPanel::instance()->setMaxLines(settings->logMaxLines());
    ProcessRunner::instance()->setDefaultTimeout(settings->processTimeoutMs());

    // 策略注入：桌面调试可用预置输出顶替真实硬件，业务代码零改动
    if (simulate) {
        ProcessRunner::instance()->installBackend(
            new LoggingCommandRunner(new SimulatedCommandRunner));
    }
    // 命令模式：Invoker 与执行器解耦，这里完成最后一次装配
    CommandInvoker::instance()->setRunner(ProcessRunner::instance()->backend());

    LogPanel::post(QStringLiteral("HMI-T113S4 %1 启动，配置 %2，全局字体 %3px，命令超时 %4ms，执行器 %5")
                   .arg(app.applicationVersion(), settings->path())
                   .arg(settings->fontPixelSize())
                   .arg(settings->processTimeoutMs())
                   .arg(ProcessRunner::instance()->backendName()),
                   LogPanel::Ok);

    MainWindow w;

    // 局域网网页文件管理：默认随程序启动，ini 里 web/autostart=false 可关掉
    if (settings->value(QStringLiteral("web/autostart"), QStringLiteral("true"))
            .compare(QStringLiteral("false"), Qt::CaseInsensitive) != 0) {
        WebShareService::instance()->start();
    }
    QObject::connect(&server, &QLocalServer::newConnection, [&server, &w]() {
        QLocalSocket *conn = server.nextPendingConnection();
        if (conn) {
            QObject::connect(conn, &QLocalSocket::disconnected, conn, &QObject::deleteLater);
            conn->disconnectFromServer();
        }
        w.raise();
        w.activateWindow();
    });

    // 板端屏 800x480 的回归手段：--size 800x480 把窗口定到该尺寸，
    // 配合 --shot 就能在桌面上核对小屏排版，不必真的上板。
    const int sizeArg = args.indexOf(QStringLiteral("--size"));
    if (sizeArg > 0 && sizeArg + 1 < args.size()) {
        const QStringList wh = args.at(sizeArg + 1).split(QLatin1Char('x'));
        if (wh.size() == 2 && wh.at(0).toInt() > 0 && wh.at(1).toInt() > 0)
            w.resize(wh.at(0).toInt(), wh.at(1).toInt());
    }

    if (settings->fullScreen() && !windowed)
        w.showFullScreen();
    else
        w.show();

    // 导航形态回归：收起态只剩图标，是这次改版最需要截图核对的状态。
    // 不提供开关的话，1024x600 下窗口宽度够，自动展开，截不到收起态。
    if (args.contains(QStringLiteral("--nav-collapsed")))
        w.forceNavCollapsed(true);
    else if (args.contains(QStringLiteral("--nav-expanded")))
        w.forceNavCollapsed(false);

    // 升级链路自检：不依赖界面，跑完 扫描→校验→安装→回滚 即退出
    if (args.contains(QStringLiteral("--upgrade-selftest")))
        return runUpgradeSelfTest();

    // GPADC 链路自检：按键 → 动作 → 切页。主窗口必须已建好（页面注册了动作）
    if (args.contains(QStringLiteral("--gpadc-selftest")))
        return runGpadcSelfTest(&w);

    // CAN 离线自检：帧解析 / ip 输出解析 / cansend 文本，不需要板子和第二路对端
    if (args.contains(QStringLiteral("--can-selftest")))
        return runCanSelfTest();

    const int pageArg = args.indexOf(QStringLiteral("--page"));
    if (pageArg > 0 && pageArg + 1 < args.size())
        w.setCurrentPage(args.at(pageArg + 1).toInt());

    // UI 回归用：--page N --shot out.png 抓取指定页的控件渲染结果后退出。
    // QWidget::grab() 直接渲染控件树，不受窗口遮挡/最小化影响，可脚本化比对。
    const int shotArg = args.indexOf(QStringLiteral("--shot"));
    if (shotArg > 0 && shotArg + 1 < args.size()) {
        const QString shotPath = args.at(shotArg + 1);
        QTimer::singleShot(700, &w, [&w, shotPath]() {
            if (!w.grab().save(shotPath))
                qWarning("截图保存失败: %s", qPrintable(shotPath));
            QCoreApplication::quit();
        });
    }

    // 离屏自检：QT_QPA_PLATFORM=offscreen ./HMI-T113S4 --selftest
    if (args.contains(QStringLiteral("--selftest")))
        QTimer::singleShot(800, &app, &QCoreApplication::quit);

    const int ret = app.exec();
    ProcessRunner::instance()->cancelAll();
    return ret;
}
