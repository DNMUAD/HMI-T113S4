#ifndef CANPAGE_H
#define CANPAGE_H

#include "basepage.h"
#include "canservice.h"

#include <QList>

class QComboBox;
class QCheckBox;
class QLineEdit;
class QPlainTextEdit;
class QSpinBox;

// CAN 页（awlink0 / awlink1）。
//
// 只负责「选接口、填帧、点按钮、看结果」；链路配置与收发的全部细节
// 都在 CanService 里（见 services/canservice.h 顶部那段说明：
// 为什么不用 Qt SerialBus、位速率为什么必须先 DOWN）。
//
// 800x480 下一屏要放：提示 1 行 + 接口行 + 帧参数行 + 4 个按钮 2 行 +
// 接收区。所以按 RS485/GPADC 页的做法压成单行控件，说明进 tooltip。
class CanPage : public BasePage
{
    Q_OBJECT
public:
    explicit CanPage(QWidget *parent = nullptr);

protected:
    void buildContent() override;
    void onEnter() override;
    void onLeave() override;

private:
    void refreshInterfaces();
    void syncInterfaceNames(const QStringList &names);
    void refreshButtons();
    void appendRx(const CanFrame &frame);
    bool buildFrame(CanFrame *frame, bool quiet = false);

    QComboBox      *m_iface;
    QComboBox      *m_bitrate;
    QCheckBox      *m_loopback;
    QComboBox      *m_frameType;
    QCheckBox      *m_remote;
    QSpinBox       *m_period;
    QLineEdit      *m_id;
    QLineEdit      *m_data;
    QPlainTextEdit *m_rxView;

    CardButton     *m_openButton;
    CardButton     *m_closeButton;
    CardButton     *m_sendButton;
    CardButton     *m_periodicButton;

    bool            m_open;
    bool            m_periodic;
};

#endif // CANPAGE_H
