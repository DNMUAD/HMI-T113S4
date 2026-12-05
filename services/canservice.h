#ifndef CANSERVICE_H
#define CANSERVICE_H

#include "canframe.h"
#include "deviceservice.h"

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

class CanWorker;
class QThread;

// 一路 CAN 接口的运行时快照。字段全部来自 sysfs 与 `ip -d link show`，
// 不缓存内核内部状态，所以刷新一次就是一次真实读数。
struct CanInterface
{
    QString name;           // awlink0 / awlink1
    // 该名字在 /sys/class/net 下真实存在。
    // 板载两路会被无条件补进候选列表（便于用户看到「应该有而没有」），
    // 因此在驱动没加载的机器上 name 有值但 present=false —— 页面的结论必须区分这两种，
    // 否则桌面 Kit 上会显示「awlink0 尚未设置位速率」，读起来像接口真的在。
    bool    present;
    bool    up;             // IFF_UP（sysfs flags bit0）
    bool    loopback;       // ctrlmode 里的 LOOPBACK
    int     bitrate;        // 0 = 还没配置过位速率
    QString state;          // ERROR-ACTIVE / ERROR-WARNING / BUS-OFF / STOPPED
    int     txErrorCounter;
    int     rxErrorCounter;

    CanInterface();

    bool    isValid() const { return !name.isEmpty(); }
    QString summary() const;        // "awlink0 · 500000 bps · UP"
};

// 板载两路 CAN（sunxi-awlink 驱动，接口名 awlink0 / awlink1）。
//
// 为什么不用 Qt SerialBus：
//   · buildroot 的 socketcan 插件靠 /sys/class/net 枚举，且**只列 IFF_UP 的接口**
//     （qt5serialbus-5.15.2/src/plugins/canbus/socketcan/socketcanbackend.cpp:145
//      的 `if (!(flags(deviceName) & DeviceIsActive)) continue;`）。
//     awlink0/1 开机默认 DOWN，插件会把它们全滤掉，页面永远「找不到接口」；
//   · 插件的 BitRateKey 走 libsocketcan，而且 applyConfigurationParameter()
//     对该分支根本没置 success（:349-354），设位速率永远返回 false，
//     上层只能拿到一句「Cannot apply parameter」；
//   · 位速率必须在接口 UP **之前**设，`ip link` 的语义也是这样
//     （net/can/dev.c:937 的 `if (dev->flags & IFF_UP) return -EBUSY;`）。
// 所以这里直接用 PF_CAN 原始套接字：零额外运行期依赖，枚举不看 UP 状态，
// 收发完全由自己掌控。链路配置（位速率 / UP / 回环）仍然走 `ip` 命令
// —— 那是 rtnl 操作，应用层不该自己拼 netlink。
//
// ── 线程模型（见 canworker.h 顶部的理由）────────────────────────
//
//   本类（GUI 线程）          工作线程
//   ├─ 枚举 / ip 命令 / 状态   CanWorker
//   ├─ 页面 API 门面          ├─ socket fd 的全部读写
//   └─ 转发信号为状态          ├─ QSocketNotifier + QTimer
//                              └─ 发送 / 周期发送
//
// 本类**不持有 fd**，也不做任何可能阻塞的系统调用。open()/sendFrame()
// 只负责投递请求，结果通过信号回来。这样即使总线满载或 TX 队列堵住，
// GUI 依然不卡。
//
// 硬件要点（原理图 RS485&CAN.pdf，详见 docs/CAN.md）：
//   · 收发器 U14 / U9 = TJA1044GTK/3Z，STB 经 R121/R120 4.7K 接地 = 正常模式，
//     没有待机控制脚，应用层不做任何模式切换；
//   · 端接是 R132/R133（CAN0）、R130/R131（CAN1）各 60.4R 串联 + C41/C40 47nF
//     中点对地的分裂端接；
//   · 对外接线在 J3 端子（CAN0 H/L = 8/9 脚，CAN1 H/L = 6/7 脚）；
//   · J14 是「CAN0/CAN1 还是触摸复位/中断 + 按键」的选择针，
//     2-3 短接才把 PB2–PB5 接到 CAN 收发器（见 docs/CAN.md 第三节）。
class CanService : public DeviceService
{
    Q_OBJECT
public:
    static CanService *instance();

