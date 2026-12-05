#include "rs485page.h"
#include "pagefactory.h"
#include "rs485service.h"
#include "statusbus.h"
#include "uimetrics.h"

#include <QComboBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QWidget>

namespace {

// 选项的 value 存进 itemData，打开端口时原样取回，
// 页面里不出现 QSerialPort 的枚举，也不必再写一张翻译表。
//
// 宽度按内容定（AdjustToContents）：帧格式三项的最长项是固定的，
// 让它们分摊行里的剩余宽度只会撑出空白，把这行最后一个控件挤出 800px 屏外。
// 另外三项共用 #frameCombo 这套更窄的 QSS（右内边距 24px 而不是 32px），
// 五个框才排得进 714px 的可视宽度。
void fillOptions(QComboBox *box, const QList<Rs485Option> &options)
{
    for (const Rs485Option &option : options)
        box->addItem(option.text, option.value);
    box->setCurrentIndex(0);        // 首项即默认：8 数据位 / 无校验 / 1 停止位 = 8N1
    box->setObjectName(QStringLiteral("frameCombo"));
    box->setSizeAdjustPolicy(QComboBox::AdjustToContents);
}

int currentValue(const QComboBox *box)
{
    return box->currentData().toInt();
}

} // namespace

Rs485Page::Rs485Page(QWidget *parent)
    : BasePage(tr("RS485"), parent)
    , m_port(nullptr)
    , m_baud(nullptr)
    , m_dataBits(nullptr)
    , m_parity(nullptr)
    , m_stopBits(nullptr)
    , m_sendText(nullptr)
    , m_rxView(nullptr)
    , m_openButton(nullptr)
    , m_closeButton(nullptr)
    , m_sendButton(nullptr)
    , m_open(false)
{
}

void Rs485Page::buildContent()
{
    // 只留操作上必须知道的一句：跳线帽决定 PE2~PE5 给 RS485 还是给以太网，
    // 装错就一个字节都收不到。端口映射、帧格式、板端排查命令见 docs/RS485.md。
    setHint(tr("跳线帽：左 RS485 / 右 以太网。"));

    // 端口、波特率、帧格式挤一行：这五项共同定义「一条链路」，
    // 少了任何一项收不到正确数据，分开排只会白占 40px 纵向空间。
    QWidget *settingRow = new QWidget(this);
    QHBoxLayout *settingRowLayout = new QHBoxLayout(settingRow);
    settingRowLayout->setContentsMargins(0, 0, 0, 0);
    settingRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_port = new QComboBox(settingRow);
    m_port->setEditable(true);
    m_port->addItems(Rs485Service::availablePorts());
    m_port->setCurrentText(QStringLiteral("/dev/ttyS2"));
    m_port->setToolTip(tr("ttyS2 = UART2，ttyS4 = UART4"));
    settingRowLayout->addWidget(m_port, 3);

    m_baud = new QComboBox(settingRow);
    m_baud->addItems(Rs485Service::baudRates());
    m_baud->setCurrentText(QStringLiteral("115200"));
    m_baud->setToolTip(tr("须与总线上其它设备一致"));
    settingRowLayout->addWidget(m_baud, 2);

    m_dataBits = new QComboBox(settingRow);
    fillOptions(m_dataBits, Rs485Service::dataBitOptions());
    settingRowLayout->addWidget(m_dataBits);

    m_parity = new QComboBox(settingRow);
    fillOptions(m_parity, Rs485Service::parityOptions());
    settingRowLayout->addWidget(m_parity);

    m_stopBits = new QComboBox(settingRow);
    fillOptions(m_stopBits, Rs485Service::stopBitOptions());
    settingRowLayout->addWidget(m_stopBits);
    addWidget(settingRow);

    QGridLayout *grid = addGrid();
    m_openButton = newButton(tr("打开串口"), [this]() {
        Rs485Service::instance()->open(m_port->currentText(), m_baud->currentText().toInt(),
                                       currentValue(m_dataBits), currentValue(m_parity),
                                       currentValue(m_stopBits));
    }, QString(), true);
    grid->addWidget(m_openButton, 0, 0);

    m_closeButton = newButton(tr("关闭串口"), []() { Rs485Service::instance()->close(); },
                              QString());
    grid->addWidget(m_closeButton, 0, 1);

    // 发送框 + 发送按钮同一行：输入完就近点发送，也省下一行高度。
    QWidget *sendRow = new QWidget(this);
    QHBoxLayout *sendRowLayout = new QHBoxLayout(sendRow);
    sendRowLayout->setContentsMargins(0, 0, 0, 0);
    sendRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_sendText = new QLineEdit(sendRow);
    m_sendText->setPlaceholderText(tr("待发送文本"));
    sendRowLayout->addWidget(m_sendText, 1);

    m_sendButton = newButton(tr("发送"), [this]() {
        Rs485Service::instance()->send(m_sendText->text().toUtf8());
    }, QString());
    m_sendButton->setMaximumWidth(110);
    sendRowLayout->addWidget(m_sendButton);
    addWidget(sendRow);

    m_rxView = new QPlainTextEdit(this);
    m_rxView->setReadOnly(true);
    m_rxView->setMaximumBlockCount(200);
    m_rxView->setMinimumHeight(72);
    m_rxView->setPlaceholderText(tr("接收区"));
    addWidget(m_rxView);

    // 五项里任意一项改动即视为「另一条链路」，先关掉再重开，
    // 避免界面显示 ttyS4/8E1 而实际还占着 ttyS2/8N1。
    const QList<QComboBox *> settingBoxes
            = QList<QComboBox *>() << m_port << m_baud << m_dataBits << m_parity << m_stopBits;
    for (QComboBox *box : settingBoxes) {
        connect(box, &QComboBox::currentTextChanged, this, [this]() { closeIfOpen(); });
    }

    connect(Rs485Service::instance(), &Rs485Service::frameReceived, this,
            [this](const QByteArray &data) {
        m_rxView->appendPlainText(QString::fromUtf8(data));
    });
    connect(StatusBus::instance(), &StatusBus::changed, this, [this](const DeviceStatus &status) {
        if (status.device != QStringLiteral("rs485"))
            return;
        m_open = (status.state == DeviceReady);
        refreshButtons();
        setStatus(tr("%1 · %2").arg(deviceStateName(status.state), status.detail));
    });

    refreshButtons();
}

void Rs485Page::closeIfOpen()
{
    // 断开状态下改参数只是改下次打开的值，不必喊一声「已关闭」。
    if (m_open)
        Rs485Service::instance()->close();
}

void Rs485Page::refreshButtons()
{
    // 未打开时「关闭」和「发送」没有意义；打开后「打开」再点会先关再开，
    // 徒增一次断链，直接禁用。禁用态由 CardButton 自己降色，不需要额外交互提示。
    if (m_openButton)
        m_openButton->setEnabled(!m_open);
    if (m_closeButton)
        m_closeButton->setEnabled(m_open);
    if (m_sendButton)
        m_sendButton->setEnabled(m_open);
}

HMI_REGISTER_PAGE("rs485", 50, QT_TR_NOOP("RS485"), Rs485Page)
