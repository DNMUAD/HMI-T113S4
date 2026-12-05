#include "canservice.h"
#include "canworker.h"
#include "command.h"
#include "commandinvoker.h"
#include "logpanel.h"
#include "processrunner.h"
#include "serviceregistry.h"
#include "singleton.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QThread>

#include <cstring>

// 本文件**不再**直接包含 <linux/can.h>：fd 的一切操作都在 canworker.cpp 里。
// GUI 侧只做枚举（读 sysfs）、配置（跑 ip 命令）与状态汇总，全是跨平台代码。

namespace {

// 板端 awlink 的两个固定接口名（board.dts 的 awlink0/awlink1 节点，
// 驱动里 strcpy(dev->name, "awlink%d")，%d 来自节点的 id 属性）。
// 和 RS485 的 /dev/ttyS2 同一个思路：/sys 下没枚举到也照样列出来，
// 让用户在页面上直接看到「应该有而没有」，好判断是驱动没加载还是名字改了。
const char *const kOnboardIfaces[] = { "awlink0", "awlink1" };

const int kOnboardIfaceCount = int(sizeof(kOnboardIfaces) / sizeof(kOnboardIfaces[0]));

// ARPHRD_CAN 的数值（include/uapi/linux/if_arp.h:56，内核在
// drivers/net/can/dev.c:628 设 dev->type = ARPHRD_CAN）。
// 写成字面量而不是引用宏：本文件要在桌面 Windows Kit 上也编得过，
// 那里没有 <linux/if_arp.h>，而这个数值是内核 ABI 的一部分，不会变。
const int kCanType = 280;

// IFF_UP：与 <net/if.h> 的 IFF_UP 同值。sysfs 的 flags 是十六进制文本，
// 这里只取最低位判断「接口是否被 ip link set up 过」。
const quint32 kIffUp = 0x1;

QString readSysfs(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromUtf8(f.readAll()).trimmed();
}

// sysfs 里的 /sys/class/net/<name>/type 是十进制文本（"280"）。
// 用十进制解析而不是十六进制：这个文件是 unsigned short 的 %u 打印。
int ifaceType(const QString &name)
{
    bool ok = false;
    const int type = readSysfs(QStringLiteral("/sys/class/net/%1/type").arg(name)).toInt(&ok);
    return ok ? type : -1;
}

quint32 ifaceFlags(const QString &name)
{
    bool ok = false;
    const quint32 flags = readSysfs(QStringLiteral("/sys/class/net/%1/flags").arg(name))
                              .toUInt(&ok, 16);          // sysfs 里是 0x1003 这种带前缀的十六进制
    return ok ? flags : 0;
}

} // namespace

// ───────────────────────────── CanFrame ─────────────────────────────

CanFrame::CanFrame()
    : id(0)
    , extended(false)
    , remote(false)
{
}

CanFrame::CanFrame(quint32 frameId, bool isExtended, const QByteArray &payload, bool isRemote)
    : id(frameId)
    , extended(isExtended)
    , remote(isRemote)
    , data(isRemote ? QByteArray() : payload)
{
}

int CanFrame::dlc() const
{
    return data.size();
}

bool CanFrame::isValid() const
{
    const quint32 limit = extended ? 0x1FFFFFFFU : 0x7FFU;
    if (id > limit)
        return false;
    if (!remote && data.size() > 8)
        return false;
    return true;
}

QString CanFrame::idText() const
{
    // can-utils 的显示习惯：标准帧 3 位十六进制（123），扩展帧 8 位（18FEF100）。
    // 位数本身就是「这是哪种帧」的视觉提示，比额外画一列类型更好读。
    return extended ? QStringLiteral("%1").arg(id, 8, 16, QLatin1Char('0')).toUpper()
                    : QStringLiteral("%1").arg(id, 3, 16, QLatin1Char('0')).toUpper();
}

QString CanFrame::dataText() const
{
    if (remote)
        return QString();
    QStringList bytes;
    for (int i = 0; i < data.size(); ++i)
        bytes << QStringLiteral("%1").arg(static_cast<quint8>(data.at(i)), 2, 16, QLatin1Char('0'))
                                    .toUpper();
    return bytes.join(QLatin1Char(' '));
}

QString CanFrame::toCanSendText() const
{
    if (remote)
        return idText() + QStringLiteral("#R");
    QString hex;
    for (int i = 0; i < data.size(); ++i)
        hex += QStringLiteral("%1").arg(static_cast<quint8>(data.at(i)), 2, 16, QLatin1Char('0'))
                                  .toUpper();
    return idText() + QLatin1Char('#') + hex;
}

// ──────────────────────────── CanInterface ──────────────────────────

CanInterface::CanInterface()
    : present(false)
    , up(false)
    , loopback(false)
    , bitrate(0)
    , txErrorCounter(0)
    , rxErrorCounter(0)
{
}