    // 板端 awlink 的时钟是 24MHz（sunxi_awlink.c:697 的 priv->awlink.clock.freq），
    // bittiming_const 为 brp 2–1024 / tseg1 1–16 / tseg2 2–8 / sjw ≤4，
    // 这几个速率都能整除出干净的采样点，是现场最常用的四档。
    static QStringList bitRates();

    // ---- 文本 → 帧（页面与离线自检共用，纯函数，不碰设备）----
    // 帧 ID 接受十六进制（可带 0x）：≤0x7FF 视为标准帧，>0x7FF 视为扩展帧。
    // 显式要求扩展时，即使是小 ID 也按 29 位发（candump 会显示 8 位十六进制）。
    static bool parseFrameId(const QString &text, bool extended, quint32 *id,
                             QString *error);
    static bool parseFrameData(const QString &text, QByteArray *data,
                               QString *error);

    // ---- 接口枚举与读数 ----
    QList<CanInterface> listInterfaces() const;   // 按名字排序；只认 type=280
    QStringList         interfaceNames() const;
    QString             currentInterface() const;

    // 指定「当前正在看/配的是哪一路」。页面切换接口下拉框时调它。
    //
    // 没有这一步时，服务只能靠 open() 知道接口 —— 而「选好接口、点应用配置、
    // 还没打开套接字」是首次使用最常见的顺序，此时服务分的接口仍是空的，
    // 刷新就退回列表第一个（awlink0），状态行报「awlink0 尚未设置位速率」，
    // 看起来像配错对象或配置失败。见 canservice.cpp 的 onDetailFinished。
    void selectInterface(const QString &name);

    // 某一路接口的最近一次读数（位速率 / 回环 / UP / 状态）。
    // 按接口名各存一份 —— 两路 CAN 是独立的两条链路，位速率和回环可以不同，
    // 页面上切换接口时显示的就该是那一路自己的值，而不是上次刷到的那路。
    // 名字不在表里时返回 isValid()==false 的空快照。
    CanInterface interfaceInfo(const QString &name) const;

    // `ip -d link show dev <if>` 输出 → 快照。抽成 static 是为了能离线自检：
    // 板端实测片段的解析规则必须可回归，不能只靠上板肉眼看。
    static CanInterface parseLinkDetail(const QString &name, const QString &ipOutput);

    // ---- 链路配置（走 CommandInvoker 的组合命令，失败即中断）----
    // 顺序固定：down → type can bitrate <n> [loopback on|off] → up。
    // 位速率在 UP 状态下改不了（内核直接 -EBUSY），所以必须先 down。
    //
    // name 就是这次操作的对象，整条序列只碰它，**不会顺带动另一路**。
    // 配置期间 m_configIface 记住它，状态行显示的也是它 —— 两处必须是同一个
    // 接口，否则会出现「配 awlink1、状态行报 awlink0」这种误导。
    void applyConfig(const QString &name, int bitrate, bool loopback);
    void setLinkUp(const QString &name, bool up);

    // 最近一次 applyConfig 的目标接口名（空 = 还没配过）。
    // 用来让刷新循环与状态行看对接口，不受 open() 影响。
    QString configInterface() const;

    // ---- 过滤器（页面上「只收哪些帧」）----
    //
    // 下发给工作线程后立即对已打开的 socket 生效；未打开则记下来等 open 一起用。
    // 空列表 = 全收。规则语义见 canframe.h / canworker.h 里的说明。
    void setFilters(const QList<CanFilterRule> &filters);
    QList<CanFilterRule> filters() const;

