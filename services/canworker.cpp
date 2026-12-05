#include "canworker.h"
#include "logpanel.h"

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
#endif

namespace {

#ifdef Q_OS_LINUX
// 把 CAN 错误帧的类别位翻成一行中文。
// 内核在上报错误帧时把类别放在 can_id 的低位，细节在 data[] 里
// （include/uapi/linux/can/error.h 的位定义与 data 下标注释）。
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

int logLevelToPanel(int level)
{
    switch (level) {
    case 1:  return LogPanel::Warn;
    case 2:  return LogPanel::Error;
    case 3:  return LogPanel::Ok;
    default: return LogPanel::Info;
    }
}

} // namespace

CanWorker::CanWorker(QObject *parent)
    : QObject(parent)
    , m_fd(-1)
    , m_notifier(nullptr)
    , m_periodic(new QTimer(this))
    , m_rxCount(0)
    , m_txCount(0)
    , m_shutdown(false)
{
    // QTimer 在哪个线程创建就属于哪个线程。本对象会被 moveToThread() 搬走，
    // 子对象（包括这个 timer）会跟着搬，所以构造里创建是安全的。
    m_periodic->setTimerType(Qt::CoarseTimer);
    connect(m_periodic, &QTimer::timeout, this, &CanWorker::onPeriodicTick);
}

CanWorker::~CanWorker()
{
    // 正常路径会先走 shutdown()；这里兜底，防止异常析构时留下 fd。
    closeSocket();
}

void CanWorker::emitLog(const QString &text, int level)
{
    emit log(text, level);
}

void CanWorker::open(const QString &iface, const QList<CanFilterRule> &filters)
{
    closeSocket();
    m_filters = filters;
    m_rxCount = 0;
    m_txCount = 0;

    if (iface.isEmpty()) {
        emit opened(iface, false, tr("接口为空"));
        return;
    }

#ifdef Q_OS_LINUX
    const QByteArray name = iface.toLocal8Bit();
    const unsigned int index = ::if_nametoindex(name.constData());
    if (index == 0) {
        emit opened(iface, false, tr("接口 %1 不存在").arg(iface));
        return;
    }

    const int fd = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        emit opened(iface, false,
                    tr("创建 CAN 套接字失败: %1")
                    .arg(QString::fromLocal8Bit(strerror(errno))));
        return;
    }

    struct sockaddr_can addr;
    memset(&addr, 0, sizeof(addr));
    addr.can_family  = AF_CAN;
    addr.can_ifindex = static_cast<int>(index);

    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        const QString reason = tr("bind %1 失败: %2")
                                   .arg(iface, QString::fromLocal8Bit(strerror(errno)));
        ::close(fd);
        emit opened(iface, false, reason);
        return;
    }

    // 订阅总线错误帧：只靠 RX 数据帧看不出「总线上没有对端」还是「对端在报错」。
    // 注意这不是数据过滤器，是独立的错误帧通道（CAN_RAW_ERR_FILTER）。
    const can_err_mask_t errMask = CAN_ERR_TX_TIMEOUT | CAN_ERR_CRTL | CAN_ERR_PROT
                                   | CAN_ERR_BUSOFF | CAN_ERR_ACK | CAN_ERR_BUSERROR
                                   | CAN_ERR_RESTARTED;
    if (::setsockopt(fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &errMask, sizeof(errMask)) < 0)
        emitLog(tr("CAN 错误帧订阅失败（不影响收发）"), 1);

    m_fd = fd;
    m_iface = iface;
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &CanWorker::onReadable);

    // 过滤器要在 bind 之后设：内核在 raw_setsockopt 里对已 bind 的 socket
    // 才会把规则真正挂到设备上（net/can/raw.c 的 CAN_RAW_FILTER 分支）。
    //
    // 没有任何筛选规则时**什么都不做**：新建的 socket 本来就有内核给的默认
    // 全收规则（raw_init() 里 dfilter = {can_id=0, can_mask=0} → RX_ALL）。
    // 这里刻意不下发，少一次系统调用，也少一个「本可以不出错」的机会。
    if (!m_filters.isEmpty())
        applyFilters();

    emitLog(tr("%1 已打开（ifindex %2）").arg(iface).arg(index), 3);
    emit countersChanged(m_rxCount, m_txCount);
    emit opened(iface, true, QString());