QString CanInterface::summary() const
{
    if (!isValid())
        return QString();

    // 结构体不是 QObject，取不到成员 tr()，用 QObject::tr 的上下文。
    // 文案与页面共用同一套说法，两处不会各写一份。
    if (!present)
        return QObject::tr("%1 不存在（内核未加载 awlink 驱动？）").arg(name);

    QStringList parts;
    parts << name;
    // bitrate 为 0 要说清「还没配」，不能显示成 "0 bps"：
    // sunxi-awlink 在没设位速率时 open_candev() 直接 -EINVAL
    // （drivers/net/can/dev.c 的 open_candev），表现是 `ip link set up` 失败，
    // 用户会以为是驱动坏了。
    parts << (bitrate > 0 ? QObject::tr("%1 bps").arg(bitrate) : QObject::tr("未设位速率"));
    if (loopback)
        parts << QObject::tr("回环");
    parts << (up ? QStringLiteral("UP") : QStringLiteral("DOWN"));
    if (!state.isEmpty() && state != QStringLiteral("STOPPED"))
        parts << state;
    return parts.join(QStringLiteral(" · "));
}

// ──────────────────────────── CanService ────────────────────────────

CanService *CanService::instance()
{
    return hmi::singleton<CanService>([]() { return new CanService; });
}

CanService::CanService(QObject *parent)
    : DeviceService(QStringLiteral("can"), QObject::tr("CAN"), 0, parent)
    , m_thread(nullptr)
    , m_worker(nullptr)
    , m_open(false)
    , m_periodic(false)
    , m_rxCount(0)
    , m_txCount(0)
    , m_detailJob(-1)
    , m_configPending(false)
    , m_configBitrate(0)
    , m_configLoopback(false)
{

    // 跨线程信号要传自定义类型，必须先注册。漏注册的表现是 Qt 打印
    // "Cannot queue arguments of type ..." 并**静默丢弃**整个 queued 调用
    // —— 帧收不到、日志不出现，但没有任何报错指向这里。
    qRegisterMetaType<CanFrame>("CanFrame");
    qRegisterMetaType<CanFilterRule>("CanFilterRule");
    qRegisterMetaType<QList<CanFilterRule> >("QList<CanFilterRule>");
    qRegisterMetaType<CanInterface>("CanInterface");

    startWorker();

    connect(ProcessRunner::instance(), &ProcessRunner::finished,
            this, &CanService::onDetailFinished);
    connect(CommandInvoker::instance(), &CommandInvoker::sequenceFinished,
            this, &CanService::onConfigFinished);
}

CanService::~CanService()
{
    if (!m_thread)
        return;

    // 关闭顺序（qt-threading 的关停约定）：
    //   1) 先在**工作线程**上跑 shutdown（关 fd、停定时器）——
    //      直接 quit() 会让 fd 留在那条线程之外，析构顺序就不可控了；
    //   2) 再 quit() 让事件循环退出；
    //   3) wait() 阻塞到线程真的结束。这里是启动期退出的唯一等待，
    //      有界（3s）且发生在程序收尾，不在事件循环里，可接受。
    emit requestShutdown();
    m_thread->quit();
    if (!m_thread->wait(3000)) {
        LogPanel::post(QStringLiteral("CAN 工作线程未在 3s 内退出，强制终止"),
                       LogPanel::Warn);
        m_thread->terminate();
        m_thread->wait(1000);
    }
}

QStringList CanService::bitRates()
{
    // 24MHz / brp 2..1024 能整除出<tseg1+tseg2+1> 的速率很多，这四档是现场最常用的，
    // 也是文章里验证过的那一档（500000）与工业常见的 125k/250k/1M。
    return QStringList() << QStringLiteral("125000") << QStringLiteral("250000")
                         << QStringLiteral("500000") << QStringLiteral("1000000");
}