    // ---- 收发 ----
    //
    // open() 是**异步**的：socket/bind/setsockopt 全在工作线程执行，
    // 结果由 opened 信号带回。返回值只表示「请求已提交」，不代表已打开。
    // 需要「是否已打开」请读 isOpen()（由 worker 的 opened 信号维护）
    // 或订阅 StatusBus 的 can 状态。
    void open(const QString &name);
    void close();
    bool isOpen() const;

    // 发帧同样异步：只投递请求，真正的 write() 在工作线程。
    // 失败通过日志与 sendFailed 信号上报，不占用调用方。
    void sendFrame(const CanFrame &frame);

    // 周期发送：定时器在工作线程里，页面不参与，避免切页后还在发。
    void startPeriodic(int intervalMs, const CanFrame &frame);
    void stopPeriodic();
    bool isPeriodicRunning() const;

    int  rxCount() const;
    int  txCount() const;
    void resetCounters();

    // 工作线程句柄，仅供自检/诊断使用（--can-selftest 要证明 fd 的宿主
    // 确实不是 GUI 线程）。业务代码不需要它。
    QThread *workerThread() const;

    void refresh() override;

signals:
    void frameReceived(const CanFrame &frame);
    void frameSent(const CanFrame &frame);
    void sendFailed(const QString &reason);
    void opened(const QString &iface, bool ok, const QString &error);
    void periodicChanged(bool running);
    void interfacesChanged(const QList<CanInterface> &interfaces);

    // GUI → 工作线程的请求（跨线程自动排队；不要在外部 emit 这些）
    void requestOpen(const QString &iface, const QList<CanFilterRule> &filters);
    void requestClose();
    void requestSetFilters(const QList<CanFilterRule> &filters);
    void requestSend(const CanFrame &frame);
    void requestStartPeriodic(int intervalMs, const CanFrame &frame);
    void requestStopPeriodic();
    void requestResetCounters();
    void requestShutdown();

private slots:
    void onDetailFinished(int jobId, int exitCode, int exitStatus, const QString &output);
    void onConfigFinished(const QString &description, bool ok, const QString &summary);
    void onWorkerOpened(const QString &iface, bool ok, const QString &error);
    void onWorkerClosed(const QString &iface);
    void onWorkerCounters(int rx, int tx);
    void onWorkerLog(const QString &text, int level);

private:
    explicit CanService(QObject *parent = nullptr);
    ~CanService() override;

    void startWorker();
    QString publishDetail() const;

    QThread    *m_thread;
    CanWorker  *m_worker;

    QString     m_iface;            // 当前（或上次）用的接口
    QList<CanFilterRule> m_filters;
    bool        m_open;             // 由 worker 的 opened/closed 信号维护
    bool        m_periodic;
    int         m_rxCount;          // 由 worker 推上来，GUI 只读
    int         m_txCount;
    int         m_detailJob;
    bool        m_configPending;    // 已排入 CommandInvoker、结果还没回
    int         m_configBitrate;    // 本次配置期望的位速率（回读校验用）
    bool        m_configLoopback;   // 本次配置期望的回环态
    // 待回读校验标记：配置命令跑完后 refresh() 是异步的，期望值与内核读数
    // 要等下一次 `ip -d link` 回来才能比，所以这个标记跨两步存活。
    bool        m_configVerify;
    QString     m_configIface;      // 最近一次 applyConfig 的目标（空 = 未配置过）
    CanInterface m_lastInfo;        // 「当前关注」那一路的最近一次读数
    // 每一路各自的最近一次读数（键 = 接口名）。m_lastInfo 是它的一个视图，
    // 避免「切到 awlink1 后看到 awlink0 的位速率」。
    QHash<QString, CanInterface> m_infos;
};

Q_DECLARE_METATYPE(CanInterface)

// CanFrame / CanFilterRule 与其容器由 canframe.h 注册

#endif // CANSERVICE_H
