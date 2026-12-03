#include "canpage.h"
#include "cardbutton.h"
#include "pagefactory.h"
#include "statusbus.h"
#include "uimetrics.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QWidget>

CanPage::CanPage(QWidget *parent)
    : BasePage(tr("CAN 总线"), parent)
    , m_iface(nullptr)
    , m_bitrate(nullptr)
    , m_loopback(nullptr)
    , m_frameType(nullptr)
    , m_remote(nullptr)
    , m_period(nullptr)
    , m_id(nullptr)
    , m_data(nullptr)
    , m_rxView(nullptr)
    , m_openButton(nullptr)
    , m_closeButton(nullptr)
    , m_sendButton(nullptr)
    , m_periodicButton(nullptr)
    , m_open(false)
    , m_periodic(false)
{
}

void CanPage::buildContent()
{
    // 只留操作上必须知道的一句。位速率必须先设、内核开关、引脚与端接
    // 这些查起来才知道的事全在 docs/CAN.md，界面不复述。
    setHint(tr("先「应用配置」设位速率再「打开」；两路要互通请把 CAN0 H/L 接到 CAN1 H/L。"));

    CanService *svc = CanService::instance();

    // ---- 第一行：接口 + 位速率 + 应用 ----
    // 三者是一条动作链（选接口 → 定位速率 → down/set/up），排一行比上下叠省 44px。
    QWidget *cfgRow = new QWidget(this);
    QHBoxLayout *cfgLayout = new QHBoxLayout(cfgRow);
    cfgLayout->setContentsMargins(0, 0, 0, 0);
    cfgLayout->setSpacing(UiMetrics::PageSpacing);

    m_iface = new QComboBox(cfgRow);
    m_iface->setEditable(true);
    m_iface->addItems(svc->interfaceNames());
    m_iface->setToolTip(tr("板载两路是 awlink0 / awlink1（sunxi-awlink 驱动）"));
    cfgLayout->addWidget(m_iface, 3);

    m_bitrate = new QComboBox(cfgRow);
    m_bitrate->addItems(CanService::bitRates());
    m_bitrate->setCurrentText(QStringLiteral("500000"));
    m_bitrate->setToolTip(tr("位速率必须与总线上其它节点一致"));
    cfgLayout->addWidget(m_bitrate, 2);

    // 回环是驱动侧的 CAN_CTRLMODE_LOOPBACK（sunxi_awlink.c:318 走 SELF_RCV_REQ
    // 而不是 TRANS_REQ），只能在接口 DOWN 时设，所以它和位速率一起提交。
    // 没有第二路 CAN 对端时，全靠它才能验证「发出去的东西自己收得到」。
    m_loopback = new QCheckBox(tr("回环"), cfgRow);
    m_loopback->setToolTip(tr("无对端时自发自收（需先 DOWN 才能改）"));
    cfgLayout->addWidget(m_loopback, 1);

    CardButton *applyBtn = newButton(tr("应用配置"), [this]() {
        CanService::instance()->applyConfig(m_iface->currentText(),
                                            m_bitrate->currentText().toInt(),
                                            m_loopback->isChecked());
    }, QString(), true);
    applyBtn->setToolTip(tr("ip link set <接口> down → type can bitrate <n> → up"));
    cfgLayout->addWidget(applyBtn, 2);
    addWidget(cfgRow);

    // ---- 第二行：帧 ID + 数据 + 帧类型 + 远程帧 ----
    //
    // 帧的四个属性挤一行。800x480 上每多一行就是 44px，而下面还要放
    // 四个按钮和接收区 —— 实测把这一行拆成两行会让接收区完全看不见。
    QWidget *frameRow = new QWidget(this);
    QHBoxLayout *frameLayout = new QHBoxLayout(frameRow);
    frameLayout->setContentsMargins(0, 0, 0, 0);
    frameLayout->setSpacing(UiMetrics::PageSpacing);

    m_id = new QLineEdit(frameRow);
    m_id->setText(QStringLiteral("123"));
    m_id->setPlaceholderText(tr("帧 ID"));
    m_id->setToolTip(tr("十六进制；≤0x7FF 是标准帧，>0x7FF 只能按扩展帧发"));
    frameLayout->addWidget(m_id, 2);

    m_data = new QLineEdit(frameRow);
    m_data->setText(QStringLiteral("1122334455667788"));
    m_data->setPlaceholderText(tr("数据，≤8 字节"));
    // 分隔符可以带也可以不带：11.22.33 / 11 22 33 / 112233 都认。
    m_data->setToolTip(tr("十六进制，最多 8 字节；可写 11223344 或 11.22.33.44"));
    frameLayout->addWidget(m_data, 3);

    m_frameType = new QComboBox(frameRow);
    m_frameType->addItems(QStringList() << tr("标准帧") << tr("扩展帧"));
    m_frameType->setToolTip(tr("扩展帧是 29 位 ID，标准帧 11 位"));
    frameLayout->addWidget(m_frameType, 2);

    m_remote = new QCheckBox(tr("远程帧"), frameRow);
    m_remote->setToolTip(tr("RTR 帧不带数据"));
    frameLayout->addWidget(m_remote, 1);
    addWidget(frameRow);

    // 远程帧没有数据段，数据框跟着禁用 —— 否则用户填了内容却发不出去，
    // 或误以为对方会收到这 8 字节。
    connect(m_remote, &QCheckBox::toggled, this, [this](bool on) {
        if (m_data)
            m_data->setEnabled(!on);
    });

    // ---- 第三行：周期间隔 + 四个动作按钮 ----
    //
    // 不套 addGrid() 的两列两行：那样要多占 48px，接收区会被顶出可视区。
    // 四个按钮各占 1/4 宽（约 150x42），仍是可触摸目标，与 GPADC 页同一做法。
    QWidget *buttonRow = new QWidget(this);
    QHBoxLayout *buttons = new QHBoxLayout(buttonRow);
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(UiMetrics::PageSpacing);

    m_period = new QSpinBox(buttonRow);
    m_period->setRange(10, 5000);
    m_period->setSingleStep(10);
    m_period->setSuffix(tr(" ms"));
    m_period->setValue(1000);
    m_period->setToolTip(tr("周期发送间隔（10–5000ms）"));
    buttons->addWidget(m_period, 14);

    m_openButton = newButton(tr("打开接口"), [this]() {
        CanService::instance()->open(m_iface->currentText());
    }, QString(), true);
    m_openButton->setToolTip(tr("创建 PF_CAN 原始套接字并 bind 到该接口"));
    buttons->addWidget(m_openButton, 20);

    m_closeButton = newButton(tr("关闭"), []() {
        CanService::instance()->close();
    }, QString());
    m_closeButton->setToolTip(tr("关闭套接字并停止周期发送"));
    buttons->addWidget(m_closeButton, 20);

    m_sendButton = newButton(tr("发送一帧"), [this]() {
        CanFrame frame;
        if (!buildFrame(&frame))
            return;
        CanService::instance()->sendFrame(frame);
    }, QString());
    m_sendButton->setToolTip(tr("发送上面填的这一帧"));
    buttons->addWidget(m_sendButton, 20);

    m_periodicButton = newButton(tr("周期发送"), [this]() {
        CanService *service = CanService::instance();
        if (service->isPeriodicRunning()) {
            service->stopPeriodic();
            return;
        }
        CanFrame frame;
        if (!buildFrame(&frame))
            return;
        service->startPeriodic(m_period->value(), frame);
    }, QString());
    m_periodicButton->setToolTip(tr("按左边的间隔反复发送同一帧"));
    buttons->addWidget(m_periodicButton, 20);

    addWidget(buttonRow);

    // ---- 接收区 ----
    m_rxView = new QPlainTextEdit(this);
    m_rxView->setReadOnly(true);
    m_rxView->setMaximumBlockCount(200);
    m_rxView->setMinimumHeight(64);
    m_rxView->setPlaceholderText(tr("接收区（帧 ID · 数据）"));
    addWidget(m_rxView);

    // 收发计数并进状态行（见下面 StatusBus 那段），不单独占一行：
    // 800x480 上多一行 24px 就会把接收区压到 3 行。

    connect(svc, &CanService::frameReceived, this, [this](const CanFrame &frame) {
        appendRx(frame);
    });
    connect(svc, &CanService::periodicChanged, this, [this](bool running) {
        m_periodic = running;
        refreshButtons();
    });
    connect(svc, &CanService::interfacesChanged, this,
            [this](const QList<CanInterface> &interfaces) {
        QStringList names;
        for (const CanInterface &info : interfaces)
            names << info.name;
        syncInterfaceNames(names);
    });

    connect(StatusBus::instance(), &StatusBus::changed, this, [this](const DeviceStatus &status) {
        if (status.device != QStringLiteral("can"))
            return;
        m_open = (status.state == DeviceReady);
        refreshButtons();

        // 计数只在接口真打开后才有意义。未打开时挂一句「RX 0 / TX 0」
        // 会把「未发现 CAN 接口」这类结论冲淡，读起来像已经通了。
        const QString head = status.detail.isEmpty() ? deviceStateName(status.state)
                                                     : status.detail;
        if (m_open) {
            CanService *service = CanService::instance();
            setStatus(tr("%1 · RX %2 / TX %3").arg(head)
                      .arg(service->rxCount()).arg(service->txCount()));
        } else {
            setStatus(head);
        }
    });

    refreshButtons();
}

