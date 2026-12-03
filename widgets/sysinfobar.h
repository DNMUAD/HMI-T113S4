#ifndef HMI_WIDGETS_SYSINFOBAR_H
#define HMI_WIDGETS_SYSINFOBAR_H

#include <QColor>
#include <QList>
#include <QWidget>

#include "sysinfo.h"

// 总览页顶部的一条板端信息横条：版本 · 温度 · 内存 · CPU · 磁盘 · 运行时长。
//
// 为什么不用 QLabel 拼字符串：
//   多段数据挤一行时，标量与数值需要不同的颜色（数值要更重、超阈值要变色），
//   用富文本就得拼 HTML，值一变整串重建，还要自己处理转义；而布局里放一堆
//   QLabel 又会在窗口变窄时被各自压扁、看不见到底哪一段被裁掉。
//   这里自己量字绘画：段与段用分隔点隔开，放不下时在末尾画省略号，
//   不会有控件被悄悄挤没。
//
// QSS 仍然生效：paintEvent 先按 PE_Widget 画 QSS 的底色/描边（#sysInfoBar），
// 再在上面画文字。所以换配色只改 style.qss，不用动这里。
class SysInfoBar : public QWidget
{
    Q_OBJECT

public:
    explicit SysInfoBar(QWidget *parent = nullptr);

    // 版本号由页面传入（QCoreApplication::applicationVersion()），
    // 这样本控件不依赖应用单例，能单独复用/测试。
    void setVersion(const QString &version);

    void setSnapshot(const SysInfoSnapshot &snapshot);
    const SysInfoSnapshot &snapshot() const { return m_snapshot; }

    QSize sizeHint() const override;

    // 一行里的一段文字：小号灰标题 + 加粗的值。
    // 公开是为了让 .cpp 里的宽度试算函数能直接操作它（见 totalWidth）。
    struct Segment
    {
        QString caption;
        QString value;
        QColor  valueColor;
    };

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QList<Segment> buildSegments() const;

    QString         m_version;
    SysInfoSnapshot m_snapshot;
};

#endif // HMI_WIDGETS_SYSINFOBAR_H