bool CanService::parseFrameId(const QString &text, bool extended, quint32 *id, QString *error)
{
    if (id)
        *id = 0;
    QString raw = text.trimmed();
    if (raw.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
        raw = raw.mid(2);
    raw = raw.remove(QLatin1Char(' '));

    if (raw.isEmpty()) {
        if (error)
            *error = tr("帧 ID 为空");
        return false;
    }

    bool ok = false;
    const quint32 value = raw.toUInt(&ok, 16);
    if (!ok) {
        if (error)
            *error = tr("帧 ID 不是合法的十六进制: %1").arg(text.trimmed());
        return false;
    }

    const quint32 limit = extended ? 0x1FFFFFFFU : 0x7FFU;
    if (value > limit) {
        if (error) {
            *error = extended
                     ? tr("扩展帧 ID 上限 0x1FFFFFFF，收到 %1").arg(value, 0, 16)
                     : tr("标准帧 ID 上限 0x7FF，%1 需要按扩展帧发送").arg(raw.toUpper());
        }
        return false;
    }

    if (id)
        *id = value;
    return true;
}

bool CanService::parseFrameData(const QString &text, QByteArray *data, QString *error)
{
    if (data)
        data->clear();

    // 分隔符有四种来源：can-utils 的 "11.22.33"、candump 的 "11 22 33"、
    // 手输常写的 "11,22,33"，以及不间断的 "112233"。统一先去掉分隔符再按两位切，
    // 于是这四种写法都成立，用户不必记格式。
    QString compact = text.trimmed();
    compact.remove(QLatin1Char(' '));
    compact.remove(QLatin1Char('.'));
    compact.remove(QLatin1Char(','));
    compact.remove(QLatin1Char('-'));

    if (compact.isEmpty()) {
        // 空数据是合法的 CAN 帧（DLC=0），不算错误。
        return true;
    }
    if (compact.size() % 2 != 0) {
        if (error)
            *error = tr("数据字节数不完整（十六进制位数为奇数）: %1").arg(text.trimmed());
        return false;
    }
    if (compact.size() / 2 > 8) {
        if (error)
            *error = tr("CAN2.0 一帧最多 8 字节，收到 %1 字节").arg(compact.size() / 2);
        return false;
    }

    static const QRegularExpression hexOnly(QStringLiteral("^[0-9A-Fa-f]+$"));
    if (!hexOnly.match(compact).hasMatch()) {
        if (error)
            *error = tr("数据里含非十六进制字符: %1").arg(text.trimmed());
        return false;
    }

    QByteArray bytes;
    for (int i = 0; i < compact.size(); i += 2) {
        bool ok = false;
        const int value = compact.mid(i, 2).toInt(&ok, 16);
        if (!ok) {
            if (error)
                *error = tr("数据解析失败: %1").arg(compact.mid(i, 2));
            return false;
        }
        bytes.append(static_cast<char>(value));
    }

    if (data)
        *data = bytes;
    return true;
}

CanInterface CanService::parseLinkDetail(const QString &name, const QString &ipOutput)
{
    CanInterface info;
    info.name = name;

    // `ip -d link show` 一次输出所有接口，每个接口一段：段首是 "N: <name>: <FLAGS> ..."，
    // 后续行都是缩进。按段首切分，找到名字匹配的那段；只查单个接口时
    // （`ip -d link show dev awlink0`）输出只有一段，同样能命中。
    const QStringList lines = ipOutput.split(QLatin1Char('\n'));
    QString block;
    bool found = false;
    static const QRegularExpression headerRx(QStringLiteral("^\\d+:\\s+([^:@\\s]+)"));
    for (const QString &line : lines) {
        const QRegularExpressionMatch m = headerRx.match(line);
        if (m.hasMatch()) {
            if (found)
                break;                       // 下一段开始，当前段结束
            if (m.captured(1) == name) {
                found = true;
                block = line + QLatin1Char('\n');
            }
            continue;
        }
        if (found)
            block += line + QLatin1Char('\n');
    }

    if (!found)
        return info;                         // 接口不在输出里 → 只留名字，其余保持默认

    info.present = true;

    // flags 段：`<NOARP,UP,LOWER_UP>`。必须按逗号切开逐项比 "UP"，
    // 直接 contains("UP") 会被 LOWER_UP 命中，把 DOWN 的接口判成 UP。
    static const QRegularExpression flagsRx(QStringLiteral("<([^>]*)>"));
    const QRegularExpressionMatch fm = flagsRx.match(block);
    if (fm.hasMatch()) {
        const QStringList tokens = fm.captured(1).split(QLatin1Char(','));
        info.up = tokens.contains(QStringLiteral("UP"));
    }

    // ctrlmode / state / berr-counter 三样都在**同一行**上，而且这一行以 `can ` 开头
    // （iproute2 ipaddress.c:247 先 print_nl() + "    can "，再调 iplink_can.c 的
    // can_print_opt 依次打印 ctrlmode、state、berr-counter）。
    //
    // 关键坑：接口头那一行里也有 `state UNKNOWN` —— 那是 netdev 的 operstate，
    // **不是** CAN 控制器的状态。之前用全块匹配 state 就抓成了 UNKNOWN，
    // 自检里 awlink0 明明写着 ERROR-ACTIVE 却判失败。所以必须先定位到 can 行。
    // 只认「以 can 起头、后面紧跟空格或 <」的那一行。
    // 不能只判 startsWith("can")：接口头那行是 `1: lo: <LOOPBACK,UP,...>`，
    // 而 lo 这一段本身也会被切进来 —— 用宽松匹配会把它当成 CAN 行，
    // 于是把 LOOPBACK 读成 CAN 的回环（自检里 awlink0 就被 lo 的
    // `<LOOPBACK,UP,LOWER_UP>` 污染过）。真正的 CAN 行由 iproute2 打头，
    // 形如 `    can <LOOPBACK,BERR-REPORTING> state ERROR-ACTIVE ...`
    // 或没有 ctrlmode 时的 `    can state STOPPED ...`。
    QString canLine;
    const QStringList blockLines = block.split(QLatin1Char('\n'));
    for (const QString &line : blockLines) {
        const QString trimmed = line.trimmed();
        if (trimmed == QStringLiteral("can")
                || trimmed.startsWith(QStringLiteral("can "))
                || trimmed.startsWith(QStringLiteral("can<"))) {
            canLine = trimmed;
            break;
        }
    }

    if (!canLine.isEmpty()) {
        // ctrlmode：`<LOOPBACK,BERR-REPORTING>`，多个模式逗号分隔。
        // 回环是驱动侧 CAN_CTRLMODE_LOOPBACK —— 发帧时走 SELF_RCV_REQ 而不是
        // TRANS_REQ（sunxi_awlink.c:318-320）。
        static const QRegularExpression cmRx(QStringLiteral("<([^>]*)>"));
        const QRegularExpressionMatch cm = cmRx.match(canLine);
        if (cm.hasMatch()) {
            const QStringList modes = cm.captured(1).split(QLatin1Char(','));
            info.loopback = modes.contains(QStringLiteral("LOOPBACK"));
        }

        static const QRegularExpression stateRx(QStringLiteral("\\bstate\\s+([A-Z][A-Z-]*)"));
        const QRegularExpressionMatch sm = stateRx.match(canLine);
        if (sm.hasMatch())
            info.state = sm.captured(1);

        static const QRegularExpression berrRx(
            QStringLiteral("\\(berr-counter\\s+tx\\s+(\\d+)\\s+rx\\s+(\\d+)\\)"));
        const QRegularExpressionMatch bm = berrRx.match(canLine);
        if (bm.hasMatch()) {
            info.txErrorCounter = bm.captured(1).toInt();
            info.rxErrorCounter = bm.captured(2).toInt();
        }
    }

    // 位速率在后面的续行里：`	  bitrate 500000 sample-point 0.875`。
    // 没配过位速率时这一行整体不存在（dev.c 的 can_fill_info 只在
    // priv->bittiming.bitrate 非 0 时才填 IFLA_CAN_BITTIMING），
    // 所以解析不到就是「还没配」，保留 0 让 summary() 说清楚。
    // 注意用 \bbitrate 而不是 bitrate：bitrate_const 那行里也有 "bitrate"，
    // 但它是 "\n\t  bitrate %u \n\t     [" 前缀，同样以 bitrate 开头，
    // 且只在内核给了 bitrate_const 时才出现（awlink 没给），
    // 加 \b 与「取第一个匹配」足以覆盖实际输出。
    static const QRegularExpression bitrateRx(QStringLiteral("\\bbitrate\\s+(\\d+)"));
    const QRegularExpressionMatch rm = bitrateRx.match(block);
    if (rm.hasMatch())
        info.bitrate = rm.captured(1).toInt();

    return info;
}

QList<CanInterface> CanService::listInterfaces() const
{
    QList<CanInterface> result;
    QList<QString> names;

    // 系统里真实存在的 CAN 设备。不按 IFF_UP 过滤 —— 这正是放弃 Qt SerialBus 的原因
    // （socketcanbackend.cpp:145 会把 DOWN 的接口全滤掉，awlink 开机就是 DOWN）。
    const QDir netDir(QStringLiteral("/sys/class/net"));
    const QStringList entries = netDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : entries) {
        if (ifaceType(name) == kCanType)
            names << name;
    }

    // 板载两路无条件补进列表，顺序固定在前面，和其它页面的做法一致。
    for (int i = kOnboardIfaceCount - 1; i >= 0; --i) {
        const QString name = QString::fromLatin1(kOnboardIfaces[i]);
        if (!names.contains(name))
            names.prepend(name);
    }

    for (const QString &name : names) {
        CanInterface info;
        info.name = name;
        // 只有真的在 /sys/class/net 下出现过的才算 present；
        // 被无条件补进来的板载名字保持 false。
        info.present = entries.contains(name);
        // UP 位始终来自 sysfs：这是最便宜且永远最新的一手读数，
        // 不能用上次 `ip -d link` 的缓存顶替（用户可能刚在别的终端 set down 过）。
        info.up = (ifaceFlags(name) & kIffUp) != 0;
        // 位速率 / 回环 / 状态只能问内核（rtnl 属性，sysfs 里没有），
        // 由 refresh() 的 `ip -d link show` 填。这里先带上上次读到的值，
        // 避免页面上刚显示的位速率在下一轮枚举时退回「未知」再跳回来。
        if (!m_lastInfo.name.isEmpty() && m_lastInfo.name == name) {
            info.bitrate = m_lastInfo.bitrate;
            info.loopback = m_lastInfo.loopback;
            info.state = m_lastInfo.state;
            info.txErrorCounter = m_lastInfo.txErrorCounter;
            info.rxErrorCounter = m_lastInfo.rxErrorCounter;
        }
        result << info;
    }

    return result;
}

