#ifndef RS485PAGE_H
#define RS485PAGE_H

#include "basepage.h"

class QComboBox;
class QLineEdit;
class QPlainTextEdit;

// 页面只负责端口/波特率选择与收发显示；方向由硬件自动收发电路控制，
// 应用层不切 DE/RE（见 docs/RS485.md）。
class Rs485Page : public BasePage
{
    Q_OBJECT
public:
    explicit Rs485Page(QWidget *parent = nullptr);

protected:
    void buildContent() override;

private:
    void refreshButtons();

    QComboBox      *m_port;
    QComboBox      *m_baud;
    QLineEdit      *m_sendText;
    QPlainTextEdit *m_rxView;
    CardButton     *m_openButton;
    CardButton     *m_closeButton;
    CardButton     *m_sendButton;
    bool            m_open;
};

#endif // RS485PAGE_H
