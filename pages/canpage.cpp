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
    , m_filter(nullptr)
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
    //
    // 这句提示会随选的接口变：选 awlink0 时把后果说重一点 ——
    // awlink0 一旦 UP 就会经 SMC 重配 pinmux（sunxi_awlink.c:588 的
    // awlink_asm_fun0，即 ndo_open 里那次调用），把 PB2/PB3 从触摸抢过来，
    // 触摸立刻失效；而 J14 短接在触摸一侧时，CAN0 在物理上根本没接到收发器，
    // 于是「触摸没了、CAN0 也不通」。这是用户实测遇到的组合。
    setHint(tr("默认用 CAN1（awlink1），不影响触摸；CAN0 需 J14 换向且会占用触摸。"));

    CanService *svc = CanService::instance();

    // ---- 第一行：接口 + 位速率 + 应用 ----
    // 三者是一条动作链（选接口 → 定位速率 → down/set/up），排一行比上下叠省 44px。
    QWidget *cfgRow = new QWidget(this);
    QHBoxLayout *cfgLayout = new QHBoxLayout(cfgRow);
    cfgLayout->setContentsMargins(0, 0, 0, 0);
    cfgLayout->setSpacing(UiMetrics::PageSpacing);

    m_iface = new QComboBox(cfgRow);
    m_iface->setObjectName(QStringLiteral("ifaceCombo"));   // 自检/UI 测试定位用
    m_iface->setEditable(true);
    m_iface->addItems(svc->interfaceNames());
    // 默认 awlink1：板端 J14 把 PB2/PB3 让给触摸后 CAN0 不可用，
    // CAN1 才是常态使用的那一路（PB4/PB5 不受跳线影响）。
    m_iface->setCurrentText(QStringLiteral("awlink1"));
    m_iface->setToolTip(tr("CAN1=awlink1（默认，不影响触摸）；CAN0=awlink0 需 J14 换向"));
    cfgLayout->addWidget(m_iface, 3);

    // 选中哪一路，服务就只认哪一路：状态行、位速率/回环读数、刷新取快照
    // 全都跟着走。不加这条时，服务只知道 open() 打开过谁 ——「选好接口直接
    // 点应用配置」是首次使用最常见的顺序，那时服务分的接口还是空的，
    // 状态行会退回列表第一个 awlink0，报「awlink0 尚未设置位速率」。
    connect(m_iface, &QComboBox::currentTextChanged, this, [this](const QString &name) {
        const QString picked = name.trimmed();
        if (picked.isEmpty())
            return;
        CanService::instance()->selectInterface(picked);

        // 选到 CAN0 时把后果讲清楚：点「应用配置」会让 awlink0 UP，
        // 而 UP 会经 SMC 抢走 PB2/PB3 —— 触摸失效。J14 若还在触摸一侧，
        // CAN0 也收不到任何东西，等于两头落空。
        if (picked.contains(QStringLiteral("awlink0"))) {
            setHint(tr("⚠ CAN0（awlink0）一旦启动会占用触摸的 PB2/PB3，触摸将失效；"
                       "且需 J14 已切到 CAN 侧才通。常态请用 CAN1。"));
        } else {
            setHint(tr("默认用 CAN1（awlink1），不影响触摸；"
                       "CAN0 需 J14 换向且会占用触摸。"));
        }
    });
    // 上面这个信号只在**变化**时发。默认值 awlink1 是在 connect 之前就设好的，
    // 因此「打开页面、不碰下拉框、直接点应用配置」时服务收不到任何通知，
    // 接口仍是空的 —— 实测就是这么漏的。这里主动同步一次当前值。
    CanService::instance()->selectInterface(m_iface->currentText().trimmed());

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

    // 「应用配置」只作用于左边选中的那一路，绝不顺带碰另一路。
    //
    // 两路 awlink 共用 PB2–PB5 这 4 个管脚（J14 换向决定给 CAN0 还是触摸），
    // 一旦把 awlink0 拉起来，PB2/PB3 就从触摸抢走，触摸立刻失效。
    // 所以这里只发一条针对选中接口的序列：down → 位速率 → up，
    // 目标名字由下拉框当前值决定，不写死、也不遍历。
    CardButton *applyBtn = newButton(tr("应用配置"), [this]() {
        const QString name = m_iface->currentText().trimmed();
        if (name.isEmpty()) {
            setStatus(tr("请先选择要配置的接口"));
            return;
        }
        // 先让服务认下这一路（状态行、之后的读数据都看它），再提交配置。
        CanService::instance()->selectInterface(name);
        CanService::instance()->applyConfig(name,
                                            m_bitrate->currentText().toInt(),
                                            m_loopback->isChecked());
    }, QString(), true);
    applyBtn->setToolTip(tr("只配置下拉框里选中的这一路：\n"
                            "ip link set <接口> down → type can bitrate <n> → up\n"
                            "不会动另一路（awlink0 一旦 UP 会占用触摸的 PB2/PB3）"));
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
    m_data->setObjectName(QStringLiteral("dataEdit"));   // 自检/UI 测试定位用
    m_data->setText(QStringLiteral("1122334455667788"));
    m_data->setPlaceholderText(tr("数据，≤8 字节"));
    // 分隔符可以带也可以不带：11.22.33 / 11 22 33 / 112233 都认。
    m_data->setToolTip(tr("十六进制，最多 8 字节；可写 11223344 或 11.22.33.44"));
    frameLayout->addWidget(m_data, 4);

    m_frameType = new QComboBox(frameRow);
    m_frameType->addItems(QStringList() << tr("标准帧") << tr("扩展帧"));
    m_frameType->setToolTip(tr("扩展帧是 29 位 ID，标准帧 11 位"));
    frameLayout->addWidget(m_frameType, 2);

    // 过滤器与帧参数同一行：CAN 是广播总线，没有目的地地址，总线上每一帧
    // 所有节点都收得到，「只关心里面一部分」只能由接收方自己筛 —— 这就是过滤器：
    //
    //     (收到的 ID & mask) == (规则 ID & mask)   成立才收
    //
    // mask 某位写 1 = 要求相等，写 0 = 不在乎。所以既能精确匹配单帧（123），
    // 也能按位段收一组（1xx = 高 3 位固定、低 8 位随意）。
    // 不命中的帧在**内核里直接丢掉**，不进缓冲区、不唤醒读循环，
    // 这是它在高负载总线上真正的价值。
    //
    // 摆在这一行而不是藏进配置：排查「收不到某个 ID」时第一件事就是看这里
    // 是不是还挂着一条件过滤器。改完自动应用，省一个按钮、也省一行高度。
    m_filter = new QLineEdit(frameRow);
    // objectName 是给 --can-selftest 用的：自检要能把这个框和帧 ID／数据框
    // 区分开，才能模拟「改完过滤器、点确定」这条真实路径。
    m_filter->setObjectName(QStringLiteral("filterEdit"));
    m_filter->setPlaceholderText(tr("过滤：空=全收/123/1xx"));
    m_filter->setToolTip(tr("按 ID 位段筛选：(收到 ID & mask) == (规则 ID & mask)\n"
                            "留空 = 全收；123 = 只收这一帧；1xx = 收 0x100~0x1FF\n"
                            "123/7FF = 显式掩码；位宽跟随左边的「标准帧/扩展帧」\n"
                            "改完点软键盘「确定」或按回车立即生效（接口已打开时不必重开）"));
    frameLayout->addWidget(m_filter, 3);
    addWidget(frameRow);

    // 提交入口接 editingFinished，**不是** returnPressed。
    //
    // 这是本轮实测踩到的坑：板端没有物理键盘，也没有 Enter 键，页面上所有
    // 输入都靠软键盘，而软键盘的「确定」发的是 editingFinished
    // （见 widgets/softkeyboard.cpp 的 finish()）。原来只连 returnPressed 的
    // 后果是：在板子上点完「确定」，过滤器这条链路一次都没跑过 ——
    // 规则没下发，socket 一直是内核默认的全收，于是「填了 5AB 还能收到 123」；
    // 连「888 超限」的红字提示也永远不会出现，因为压根没走到解析那一步。
    // 桌面按回车两个信号都会发（实测 returnPressed → editingFinished），
    // 所以接 editingFinished 同时覆盖「回车」和「软键盘确定」两种操作。
    connect(m_filter, &QLineEdit::editingFinished, this, [this]() { applyFilter(); });

    // 帧类型（标准/扩展）决定过滤器的位宽，改它必须重新解析一次，
    // 否则界面上写着「扩展帧」，挂着的还是 11 位规则，两边对不上。
    connect(m_frameType, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
        if (m_filter && !m_filter->text().trimmed().isEmpty())
            applyFilter();
    });

    // 注意：RTR 勾选框到第三行才创建，它和数据框的联动 connect 也写在
    // 创建它的地方。之前这段写在 m_remote 还是 nullptr 的时候，Qt 只打了
    // 一行 "invalid nullptr parameter" 就跳过 —— 于是「勾 RTR 禁数据框」
    // 这个功能一直是死的，界面上毫无迹象。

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
    buttons->addWidget(m_period, 3);

    // RTR = Remote Transmission Request（远程请求帧）。
    //
    // CAN 里同一个 ID 有两种帧：
    //   · 数据帧：本节点把 0~8 字节数据发出去（绝大多数场景）；
    //   · 远程帧：**不带数据**，相当于问「这个 ID 的数据谁有？请发出来」。
    //     收到远程帧的节点据此回一个同 ID 的数据帧。
    //
    // 它是个老式设计：没有寻址能力，谁都能应答，容易撞车；
    // 现代 CAN 应用（尤其 CANopen/J1939）基本改用「周期广播」代替远程请求。
    // 所以这块勾选框多数时候用不上，勾了也只是发一个 DLC>0 但无数据的帧。
    //
    // 勾上后数据框会被禁用 —— 远程帧本来就没有数据段。
    m_remote = new QCheckBox(tr("RTR"), buttonRow);
    m_remote->setToolTip(tr("远程请求帧（Remote Transmission Request）\n"
                            "不带数据，等于问「谁有这个 ID 的数据」\n"
                            "老式机制，现代 CAN 多用周期广播代替，一般不用勾"));
    buttons->addWidget(m_remote, 1);

    // 远程帧没有数据段，数据框跟着禁用 —— 否则用户填了内容却发不出去，
    // 或误以为对方会收到这 8 字节。连接必须紧跟控件创建，不能提到前面去。
    connect(m_remote, &QCheckBox::toggled, this, [this](bool on) {
        if (m_data)
            m_data->setEnabled(!on);
    });

    m_openButton = newButton(tr("打开接口"), [this]() {
        CanService::instance()->open(m_iface->currentText());
    }, QString(), true);
    m_openButton->setToolTip(tr("创建 PF_CAN 原始套接字并 bind 到该接口"));
    buttons->addWidget(m_openButton, 3);

    // 「关闭」只关套接字，**不会**把接口 down 掉。这个区别在 AWLINK 上很要紧：
    // sunxi_awlink_stop()（sunxi_awlink.c:224）只进复位模式、关中断，
    // **不恢复 pinmux**；引脚是 ndo_open 里经 SMC（awlink_asm_fun0）配的，
    // 关的时候没人逆操作。所以 awlink0 一旦 UP 过，PB2/PB3 就留在 CAN 模式，
    // 触摸不会因为 down 而回来 —— 要恢复只能重启板子。
    // 提示写在 tooltip 里，免得有人以为点关闭就能救回触摸。
    m_closeButton = newButton(tr("关闭"), []() {
        CanService::instance()->close();
    }, QString());
    m_closeButton->setToolTip(tr("只关闭套接字并停止周期发送，不会把接口 down\n"
                                 "awlink0 一旦启动过，PB2/PB3 会留在 CAN 模式，\n"
                                 "触摸要重启板子才恢复"));
    buttons->addWidget(m_closeButton, 3);

    m_sendButton = newButton(tr("发送一帧"), [this]() {
        CanFrame frame;
        if (!buildFrame(&frame))
            return;
        CanService::instance()->sendFrame(frame);
    }, QString());
    m_sendButton->setToolTip(tr("发送上面填的这一帧"));
    buttons->addWidget(m_sendButton, 3);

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
    buttons->addWidget(m_periodicButton, 3);

    addWidget(buttonRow);

    // ---- 接收区 ----
    m_rxView = new QPlainTextEdit(this);
    m_rxView->setReadOnly(true);
    m_rxView->setMaximumBlockCount(200);
    // 高度取 88：800x480 上扣掉标题/提示/状态行/日志条后，内容区只剩约 244px，
    // 四行控件（配置/帧/过滤/按钮）各 42 + 间距已占 192。
    // 88 能保证接收区露出 4 行以上，再多就会把整页顶出滚动区。
    m_rxView->setMinimumHeight(88);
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
        // 「能不能发送」只认服务自己的 isOpen()（= worker 真的建好并 bind 了套接字），
        // 不从状态码反推。以前这里是 `status.state == DeviceReady`，而
        // DeviceReady 曾被「接口已 UP」误发过一次，结果页面认为已打开、
        // 发送按钮亮起，点下去却提示「CAN 未打开」—— 两个概念被状态码混在了一起：
        //   · 接口 UP      = `ip link set up` 成功，内核开始收发总线电平
        //   · 套接字已打开 = socket(PF_CAN)+bind 成功，程序才真能收到帧
        // 配置只做到前者，后者要显式点「打开接口」。
        m_open = CanService::instance()->isOpen();
        refreshButtons();

        // 计数只在接口真打开后才有意义。未打开时挂一句「RX 0 / TX 0」
        // 会把「未发现 CAN 接口」这类结论冲淡，读起来像已经通了。
        const QString head = status.detail.isEmpty() ? deviceStateName(status.state)
                                                     : status.detail;

        // 过滤器解析失败时，状态行优先显示那条错误。
        // 否则下一条接收计数一刷新就把它盖掉，用户只看到「过滤器没生效」，
        // 看不到「为什么没生效」——实测填 888（超出标准帧 7FF）就是这个表现。
        if (!m_filterError.isEmpty()) {
            setStatus(m_filterError);
            return;
        }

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

    // 重建时保留用户当前的选择（可编辑下拉框里可能是手输的名字）。
    // 只有在原来为空时才给默认值 —— 而默认值**不是** names.first()：
    // 列表第一个是 awlink0（板载候选按 awlink0/awlink1 顺序补入），
    // 但 CAN0 的 PB2/PB3 在 J14 换向后要留给触摸，常态该用 CAN1。
    // 这里直接取 awlink1，只有它不在候选里才退回第一个。
    const QString current = m_iface->currentText();
    m_iface->clear();
    m_iface->addItems(names);
    if (!current.isEmpty()) {
        m_iface->setCurrentText(current);
    } else {
        const int preferred = m_iface->findText(QStringLiteral("awlink1"));
        m_iface->setCurrentIndex(preferred >= 0 ? preferred : 0);
    }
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