QStringList CanService::interfaceNames() const
{
    QStringList names;
    const QList<CanInterface> list = listInterfaces();
    for (const CanInterface &info : list)
        names << info.name;
    return names;
}

QString CanService::currentInterface() const
{
    return m_iface;
}

CanInterface CanService::interfaceInfo(const QString &name) const
{
    return m_infos.value(name, CanInterface());
}

void CanService::selectInterface(const QString &name)
{
    if (name == m_configIface)
        return;
    m_configIface = name;
    // 立刻用已知快照刷新一次状态行，不必等下一轮 `ip -d link`
    // （那个是异步的，中间会有几百毫秒仍显示旧接口的结论）。
    if (m_infos.contains(name)) {
        m_lastInfo = m_infos.value(name);
        if (!isOpen())
            publish(DeviceOff, m_lastInfo.summary());
    }
}

void CanService::refresh()
{
    if (m_detailJob >= 0)
        return;                              // 上一次还没回来，别堆命令

    m_detailJob = ProcessRunner::instance()->run(
        QStringLiteral("ip"),
        QStringList() << QStringLiteral("-d") << QStringLiteral("link")
                      << QStringLiteral("show"));
}

void CanService::onDetailFinished(int jobId, int exitCode, int, const QString &output)
{
    if (jobId != m_detailJob)
        return;
    m_detailJob = -1;

    if (exitCode != 0) {
        publish(DeviceError, tr("读取接口信息失败"));
        return;
    }

    QList<CanInterface> list = listInterfaces();
    for (int i = 0; i < list.size(); ++i) {
        const CanInterface parsed = parseLinkDetail(list.at(i).name, output);
        if (!parsed.isValid())
            continue;
        list[i] = parsed;
    }

    // 当前接口的快照单独留一份，summary() / 状态行用它。
    //
    // 看哪个接口的顺序：选中/正在配置的那个 → 列表第一个。
    //
    // 这里原来写的是 `m_iface.isEmpty() ? list.first() : m_iface`，
    // 而 m_iface 只在 open() 里才被赋值 —— 于是「选 awlink1 点应用配置、
    // 但还没打开套接字」时 m_iface 仍是空的，m_lastInfo 取到了列表第一个
    // awlink0（板载候选按 awlink0/awlink1 补入），状态行就报
    // 「awlink0 尚未设置位速率」，读起来像是配置失败、配错了对象。
    // 实际 `ip link set` 动的是 awlink1。这是本轮用户报的问题一。
    const QString wanted = !m_configIface.isEmpty()
                           ? m_configIface
                           : (m_iface.isEmpty()
                              ? (list.isEmpty() ? QString() : list.first().name)
                              : m_iface);
    // 每一路各存一份：两路独立，位速率/回环可以不同，页面切接口时
    // 必须读到那一路自己的值（见 canservice.h 的 interfaceInfo 说明）。
    m_infos.clear();
    for (const CanInterface &info : list)
        m_infos.insert(info.name, info);

    m_lastInfo = m_infos.contains(wanted) ? m_infos.value(wanted) : CanInterface();

    emit interfacesChanged(list);

    // ── 配置回读校验 ──
    // 只有真正拿到目标接口的读数才比：接口不存在时 m_lastInfo 是空快照，
    // 拿它比会误报「位速率没生效」。
    if (m_configVerify) {
        m_configVerify = false;
        if (m_lastInfo.isValid() && m_lastInfo.present) {
            const bool rateOk = (m_lastInfo.bitrate == m_configBitrate);
            const bool loopOk = (m_lastInfo.loopback == m_configLoopback);
            if (!rateOk || !loopOk) {
                QStringList diffs;
                if (!rateOk)
                    diffs << tr("位速率期望 %1，实际 %2")
                             .arg(m_configBitrate)
                             .arg(m_lastInfo.bitrate > 0
                                  ? QString::number(m_lastInfo.bitrate)
                                  : tr("未设置"));
                if (!loopOk)
                    diffs << tr("回环期望 %1，实际 %2")
                             .arg(m_configLoopback ? tr("开") : tr("关"))
                             .arg(m_lastInfo.loopback ? tr("开") : tr("关"));
                publish(DeviceError, tr("%1 配置未生效：%2")
                        .arg(m_lastInfo.name, diffs.join(QStringLiteral("；"))));
                return;
            }
            // 位速率与回环都对上了 = **链路层**配好了。
            //
            // 但「链路层就绪」不等于「本程序能收发」：
            //   · 接口 UP      = `ip link set up` 成功，内核开始处理总线电平；
            //   · 套接字已打开 = socket(PF_CAN) + bind 成功，才能收帧、发帧。
            // 这两个概念被同一个状态码顶替过一次，症状是：点「应用配置」后
            // 接口自动启动了、看起来一切正常，点「发送一帧」却提示
            // 「CAN 未打开，发送取消」；必须先「关闭」再「打开接口」才行。
            // 原因是这里当时发的是 `m_lastInfo.up ? DeviceReady : DeviceOff`，
            // 页面又从 DeviceReady 反推「已打开」，于是发送按钮被误点亮，
            // 而 CanService::m_open 仍是 false（worker 没建 socket），
            // sendFrame() 一进门就拦掉。
            //
            // 现在的处理：回读通过就顺手把套接字开起来，让「应用配置」真正
            // 达到「配好即可用」。状态码不在这里推断 —— open() 内部发
            // DeviceBusy，随后 onWorkerOpened() 按套接字的真实结果发
            // DeviceReady 或 DeviceError。
            if (!m_lastInfo.up) {
                // 位速率对上了但接口没起来。此时 bind 仍会成功（内核允许对
                // DOWN 的接口 bind），可收不到任何帧 —— 与其让用户以为开了，
                // 不如明确说没起来。
                publish(DeviceError,
                        tr("%1 位速率已配置，但接口未启动（检查内核日志）")
                        .arg(m_lastInfo.name));
                return;
            }

            LogPanel::post(tr("CAN %1 已配置 %2 bps%3，正在打开套接字")
                           .arg(m_lastInfo.name)
                           .arg(m_lastInfo.bitrate)
                           .arg(m_lastInfo.loopback ? tr(" · 回环") : QString()),
                           LogPanel::Ok);
            open(m_lastInfo.name);
            return;
        }
    }

    if (isOpen()) {
        publish(DeviceReady, publishDetail());
        return;
    }

    // 未打开时给出「能看出问题」的结论，而不是笼统的「就绪」：
    // 接口在但没配位速率 → 明确说「尚未设置位速率」，因为此时 `ip link set up` 必然失败。
    // 注意按 present 判，不按列表是否为空：桌面 Kit 与「驱动没加载」的板子上，
    // awlink0/1 只是被补进来的候选名字，不能据此说「接口在」。
    bool anyPresent = false;
    for (const CanInterface &info : list)
        anyPresent = anyPresent || info.present;

    if (!anyPresent) {
        publish(DeviceError, tr("未发现 CAN 接口（内核未开 CONFIG_CAN/AWLINK_SUN8I？）"));
        return;
    }
    if (m_lastInfo.isValid() && !m_lastInfo.present)
        publish(DeviceError, tr("%1 不存在").arg(m_lastInfo.name));
    else if (m_lastInfo.isValid() && m_lastInfo.bitrate <= 0)
        publish(DeviceOff, tr("%1 尚未设置位速率").arg(m_lastInfo.name));
    else if (m_lastInfo.isValid())
        publish(DeviceOff, tr("%1 %2").arg(m_lastInfo.name,
                                          m_lastInfo.up ? tr("已启动") : tr("未启动")));
    else
        publish(DeviceOff, tr("%1 个 CAN 接口").arg(list.size()));
}

