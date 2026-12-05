// 端到端（界面链路）：验证「选哪一路就只配哪一路」。
//
// 用户实测报的问题：首次进 CAN 页，选 awlink1 → 点「应用配置」，
// 状态栏提示「awlink0 尚未设置位速率」，配置看起来没生效。
//
// 根因有两层，都不是 ip 命令拼错：
//   1) CanService::applyConfig() 收到了 name，但**从没存下来**；
//      状态行用的是 m_iface，而 m_iface 只在 open() 里赋值。
//      「选接口 → 点应用配置 → 还没打开套接字」是首次使用最常见的顺序，
//      此时 m_iface 仍是空的，onDetailFinished 就退回列表第一个 awlink0。
//   2) 只有一份 m_lastInfo，两路接口的位速率/回环会互相覆盖。
//
// 这条测试盯的就是这两点：状态行里的接口名必须是用户选的那个，
// 且下发的命令里只出现那一个接口名。
#include "canpage.h"
#include "canservice.h"
#include "commandinvoker.h"
#include "logpanel.h"
#include "processrunner.h"
#include "simulatedcommandrunner.h"

#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QEventLoop>
#include <QRegularExpression>
#include <QTimer>

#include <cstdio>

static void pump(int ms)
{
    QEventLoop l;
    QTimer::singleShot(ms, &l, &QEventLoop::quit);
    l.exec();
}

// 记录所有提交过的命令，供断言「有没有顺带碰另一路」。
class RecordingRunner : public SimulatedCommandRunner
{
public:
    mutable QStringList commands;
    int submit(const CommandSpec &spec) override
    {
        commands << (spec.programName() + QLatin1Char(' ') + spec.arguments().join(QLatin1Char(' ')));
        return SimulatedCommandRunner::submit(spec);
    }
    QString backendName() const override { return QStringLiteral("recording"); }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    RecordingRunner *rec = new RecordingRunner;
    // LoggingCommandRunner 是装饰器：不套它也能跑，这里直接用底层，
    // 避免日志装饰增加噪声。
    ProcessRunner::instance()->installBackend(rec);
    CommandInvoker::instance()->setRunner(ProcessRunner::instance()->backend());

    CanService *svc = CanService::instance();

    CanPage page;
    page.initialize();

    QComboBox *iface = page.findChild<QComboBox *>(QStringLiteral("ifaceCombo"));
    if (!iface) {
        printf("★ 找不到接口下拉框（objectName=ifaceCombo）\n");
        return 1;
    }
    printf("下拉框初值：%s\n", qPrintable(iface->currentText()));

    // ---- 1) 选 awlink1，服务应当认下这一路 ----
    iface->setCurrentText(QStringLiteral("awlink1"));
    pump(200);
    const QString svcIface1 = svc->configInterface();
    printf("选 awlink1 后 configInterface()=%s  %s\n",
           qPrintable(svcIface1),
           svcIface1 == QStringLiteral("awlink1") ? "OK" : "★ 没认下 ★");

    // ---- 2) 点「应用配置」，下发的命令只能出现 awlink1 ----
    // 按钮是 newButton 建的，按文案找。
    rec->commands.clear();
    CardButton *apply = nullptr;
    const QList<CardButton *> btns = page.findChildren<CardButton *>();
    for (int i = 0; i < btns.size(); ++i) {
        if (btns.at(i)->text().contains(QStringLiteral("应用配置")))
            apply = btns.at(i);
    }
    if (!apply) {
        printf("★ 找不到「应用配置」按钮\n");
        return 1;
    }
    apply->click();
    pump(1500);       // 等命令序列与回读刷新跑完

    printf("\n下发的命令：\n");
    for (int i = 0; i < rec->commands.size(); ++i)
        printf("  %s\n", qPrintable(rec->commands.at(i)));

    bool touchedAwlink0 = false;
    bool touchedAwlink1 = false;
    for (int i = 0; i < rec->commands.size(); ++i) {
        const QString &c = rec->commands.at(i);
        if (c.contains(QStringLiteral("awlink0")))
            touchedAwlink0 = true;
        if (c.contains(QStringLiteral("awlink1")))
            touchedAwlink1 = true;
    }
    printf("\n→ 碰了 awlink1：%s，碰了 awlink0：%s\n",
           touchedAwlink1 ? "是" : "否", touchedAwlink0 ? "是" : "否");

    // ---- 3) 状态行的结论必须指向 awlink1 ----
    // 状态行是 BasePage 的 pageStatus，读它的文本。
    QLabel *status = page.findChild<QLabel *>(QStringLiteral("pageStatus"));
    QString statusText;
    if (status) {
        // BasePage 里可能有多个同名 label（GPADC 页也这么干），取 can 页自己的
        const QList<QLabel *> labels = page.findChildren<QLabel *>(QStringLiteral("pageStatus"));
        if (!labels.isEmpty())
            statusText = labels.first()->text();
    }
    printf("状态行：%s\n\n", qPrintable(statusText));

    int failures = 0;
    if (svcIface1 != QStringLiteral("awlink1")) {
        printf("FAIL 选 awlink1 后服务没认下这一路（状态行会去看 awlink0）\n");
        ++failures;
    }
    if (!touchedAwlink1) {
        printf("FAIL 应用配置没有下发任何针对 awlink1 的命令\n");
        ++failures;
    }
    if (touchedAwlink0) {
        printf("FAIL 应用配置顺带碰了 awlink0（会把触摸的 PB2/PB3 抢走）\n");
        ++failures;
    }
    if (!statusText.contains(QStringLiteral("awlink1"))) {
        printf("FAIL 状态行没有指向 awlink1：%s\n", qPrintable(statusText));
        ++failures;
    }
    if (statusText.contains(QStringLiteral("awlink0"))) {
        printf("FAIL 状态行提到了 awlink0：%s\n", qPrintable(statusText));
        ++failures;
    }

    printf("失败 %d 项\n", failures);
    return failures;
}