void CanPage::onEnter()
{
    // 进页就重读一次接口列表与位速率：可能刚在别的终端里改过链路，
    // 页面显示的是旧值会让「应用配置」白点一次。
    refreshInterfaces();
}

void CanPage::onLeave()
{
    // 离开页面就停周期发送：定时器在服务里，用户看不到这一页却还在往总线灌帧，
    // 现场很难联想到是这个页面造成的。套接字不关，回来后计数与连接都还在。
    if (CanService::instance()->isPeriodicRunning())
        CanService::instance()->stopPeriodic();
}

void CanPage::refreshInterfaces()
{
    CanService *svc = CanService::instance();
    syncInterfaceNames(svc->interfaceNames());
    svc->refresh();
}

void CanPage::syncInterfaceNames(const QStringList &names)
{
    if (!m_iface || names.isEmpty())
        return;

    // 逐个比对而不是只比数量：数量不变但内容变了（比如接口被改名/换了一路）时，
    // 只比数量会把旧名字留在下拉框里，用户点了它必然打开失败。
    QStringList existing;
    for (int i = 0; i < m_iface->count(); ++i)
        existing << m_iface->itemText(i);
    if (existing == names)
        return;

    // 重建时保留用户当前的选择（可编辑下拉框里可能是手输的名字）；
    // 只有在原来为空时才落到第一个，避免把用户的选择悄悄改掉。
    const QString current = m_iface->currentText();
    m_iface->clear();
    m_iface->addItems(names);
    m_iface->setCurrentText(current.isEmpty() ? names.first() : current);
}

