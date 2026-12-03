#include "canservice.h"
#include "command.h"
#include "commandinvoker.h"
#include "logpanel.h"
#include "processrunner.h"
#include "serviceregistry.h"
#include "singleton.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QTimer>

#include <cstring>

#ifdef Q_OS_LINUX
#include <errno.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <linux/if_arp.h>
#endif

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

#ifdef Q_OS_LINUX
// 把 CAN 错误帧的类别位翻成一行中文。
// 内核在上报错误帧时把类别放在 can_id 的低位，具体细节在 data[] 里
// （include/uapi/linux/can/error.h 的位定义与 data 下标注释）。
//
// 整个函数（含签名）都放在 Q_OS_LINUX 里：struct can_frame 与 CAN_ERR_* 只有
// Linux 内核头提供，Windows 桌面 Kit 编不过。唯一的调用点在 onReadable()，
// 它本来就在同一个条件里。
QString errText(const struct can_frame &raw)
{
    QStringList parts;
    if (raw.can_id & CAN_ERR_TX_TIMEOUT)
        parts << QObject::tr("发送超时");
    if (raw.can_id & CAN_ERR_BUSOFF)
        parts << QObject::tr("总线关闭 BUS-OFF");
    if (raw.can_id & CAN_ERR_ACK)
        parts << QObject::tr("无应答（总线上没有其它节点）");
    if (raw.can_id & CAN_ERR_BUSERROR)
        parts << QObject::tr("总线错误");
    if (raw.can_id & CAN_ERR_RESTARTED)
        parts << QObject::tr("控制器已自动恢复");
    if (raw.can_id & CAN_ERR_CRTL) {
        QString ctrl;
        switch (raw.data[1]) {
        case CAN_ERR_CRTL_RX_OVERFLOW: ctrl = QObject::tr("接收溢出"); break;
        case CAN_ERR_CRTL_TX_OVERFLOW: ctrl = QObject::tr("发送溢出"); break;
        case CAN_ERR_CRTL_RX_WARNING:  ctrl = QObject::tr("接收错误警告"); break;
        case CAN_ERR_CRTL_TX_WARNING:  ctrl = QObject::tr("发送错误警告"); break;
        case CAN_ERR_CRTL_RX_PASSIVE:  ctrl = QObject::tr("接收错误被动"); break;
        case CAN_ERR_CRTL_TX_PASSIVE:  ctrl = QObject::tr("发送错误被动"); break;
        default:                       ctrl = QObject::tr("控制器错误"); break;
        }
        parts << ctrl;
    }
    if (raw.can_id & CAN_ERR_PROT) {
        // data[2] 是错误类别位，data[3] 是出错位置码（LOC_*）。
        // 两者是不同维度：类别说「哪种错」，位置说「在帧的哪一段出的」。
        // 例如 CRC 错的表现是 data[2]=FORM + data[3]=LOC_CRC_SEQ，
        // <linux/can/error.h> 里没有独立的 CAN_ERR_PROT_CRC 宏。
        QString prot;
        if (raw.data[2] & CAN_ERR_PROT_BIT)
            prot = QObject::tr("位错误");
        else if (raw.data[2] & CAN_ERR_PROT_FORM)
            prot = QObject::tr("格式错误");
        else if (raw.data[2] & CAN_ERR_PROT_STUFF)
            prot = QObject::tr("填充错误");
        else if (raw.data[2] & CAN_ERR_PROT_OVERLOAD)
            prot = QObject::tr("总线过载");
        else if (raw.data[2] & CAN_ERR_PROT_BIT0)
            prot = QObject::tr("无法发出显性位");
        else if (raw.data[2] & CAN_ERR_PROT_BIT1)
            prot = QObject::tr("无法发出隐性位");
        else
            prot = QObject::tr("协议错误");

        if (raw.data[3] == CAN_ERR_PROT_LOC_CRC_SEQ)
            prot += QObject::tr("（CRC 序列）");
        else if (raw.data[3] == CAN_ERR_PROT_LOC_ACK)
            prot += QObject::tr("（ACK 位）");
        else if (raw.data[3] == CAN_ERR_PROT_LOC_EOF)
            prot += QObject::tr("（帧结束）");

        if (raw.data[2] & CAN_ERR_PROT_TX)
            prot += QObject::tr("（发送时）");
        parts << prot;
    }
    if (parts.isEmpty())
        parts << QStringLiteral("0x%1").arg(raw.can_id & CAN_ERR_MASK, 0, 16);
    return parts.join(QStringLiteral(" / "));
}
#endif // Q_OS_LINUX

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
    , m_fd(-1)
    , m_notifier(nullptr)
    , m_periodic(new QTimer(this))
    , m_detailJob(-1)
    , m_configPending(false)
    , m_rxCount(0)
    , m_txCount(0)
{
    qRegisterMetaType<CanFrame>("CanFrame");
    qRegisterMetaType<CanInterface>("CanInterface");

    m_periodic->setTimerType(Qt::CoarseTimer);
    connect(m_periodic, &QTimer::timeout, this, &CanService::onPeriodicTick);

    connect(ProcessRunner::instance(), &ProcessRunner::finished,
            this, &CanService::onDetailFinished);
    connect(CommandInvoker::instance(), &CommandInvoker::sequenceFinished,
            this, &CanService::onConfigFinished);
}