#else
    emit opened(iface, false, tr("桌面环境不支持"));
#endif
}

void CanWorker::close()
{
    if (m_fd < 0) {
        emit opened(m_iface, false, tr("未打开"));
        return;
    }
    stopPeriodic();
    const QString iface = m_iface;
    closeSocket();
    emit closed(iface);
}

void CanWorker::closeSocket()
{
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
}

bool CanWorker::applyFilters()
{
#ifdef Q_OS_LINUX
    if (m_fd < 0)
        return false;

    // 编码成内核要的 can_filter 数组。
    // 注意 encode() 对「全收」返回的是**一条** {0,0}，不是空列表 ——
    // 这是本模块踩过的坑，详见 canframe.h 里 CanFilterWire 的说明。
    const QList<CanFilterWire> wire = CanFilterRule::encode(m_filters);

    QVector<struct can_filter> raw;
    raw.reserve(wire.size());
    for (const CanFilterWire &w : wire) {
        struct can_filter f;
        f.can_id   = w.canId;
        f.can_mask = w.canMask;
        raw << f;
    }

    const int bytes = int(raw.size() * sizeof(struct can_filter));
    if (::setsockopt(m_fd, SOL_CAN_RAW, CAN_RAW_FILTER, raw.constData(), bytes) < 0) {
        emitLog(tr("设置过滤器失败: %1")
                .arg(QString::fromLocal8Bit(strerror(errno))), 1);
        return false;
    }

    if (wire.size() == 1 && wire.first().canMask == 0) {
        emitLog(tr("过滤器：全收（RX_ALL，不做 ID 判断）"), 0);
        return true;
    }

    QStringList texts;
    for (const CanFilterRule &rule : m_filters) {
        if (rule.isValid() && !rule.isMatchAll())
            texts << rule.text();
    }
    emitLog(tr("过滤器：%1（共 %2 条，任意命中即收）")
            .arg(texts.join(QStringLiteral(", ")))
            .arg(texts.size()), 0);
    return true;
#else
    return false;
#endif
}

void CanWorker::setFilters(const QList<CanFilterRule> &filters)
{
    m_filters = filters;
    if (m_fd >= 0)
        applyFilters();
}

void CanWorker::sendFrame(const CanFrame &frame)
{
    if (!frame.isValid()) {
        emit sendFailed(tr("帧非法: %1").arg(frame.toCanSendText()));
        return;
    }
    if (m_fd < 0) {
        emit sendFailed(tr("CAN 未打开，发送取消"));
        return;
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

    // 这一句是本次线程化的主要理由：TX 队列满时它会阻塞，最长约 10ms。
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
        emit sendFailed(reason);
        return;
    }

    ++m_txCount;
    emit frameSent(frame);
    emit countersChanged(m_rxCount, m_txCount);
#else
    Q_UNUSED(frame)
#endif
}

