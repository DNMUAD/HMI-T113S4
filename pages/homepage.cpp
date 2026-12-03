#include "homepage.h"
#include "command.h"
#include "commandinvoker.h"
#include "logpanel.h"
#include "pagefactory.h"
#include "serviceregistry.h"
#include "statusbus.h"
#include "sysinfo.h"
#include "sysinfobar.h"

#include <QCoreApplication>
#include <QGridLayout>
#include <QTimer>

HomePage::HomePage(QWidget *parent)
    : BasePage(tr("总览"), parent)
    , m_info(nullptr)
    , m_probe(nullptr)
    , m_timer(nullptr)
    , m_waitingSequence(false)
{
}

HomePage::~HomePage()
{
    delete m_probe;
}

void HomePage::buildContent()
{
    // 原来这里有两行：黄底提示条（跳线帽说明）和状态行的默认「就绪」。
    // 两者都不携带本页的实时信息，却各占一行高度；而 800x480 下内容区只有
    // 两百多像素，顶掉的是下面的按钮。总览页改成「一行板端信息 + 四个入口」
    // 之后，提示条内容与本页无关（跳线帽在以太网 / RS485 两页已各自说明），
    // 直接不调用 setHint()；默认的「就绪」用 setStatusAutoHide() 收起，
    // 但按钮带来的实际反馈（序列结果、状态汇总）仍会自己浮出来。
    setStatusAutoHide(true);

    // 板端信息横条：版本 / 温度 / 内存 / CPU / 磁盘 / 运行时长，压成一行。
    // 为什么做成一个自绘控件而不是多行 QLabel（见 widgets/sysinfobar.h）：
    // 一行里要分「标题-数值」两种字重视觉，且窄屏时不能被悄悄挤掉某一段。
    m_info = new SysInfoBar(this);
    m_info->setVersion(QCoreApplication::applicationVersion());
    m_info->setToolTip(tr("数据取自 /proc 与 /sys，每 2 秒刷新一次"));
    addWidget(m_info);

    m_probe = new SysInfoProbe;

    QGridLayout *grid = addGrid();
    grid->addWidget(newButton(tr("刷新状态栏"), []() {
        // 注册表统一刷新，新增服务不必改这里
        ServiceRegistry::instance()->refreshAll();
        LogPanel::post(tr("已下发全量状态刷新"), LogPanel::Ok);
    }, tr("遍历服务注册表逐个探测"), true), 0, 0);

    grid->addWidget(newButton(tr("环境自检"), [this]() {
        // 组合命令（Composite）：四条诊断命令按顺序跑，输出统一进日志
        CommandSequence *sequence = new CommandSequence(tr("环境自检"));
        sequence->add(new ShellCommand(CommandSpec(QStringLiteral("uname"))
                                       .arg(QStringLiteral("-a")), tr("内核版本")))
                ->add(new ShellCommand(CommandSpec(QStringLiteral("ls"))
                                       .arg(QStringLiteral("/dev/i2c-2"))
                                       .arg(QStringLiteral("/dev/ttyS2"))
                                       .quiet(), tr("关键设备节点")))
                ->add(new ShellCommand(CommandSpec(QStringLiteral("ip"))
                                       .arg(QStringLiteral("-4")).arg(QStringLiteral("addr"))
                                       .arg(QStringLiteral("show")), tr("网络地址")))
                ->add(new ShellCommand(CommandSpec(QStringLiteral("pidof"))
                                       .arg(QStringLiteral("adbd")).quiet(), tr("adbd 进程")));
        m_waitingSequence = true;
        CommandInvoker::instance()->enqueue(sequence);
    }, tr("内核 / 设备节点 / 网络 / adbd"), true), 0, 1);

    grid->addWidget(newButton(tr("状态汇总"), [this]() {
        const QList<DeviceStatus> all = StatusBus::instance()->snapshot();
        if (all.isEmpty()) {
            setStatus(tr("尚无设备上报状态"));
            return;
        }
        QStringList lines;
        for (int i = 0; i < all.size(); ++i) {
            const DeviceStatus &s = all.at(i);
            lines << QStringLiteral("%1=%2(%3)").arg(s.device, deviceStateName(s.state), s.detail);
        }
        setStatus(lines.join(QStringLiteral("  ")));
    }, tr("从 StatusBus 读取全部设备状态")), 1, 0);

    grid->addWidget(newButton(tr("日志自检"), []() {
        LogPanel::post(QStringLiteral("INFO 自检：页面、服务、ProcessRunner 链路正常"), LogPanel::Info);
        LogPanel::post(QStringLiteral("OK   自检：日志面板可写、限 500 行"), LogPanel::Ok);
    }, tr("验证统一日志链路")), 1, 1);

    connect(CommandInvoker::instance(), &CommandInvoker::sequenceFinished,
            this, &HomePage::onSequenceFinished);

    // 定时刷新：CPU 占用只能靠两次 /proc/stat 的差值算（单次读数只给出
    // 开机以来的平均值），温度/内存也要有变化才看得出板子忙不忙。
    // 只在总览页可见时跑，切走就停——否则 11 个页面各挂一个定时器，
    // 在 800x480 的单核小屏上纯属白烧 CPU。
    m_timer = new QTimer(this);
    m_timer->setInterval(2000);
    connect(m_timer, &QTimer::timeout, this, &HomePage::refreshInfo);

    refreshInfo();
}

void HomePage::onEnter()
{
    refreshInfo();
    if (m_timer && !m_timer->isActive())
        m_timer->start();
    ServiceRegistry::instance()->refreshAll();
}

void HomePage::onLeave()
{
    if (m_timer)
        m_timer->stop();
}

void HomePage::onSequenceFinished(const QString &description, bool ok, const QString &summary)
{
    if (!m_waitingSequence)
        return;
    m_waitingSequence = false;
    setStatus(ok ? tr("「%1」完成 · %2").arg(description, summary)
                 : tr("「%1」失败 · %2").arg(description, summary));
}

void HomePage::refreshInfo()
{
    if (!m_info || !m_probe)
        return;

    const SysInfoSnapshot s = m_probe->sample();
    m_info->setSnapshot(s);

    // 一行只放得下百分比；具体用量放悬停提示，需要时点开看，
    // 不为此多占一行的宽度。
    QStringList detail;
    if (s.memoryValid) {
        detail << tr("内存 %1 MB / %2 MB（可用 %3 MB）")
                      .arg(s.memoryUsedKb / 1024)
                      .arg(s.memoryTotalKb / 1024)
                      .arg((s.memoryTotalKb - s.memoryUsedKb) / 1024);
    }
    if (s.diskValid) {
        detail << tr("根分区 %1 GB / %2 GB")
                      .arg(double(s.diskUsedKb) / 1024.0 / 1024.0, 0, 'f', 1)
                      .arg(double(s.diskTotalKb) / 1024.0 / 1024.0, 0, 'f', 1);
    }
    if (!detail.isEmpty()) {
        detail << tr("数据取自 /proc 与 /sys，每 2 秒刷新一次");
        m_info->setToolTip(detail.join(QStringLiteral("\n")));
    }
}

HMI_REGISTER_PAGE("home", 0, nullptr, HomePage)