CanService::~CanService()
{
#ifdef Q_OS_LINUX
    // ::close() 是 POSIX 的；Windows 上没有同名函数，桌面 Kit 会编不过。
    if (m_fd >= 0)
        ::close(m_fd);
#endif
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
    // 还没选过接口时（m_iface 为空）取列表第一个，即 awlink0。
    const QString wanted = m_iface.isEmpty()
                           ? (list.isEmpty() ? QString() : list.first().name)
                           : m_iface;
    for (const CanInterface &info : list) {
        if (info.name == wanted) {
            m_lastInfo = info;
            break;
        }
    }

    emit interfacesChanged(list);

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
    parts << m_iface;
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

    // 不论成败都重读位速率与 ctrlmode：页面上的「回环」开关和状态行都以内核为准，
    // 不能拿用户刚点的值当结果（-EBUSY、驱动不支持都会让 set 静默失败，
    // exit code 仍是 0 —— ip 只在参数错时才非零退出）。
    refresh();

    if (ok)
        publish(isOpen() ? DeviceReady : DeviceOff, summary);
    else
        publish(DeviceError, tr("配置失败: %1").arg(summary));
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

bool CanService::open(const QString &name)
{
    if (isOpen() && name == m_iface)
        return true;
    close();

    if (name.isEmpty()) {
        publish(DeviceError, tr("接口为空"));
        return false;
    }

#ifdef Q_OS_LINUX
    const QByteArray iface = name.toLocal8Bit();
    const unsigned int index = ::if_nametoindex(iface.constData());
    if (index == 0) {
        const QString reason = tr("接口 %1 不存在").arg(name);
        LogPanel::post(QStringLiteral("CAN %1").arg(reason), LogPanel::Error);
        publish(DeviceError, reason);
        return false;
    }

    const int fd = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        const QString reason = tr("创建 CAN 套接字失败: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        LogPanel::post(QStringLiteral("CAN %1").arg(reason), LogPanel::Error);
        publish(DeviceError, reason);
        return false;
    }

    struct sockaddr_can addr;
    memset(&addr, 0, sizeof(addr));
    addr.can_family  = AF_CAN;
    addr.can_ifindex = static_cast<int>(index);

    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        const QString reason = tr("bind %1 失败: %2")
                                   .arg(name, QString::fromLocal8Bit(strerror(errno)));
        LogPanel::post(QStringLiteral("CAN %1").arg(reason), LogPanel::Error);
        ::close(fd);
        publish(DeviceError, reason);
        return false;
    }

    // 订阅总线错误帧：只靠 RX 数据帧看不出「总线上没有对端」还是「对端在报错」。
    // 掩码取常见的几类，其余（如 CRTL 的溢出位）也算在 CRTL 里一并上报。
    const can_err_mask_t errMask = CAN_ERR_TX_TIMEOUT | CAN_ERR_CRTL | CAN_ERR_PROT
                                   | CAN_ERR_BUSOFF | CAN_ERR_ACK | CAN_ERR_BUSERROR
                                   | CAN_ERR_RESTARTED;
    if (::setsockopt(fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &errMask, sizeof(errMask)) < 0)
        LogPanel::post(QStringLiteral("CAN 错误帧订阅失败（不影响收发）"), LogPanel::Warn);

    m_fd = fd;
    m_iface = name;
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &CanService::onReadable);

    LogPanel::post(QStringLiteral("CAN %1 已打开（ifindex %2）").arg(name).arg(index),
                   LogPanel::Ok);
    publish(DeviceReady, publishDetail());
    return true;