void CanPage::refreshButtons()
{
    // 未打开时「关闭 / 发送 / 周期」都没有意义；打开后「打开」再点会先关再开，
    // 徒增一次断链。禁用态由 CardButton 自己降色，不需要额外交互提示。
    if (m_openButton)
        m_openButton->setEnabled(!m_open);
    if (m_closeButton)
        m_closeButton->setEnabled(m_open);
    if (m_sendButton)
        m_sendButton->setEnabled(m_open);
    if (m_periodicButton) {
        m_periodicButton->setEnabled(m_open || m_periodic);
        m_periodicButton->setText(m_periodic ? tr("停止周期") : tr("周期发送"));
    }
    if (m_iface)
        m_iface->setEnabled(!m_open);
    if (m_bitrate)
        m_bitrate->setEnabled(!m_open);
    if (m_loopback)
        m_loopback->setEnabled(!m_open);
}

bool CanPage::buildFrame(CanFrame *frame, bool quiet)
{
    if (!frame)
        return false;

    const bool extended = (m_frameType->currentIndex() == 1);
    const bool remote = m_remote->isChecked();

    quint32 id = 0;
    QString error;
    if (!CanService::parseFrameId(m_id->text(), extended, &id, &error)) {
        if (!quiet)
            setStatus(error);
        return false;
    }

    QByteArray data;
    if (!remote && !CanService::parseFrameData(m_data->text(), &data, &error)) {
        if (!quiet)
            setStatus(error);
        return false;
    }

    *frame = CanFrame(id, extended, data, remote);
    return true;
}

void CanPage::appendRx(const CanFrame &frame)
{
    if (!m_rxView)
        return;

    // 与 candump 的列对齐：ID · 长度 · 数据。远程帧打印 R，
    // 和 can-utils 记法一致，方便把界面输出和命令行抓包对着看。
    const QString line = frame.remote
                         ? QStringLiteral("%1  [R]").arg(frame.idText())
                         : QStringLiteral("%1  [%2]  %3")
                               .arg(frame.idText())
                               .arg(frame.dlc())
                               .arg(frame.dataText());
    m_rxView->appendPlainText(line);
}

HMI_REGISTER_PAGE("can", 60, QT_TR_NOOP("CAN"), CanPage)
