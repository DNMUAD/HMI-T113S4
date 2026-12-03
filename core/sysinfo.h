#ifndef HMI_CORE_SYSINFO_H
#define HMI_CORE_SYSINFO_H

#include <QElapsedTimer>
#include <QString>
#include <QtGlobal>

// 板端基础信息采集：版本 / 温度 / 内存 / CPU / 磁盘 / 运行时长。
//
// 为什么单独成文件而不写在 pages/homepage.cpp 里：
//   · 数据来源全是「读一个 /proc 或 /sys 里的文本文件 + 一次 statvfs」，
//     属于取数逻辑，和界面无关，放进 core/ 才能被其它界面（比如以后的
//     设备详情页、网页端 /api/status）复用；
//   · 解析代码有变长字段（meminfo 的列、/proc/stat 的 tick 序列），
//     放在页面里会把 buildContent() 淹掉。
//
// 为什么不用 shell 命令（free / df / uptime）：
//   板端 BusyBox 的几个输出格式不一致（df 的列数、free 的 -m 支持情况都因
//   构建选项而变），还要额外 fork 进程。直接读内核接口既没有解析歧义，
//   也不会经 ProcessRunner 在日志里刷一串 `$ free -m`。
//
// 约束：这里的函数都是同步读文件/系统调用，都只读几十字节到几 KB，
// 耗时在微秒级，不会卡住事件循环（与 services/wifiservice.cpp 读 /proc 同一做法）。
struct SysInfoSnapshot
{
    bool    temperatureValid = false;
    double  temperatureC     = 0.0;

    bool    memoryValid      = false;
    double  memoryPercent    = 0.0;      // 已用百分比（0-100）
    qint64  memoryUsedKb     = 0;
    qint64  memoryTotalKb    = 0;

    bool    cpuValid         = false;
    double  cpuPercent       = 0.0;      // 距上次采样的平均占用（0-100）

    bool    diskValid        = false;
    double  diskPercent      = 0.0;      // 根分区已用百分比（0-100）
    quint64 diskUsedKb       = 0;
    quint64 diskTotalKb      = 0;

    bool    uptimeValid      = false;
    qint64  uptimeSec        = 0;
};

// 有状态的采样器：CPU 占用必须靠两次 /proc/stat 的差值算，
// 单个瞬时读数只能给出「开机以来的平均值」。
// 构造时就把首次 tick 读进来，于是第一次 sample() 拿到的就是
// 「进程启动至今」的真实占用，而不是开机平均值。
class SysInfoProbe
{
public:
    SysInfoProbe();

    // 采一次样。多次调用之间会保留上次的 CPU tick，用来求增量。
    SysInfoSnapshot sample();

    const SysInfoSnapshot &last() const { return m_last; }

private:
    struct CpuTicks
    {
        quint64 total = 0;   // 前 8 个字段之和（user..steal）
        quint64 idle  = 0;   // idle + iowait
        bool    valid = false;
    };

    static CpuTicks readCpuTicks();

    CpuTicks        m_prev;
    QElapsedTimer   m_prevTimer;    // 距上次 CPU 采样过了多久，用来判定间隔够不够
    SysInfoSnapshot m_last;
};

#endif // HMI_CORE_SYSINFO_H
