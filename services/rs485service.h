#ifndef RS485SERVICE_H
#define RS485SERVICE_H

#include "deviceservice.h"

#include <QByteArray>
#include <QList>
#include <QStringList>

class QSerialPort;

// 下拉框的一个选项：text 给界面显示，value 是 QSerialPort 枚举的取值。
// 界面只把这个 value 原样存进 itemData、打开时再原样传回来，
// 所以页面里不会出现 QSerialPort::Data8 这类枚举。
struct Rs485Option
{
    QString text;
    int     value;
};

// 板载两路 RS485：UART2 → /dev/ttyS2、UART4 → /dev/ttyS4（编号来自 dtsi 的
// serial2/serial4 别名）。半双工方向由板上自动收发电路控制，没有 DE 控制脚，
// 应用层只设字节帧格式（默认 8N1）。细节见 docs/RS485.md。
class Rs485Service : public DeviceService
{
    Q_OBJECT
public:
    static Rs485Service *instance();

    static QStringList baudRates();        // 9600 / 19200 / 38400 / 115200
    static QStringList availablePorts();

    // 帧格式三项。列表首项是默认值（8 位 / 无校验 / 1 位 = 8N1），
    // 页面装填完直接落在第 0 项，不需要再认一遍 Qt SerialPort 的枚举。
    static QList<Rs485Option> dataBitOptions();   // 8 / 7 / 6 / 5
    static QList<Rs485Option> parityOptions();    // 无 / 偶 / 奇
    static QList<Rs485Option> stopBitOptions();   // 1 / 2

    bool open(const QString &port, int baudRate, int dataBits, int parity, int stopBits);
    void close();
    void send(const QByteArray &data);
    bool isOpen() const;

signals:
    void frameReceived(const QByteArray &data);

private:
    explicit Rs485Service(QObject *parent = nullptr);
    QSerialPort *m_port;
};

#endif // RS485SERVICE_H