#else
    Q_UNUSED(name)
    LogPanel::post(QStringLiteral("CAN 仅在目标板 Linux 上可用（桌面 Kit 跳过）"), LogPanel::Warn);
    publish(DeviceOff, tr("桌面环境不支持"));
    return false;
#endif
}

void CanService::close()
{
    stopPeriodic();

    if (m_notifier) {
        m_notifier->setEnabled(false);
        m_notifier->deleteLater();
        m_notifier = nullptr;
    }
#ifdef Q_OS_LINUX
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
#endif
    if (!m_iface.isEmpty())
        publish(DeviceOff, tr("%1 已关闭").arg(m_iface));
    else
        publish(DeviceOff, tr("未打开"));
}

bool CanService::isOpen() const
{
    return m_fd >= 0;
}

bool CanService::sendFrame(const CanFrame &frame)
{
    if (!frame.isValid()) {
        LogPanel::post(QStringLiteral("CAN 帧非法，发送取消: %1").arg(frame.toCanSendText()),
                       LogPanel::Warn);
        return false;
    }
    if (!isOpen()) {
        LogPanel::post(QStringLiteral("CAN 未打开，发送取消"), LogPanel::Warn);
        return false;
    }

#ifdef Q_OS_LINUX
    struct can_frame raw;
    memset(&raw, 0, sizeof(raw));

    raw.can_id = frame.id;
    if (frame.extended)
        raw.can_id |= CAN_EFF_FLAG;
    if (frame.remote)
        raw.can_id |= CAN_RTR_FLAG;
    raw.can_dlc = static_cast<__u8>(frame.remote ? 0 : frame.data.size());
    for (int i = 0; i < frame.data.size() && i < 8; ++i)
        raw.data[i] = static_cast<__u8>(frame.data.at(i));

    const ssize_t n = ::write(m_fd, &raw, sizeof(raw));
    if (n != static_cast<ssize_t>(sizeof(raw))) {
        // 最常见的两种：接口没 UP → ENETDOWN；内核 TX 队列满 → ENOBUFS。
        // 这两种都不是「代码错了」，要在日志里说清，否则用户只看到「发送失败」。
        const int err = errno;
        QString reason;
        if (err == ENETDOWN)
            reason = tr("接口 %1 未 UP，内核拒绝发送").arg(m_iface);
        else if (err == ENOBUFS)
            reason = tr("发送队列满（总线无应答或仲裁丢失）");
        else
            reason = QString::fromLocal8Bit(strerror(err));
        LogPanel::post(QStringLiteral("CAN TX 失败 %1: %2").arg(frame.toCanSendText(), reason),
                       LogPanel::Error);
        publish(DeviceError, reason);
        return false;
    }

    ++m_txCount;
    emit frameSent(frame);
    if (isOpen())
        publish(DeviceReady, publishDetail());
    return true;
#else
    Q_UNUSED(frame)
    return false;
#endif
}

