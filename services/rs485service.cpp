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

// 下拉框选项里找不到的值一律退回默认项（列表第 0 项）。
// 不这么做的话，QSerialPort::setDataBits 收到未定义的数字会静默不改，
// 端口就按上一次的帧格式打开，界面与实际对不上。
int normalize(const QList<Rs485Option> &options, int value)
{
    for (const Rs485Option &option : options) {
        if (option.value == value)
            return value;
    }
    return options.first().value;
}

// 「8N1」这种缩写：数据位 + 校验字母（N/E/O）+ 停止位。
QString frameSpec(int dataBits, int parity, int stopBits)
{
    QChar check = QLatin1Char('N');
    if (parity == QSerialPort::EvenParity)
        check = QLatin1Char('E');
    else if (parity == QSerialPort::OddParity)
        check = QLatin1Char('O');
    return QStringLiteral("%1%2%3").arg(dataBits).arg(check).arg(stopBits);
}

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

// 帧格式三项的候选值。value 直接存 QSerialPort 的枚举原始值
// （Data5..Data8 = 5..8、NoParity/EvenParity/OddParity、OneStop/TwoStop），
// 这样 open() 里不必再写一张翻译表，界面也不接触这些枚举。
QList<Rs485Option> Rs485Service::dataBitOptions()
{
    QList<Rs485Option> options;
    // 文案自带「数据位」，否则和停止位的「1 位」在触屏上分不清谁是谁
    // （触屏没有 tooltip，靠悬停才给的信息等于没有）。
    Rs485Option option;
    option.text = tr("8 数据位"); option.value = QSerialPort::Data8; options << option;
    option.text = tr("7 数据位"); option.value = QSerialPort::Data7; options << option;
    option.text = tr("6 数据位"); option.value = QSerialPort::Data6; options << option;
    option.text = tr("5 数据位"); option.value = QSerialPort::Data5; options << option;
    return options;
}

QList<Rs485Option> Rs485Service::parityOptions()
{
    // 只留无 / 偶 / 奇三种。Mark / Space 校验在 RS485 现场几乎见不到，
    // 多列两项会把下拉框撑宽，挤掉同一行里更常用的波特率。
    QList<Rs485Option> options;
    Rs485Option option;
    option.text = tr("无校验"); option.value = QSerialPort::NoParity;   options << option;
    option.text = tr("偶校验"); option.value = QSerialPort::EvenParity; options << option;
    option.text = tr("奇校验"); option.value = QSerialPort::OddParity;  options << option;
    return options;
}

QList<Rs485Option> Rs485Service::stopBitOptions()
{
    QList<Rs485Option> options;
    Rs485Option option;
    option.text = tr("1 停止位"); option.value = QSerialPort::OneStop; options << option;
    option.text = tr("2 停止位"); option.value = QSerialPort::TwoStop; options << option;
    return options;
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

bool Rs485Service::open(const QString &port, int baudRate, int dataBits, int parity, int stopBits)
{
    if (port.isEmpty()) {
        publish(DeviceError, tr("端口为空"));
        return false;
    }
    if (m_port->isOpen())
        m_port->close();

    // 帧格式越界就退回 8N1：宁可打开成默认格式，也不要带着未定义的枚举去
    // 打开一个界面看不懂的端口。
    dataBits = normalize(dataBitOptions(), dataBits);
    parity   = normalize(parityOptions(), parity);
    stopBits = normalize(stopBitOptions(), stopBits);
    const QString spec = frameSpec(dataBits, parity, stopBits);

    m_port->setPortName(port);
    m_port->setBaudRate(baudRate);
    m_port->setDataBits(QSerialPort::DataBits(dataBits));
    m_port->setParity(QSerialPort::Parity(parity));
    m_port->setStopBits(QSerialPort::StopBits(stopBits));
    m_port->setFlowControl(QSerialPort::NoFlowControl);

    const bool ok = m_port->open(QIODevice::ReadWrite);
    LogPanel::post(QStringLiteral("RS485 %1 @ %2 %3 %4")
                   .arg(port).arg(baudRate).arg(spec)
                   .arg(ok ? QStringLiteral("打开成功") : m_port->errorString()),
                   ok ? LogPanel::Ok : LogPanel::Error);
    publish(ok ? DeviceReady : DeviceError,
            ok ? tr("%1 @ %2 bps %3").arg(port).arg(baudRate).arg(spec)
               : m_port->errorString());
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
