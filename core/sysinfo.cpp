#include "sysinfo.h"

#include <QDir>
#include <QFile>
#include <QStringList>

#include <sys/statvfs.h>

namespace {

QString readTrimmed(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromUtf8(f.readLine()).trimmed();
}

// /proc/meminfo 的一行是 "MemTotal:       233696 kB"，
// 统一取「第一个空白分隔的数字」。
qint64 meminfoKb(const QString &text, const char *key)
{
    const QString prefix = QString::fromLatin1(key) + QLatin1Char(':');
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (int i = 0; i < lines.size(); ++i) {
        const QString &line = lines.at(i);
        if (!line.startsWith(prefix))
            continue;
        const QStringList parts = line.mid(prefix.size())
                                      .split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (!parts.isEmpty())
            return parts.first().toLongLong();
        return 0;
    }
    return -1;      // -1 = 没有这个字段（调用方据此决定是否回退算法）
}

// 温度：优先 zone0，找不到再扫前几个 zone。
// 这块板的内核把 SoC 温度挂在 thermal_zone0（type = cpu-thermal），
// 但换内核或加散热节点后编号会变，所以不写死只读一个文件。
QString thermalFile()
{
    for (int i = 0; i < 10; ++i) {
        const QString path = QStringLiteral("/sys/class/thermal/thermal_zone%1/temp").arg(i);
        if (QFile::exists(path))
            return path;
    }
    return QString();
}

} // namespace

SysInfoProbe::SysInfoProbe()
    : m_prev(readCpuTicks())
{
    // 构造函数里就起表：第一次 sample() 距此刻多久是可知的，
    // 只有跨过 kMinCpuIntervalMs 才用它算增量。
    m_prevTimer.start();
}