void CanService::onReadable()
{
#ifdef Q_OS_LINUX
    // 一次可能积压多帧：套接字是阻塞的，用 MSG_DONTWAIT 循环读到 EAGAIN 为止，
    // 避免「一次只读一帧、通知不再触发」把后面的帧压在内核缓冲里。
    while (m_fd >= 0) {
        struct can_frame raw;
        const ssize_t n = ::recv(m_fd, &raw, sizeof(raw), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            const QString reason = QString::fromLocal8Bit(strerror(errno));
            LogPanel::post(QStringLiteral("CAN RX 失败: %1").arg(reason), LogPanel::Error);
            publish(DeviceError, reason);
            break;
        }
        if (n < static_cast<ssize_t>(sizeof(raw)))
            break;                            // 半帧不可能出现，防御性返回

        // 错误帧：id 带 CAN_ERR_FLAG，data[0..7] 是错误类别位。
        // 不作为普通数据帧上报，否则页面上「123 11 22」和总线错误混在一列里分不清。
        if (raw.can_id & CAN_ERR_FLAG) {
            LogPanel::post(QStringLiteral("CAN 总线错误帧: %1").arg(errText(raw)),
                           LogPanel::Warn);
            continue;
        }

        CanFrame frame;
        frame.extended = (raw.can_id & CAN_EFF_FLAG) != 0;
        frame.remote   = (raw.can_id & CAN_RTR_FLAG) != 0;
        frame.id       = raw.can_id & (frame.extended ? CAN_EFF_MASK : CAN_SFF_MASK);
        if (!frame.remote) {
            const int dlc = qMin<int>(raw.can_dlc, 8);
            frame.data = QByteArray(reinterpret_cast<const char *>(raw.data), dlc);
        }

        ++m_rxCount;
        emit frameReceived(frame);
        if (!m_periodic->isActive())
            publish(DeviceReady, publishDetail());
    }
#endif
}

void CanService::startPeriodic(int intervalMs, const CanFrame &frame)
{
    if (intervalMs <= 0) {
        stopPeriodic();
        return;
    }
    if (!isOpen()) {
        LogPanel::post(QStringLiteral("CAN 未打开，周期发送不启动"), LogPanel::Warn);
        return;
    }
    if (!frame.isValid()) {
        LogPanel::post(QStringLiteral("CAN 帧非法，周期发送不启动"), LogPanel::Warn);
        return;
    }

    m_periodicFrame = frame;
    m_periodic->start(intervalMs);
    emit periodicChanged(true);
    LogPanel::post(QStringLiteral("CAN 周期发送已启动: %1 / %2ms")
                   .arg(frame.toCanSendText()).arg(intervalMs), LogPanel::Ok);
}

void CanService::stopPeriodic()
{
    if (!m_periodic->isActive())
        return;
    m_periodic->stop();
    emit periodicChanged(false);
    LogPanel::post(QStringLiteral("CAN 周期发送已停止"), LogPanel::Info);
}

bool CanService::isPeriodicRunning() const
{
    return m_periodic->isActive();
}

void CanService::onPeriodicTick()
{
    if (!sendFrame(m_periodicFrame)) {
        // 发送失败（多半是接口被外部 ip 命令设成 DOWN 了）就别再每周期刷屏，
        // 直接停掉，让用户看到状态行的错误再决定下一步。
        stopPeriodic();
    }
}

int CanService::rxCount() const
{
    return m_rxCount;
}

int CanService::txCount() const
{
    return m_txCount;
}

void CanService::resetCounters()
{
    m_rxCount = 0;
    m_txCount = 0;
    if (isOpen())
        publish(DeviceReady, publishDetail());
}

HMI_REGISTER_SERVICE("can", CanService)
