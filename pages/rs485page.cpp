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

Rs485Page::Rs485Page(QWidget *parent)
    : BasePage(tr("RS485"), parent)
    , m_port(nullptr)
    , m_baud(nullptr)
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
    // 装错就一个字节都收不到。端口映射、8N1、板端排查命令见 docs/RS485.md。
    setHint(tr("跳线帽：左 RS485 / 右 以太网。"));

    // 端口 + 波特率同一行：两者成对使用，并排比上下叠更省一行的纵向空间。
    QWidget *settingRow = new QWidget(this);
    QHBoxLayout *settingRowLayout = new QHBoxLayout(settingRow);
    settingRowLayout->setContentsMargins(0, 0, 0, 0);
    settingRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_port = new QComboBox(settingRow);
    m_port->setEditable(true);
    m_port->addItems(Rs485Service::availablePorts());
    m_port->setCurrentText(QStringLiteral("/dev/ttyS2"));
    settingRowLayout->addWidget(m_port, 2);

    m_baud = new QComboBox(settingRow);
    m_baud->addItems(Rs485Service::baudRates());
    m_baud->setCurrentText(QStringLiteral("115200"));
    settingRowLayout->addWidget(m_baud, 1);
    addWidget(settingRow);

    QGridLayout *grid = addGrid();
    m_openButton = newButton(tr("打开串口"), [this]() {
        Rs485Service::instance()->open(m_port->currentText(), m_baud->currentText().toInt());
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

    // 端口或波特率改动即视为「另一条链路」，先关掉再重开，
    // 避免界面显示 ttyS4 而实际还占着 ttyS2。
    connect(m_port, &QComboBox::currentTextChanged, this, [this]() {
        if (m_open)
            Rs485Service::instance()->close();
    });
    connect(m_baud, &QComboBox::currentTextChanged, this, [this]() {
        if (m_open)
            Rs485Service::instance()->close();
    });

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
