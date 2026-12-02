#include "rs485service.h"
#include "logpanel.h"
#include "serviceregistry.h"
#include "singleton.h"

#include <QSerialPort>
#include <QSerialPortInfo>

namespace {

// 板载两路 RS485 的固定节点名。板端 /dev 下没有对应设备节点时
// QSerialPortInfo 不会列出它们，所以无条件补进候选。
const char *const kOnboardPorts[] = { "/dev/ttyS2", "/dev/ttyS4" };

// 只有这几种错误代表链路真的坏了；NoError / TimeoutError 等在正常开关
// 与短帧收发时都会出现，一律上报会把状态灯刷成红色。
bool isFatalSerialError(QSerialPort::SerialPortError error)
{
    switch (error) {
    case QSerialPort::DeviceNotFoundError:
    case QSerialPort::PermissionError:
    case QSerialPort::ResourceError:
    case QSerialPort::UnsupportedOperationError:
        return true;
    default:
        return false;
    }
}

} // namespace

Rs485Service *Rs485Service::instance()
{
    return hmi::singleton<Rs485Service>([]() { return new Rs485Service; });
}

Rs485Service::Rs485Service(QObject *parent)
    : DeviceService(QStringLiteral("rs485"), QObject::tr("RS485"), 0, parent)
    , m_port(new QSerialPort(this))
{
    connect(m_port, &QSerialPort::readyRead, this, [this]() {
        const QByteArray data = m_port->readAll();
        if (!data.isEmpty())
            emit frameReceived(data);
    });

    // 线缆拔出、权限丢失时 QSerialPort 只发信号不断开，不接的话界面会一直
    // 停在「就绪」。这里把致命错误转成状态与日志，并关掉端口让状态自洽。
    connect(m_port, &QSerialPort::errorOccurred, this,
            [this](QSerialPort::SerialPortError error) {
        if (error == QSerialPort::NoError || !m_port->isOpen() || !isFatalSerialError(error))
            return;
        const QString reason = m_port->errorString();
        LogPanel::post(QStringLiteral("RS485 %1 链路错误: %2")
                       .arg(m_port->portName(), reason), LogPanel::Error);
        m_port->close();
        publish(DeviceError, reason);
    });
}

QStringList Rs485Service::baudRates()
{
    return QStringList() << QStringLiteral("9600") << QStringLiteral("19200")
                         << QStringLiteral("38400") << QStringLiteral("115200");
}

QStringList Rs485Service::availablePorts()
{
    QStringList ports;
    const QList<QSerialPortInfo> infos = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : infos)
        ports << info.systemLocation();

    // 倒序 prepend，让下拉框前两项依次是 ttyS2、ttyS4。
    for (int i = int(sizeof(kOnboardPorts) / sizeof(kOnboardPorts[0])) - 1; i >= 0; --i) {
        const QString name = QString::fromLatin1(kOnboardPorts[i]);
        if (!ports.contains(name))
            ports.prepend(name);
    }
    return ports;
}

bool Rs485Service::open(const QString &port, int baudRate)
{
    if (port.isEmpty()) {
        publish(DeviceError, tr("端口为空"));
        return false;
    }
    if (m_port->isOpen())
        m_port->close();

    m_port->setPortName(port);
    m_port->setBaudRate(baudRate);
    m_port->setDataBits(QSerialPort::Data8);
    m_port->setParity(QSerialPort::NoParity);
    m_port->setStopBits(QSerialPort::OneStop);
    m_port->setFlowControl(QSerialPort::NoFlowControl);

    const bool ok = m_port->open(QIODevice::ReadWrite);
    LogPanel::post(QStringLiteral("RS485 %1 @ %2 %3")
                   .arg(port).arg(baudRate)
                   .arg(ok ? QStringLiteral("打开成功") : m_port->errorString()),
                   ok ? LogPanel::Ok : LogPanel::Error);
    publish(ok ? DeviceReady : DeviceError,
            ok ? tr("%1 @ %2 bps").arg(port).arg(baudRate) : m_port->errorString());
    return ok;
}

void Rs485Service::close()
{
    if (m_port->isOpen())
        m_port->close();
    publish(DeviceOff, tr("已关闭"));
}

void Rs485Service::send(const QByteArray &data)
{
    if (!m_port->isOpen()) {
        LogPanel::post(QStringLiteral("RS485 未打开，发送取消"), LogPanel::Warn);
        return;
    }
    if (data.isEmpty())
        return;

    const qint64 n = m_port->write(data);
    if (n < 0) {
        LogPanel::post(QStringLiteral("RS485 发送失败: %1").arg(m_port->errorString()), LogPanel::Error);
    } else if (n < data.size()) {
        LogPanel::post(QStringLiteral("RS485 只写入 %1/%2 字节").arg(n).arg(data.size()), LogPanel::Warn);
    } else {
        LogPanel::post(QStringLiteral("RS485 TX %1 字节").arg(n), LogPanel::Ok);
    }
}

bool Rs485Service::isOpen() const
{
    return m_port->isOpen();
}

HMI_REGISTER_SERVICE("rs485", Rs485Service)