QString CanService::publishDetail() const
{
    QStringList parts;
    // 打开着就报套接字绑定的那一路（那才是数据真正走的接口）；
    // 没打开但配置过，报配置目标 —— 两个名字一致时不会看出区别，
    // 不一致时（比如刚 open 了 awlink1 又去配 awlink0）必须报正在用的那个。
    parts << (!m_iface.isEmpty() ? m_iface : m_configIface);
    if (m_lastInfo.bitrate > 0)
        parts << tr("%1 bps").arg(m_lastInfo.bitrate);
    if (m_lastInfo.loopback)
        parts << tr("回环");
    parts << tr("RX %1 / TX %2").arg(m_rxCount).arg(m_txCount);
    return parts.join(QStringLiteral(" · "));
}

void CanService::applyConfig(const QString &name, int bitrate, bool loopback)
{
    if (name.isEmpty()) {
        publish(DeviceError, tr("接口为空"));
        return;
    }
    if (bitrate <= 0) {
        publish(DeviceError, tr("位速率必须大于 0"));
        return;
    }
    if (m_configPending) {
        LogPanel::post(QStringLiteral("CAN 已有配置动作在执行，忽略本次请求"), LogPanel::Warn);
        return;
    }

    // 记住这次要配的是谁、配成什么。之后的状态行、刷新取快照都以它为准，
    // 不再退回「列表第一个」（那是 awlink0，用户根本没选它）。
    // 期望值用来回读校验：`ip link set` 在参数不被驱动接受时**仍然 exit 0**
    // （例如驱动不支持某个 ctrlmode），只看退出码会误报「配置成功」。
    m_configIface = name;
    m_configBitrate = bitrate;
    m_configLoopback = loopback;

    // 顺序不能变：位速率和 ctrlmode 在内核里都要求接口先 DOWN
    // （drivers/net/can/dev.c:937 与 :978 的 `if (dev->flags & IFF_UP) return -EBUSY;`）。
    // 这也是文章里那句「需要设置完成 awlink 接口速度才能使能 awlink 接口」的内核原因：
    // sunxi-awlink 在 ndo_open() 里才把 bittiming 写进寄存器
    // （sunxi_awlink.c:206-208 的 awlink_asm_start + set_bittiming），
    // 并且 open_candev() 在位速率为 0 时直接返回 -EINVAL。
    CommandSpec setSpec(QStringLiteral("ip"));
    setSpec.args(QStringList() << QStringLiteral("link") << QStringLiteral("set") << name
                               << QStringLiteral("type") << QStringLiteral("can")
                               << QStringLiteral("bitrate") << QString::number(bitrate)
                               << QStringLiteral("loopback")
                               << (loopback ? QStringLiteral("on") : QStringLiteral("off")));

    CommandSequence *sequence = new CommandSequence(tr("CAN 配置 %1 @ %2").arg(name).arg(bitrate));
    sequence->add(new ShellCommand(CommandSpec(QStringLiteral("ip"))
                                   .args(QStringList() << QStringLiteral("link")
                                                       << QStringLiteral("set") << name
                                                       << QStringLiteral("down")),
                                   tr("接口 DOWN（改位速率的前提）")))
            ->add(new ShellCommand(setSpec, tr("设位速率 %1").arg(bitrate)))
            ->add(new ShellCommand(CommandSpec(QStringLiteral("ip"))
                                   .args(QStringList() << QStringLiteral("link")
                                                       << QStringLiteral("set") << name
                                                       << QStringLiteral("up")),
                                   tr("接口 UP")));

    // 位速率必须在 UP 之前落地，所以这条序列不能和别的硬件动作并行。
    // 交给 CommandInvoker 串行排队，与 ETH「一键联网」共用同一条队列。
    publish(DeviceBusy, tr("配置 %1 @ %2").arg(name).arg(bitrate));
    m_configPending = true;
    CommandInvoker::instance()->enqueue(sequence);
}

