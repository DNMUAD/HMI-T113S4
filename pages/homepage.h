#ifndef HOMEPAGE_H
#define HOMEPAGE_H

#include "basepage.h"

class QTimer;
class SysInfoBar;
class SysInfoProbe;

// 总览页：一行板端信息 + 状态自检入口（导航顶部独立按钮进入，不占 11 项功能导航）
class HomePage : public BasePage
{
    Q_OBJECT
public:
    explicit HomePage(QWidget *parent = nullptr);
    ~HomePage() override;

    void onEnter() override;
    void onLeave() override;

protected:
    void buildContent() override;

private slots:
    void onSequenceFinished(const QString &description, bool ok, const QString &summary);

private:
    void refreshInfo();

    SysInfoBar *m_info;
    SysInfoProbe *m_probe;      // 有状态：CPU 占用靠两次采样求差
    QTimer     *m_timer;
    bool        m_waitingSequence;
};

#endif // HOMEPAGE_H