void CanWorker::onReadable()
{
#ifdef Q_OS_LINUX
    // 一次可能积压多帧：循环读到 EAGAIN 为止。用 MSG_DONTWAIT 而不是把
    // socket 设成非阻塞，是为了不改 socket 属性（后续 write 仍走默认行为）。
    int guard = 0;
    while (m_fd >= 0 && guard++ < 256) {
        struct can_frame raw;
        const ssize_t n = ::recv(m_fd, &raw, sizeof(raw), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            emitLog(tr("CAN RX 失败: %1")
                    .arg(QString::fromLocal8Bit(strerror(errno))), 2);
            break;
        }
        if (n < static_cast<ssize_t>(sizeof(raw)))
            break;                            // 半帧不可能出现，防御性返回

        // 错误帧：id 带 CAN_ERR_FLAG，data[0..7] 是错误类别位。
        // 不作为普通数据帧上报，否则页面上「123 11 22」和总线错误混在一列里分不清。
        if (raw.can_id & CAN_ERR_FLAG) {
            emitLog(tr("总线错误帧: %1").arg(errText(raw)), 1);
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
    }
    // 每批只推一次计数，避免每帧一个跨线程事件。
    if (guard > 1)
        emit countersChanged(m_rxCount, m_txCount);
#else
    // 桌面无 fd，不会到这里
#endif
}

void CanWorker::startPeriodic(int intervalMs, const CanFrame &frame)
{
    if (intervalMs <= 0) {
        stopPeriodic();
        return;
    }
    if (m_fd < 0) {
        emitLog(tr("CAN 未打开，周期发送不启动"), 1);
        return;
    }
    if (!frame.isValid()) {
        emitLog(tr("CAN 帧非法，周期发送不启动"), 1);
        return;
    }

    m_periodicFrame = frame;
    m_periodic->start(intervalMs);
    emit periodicChanged(true);
    emitLog(tr("周期发送已启动: %1 / %2ms")
            .arg(frame.toCanSendText()).arg(intervalMs), 3);
}

void CanWorker::stopPeriodic()
{
    if (!m_periodic->isActive())
        return;
    m_periodic->stop();
    emit periodicChanged(false);
    emitLog(tr("周期发送已停止"), 0);
}

void CanWorker::onPeriodicTick()
{
    if (m_fd < 0) {
        stopPeriodic();
        return;
    }
    sendFrame(m_periodicFrame);
}

void CanWorker::resetCounters()
{
    m_rxCount = 0;
    m_txCount = 0;
    emit countersChanged(m_rxCount, m_txCount);
}

void CanWorker::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;

    m_periodic->stop();
    closeSocket();
}

// ─────────────────────── CanFilterWire ──────────────────────────

CanFilterWire::CanFilterWire()
    : canId(0)
    , canMask(0)
{
}

CanFilterWire::CanFilterWire(quint32 id, quint32 mask)
    : canId(id)
    , canMask(mask)
{
}

bool CanFilterWire::equal(const CanFilterWire &other) const
{
    return canId == other.canId && canMask == other.canMask;
}

// ─────────────────────── CanFilterRule ──────────────────────────

CanFilterRule::CanFilterRule()
    : id(0)
    , mask(0)
    , extended(false)
{
}

CanFilterRule::CanFilterRule(quint32 filterId, quint32 filterMask, bool isExtended)
    : id(filterId)
    , mask(filterMask)
    , extended(isExtended)
{
}

QString CanFilterRule::text() const
{
    if (isMatchAll())
        return QObject::tr("全收");
    const int width = extended ? 8 : 3;
    return QStringLiteral("%1/%2")
            .arg(id, width, 16, QLatin1Char('0'))
            .arg(mask, width, 16, QLatin1Char('0'))
            .toUpper();
}

bool CanFilterRule::isValid() const
{
    const quint32 limit = extended ? 0x1FFFFFFFU : 0x7FFU;
    return id <= limit && mask <= limit;
}

CanFilterWire CanFilterRule::toWire() const
{
    // 「全收」= 一条 mask=0 的规则。绝不能在调用处改成「什么都不传」：
    // setsockopt(CAN_RAW_FILTER, nullptr, 0) 会把 socket 的接收规则清空，
    // 结果是收不到任何帧（内核 raw.c 的 count=0 分支：不注册新的、
    // 却注销掉旧的）。详见 canworker.cpp applyFilters()。
    if (isMatchAll())
        return CanFilterWire(0, 0);

    CanFilterWire w;
    w.canId   = id;
    w.canMask = mask;

    // 帧格式位必须进 mask：标准帧与扩展帧共用同一个接收队列，
    // 不比对这一位就无法区分两者（见 canworker.h 的说明）。
    w.canMask |= CAN_EFF_FLAG;
    if (extended)
        w.canId |= CAN_EFF_FLAG;
    else
        w.canId &= ~CAN_EFF_FLAG;
    return w;
}