void CanService::onConfigFinished(const QString &description, bool ok, const QString &summary)
{
    if (!m_configPending)
        return;
    // CommandInvoker 的汇报是全局的，需要按描述过滤出自己这条。
    // 前缀带空格，避免以后出现 "CANFD ..." 之类同前缀描述被误认。
    if (!description.startsWith(QStringLiteral("CAN ")))
        return;

    m_configPending = false;

    if (!ok) {
        m_configVerify = false;
        publish(DeviceError, tr("配置失败: %1").arg(summary));
        return;
    }

    // 命令跑完不等于配上了。`ip link set` 在驱动不接受某个参数时
    // **仍然 exit 0**（典型：驱动不支持某个 ctrlmode），只看退出码会误报成功。
    // 所以置上回读标记，等 refresh() 把内核读数取回来后与期望值比对，
    // 结论由「内核实际是什么」决定，而不是「命令返回了什么」。
    m_configVerify = true;
    refresh();

    // 这一句只是「命令层面跑通了」，真正的结论在 onDetailFinished 回读之后。
    publish(DeviceBusy, tr("已下发 %1 @ %2，回读校验中").arg(m_configIface).arg(m_configBitrate));
}

QString CanService::configInterface() const
{
    return m_configIface;
}

void CanService::setLinkUp(const QString &name, bool up)
{
    if (name.isEmpty()) {
        publish(DeviceError, tr("接口为空"));
        return;
    }
    ProcessRunner::instance()->run(QStringLiteral("ip"),
                                   QStringList() << QStringLiteral("link")
                                                 << QStringLiteral("set") << name
                                                 << (up ? QStringLiteral("up")
                                                        : QStringLiteral("down")));
}

