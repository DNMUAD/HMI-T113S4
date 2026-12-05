#ifndef CANWORKER_H
#define CANWORKER_H

#include <QList>
#include <QObject>
#include <QString>

#include "canframe.h"

class QSocketNotifier;
class QTimer;

// 跑在工作线程里的 CAN 宿主：持有 socket fd、QSocketNotifier 与周期定时器。
//
// ── 为什么这些必须挪到工作线程 ───────────────────────────────────
//
// 按 qt-general-dev 的硬规则「业务不能卡界面」，CAN 的三条路径都要盘一遍：
//
//   · write()（发帧）**不是**无阻塞的。sunxi_awlink 的 ndo_start_xmit 里有
//     200 次 udelay(50) 的轮询等 TBUF 就绪（sunxi_awlink.c:277-293），
//     最长约 10ms 卡住调用线程；TX 队列满时内核还会再排队。
//     留在 GUI 线程，连发几帧就是肉眼可见的顿挫。
//   · recv() 尽管用了 MSG_DONTWAIT，但一次回调要读多少帧取决于总线流量。
//     250kbps 满载时一帧约 0.5ms，一批读下来同样占用 GUI 线程。
//   · open() 的 socket()/bind()/setsockopt() 是系统调用；接口刚被
//     `ip link` 改动过时 bind() 可能等待。
//
// 所以 fd 的整个生命周期（创建、读、写、关闭）都收在这条线程里，
// 不加锁也不需要锁：谁创建谁使用，别的线程只通过信号槽投递请求。
//
// ── 事件方向 ─────────────────────────────────────────────────────
//
//   本类信号 → 队列投递 → CanService（GUI 线程）
//
// 跨线程 emit 是安全的：Qt 的 AutoConnection 会按「发送线程 != 接收对象线程」
// 判成 QueuedConnection，postEvent 自身线程安全。前提是参数类型已
// qRegisterMetaType —— CanFrame / CanFilterRule / QList<CanFilterRule>
// 在 CanService 构造时统一注册。
class CanWorker : public QObject
{
    Q_OBJECT
public:
    explicit CanWorker(QObject *parent = nullptr);
    ~CanWorker() override;

public slots:
    // 打开 socket。结果由 opened 信号带回：调用方在 GUI 线程，不能同步等。
    void open(const QString &iface, const QList<CanFilterRule> &filters);
    void close();

    // 更新过滤器。接口已打开时立即生效；未打开则记下来，等 open 时一起用。
    void setFilters(const QList<CanFilterRule> &filters);

    void sendFrame(const CanFrame &frame);
    void startPeriodic(int intervalMs, const CanFrame &frame);
    void stopPeriodic();

    // 计数归零。必须在工作线程做：计数在 onReadable()/sendFrame() 里 ++，
    // GUI 线程直接改就是数据竞争（哪怕只是 int，读写撕裂在不同架构上表现不同）。
    void resetCounters();

    // 线程退出前调用：停定时器、关 fd。必须在这条线程上执行。
    void shutdown();

signals:
    void opened(const QString &iface, bool ok, const QString &error);
    void closed(const QString &iface);
    void frameReceived(const CanFrame &frame);
    void frameSent(const CanFrame &frame);
    void sendFailed(const QString &reason);
    void periodicChanged(bool running);
    // 计数在主线程也要显示，但只有 worker 知道真实数字，所以推上去。
    void countersChanged(int rx, int tx);
    void log(const QString &text, int level);        // 0=Info 1=Warn 2=Error 3=Ok

private slots:
    void onReadable();
    void onPeriodicTick();

private:
    bool applyFilters();
    void closeSocket();
    void emitLog(const QString &text, int level);

    int                  m_fd;
    QSocketNotifier     *m_notifier;
    QTimer              *m_periodic;
    QString              m_iface;
    QList<CanFilterRule> m_filters;
    CanFrame             m_periodicFrame;
    int                  m_rxCount;
    int                  m_txCount;
    bool                 m_shutdown;
};

#endif // CANWORKER_H
