#ifndef CANSERVICE_H
#define CANSERVICE_H

#include "deviceservice.h"

#include <QByteArray>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QStringList>

class QSocketNotifier;
class QTimer;

// ── CAN 帧值对象 ────────────────────────────────────────────────
//
// 与 core/btdevice.h 同一个角色：观察者链上流动的「事件对象」。
// 这里留在 services/ 而不是提到 core/，因为只有 CanService 与 CanPage 用它，
// models/ 不参与；等以后有第二层要共用再往上提。
struct CanFrame
{
    quint32    id;          // 11 位标准帧 或 29 位扩展帧，都不带标志位
    bool       extended;    // true = 扩展帧（29 位 ID）
    bool       remote;      // true = 远程请求帧（RTR），data 恒为空
    QByteArray data;        // 0–8 字节

    CanFrame();
    CanFrame(quint32 frameId, bool isExtended, const QByteArray &payload,
             bool isRemote = false);

    int     dlc() const;            // data.size()，CAN2.0 上限 8
    bool    isValid() const;        // ID 落在对应位宽内、数据 ≤8
    QString idText() const;         // "123" / "18FEF100"（大写十六进制，不带 0x）
    QString dataText() const;       // "11 22 33"，远程帧返回空串

    // 与 can-utils 的 cansend 语法对齐："123#1122334455" / "18FEF100#22"
    // 远程帧用 "123#R"（candump 也用 R 表示），便于和板端命令行工具对照。
    QString toCanSendText() const;
};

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
// 所以这里直接用 PF_CAN 原始套接字 + QSocketNotifier：零额外运行期依赖，
// 枚举不看 UP 状态，收发完全由自己掌控。链路配置（位速率 / UP / 回环）
// 仍然走 `ip` 命令 —— 那是 rtnl 操作，应用层不该自己拼 netlink。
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

    // `ip -d link show dev <if>` 输出 → 快照。抽成 static 是为了能离线自检：
    // 板端实测片段的解析规则必须可回归，不能只靠上板肉眼看。
    static CanInterface parseLinkDetail(const QString &name, const QString &ipOutput);

    // ---- 链路配置（走 CommandInvoker 的组合命令，失败即中断）----
    // 顺序固定：down → type can bitrate <n> [loopback on|off] → up。
    // 位速率在 UP 状态下改不了（内核直接 -EBUSY），所以必须先 down。
    void applyConfig(const QString &name, int bitrate, bool loopback);
    void setLinkUp(const QString &name, bool up);

    // ---- 收发 ----
    bool open(const QString &name);
    void close();
    bool isOpen() const;

    bool sendFrame(const CanFrame &frame);

    // 周期发送：定时器在服务里，页面不参与，避免切页后还在发。
    void startPeriodic(int intervalMs, const CanFrame &frame);
    void stopPeriodic();
    bool isPeriodicRunning() const;

    int  rxCount() const;
    int  txCount() const;
    void resetCounters();

    void refresh() override;

signals:
    void frameReceived(const CanFrame &frame);
    void frameSent(const CanFrame &frame);
    void periodicChanged(bool running);
    void interfacesChanged(const QList<CanInterface> &interfaces);

private slots:
    void onReadable();
    void onDetailFinished(int jobId, int exitCode, int exitStatus, const QString &output);
    void onConfigFinished(const QString &description, bool ok, const QString &summary);
    void onPeriodicTick();

private:
    explicit CanService(QObject *parent = nullptr);
    ~CanService() override;

    QString publishDetail() const;

    int              m_fd;
    QSocketNotifier *m_notifier;
    QString          m_iface;           // 当前打开的接口（未打开时是「上次用的」）
    QTimer          *m_periodic;
    CanFrame         m_periodicFrame;
    int              m_detailJob;
    bool             m_configPending;   // 已排入 CommandInvoker、结果还没回
    int              m_rxCount;
    int              m_txCount;
    CanInterface     m_lastInfo;        // 选中接口的最近一次读数（位速率/回环/状态）
};

Q_DECLARE_METATYPE(CanFrame)
Q_DECLARE_METATYPE(CanInterface)

#endif // CANSERVICE_H