// ─────────────────── 工作线程 ───────────────────

void CanService::startWorker()
{
    m_thread = new QThread(this);
    m_thread->setObjectName(QStringLiteral("canWorker"));

    // worker 没有 parent：moveToThread 要求对象没有父对象，
    // 否则 Qt 会拒绝迁移。它的销毁由 m_thread 的 finished 兜住。
    m_worker = new CanWorker;
    m_worker->moveToThread(m_thread);

    // GUI → 工作线程（跨线程自动排成 QueuedConnection）
    connect(this, &CanService::requestOpen, m_worker, &CanWorker::open);
    connect(this, &CanService::requestClose, m_worker, &CanWorker::close);
    connect(this, &CanService::requestSetFilters, m_worker, &CanWorker::setFilters);
    connect(this, &CanService::requestSend, m_worker, &CanWorker::sendFrame);
    connect(this, &CanService::requestStartPeriodic, m_worker, &CanWorker::startPeriodic);
    connect(this, &CanService::requestStopPeriodic, m_worker, &CanWorker::stopPeriodic);
    connect(this, &CanService::requestResetCounters, m_worker, &CanWorker::resetCounters);
    connect(this, &CanService::requestShutdown, m_worker, &CanWorker::shutdown);

    // 工作线程 → GUI
    connect(m_worker, &CanWorker::opened, this, &CanService::onWorkerOpened);
    connect(m_worker, &CanWorker::closed, this, &CanService::onWorkerClosed);
    connect(m_worker, &CanWorker::frameReceived, this, &CanService::frameReceived);
    connect(m_worker, &CanWorker::frameSent, this, &CanService::frameSent);
    connect(m_worker, &CanWorker::sendFailed, this, &CanService::sendFailed);
    connect(m_worker, &CanWorker::periodicChanged, this, [this](bool running) {
        m_periodic = running;
        emit periodicChanged(running);
    });
    connect(m_worker, &CanWorker::countersChanged, this, &CanService::onWorkerCounters);
    connect(m_worker, &CanWorker::log, this, &CanService::onWorkerLog);

    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread->start();
}

