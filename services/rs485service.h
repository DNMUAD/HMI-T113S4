#ifndef RS485SERVICE_H
#define RS485SERVICE_H

#include "deviceservice.h"

#include <QByteArray>
#include <QStringList>

class QSerialPort;

// 板载两路 RS485：UART2 → /dev/ttyS2、UART4 → /dev/ttyS4（编号来自 dtsi 的
// serial2/serial4 别名）。半双工方向由板上自动收发电路控制，没有 DE 控制脚，
// 应用层只做 8N1 收发。细节见 docs/RS485.md。
class Rs485Service : public DeviceService
{
    Q_OBJECT
public:
    static Rs485Service *instance();

    static QStringList baudRates();        // 9600 / 19200 / 38400 / 115200
    static QStringList availablePorts();

    bool open(const QString &port, int baudRate);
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