void CanPage::applyFilter()
{
    // 位宽跟随帧参数里的「标准帧 / 扩展帧」：绝大多数场景下「我在收什么帧」
    // 和「我在发什么帧」是同一类，多摆一个下拉只会让人多看一眼。
    // 真要收扩展帧而发标准帧，先切帧类型再回车即可。
    CanFilterRule rule;
    QString error;
    if (!CanFilterRule::parse(m_filter->text(), m_frameType->currentIndex() == 1,
                              &rule, &error)) {
        // 解析失败要留下痕迹：既写进 m_filterError（防被计数刷新盖掉），
        // 也把输入框标红，让人一眼看到「这条件没生效」。
        m_filterError = tr("过滤器无效：%1").arg(error);
        m_filter->setStyleSheet(QStringLiteral("border: 2px solid #C62828;"));
        setStatus(m_filterError);
        return;
    }

    // 解析成功：清掉错误态与红框
    m_filterError.clear();
    m_filter->setStyleSheet(QString());

    QList<CanFilterRule> rules;
    if (!rule.isMatchAll())
        rules << rule;
    CanService::instance()->setFilters(rules);

    setStatus(rule.isMatchAll()
              ? tr("过滤器已清除：全部接收")
              : tr("过滤器已设：%1（不命中的帧由内核丢弃）").arg(rule.text()));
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
