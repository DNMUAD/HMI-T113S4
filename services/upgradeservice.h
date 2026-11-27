#ifndef UPGRADESERVICE_H
#define UPGRADESERVICE_H

#include "deviceservice.h"

#include <QList>
#include <QString>
#include <QStringList>

class QThread;
class QTimer;
class UpgradeWorker;

// U 盘升级引擎。
//
// 架构参考 qt/qtotaupdate（Qt 官方 Embedded Linux OTA）的「清单 → 校验 → 落地 →
// 原子切换 → 回滚」流程，但我们的板端是 buildroot 直接铺文件、没有 ostree，
// 所以把「网络下载 + ostree deploy」换成「U 盘读包 + rename 覆盖」：
//
//   1. 扫描可移动卷，找 <挂载点>/hmi-upgrade/manifest.json
//   2. 逐文件算 SHA-256，与清单比对（不一致一律不装）
//   3. 复制成同目录的 `<目标>.new`，再 rename 到目标位置
//      —— rename 是原子的，且 Linux 允许替换正在运行的可执行文件（cp 会 ETXTBSY）
//   4. 覆盖前把原文件备份到 `.bak`，任一步失败按备份回滚
//   5. 写 upgrade-state.json 标记「待重启生效」，由页面提示重启
//
// 线程模型：SHA-256 与大文件复制都在 UpgradeWorker 跑（services/upgradeworker.*），
// 本类只在 GUI 线程收发信号、维护状态。实测 60MB 文件 SHA-256 在 x86 要 293ms，
// 板端 A7 按 8–15 倍算就是 2.3–4.4s —— 留在 GUI 线程会卡死界面。
//
// 安全边界：清单里的相对路径禁止 .. 与绝对路径，target 只认 bin/i18n/config 三类，
// 目标位置写死在 targetPathFor() 里，包无法把文件写到别处。
//
// 主程序落盘位置：板端默认 **`/QtApplication`**（根目录），其次才是
// `/usr/bin/QtApplication`。这个顺序必须与开机脚本 S70launcher 一致 ——
// 它按 `/QtApplication` → `/usr/bin/QtApplication` → `/usr/bin/Launcher`
// 取第一个存在的可执行文件。本板 rootfs 实际存在的是 `/QtApplication`，
// 只往 `/usr/bin` 写会让升级「显示成功但重启后仍跑旧程序」。
// 需要另一种布局时用 ini 的 `[upgrade] binTarget=usrbin` 切换。
//
// 介质识别（板端 T113-S4 实测）：//   · /etc/mdev/mdev.conf 把 sd[a-z]([0-9])? 交给 /etc/mdev/udisk_insert，
//     后者 mkdir -p /mnt/usb/$MDEV 并 mount 到那里 —— U 盘是 /mnt/usb/sda1 这种形态；
//   · 板端最多同时插 3 个 U 盘：sda1 / sdb1 / sdc1；
//   · **只认 U 盘（/dev/sd*），不认 TF 卡（/dev/mmcblk*、/mnt/sdcard）**：
//     TF 卡槽里插的是系统镜像卡，不是升级包介质，混进来有误刷风险；
//   · /mnt/UDISK 是 S60mount_udisk 挂的内部用户分区（SDNAND），不是 U 盘，
//     必须排除，否则「往内部盘放个包」会被当成升级源；
//   · mdev 先 mkdir 再 mount，mount 失败时目录仍留在 /mnt/usb 下，
//     只判断「目录存在」会把空壳目录当成 U 盘，所以必须校验它确实是一个挂载点。
//
// 关键语义区分（旧实现混为一谈，导致「插了 U 盘却显示未检测到 U 盘」）：
//   · 有没有介质    —— detectedMedia()，纯探测结果；
//   · 有没有升级包  —— hasPackage() / mediaPath()，只有真找到清单才成立。
// 页面两者都显示，插着 U 盘但没放包时明确提示「已插入，但没有包」。
class UpgradeService : public DeviceService
{
    Q_OBJECT
public:
    enum State {        Idle,           // 还没扫过
        NoMedia,        // 没有可移动卷
        NoPackage,      // 有卷但没有升级包
        PackageFound,   // 找到包，未校验
        Verifying,
        Verified,       // 校验通过，可安装
        VerifyFailed,
        Installing,
        Installed,      // 已覆盖，等待重启
        InstallFailed,
        RollingBack,
        RolledBack
    };
    Q_ENUM(State)

    struct FileEntry
    {
        QString target;      // bin / i18n / config
        QString path;        // 包内相对路径
        QString sha256;      // 期望值，可为空表示不校验
        qint64  size;
        bool    executable;
    };

    struct Package
    {
        Package() : size(0) {}
        QString rootPath;        // U 盘上的 hmi-upgrade 目录
        QString product;
        QString version;
        QString notes;
        QList<FileEntry> files;
        qint64  size;            // 全部文件字节数
    };

