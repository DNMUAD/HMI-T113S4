#include "canpage.h"
#include "cardbutton.h"
#include "pagefactory.h"
#include "processrunner.h"
#include "logpanel.h"
#include "uimetrics.h"

#include <QComboBox>
#include <QGridLayout>
#include <QSpinBox>
#include <QStringList>
#include <QWidget>

#ifdef HMI_HAVE_CAN
#include <QCanBus>
#endif

CanPage::CanPage(QWidget *parent)
    : BasePage(tr("CAN 总线"), parent)
    , m_iface(nullptr)
    , m_bitrate(nullptr)
    , m_frameType(nullptr)
    , m_period(nullptr)
{
}

void CanPage::buildContent()
{
    // 提示必须压成一行：800 宽且导航展开时内容区只剩 620px，
    // 两行提示会让最下面的「发送测试帧」被日志面板压掉约 8px。
    // 内核 / DTS 的完整前置条件与排查步骤写在 docs 里，tooltip 里也给全文。
    setHint(tr("M5 前置：内核开 CONFIG_CAN / AWLINK_SUN8I，qmake CONFIG+=hmi_can。"));

    // 四个参数两列排：800x480 下一行一个会把下方 5 个按钮全挤到滚动区外，
    // 用户得先滚屏才能看到「检测设备」，很容易以为页面只有输入框。
    QWidget *paramRow = new QWidget(this);
    QGridLayout *params = new QGridLayout(paramRow);
    params->setContentsMargins(0, 0, 0, 0);
    params->setSpacing(UiMetrics::PageSpacing);
    params->setColumnStretch(0, 1);
    params->setColumnStretch(1, 1);

    m_iface = new QComboBox(paramRow);
    m_iface->setEditable(true);
    m_iface->addItems(QStringList() << QStringLiteral("awlink0") << QStringLiteral("awlink1"));
    params->addWidget(m_iface, 0, 0);

    m_bitrate = new QComboBox(paramRow);
    m_bitrate->addItems(QStringList() << QStringLiteral("125000") << QStringLiteral("250000")
                                      << QStringLiteral("500000") << QStringLiteral("1000000"));
    params->addWidget(m_bitrate, 0, 1);

    m_frameType = new QComboBox(paramRow);
    m_frameType->addItems(QStringList() << tr("标准帧") << tr("扩展帧"));
    params->addWidget(m_frameType, 1, 0);

    m_period = new QSpinBox(paramRow);
    m_period->setRange(0, 5000);
    m_period->setSuffix(tr(" ms"));
    m_period->setValue(1000);
    params->addWidget(m_period, 1, 1);

    addWidget(paramRow);

    // 五个动作按钮都用单行高度（42px）+ tooltip 说明。
    // 两行 54px 的版本在 800 宽且导航展开时，4 个按钮占两排 + 「发送测试帧」
    // 一排共 172px，加上参数区 84 与提示 2 行，最后的「发送测试帧」被切掉。
    // 按钮标题本身已经说清动作，命令行细节属于调试信息，放 tooltip 更合适。
    QGridLayout *grid = addGrid();

    CardButton *detectBtn = newButton(tr("检测设备"), []() {
        ProcessRunner::instance()->run(QStringLiteral("ip"),
                                       QStringList() << QStringLiteral("-d") << QStringLiteral("link")
                                                     << QStringLiteral("show"));
    }, QString(), true);
    detectBtn->setToolTip(tr("ip -d link show，期望输出里有 type can"));
    grid->addWidget(detectBtn, 0, 0);

    CardButton *bitrateBtn = newButton(tr("配置位速率"), [this]() {
        ProcessRunner::instance()->run(QStringLiteral("ip"),
                                       QStringList() << QStringLiteral("link") << QStringLiteral("set")
                                                     << m_iface->currentText() << QStringLiteral("type")
                                                     << QStringLiteral("can") << QStringLiteral("bitrate")
                                                     << m_bitrate->currentText());
    }, QString());
    bitrateBtn->setToolTip(tr("ip link set <接口> type can bitrate <位速率>"));
    grid->addWidget(bitrateBtn, 0, 1);

    CardButton *upBtn = newButton(tr("启用接口"), [this]() {
        ProcessRunner::instance()->run(QStringLiteral("ip"),
                                       QStringList() << QStringLiteral("link") << QStringLiteral("set")
                                                     << m_iface->currentText() << QStringLiteral("up"));
    }, QString());
    upBtn->setToolTip(tr("ip link set <接口> up"));
    grid->addWidget(upBtn, 1, 0);

    CardButton *loopBtn = newButton(tr("回环模式"), [this]() {
        ProcessRunner::instance()->run(QStringLiteral("ip"),
                                       QStringList() << QStringLiteral("link") << QStringLiteral("set")
                                                     << m_iface->currentText() << QStringLiteral("type")
                                                     << QStringLiteral("can") << QStringLiteral("loopback")
                                                     << QStringLiteral("on"));
    }, QString());
    loopBtn->setToolTip(tr("ip link set <接口> type can loopback on（无对端时自发自收）"));
    grid->addWidget(loopBtn, 1, 1);

    CardButton *sendBtn = newButton(tr("发送测试帧"), [this]() {
        const QString frame = m_frameType->currentIndex() == 0
                              ? QStringLiteral("123#1122334455667788")
                              : QStringLiteral("12345678#1122334455667788");
        ProcessRunner::instance()->run(QStringLiteral("cansend"),
                                       QStringList() << m_iface->currentText() << frame);
    }, QString());
    sendBtn->setToolTip(tr("cansend <接口> 123#1122334455667788"));
    grid->addWidget(sendBtn, 2, 0, 1, 2);

    // 探测结果写进页面状态行（与顶部「就绪」同一个控件）。
    // 原来单独一个 QLabel 既多占一行，又和状态行给出两个互相矛盾的结论。
    connect(ProcessRunner::instance(), &ProcessRunner::finished, this,
            [this](int, int code, int, const QString &out) {
        if (out.contains(QStringLiteral("type can")))
            setStatus(tr("已检测到 CAN 接口（type can）"));
        else if (code != 0)
            setStatus(tr("命令执行失败，详见日志"));
    });

#ifdef HMI_HAVE_CAN
    // M5：QCanBus::instance()->plugins() 找 socketcan →
    //     createDevice("socketcan", "awlink0") → connectDevice() → writeFrame()/framesReceived()
    LogPanel::post(tr("CAN 插件: %1").arg(QCanBus::instance()->plugins().join(QStringLiteral(", "))), LogPanel::Info);
#endif
}

HMI_REGISTER_PAGE("can", 60, QT_TR_NOOP("CAN"), CanPage)
