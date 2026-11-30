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
{
}

void Rs485Page::buildContent()
{
    setHint(tr("跳线帽：左 RS485 / 右 以太网。半双工方向由驱动 sunxi,uart-485oe 管，应用层无需切换。"
               " 板端请先 ls /dev/ttyS* + dmesg | grep ttyS 核对端口（文档写的 /dev/ttyRS485 本 SDK 未验证）。"));

    // 端口 + 波特率同一行：两者成对使用，并排比上下叠更省一行的纵向空间，
    // 800x480 上正好把「发送」按钮和接收区都留在首屏。
    QWidget *settingRow = new QWidget(this);
    QHBoxLayout *settingRowLayout = new QHBoxLayout(settingRow);
    settingRowLayout->setContentsMargins(0, 0, 0, 0);
    settingRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_port = new QComboBox(settingRow);
    m_port->setEditable(true);
    m_port->addItems(Rs485Service::availablePorts());
    settingRowLayout->addWidget(m_port, 2);

    m_baud = new QComboBox(settingRow);
    m_baud->addItems(Rs485Service::baudRates());
    m_baud->setCurrentText(QStringLiteral("115200"));
    settingRowLayout->addWidget(m_baud, 1);
    addWidget(settingRow);

    QGridLayout *grid = addGrid();
    grid->addWidget(newButton(tr("打开串口"), [this]() {
        Rs485Service::instance()->open(m_port->currentText(), m_baud->currentText().toInt());
    }, tr("8N1，无流控"), true), 0, 0);
    grid->addWidget(newButton(tr("关闭串口"), []() { Rs485Service::instance()->close(); }, tr("释放 /dev/ttyS2")), 0, 1);

    // 发送框 + 发送按钮同一行：输入完就近点发送，也省下一行高度。
    QWidget *sendRow = new QWidget(this);
    QHBoxLayout *sendRowLayout = new QHBoxLayout(sendRow);
    sendRowLayout->setContentsMargins(0, 0, 0, 0);
    sendRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_sendText = new QLineEdit(sendRow);
    m_sendText->setPlaceholderText(tr("发送内容（与 USB-485 对端互测，或 TX/RX 短接回环）"));
    sendRowLayout->addWidget(m_sendText, 1);

    CardButton *send = newButton(tr("发送"), [this]() {
        Rs485Service::instance()->send(m_sendText->text().toUtf8());
    }, QString());
    send->setMaximumWidth(110);
    sendRowLayout->addWidget(send);
    addWidget(sendRow);

    m_rxView = new QPlainTextEdit(this);
    m_rxView->setReadOnly(true);
    m_rxView->setMaximumBlockCount(200);
    m_rxView->setMinimumHeight(72);
    m_rxView->setPlaceholderText(tr("接收区"));
    addWidget(m_rxView);

    connect(Rs485Service::instance(), &Rs485Service::frameReceived, this,
            [this](const QByteArray &data) {
        m_rxView->appendPlainText(QString::fromUtf8(data));
    });
    connect(StatusBus::instance(), &StatusBus::changed, this, [this](const DeviceStatus &status) {
        if (status.device != QStringLiteral("rs485"))
            return;
        setStatus(tr("%1 · %2").arg(deviceStateName(status.state), status.detail));
    });
}

HMI_REGISTER_PAGE("rs485", 50, QT_TR_NOOP("RS485"), Rs485Page)