    static UpgradeService *instance();

    void refresh() override;          // 周期探测：先判有没有 U 盘，再决定要不要读包
    void scan();                      // 完整扫描：找挂载点 + 解析清单
    void verify();                    // 逐文件校验 SHA-256
    void install();                   // 覆盖安装（失败自动回滚）
    void rollback();                  // 用 .bak 恢复上一版
    void restart();                   // 板端 sync + reboot

    bool isBusy() const;              // 校验 / 安装 / 回滚进行中（此时介质变化不能打断）
    bool hasPackage() const;
    const Package &package() const;
    QString mediaPath() const;        // 当前【有升级包的】U 盘挂载点；没有包时为空
    QStringList detectedMedia() const;// 最近一次探测到的介质挂载点（与有没有包无关）
    State state() const;
    int progress() const;
    QString message() const;
    QString currentVersion() const;   // 程序自身版本
    QString pendingVersion() const;   // 已安装待重启生效的版本
    bool needsRestart() const;

    // 主程序这一版会覆盖到哪个文件。页面和 --upgrade-selftest 都显示它：
    // 「装到哪」是现场最容易搞错的一件事（本板必须落到 /QtApplication，
    // 写 /usr/bin 会被 S70launcher 忽略），能直接看到比翻文档快。
    static QString binInstallPath();

    // 包根目录名与候选挂载根，可被 ini 的 [upgrade] 段覆盖
    static QString packageDirName();
    static QStringList mediaRoots();

    // 从 /proc/mounts 的文本解析出可移动介质挂载点（U 盘优先，其次 TF 卡）。
    // 抽成纯函数是为了能离线验证：这段「按设备名 + 文件系统 + 排除内部盘」的
    // 判定逻辑正是之前漏掉 /mnt/usb/sda1 的地方，不该只能靠上板才能测。
    static QStringList parseMountTable(const QString &mountsText);

    // 板端热插拔脚本实际使用的挂载父目录（/mnt/usb 等）。
    // 从 /proc/mounts 拿不到时靠它兜底，也是 ini 未配置时的默认探测范围。
    static QStringList mediaParents();

signals:
    void stateChanged(UpgradeService::State state);
    void progressChanged(int percent, const QString &text);
    void packageChanged();

    // GUI → 工作线程（文件 IO 都在那边做，见 upgradeworker.h）
    void requestHash(const QString &path);
    void requestInstall(const QString &src, const QString &dst,
                        bool executable, bool backupOld);
    void requestRestore(const QString &dst, const QString &bak);

private:
    explicit UpgradeService(QObject *parent = nullptr);
    ~UpgradeService() override;

    void setState(State state, const QString &message = QString());
    void setProgress(int percent, const QString &text);
    // 只在「包信息真的变了」时发 packageChanged：
    // refresh() 在「插着盘但没放包」这种稳态下每 5s 重扫一次清单，
    // 无条件 emit 会让页面每 5s 重建整块文本（板端 800x480 可见跳字）。
    // 记下上次广播时的包指纹，用于去重。
    void emitPackageChangedIfChanged();
    QString packageFingerprint() const;

    void startWorker();
    void stepVerify();
    void advanceVerify();
    void stepInstall();
    void continueRollback();

    // 工作线程回来的结果（都在 GUI 线程执行）
    void onHashFinished(const QString &hexDigest);
    void onInstallFinished(bool ok, const QString &error);
    void onRestoreFinished(bool ok);

    // 校验/安装的「当前待办」——请求发出去之后、结果回来之前的上下文
    struct PendingOp
    {
        enum Kind { None, Verify, Install, Rollback };
        PendingOp() : kind(None), index(0) {}
        Kind    kind;
        int     index;         // 第几个文件
        QString src;           // 供错误文案用
        QString dst;
        QString bak;
    };

    static QString targetPathFor(const FileEntry &entry);
    static QString targetPathForTarget(const QString &target, const QString &fileName);
    // state 文件只有几百字节，留在 GUI 线程写（不构成阻塞），
    // 真正耗时的是 SHA-256 与大文件复制，那些已挪到 worker。
    static QString stateFilePath();
    static bool writeStateFile(const QString &version, const QString &backupDir);

    Package m_package;
    QString m_mediaRoot;              // 有升级包的那个介质根（无包时为空）
    QStringList m_detected;           // 最近一次探测到的介质根（有序，USB 优先）
    State   m_state;
    int     m_progress;
    QString m_message;
    QString m_pendingVersion;
    int     m_step;                   // 当前处理到第几个文件
    QString m_lastEmittedFingerprint; // 上次 packageChanged 广播时的包指纹
    QList<QPair<QString, QString> > m_backups;   // 目标 → 备份

    QThread      *m_thread;
    UpgradeWorker *m_worker;
    PendingOp     m_pending;
    int           m_restoredCount;    // 回滚已恢复个数
};

#endif // UPGRADESERVICE_H