QList<CanFilterWire> CanFilterRule::encode(const QList<CanFilterRule> &rules)
{
    QList<CanFilterWire> out;
    for (const CanFilterRule &rule : rules) {
        if (!rule.isValid())
            continue;
        // 任何一条「全收」都会把整组退化成全收：挂一条 RX_ALL 再挂若干
        // 精确规则没有意义（RX_ALL 已经把所有帧放进来了）。
        if (rule.isMatchAll())
            return QList<CanFilterWire>() << CanFilterWire(0, 0);
        out << rule.toWire();
    }
    // 空列表也要给一条 {0,0}：这是「没有筛选条件」的正确表达。
    if (out.isEmpty())
        out << CanFilterWire(0, 0);
    return out;
}

bool CanFilterRule::parse(const QString &text, bool extended, CanFilterRule *rule,
                          QString *error)
{
    if (rule)
        *rule = CanFilterRule();

    QString raw = text.trimmed();
    if (raw.isEmpty()) {
        // 空输入 = 全收。这是最常用的默认值，不该报错。
        if (rule) {
            rule->id = 0;
            rule->mask = 0;
            rule->extended = extended;
        }
        return true;
    }

    const quint32 limit = extended ? 0x1FFFFFFFU : 0x7FFU;
    const int width = extended ? 8 : 3;

    QString idPart = raw;
    QString maskPart;
    const int slash = raw.indexOf(QLatin1Char('/'));
    if (slash >= 0) {
        idPart = raw.left(slash).trimmed();
        maskPart = raw.mid(slash + 1).trimmed();
    }

    // 末尾的 x/X 是通配：'1xx' 等价于 id=0x100 mask=0x700。
    // 这是查手册时最常见的记法（CAN 的 ID 常按位段划分含义），
    // 直接支持能让用户把手册上的写法原样抄进来。
    quint32 wildcardMask = limit;
    QString hexPart = idPart;
    int wildFrom = idPart.size();
    for (int i = 0; i < idPart.size(); ++i) {
        const QChar c = idPart.at(i);
        if (c == QLatin1Char('x') || c == QLatin1Char('X')) {
            if (wildFrom == idPart.size())
                wildFrom = i;
            hexPart[i] = QLatin1Char('0');
        }
    }
    if (wildFrom < idPart.size()) {
        // 每一位十六进制占 4 bit；从 wildFrom 起全部通配。
        const int wildBits = (idPart.size() - wildFrom) * 4;
        wildcardMask = (wildBits >= 32) ? 0u : (limit & ~((1u << wildBits) - 1u));
    }

    for (QChar &c : hexPart) {
        if (c.isLetter() && !(c >= QLatin1Char('a') && c <= QLatin1Char('f'))
                && !(c >= QLatin1Char('A') && c <= QLatin1Char('F'))) {
            if (error)
                *error = QObject::tr("帧 ID 含非法字符: %1").arg(idPart);
            return false;
        }
    }

    bool ok = false;
    const quint32 id = hexPart.toUInt(&ok, 16);
    if (!ok || id > limit) {
        if (error)
            *error = extended
                     ? QObject::tr("扩展帧 ID 上限 1FFFFFFF，收到 %1").arg(idPart)
                     : QObject::tr("标准帧 ID 上限 7FF，%1 需要按扩展帧填写")
                       .arg(idPart.toUpper());
        return false;
    }

    quint32 mask = wildcardMask;
    if (!maskPart.isEmpty()) {
        // 显式给 mask 时以它为准，与通配写法互斥（给了就没必要再猜）。
        bool mok = false;
        mask = maskPart.toUInt(&mok, 16);
        if (!mok || mask > limit) {
            if (error)
                *error = QObject::tr("掩码不合法: %1").arg(maskPart);
            return false;
        }
    }

    if (rule) {
        rule->id = id & mask;      // 被 mask 掉的位不必留下脏值
        rule->mask = mask;
        rule->extended = extended;
    }
    Q_UNUSED(width)
    return true;
}