void CanService::onWorkerOpened(const QString &iface, bool ok, const QString &error)
{
    m_open = ok;
    if (ok) {
        m_iface = iface;
        LogPanel::post(QStringLiteral("CAN %1").arg(iface), LogPanel::Ok);
        publish(DeviceReady, publishDetail());
    } else {
        LogPanel::post(QStringLiteral("CAN 打开失败: %1").arg(error), LogPanel::Error);
        publish(DeviceError, error);
    }
    emit opened(iface, ok, error);
}

void CanService::onWorkerClosed(const QString &iface)
{
    m_open = false;
    m_periodic = false;
    publish(DeviceOff, iface.isEmpty() ? tr("已关闭") : tr("%1 已关闭").arg(iface));
}

void CanService::onWorkerCounters(int rx, int tx)
{
    m_rxCount = rx;
    m_txCount = tx;
    // 打开着就顺手刷新状态行的计数。未打开时不推，避免盖掉「未发现接口」这类结论。
    if (m_open)
        publish(DeviceReady, publishDetail());
}

void CanService::onWorkerLog(const QString &text, int level)
{
    // CanWorker 里不能直接用 LogPanel：虽然 LogPanel::post 本身线程安全，
    // 但保持「工作线程只发信号」这条边界，日志也走队列回到 GUI 线程再记。
    LogPanel::Level lv = LogPanel::Info;
    switch (level) {
    case 1:  lv = LogPanel::Warn;  break;
    case 2:  lv = LogPanel::Error; break;
    case 3:  lv = LogPanel::Ok;    break;
    default: lv = LogPanel::Info;  break;
    }
    LogPanel::post(QStringLiteral("CAN %1").arg(text), lv);
}

// ─────────────────── 收发门面 ───────────────────

void CanService::open(const QString &name)
{
    if (name.isEmpty()) {
        publish(DeviceError, tr("接口为空"));
        return;
    }
    if (m_open && name == m_iface)
        return;

    m_iface = name;
    publish(DeviceBusy, tr("打开 %1").arg(name));
    emit requestOpen(name, m_filters);
}

void CanService::close()
{
    if (!m_open) {
        publish(DeviceOff, tr("未打开"));
        return;
    }
    emit requestClose();
}

bool CanService::isOpen() const
{
    return m_open;
}

void CanService::sendFrame(const CanFrame &frame)
{
    if (!frame.isValid()) {
        LogPanel::post(QStringLiteral("CAN 帧非法，发送取消: %1").arg(frame.toCanSendText()),
                       LogPanel::Warn);
        return;
    }
    if (!m_open) {
        LogPanel::post(QStringLiteral("CAN 未打开，发送取消"), LogPanel::Warn);
        return;
    }
    emit requestSend(frame);
}

void CanService::setFilters(const QList<CanFilterRule> &filters)
{
    m_filters = filters;
    emit requestSetFilters(filters);
}

QList<CanFilterRule> CanService::filters() const
{
    return m_filters;
}

void CanService::startPeriodic(int intervalMs, const CanFrame &frame)
{
    if (intervalMs <= 0) {
        stopPeriodic();
        return;
    }
    if (!m_open) {
        LogPanel::post(QStringLiteral("CAN 未打开，周期发送不启动"), LogPanel::Warn);
        return;
    }
    if (!frame.isValid()) {
        LogPanel::post(QStringLiteral("CAN 帧非法，周期发送不启动"), LogPanel::Warn);
        return;
    }
    emit requestStartPeriodic(intervalMs, frame);
}

void CanService::stopPeriodic()
{
    if (!m_periodic)
        return;
    emit requestStopPeriodic();
}

bool CanService::isPeriodicRunning() const
{
    return m_periodic;
}

int CanService::rxCount() const
{
    return m_rxCount;
}

int CanService::txCount() const
{
    return m_txCount;
}

QThread *CanService::workerThread() const
{
    return m_thread;
}

void CanService::resetCounters()
{
    // 真正的归零在工作线程里做（requestResetCounters → CanWorker::resetCounters），
    // 归零后的数字再经 countersChanged 推回来。GUI 侧不直接改 m_rxCount/m_txCount，
    // 否则会和 onReadable() 里的 ++ 构成数据竞争。
    emit requestResetCounters();
}


HMI_REGISTER_SERVICE("can", CanService)