SysInfoProbe::CpuTicks SysInfoProbe::readCpuTicks()
{
    CpuTicks ticks;
    QFile f(QStringLiteral("/proc/stat"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return ticks;

    // 首行形如：cpu  10736 143 3210 80421 256 0 118 0 0 0
    // 字段依次是 user nice system idle iowait irq softirq steal guest guest_nice。
    // guest / guest_nice 已经算在 user / nice 里，必须排除，否则总量偏大会低估占用率。
    const QString line = QString::fromUtf8(f.readLine()).trimmed();
    const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.size() < 5 || parts.first() != QStringLiteral("cpu"))
        return ticks;

    const int n = qMin(parts.size(), 9);        // cpu + 前 8 个时间片
    quint64 sum = 0;
    quint64 idle = 0;
    for (int i = 1; i < n; ++i) {
        const quint64 v = parts.at(i).toULongLong();
        sum += v;
        if (i == 4 || i == 5)                   // idle / iowait
            idle += v;
    }
    ticks.total = sum;
    ticks.idle = idle;
    ticks.valid = sum > 0;
    return ticks;
}

SysInfoSnapshot SysInfoProbe::sample()
{
    SysInfoSnapshot s;

    // ---- 温度 ----
    // 内核给的是毫摄氏度（"45000"），个别驱动给的是摄氏度（"45"）。
    // 按量级区分：> 1000 当毫度处理，避免出现 45000 °C 这种读数。
    const QString tpath = thermalFile();
    if (!tpath.isEmpty()) {
        const QString raw = readTrimmed(tpath);
        bool ok = false;
        const double v = raw.toDouble(&ok);
        if (ok) {
            s.temperatureC = (v > 1000.0) ? v / 1000.0 : v;
            s.temperatureValid = true;
        }
    }

    // ---- 内存 ----
    // 用 MemAvailable 而不是 MemFree：Linux 会把大部分空闲内存拿去做页缓存，
    // MemFree 常年只有十几 MB，按它算出来永远是「内存 95%」，没有参考价值。
    // MemAvailable 是内核估算的「不换出也能给新进程用」的量（3.14+ 提供，
    // 这块板的 5.4 内核有）。缺失时退回 Total-Free-Buffers-Cached 的老算法。
    QFile memFile(QStringLiteral("/proc/meminfo"));
    if (memFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString mem = QString::fromUtf8(memFile.readAll());
        const qint64 total = meminfoKb(mem, "MemTotal");
        if (total > 0) {
            qint64 avail = meminfoKb(mem, "MemAvailable");
            if (avail < 0) {
                const qint64 freeKb = qMax<qint64>(0, meminfoKb(mem, "MemFree"));
                const qint64 buffers = qMax<qint64>(0, meminfoKb(mem, "Buffers"));
                const qint64 cached = qMax<qint64>(0, meminfoKb(mem, "Cached"));
                avail = qMax<qint64>(0, total - freeKb - buffers - cached);
            }
            avail = qBound<qint64>(0, avail, total);
            s.memoryTotalKb = total;
            s.memoryUsedKb = total - avail;
            s.memoryPercent = 100.0 * double(s.memoryUsedKb) / double(total);
            s.memoryValid = true;
        }
    }

    // ---- CPU ----
    //
    // 必须靠两次 /proc/stat 求差。这里要小心两种「差值不可信」的情况，
    // 否则会读出 100% 或乱跳：
    //   1) 间隔太短。/proc/stat 的 tick 是离散的（USER_HZ 通常 100，即 10ms
    //      一格）。进程刚启动时构造函数那次采样与第一次 sample() 可能只隔
    //      几毫秒，差值只有一两个 tick：恰好这段时间全在忙就得到 100%，
    //      全在 idle 就是 0%。这不是负载，是量化误差。
    //   2) 两次落在同一格，total 没有增长，算不出比值。
    // 两种情况下都沿用上一次的有效值（没有就退回「开机以来」的平均值）。
    const int kMinCpuIntervalMs = 300;   // 至少跨 30 个 tick 才谈得上比例

    const CpuTicks now = readCpuTicks();
    if (now.valid) {
        const bool intervalOk = m_prevTimer.isValid()
                                && m_prevTimer.elapsed() >= kMinCpuIntervalMs;
        if (m_prev.valid && intervalOk && now.total > m_prev.total) {
            const quint64 dTotal = now.total - m_prev.total;
            const quint64 dIdle = (now.idle >= m_prev.idle) ? (now.idle - m_prev.idle) : 0;
            const quint64 dBusy = (dTotal >= dIdle) ? (dTotal - dIdle) : 0;
            s.cpuPercent = 100.0 * double(dBusy) / double(dTotal);
            m_prev = now;
            m_prevTimer.restart();
        } else if (m_last.cpuValid) {
            // 间隔不足：沿用上次的值，读数不会突然从「正常」跳到 100%。
            s.cpuPercent = m_last.cpuPercent;
        } else {
            // 进程刚起来、一次有效差值都还没有：退化成「开机以来」的平均占用。
            // 这比显示 0% 或空白诚实，且只存在于开头两三个采样周期。
            const quint64 busy = (now.total >= now.idle) ? (now.total - now.idle) : 0;
            s.cpuPercent = 100.0 * double(busy) / double(now.total);
            m_prev = now;
            m_prevTimer.restart();
        }
        s.cpuValid = true;
    }

    // ---- 磁盘（根分区）----
    // statvfs 而不是读 /proc/mounts 再算：后者要自己处理 overlay/只读根、
    // 挂载点转义等分支，而 df 的可用/已用语义本来就有两种口径。
    struct statvfs vfs;
    if (::statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
        const quint64 bsize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
        const quint64 total = quint64(vfs.f_blocks) * bsize;
        // 已用 = 总块 - 空闲块（不含 root 保留块），与 df 的 Use% 口径一致
        const quint64 used = quint64(vfs.f_blocks - vfs.f_bfree) * bsize;
        s.diskTotalKb = total / 1024;
        s.diskUsedKb = used / 1024;
        s.diskPercent = total ? 100.0 * double(used) / double(total) : 0.0;
        s.diskValid = true;
    }

    // ---- 运行时长 ----
    const QString up = readTrimmed(QStringLiteral("/proc/uptime"));
    if (!up.isEmpty()) {
        bool ok = false;
        const double sec = up.split(QLatin1Char(' '), Qt::SkipEmptyParts)
                               .value(0).toDouble(&ok);
        if (ok && sec >= 0) {
            s.uptimeSec = qint64(sec);
            s.uptimeValid = true;
        }
    }

    m_last = s;
    return s;
}
