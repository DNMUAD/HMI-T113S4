#include "upgradeservice.h"

#include "appsettings.h"
#include "logpanel.h"
#include "serviceregistry.h"
#include "singleton.h"
#include "upgradeworker.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cstdio>

namespace {

const char *kProduct = "HMI-T113S4";

// 包内相对路径必须安全：不能是绝对路径、不能含 .. 或盘符，
// 否则一个恶意/错误清单就能把文件写到任意位置。
bool safeRelativePath(const QString &p)
{
    if (p.trimmed().isEmpty())
        return false;
    if (QDir::isAbsolutePath(p) || p.startsWith(QLatin1Char('/')))
        return false;
    if (p.contains(QLatin1String("..")) || p.contains(QLatin1Char(':')))
        return false;
    return true;
}

// 只认这三类目标，具体落盘位置由 targetPathFor() 写死，包无法指定任意路径
bool knownTarget(const QString &t)
{
    return t == QLatin1String("bin") || t == QLatin1String("i18n")
        || t == QLatin1String("config");
}

// /proc/mounts 用八进制转义表示挂载点里的特殊字符（空格 = \040）。
// 不还原的话，标签里带空格的 U 盘路径是错的，后面拼 <挂载点>/hmi-upgrade 必然找不到。
QString unescapeMountField(const QString &s)
{
    if (!s.contains(QLatin1Char('\\')))
        return s;
    QString out;
    out.reserve(s.size());
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s.at(i);
        if (c == QLatin1Char('\\') && i + 3 < s.size()) {
            bool ok = false;
            const int code = s.mid(i + 1, 3).toInt(&ok, 8);
            if (ok && code > 0 && code < 256) {
                out.append(QChar(ushort(code)));
                i += 3;
                continue;
            }
        }
        out.append(c);
    }
    return out;
}

// 设备名白名单：**只认 U 盘**。
//
// 板端最多同时插 3 个 U 盘，内核按接入顺序分配 sda/sdb/sdc，分区是
// sda1、sdb1、sdc1。这里用**前缀**匹配而不是枚举 sda1/sdb1/sdc1——
// 枚举漏一个就少认一块盘，而前缀天然覆盖任意块数。
//
// 为什么不认 /dev/mmcblk：TF 卡槽里插的是**系统镜像卡**，不是升级包介质。
// 把 mmcblk 纳入白名单会让一张装着镜像的 TF 卡被当成升级源——
// 既有误刷风险，也会在「只插了 TF 卡」时错误地报「已插入介质」。
// 所以这里明确只认 /dev/sd*（USB 存储）。
//
// 内部 SDNAND 用户分区是 /dev/by-name/UDISK（ubi 卷），
// 不以 /dev/sd 开头，天然不会命中；excludedMount() 里另有一道兜底。
bool removableDevice(const QString &dev)
{
    return dev.startsWith(QLatin1String("/dev/sd"));
}

// 文件系统白名单：进一步把上面按设备名筛出来的结果收窄到「存储卷」。
// 只看设备名不够——/proc/mounts 里同名设备偶尔还会出现 bind mount 之类。
bool removableFs(const QString &fs)
{
    static const char *const kFs[] = {
        "vfat", "msdos", "exfat", "ntfs", "ntfs3", "fuseblk",
        "ext2", "ext3", "ext4", "iso9660", "udf"
    };
    for (size_t i = 0; i < sizeof(kFs) / sizeof(kFs[0]); ++i) {
        if (fs == QLatin1String(kFs[i]))
            return true;
    }
    return false;
}

struct MountEntry
{
    QString dev;
    QString mnt;
    QString fs;
};

// 内部用户分区 / 根 / boot / TF 卡永远不是升级源
bool excludedMount(const QString &mnt)
{
    if (mnt == QLatin1String("/"))
        return true;
    if (mnt.startsWith(QLatin1String("/boot")))
        return true;
    if (mnt == QLatin1String("/mnt/UDISK"))       // S60mount_udisk 挂的内部 SDNAND 用户区
        return true;
    // TF 卡槽插的是系统镜像卡，不是升级包介质；即使被挂到别处也一律排除
    if (mnt == QLatin1String("/mnt/sdcard") || mnt.startsWith(QLatin1String("/mnt/sdcard/")))
        return true;
    return false;
}

// 名字像不像 U 盘设备节点名：sda1 / sdb1 / sdc1。
// 用于「直接挂在 /mnt/<dev> 下」的老约定（某些 rootfs 就是这么挂的）。
// 不含 mmcblk —— TF 卡插的是系统镜像，不是升级包介质。
bool looksLikeDeviceName(const QString &name)
{
    static const QRegularExpression rx(QStringLiteral("^(sd[a-z]+\\d*|nvme\\d+n\\d+p\\d+|sr\\d+)$"));
    return rx.match(name).hasMatch();
}

// 挂载点是否落在「已知的介质挂载位置」。
//
// 这是本函数最关键的收口：只认 U 盘的挂载子树，外加 /mnt 下名字像
// U 盘设备节点的直接子目录。
// 只按设备名 + 文件系统筛是不够的 —— U 盘和系统盘在内核眼里都是 /dev/sdX，
// 光看它们分不出来，而真正的 U 盘只会挂在这几个约定位置。
//
// 不收 /mnt/sdcard：那是 TF 卡的挂载点，卡里装的是系统镜像，不是升级包。
bool underMediaParent(const QString &mnt)
{
    // 与本板 mdev 约定一致：U 盘 /mnt/usb/<dev>；
    // /media、/run/media 是 systemd/udisks 的自动挂载位置；
    // /mnt/udisk 见于部分全志/瑞芯微 rootfs。
    static const char *const kParents[] = {
        "/mnt/usb", "/mnt/udisk", "/media", "/run/media"
    };
    for (size_t i = 0; i < sizeof(kParents) / sizeof(kParents[0]); ++i) {
        const QLatin1String pre(kParents[i]);
        if (mnt == pre || mnt.startsWith(pre + QLatin1Char('/')))
            return true;
    }

    // /mnt/<dev> 形式：只认直接一层，且名字必须像设备节点。
    // /mnt/wslg/distro、/mnt/UDISK、/mnt/sdcard 这类都不会命中。
    if (mnt.startsWith(QLatin1String("/mnt/"))) {
        const QString rest = mnt.mid(5);
        if (!rest.isEmpty() && !rest.contains(QLatin1Char('/')))
            return looksLikeDeviceName(rest);
    }
    return false;
}

// 排序权重：/mnt/usb 优先，其余介质位置在后。
// 多盘同时插着时，先扫到的那块盘的包胜出——让优先级稳定可预期。
int rootRank(const QString &mnt)
{
    if (mnt == QLatin1String("/mnt/usb") || mnt.startsWith(QLatin1String("/mnt/usb/")))
        return 0;
    return 1;
}

} // namespace

UpgradeService *UpgradeService::instance()
{
    return hmi::singleton<UpgradeService>([]() { return new UpgradeService; });
}

UpgradeService::UpgradeService(QObject *parent)
    // 5s 轮询：只做「插没插 U 盘」的轻量判断，介质变化时才真正读清单
    : DeviceService(QStringLiteral("upgrade"), QObject::tr("U 盘升级"), 5000, parent)
    , m_state(Idle)
    , m_progress(0)
    , m_step(0)
    , m_thread(nullptr)
    , m_worker(nullptr)
    , m_restoredCount(0)
{
    // 上次安装过、还没重启：把待生效版本读出来，页面顶部会提示
    QFile f(stateFilePath());
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
        m_pendingVersion = obj.value(QStringLiteral("version")).toString();
        f.close();
    }

    startWorker();
}

UpgradeService::~UpgradeService()
{
    // 与 BtService 同一套路：先让线程退出，再等它真正结束。
    // worker 无 parent（moveToThread 后由线程 finished 触发 deleteLater），
    // 这里只负责停线程。
    if (m_thread) {
        m_thread->quit();
        m_thread->wait(3000);
    }
}

void UpgradeService::startWorker()
{
    m_thread = new QThread(this);
    m_thread->setObjectName(QStringLiteral("upgradeWorker"));

    m_worker = new UpgradeWorker;          // 无 parent，线程结束时 deleteLater
    m_worker->moveToThread(m_thread);

    // GUI → 工作线程
    connect(this, &UpgradeService::requestHash, m_worker, &UpgradeWorker::hashFile);
    connect(this, &UpgradeService::requestInstall, m_worker, &UpgradeWorker::installFile);
    connect(this, &UpgradeService::requestRestore, m_worker, &UpgradeWorker::restoreFile);

    // 工作线程 → GUI（跨线程自动 QueuedConnection）
    connect(m_worker, &UpgradeWorker::hashFinished, this, &UpgradeService::onHashFinished);
    connect(m_worker, &UpgradeWorker::installFinished, this, &UpgradeService::onInstallFinished);
    connect(m_worker, &UpgradeWorker::restoreFinished, this, &UpgradeService::onRestoreFinished);

    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);

    m_thread->start();
}

QString UpgradeService::packageDirName()
{
    const QString v = AppSettings::instance()->value(QStringLiteral("upgrade/packageDir"));
    return v.trimmed().isEmpty() ? QStringLiteral("hmi-upgrade") : v.trimmed();
}

// 热插拔脚本实际使用的挂载父目录。板端实测（SDK 里的 /etc/mdev/*）：
//   udisk_insert  → /mnt/usb/$MDEV     （U 盘）
// 其余几个是通用发行版的约定，留着兼容别的 rootfs，不影响本板。
// 不含 /mnt/sdcard：TF 卡里装的是系统镜像，不是升级包介质。
QStringList UpgradeService::mediaParents()
{
    return QStringList()
        << QStringLiteral("/mnt/usb")
        << QStringLiteral("/media") << QStringLiteral("/run/media")
        << QStringLiteral("/mnt/udisk") << QStringLiteral("/mnt");
}

QStringList UpgradeService::mediaRoots()
{
    // ini 显式配置优先（桌面调试可以指一个普通目录当 U 盘用，也可现场写死挂载点）
    const QString configured = AppSettings::instance()->value(QStringLiteral("upgrade/roots"));
    if (!configured.trimmed().isEmpty()) {
        QStringList out;
        const QStringList parts = configured.split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &p : parts) {
            const QString t = p.trimmed();
            if (t.isEmpty() || !QFileInfo(t).isDir())
                continue;
            const QString canon = QFileInfo(t).canonicalFilePath();
            const QString clean = QDir::cleanPath(canon.isEmpty() ? t : canon);
            if (!out.contains(clean))
                out << clean;
        }
        return out;
    }

    QFile f(QStringLiteral("/proc/mounts"));
    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString all = QString::fromLocal8Bit(f.readAll());
        f.close();
        return parseMountTable(all);
    }

    // 兜底：/proc/mounts 读不到（极小概率）时，扫挂载父目录的一级子目录。
    // 只收「非空目录」，尽量少把 mdev 留下的空壳目录当成 U 盘。
    QStringList roots;
    const QStringList parents = QStringList()
        << QStringLiteral("/mnt/usb")
        << QStringLiteral("/media") << QStringLiteral("/run/media");
    for (const QString &parent : parents) {
        QDir dir(parent);
        if (!dir.exists())
            continue;
        const QStringList subs = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &sub : subs) {
            const QString path = QDir::cleanPath(dir.absoluteFilePath(sub));
            if (roots.contains(path))
                continue;
            QDir probe(path);
            if (!probe.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot).isEmpty())
                roots << path;
        }
    }
    return roots;
}

QStringList UpgradeService::parseMountTable(const QString &mountsText)
{
    QStringList roots;
    QList<MountEntry> table;

    const QStringList lines = mountsText.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QStringList cols = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (cols.size() < 3)
            continue;
        MountEntry e;
        e.dev = unescapeMountField(cols.at(0));
        e.mnt = unescapeMountField(cols.at(1));
        e.fs  = cols.at(2);
        table.append(e);
    }

    for (const MountEntry &e : table) {
        if (!removableDevice(e.dev) || !removableFs(e.fs))
            continue;
        if (excludedMount(e.mnt) || !underMediaParent(e.mnt))
            continue;
        if (!roots.contains(e.mnt))
            roots << e.mnt;
    }

    std::stable_sort(roots.begin(), roots.end(),
                     [](const QString &a, const QString &b) {
                         return rootRank(a) < rootRank(b);
                     });
    return roots;
}

// ------------------------------------------------------------------ 扫描

void UpgradeService::scan()
{
    m_package = Package();
    m_mediaRoot.clear();
    m_step = 0;

    const QStringList roots = mediaRoots();
    m_detected = roots;

    if (roots.isEmpty()) {
        setState(NoMedia, tr("未检测到 U 盘（已查 %1）")
                              .arg(mediaParents().join(QLatin1Char(' '))));
        emitPackageChangedIfChanged();
        return;
    }

    for (const QString &root : roots) {
        const QString dir = QDir::cleanPath(root + QLatin1Char('/') + packageDirName());
        const QString manifestPath = dir + QLatin1String("/manifest.json");
        if (!QFileInfo::exists(manifestPath))
            continue;

        QFile f(manifestPath);
        if (!f.open(QIODevice::ReadOnly)) {
            setState(NoPackage, tr("无法读取 %1").arg(manifestPath));
            emitPackageChangedIfChanged();
            return;
        }
        const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
        f.close();

        // ---- 清单校验：产品名、版本、文件表 ----
        const QString product = obj.value(QStringLiteral("product")).toString();
        if (!product.isEmpty() && product != QLatin1String(kProduct)) {
            setState(NoPackage, tr("升级包产品不匹配：%1").arg(product));
            emitPackageChangedIfChanged();
            return;
        }
        const QString version = obj.value(QStringLiteral("version")).toString().trimmed();
        if (version.isEmpty()) {
            setState(NoPackage, tr("清单缺少 version"));
            emitPackageChangedIfChanged();
            return;
        }

        Package pkg;
        pkg.rootPath   = dir;
        pkg.product    = product;
        pkg.version    = version;
        pkg.notes      = obj.value(QStringLiteral("notes")).toString();

        const QJsonArray files = obj.value(QStringLiteral("files")).toArray();
        for (const QJsonValue &v : files) {
            const QJsonObject fo = v.toObject();
            FileEntry e;
            e.target     = fo.value(QStringLiteral("target")).toString();
            e.path       = fo.value(QStringLiteral("path")).toString();
            e.sha256     = fo.value(QStringLiteral("sha256")).toString().trimmed();
            e.size       = static_cast<qint64>(fo.value(QStringLiteral("size")).toDouble());
            e.executable = fo.value(QStringLiteral("mode")).toString().contains(QLatin1String("755"));

            if (!knownTarget(e.target) || !safeRelativePath(e.path)) {
                setState(NoPackage, tr("清单路径非法：%1 → %2").arg(e.target, e.path));
                emitPackageChangedIfChanged();
                return;
            }
            pkg.size += e.size;
            pkg.files << e;
        }

        if (pkg.files.isEmpty()) {
            setState(NoPackage, tr("清单里没有任何文件"));
            emitPackageChangedIfChanged();
            return;
        }

        m_package = pkg;
        m_mediaRoot = root;
        setState(PackageFound, tr("发现升级包 v%1（%2 个文件）").arg(version).arg(pkg.files.size()));
        setProgress(0, QString());
        emitPackageChangedIfChanged();
        return;
    }

    // 找到了介质但没有包：把「盘在哪」明确说出来。
    // 旧实现到这里只留 m_mediaRoot 为空，页面于是显示「未检测到 U 盘」——
    // 插着盘却报没盘，是最容易误判成路径错误的一种表现。
    // message 里不重复介质路径（页面「介质」一行已经报了），只说缺什么、该放哪。
    setState(NoPackage, tr("U 盘里没有 %1/manifest.json，请把升级包拷到盘根目录")
                            .arg(packageDirName()));
    emitPackageChangedIfChanged();
}

// ------------------------------------------------------------------ 校验

void UpgradeService::verify()
{
    if (m_package.files.isEmpty())
        return;
    if (m_state != PackageFound && m_state != VerifyFailed && m_state != NoPackage)
        return;

    m_step = 0;
    setState(Verifying, tr("正在校验…"));
    setProgress(0, tr("开始校验"));

    // 每 tick 处理一个文件，避免大文件把 UI 卡死
    QTimer::singleShot(0, this, &UpgradeService::stepVerify);
}

void UpgradeService::stepVerify()
{
    if (m_state != Verifying)
        return;

    if (m_step >= m_package.files.size()) {
        setProgress(100, tr("校验通过"));
        setState(Verified, tr("校验通过，可以升级"));
        return;
    }

    const FileEntry &e = m_package.files.at(m_step);
    const QString src = QDir::cleanPath(m_package.rootPath + QLatin1Char('/') + e.path);

    // 存在性/大小这类 stat 很快，留在 GUI 线程没问题；
    // 只有 SHA-256 要读整文件，交给 worker。
    if (!QFileInfo(src).exists() || !QFileInfo(src).isFile()) {
        const QString error = tr("包内缺少 %1").arg(e.path);
        setProgress(0, error);
        setState(VerifyFailed, error);
        LogPanel::post(tr("升级包校验失败：%1").arg(error), LogPanel::Error);
        return;
    }
    const qint64 actualSize = QFileInfo(src).size();
    if (e.size > 0 && actualSize != e.size) {
        const QString error = tr("%1 大小不符（期望 %2，实际 %3）")
                                  .arg(e.path).arg(e.size).arg(actualSize);
        setProgress(0, error);
        setState(VerifyFailed, error);
        LogPanel::post(tr("升级包校验失败：%1").arg(error), LogPanel::Error);
        return;
    }
    if (e.sha256.isEmpty()) {
        // 清单没给校验和就只验存在性，无需进 worker
        advanceVerify();
        return;
    }

    m_pending.kind  = PendingOp::Verify;
    m_pending.index = m_step;
    m_pending.src   = src;
    emit requestHash(src);
}

// 校验推进到下一个文件（GUI 线程）
void UpgradeService::advanceVerify()
{
    ++m_step;
    setProgress(m_step * 100 / m_package.files.size(),
                tr("已校验 %1/%2").arg(m_step).arg(m_package.files.size()));
    QTimer::singleShot(0, this, &UpgradeService::stepVerify);
}

void UpgradeService::onHashFinished(const QString &hexDigest)
{
    if (m_state != Verifying || m_pending.kind != PendingOp::Verify)
        return;

    const FileEntry &e = m_package.files.at(m_pending.index);
    m_pending.kind = PendingOp::None;

    if (hexDigest.isEmpty()) {
        const QString error = tr("%1 读取失败或读取中断").arg(e.path);
        setProgress(0, error);
        setState(VerifyFailed, error);
        LogPanel::post(tr("升级包校验失败：%1").arg(error), LogPanel::Error);
        return;
    }
    if (hexDigest.compare(e.sha256, Qt::CaseInsensitive) != 0) {
        const QString error = tr("%1 校验和不符").arg(e.path);
        setProgress(0, error);
        setState(VerifyFailed, error);
        LogPanel::post(tr("升级包校验失败：%1").arg(error), LogPanel::Error);
        return;
    }
    advanceVerify();
}

// ------------------------------------------------------------------ 安装

QString UpgradeService::targetPathFor(const FileEntry &entry)
{
    return targetPathForTarget(entry.target, QFileInfo(entry.path).fileName());
}

QString UpgradeService::targetPathForTarget(const QString &target, const QString &fileName)
{
#ifdef HMI_DEVICE_TARGET
    // 板端实际部署位置。
    //
    // bin 首选根目录 /QtApplication，其次才是 /usr/bin/QtApplication ——
    // 这不是随便挑的，必须与开机脚本 S70launcher 的探测顺序一致：
    //
    //   for candidate in /QtApplication /usr/bin/QtApplication /usr/bin/Launcher
    //
    // S70launcher 取「第一个存在的可执行文件」来启动。本板 SDK 的 rootfs 里
    // 实际存在的是 /QtApplication（/usr/bin/QtApplication 根本不存在），
    // 所以只往 /usr/bin 写会导致：升级显示成功、重启后 launcher 仍然拉起根目录
    // 那个旧二进制，升级等于没生效。写到 /QtApplication 才是「重启即生效」。
    //
    // 想改用 /usr/bin 的情形：该板 rootfs 里没有 /QtApplication，
    // 或有意让 launcher 走第二个候选。此时把 upgrade/binTarget 配置成
    // usrbin 即可，不需要改代码。
    if (target == QLatin1String("bin"))
        return binInstallPath();
    if (target == QLatin1String("i18n"))
        return QStringLiteral("/usr/share/hmi/i18n/") + fileName;
    return QStringLiteral("/etc/hmi.ini");
#else
    // 桌面 Kit 调试走沙箱：普通用户没有 /usr/bin、/etc 的写权限，
    // 而且 --upgrade-selftest 会真的覆盖文件，不该动开发机的系统目录。
    // 换成沙箱后「复制 / 备份 / rename 原子替换 / 回滚」的完整逻辑仍然原样跑通，
    // 与 docs/UPGRADE.md 的「桌面调试」一节保持一致。
    const QString base = QCoreApplication::applicationDirPath()
                         + QStringLiteral("/_upgrade_target");
    if (target == QLatin1String("bin"))
        return base + QStringLiteral("/QtApplication");
    if (target == QLatin1String("i18n"))
        return base + QStringLiteral("/i18n/") + fileName;
    return base + QStringLiteral("/hmi.ini");
#endif
}

// 主程序落盘位置。默认取根目录（与 S70launcher 的第一候选一致），
// ini 的 [upgrade] binTarget=usrbin 可切到 /usr/bin。
QString UpgradeService::binInstallPath()
{
#ifdef HMI_DEVICE_TARGET
    const QString v = AppSettings::instance()
                          ->value(QStringLiteral("upgrade/binTarget"))
                          .trimmed().toLower();
    if (v == QLatin1String("usrbin") || v == QLatin1String("usr/bin")
        || v == QLatin1String("/usr/bin"))
        return QStringLiteral("/usr/bin/QtApplication");
    return QStringLiteral("/QtApplication");
#else
    return QCoreApplication::applicationDirPath() + QStringLiteral("/_upgrade_target/QtApplication");
#endif
}

void UpgradeService::install()
{
    if (m_state != Verified)
        return;

    m_step = 0;
    m_backups.clear();
    setState(Installing, tr("正在安装…"));
    setProgress(0, tr("开始安装"));
    QTimer::singleShot(0, this, &UpgradeService::stepInstall);
}

void UpgradeService::stepInstall()
{
    if (m_state != Installing)
        return;

    if (m_step >= m_package.files.size()) {
        // 全部覆盖完成，记录待生效版本
        writeStateFile(m_package.version, QString());
        m_pendingVersion = m_package.version;
        setProgress(100, tr("安装完成"));
        setState(Installed, tr("已安装 v%1，重启后生效").arg(m_package.version));
        LogPanel::post(tr("升级包 v%1 安装完成，%2 个文件已覆盖，等待重启")
                           .arg(m_package.version).arg(m_package.files.size()),
                       LogPanel::Ok);
        return;
    }

    const FileEntry &e = m_package.files.at(m_step);
    const QString dst = targetPathFor(e);
    const QString src = QDir::cleanPath(m_package.rootPath + QLatin1Char('/') + e.path);

    // 落盘整套流程（.new → 权限 → .bak → rename）都在 worker 里做，
    // 这里只记下「这一轮在处理第几个文件」，结果由 onInstallFinished 接。
    m_pending.kind  = PendingOp::Install;
    m_pending.index = m_step;
    m_pending.dst   = dst;
    m_pending.bak   = dst + QStringLiteral(".bak");
    m_pending.src   = e.path;
    emit requestInstall(src, dst, e.executable, true);
}

void UpgradeService::onInstallFinished(bool ok, const QString &error)
{
    if (m_state != Installing || m_pending.kind != PendingOp::Install)
        return;

    const FileEntry &e = m_package.files.at(m_pending.index);
    const QString dst  = m_pending.dst;
    const QString bak  = m_pending.bak;
    m_pending.kind = PendingOp::None;

    if (!ok) {
        LogPanel::post(tr("安装失败：%1，开始回滚").arg(error), LogPanel::Error);
        // worker 可能在备份之前就失败了，只有 .bak 真存在才记入回滚表
        if (QFileInfo::exists(bak))
            m_backups.append(qMakePair(dst, bak));
        rollback();
        setState(InstallFailed, error);
        setProgress(0, error);
        return;
    }

    if (QFileInfo::exists(bak))
        m_backups.append(qMakePair(dst, bak));

    ++m_step;
    setProgress(m_step * 90 / m_package.files.size(),
                tr("已覆盖 %1/%2").arg(m_step).arg(m_package.files.size()));
    Q_UNUSED(e)
    QTimer::singleShot(0, this, &UpgradeService::stepInstall);
}

// ------------------------------------------------------------------ 回滚

void UpgradeService::rollback()
{
    if (m_backups.isEmpty()) {
        // 没有备份 ≠ 什么都不用做：目标文件原本不存在（首次安装），
        // 或者安装失败发生在备份之前。此时「待生效」标记同样必须清掉，
        // 否则页面会一直提示「待生效 vX」而实际什么都没生效。
        // 这条分支以前直接 return，导致 --upgrade-selftest 第一轮会残留
        // hmi-upgrade-state.json。
        m_pendingVersion.clear();
        writeStateFile(QString(), QString());
        setState(RolledBack, tr("没有可回滚的备份"));
        return;
    }

    setState(RollingBack, tr("正在回滚…"));
    m_restoredCount = 0;
    continueRollback();
}

// 逆序逐个恢复：每恢复一个就回 worker 再来下一个，直到表空。
// 之所以不一次性把整表丢给 worker：回滚是异常路径，逐条回报便于
// 单个文件恢复失败时把「恢复了几个」如实报出来。
void UpgradeService::continueRollback()
{
    if (m_state != RollingBack)
        return;

    if (m_backups.isEmpty()) {
        m_pendingVersion.clear();
        writeStateFile(QString(), QString());
        setState(RolledBack, tr("已回滚 %1 个文件").arg(m_restoredCount));
        LogPanel::post(tr("升级回滚完成，恢复 %1 个文件").arg(m_restoredCount),
                       LogPanel::Warn);
        return;
    }

    const QPair<QString, QString> item = m_backups.takeLast();   // 最后写入的最先退回
    m_pending.kind = PendingOp::Rollback;
    m_pending.dst  = item.first;
    m_pending.bak  = item.second;
    emit requestRestore(item.first, item.second);
}

void UpgradeService::onRestoreFinished(bool ok)
{
    if (m_state != RollingBack || m_pending.kind != PendingOp::Rollback)
        return;

    m_pending.kind = PendingOp::None;
    if (ok)
        ++m_restoredCount;
    QTimer::singleShot(0, this, &UpgradeService::continueRollback);
}

// ------------------------------------------------------------------ 重启

void UpgradeService::restart()
{
#ifdef HMI_DEVICE_TARGET
    LogPanel::post(tr("正在同步并重启…"), LogPanel::Warn);
    // 先 sync 落盘再 reboot，避免刚写入的文件还在 page cache 里就断电
    QProcess::startDetached(QStringLiteral("sh"),
                            QStringList() << QStringLiteral("-c")
                                          << QStringLiteral("sync; sleep 1; reboot"));
#else
    LogPanel::post(tr("桌面环境不执行重启：请手动关闭程序后重新启动"),
                   LogPanel::Warn);
#endif
}

// ------------------------------------------------------------------ 查询

bool UpgradeService::hasPackage() const
{
    return !m_package.rootPath.isEmpty() && !m_package.files.isEmpty();
}

bool UpgradeService::isBusy() const
{
    return m_state == Verifying || m_state == Installing || m_state == RollingBack;
}

const UpgradeService::Package &UpgradeService::package() const
{
    return m_package;
}

QString UpgradeService::mediaPath() const
{
    return m_mediaRoot;
}

QStringList UpgradeService::detectedMedia() const
{
    return m_detected;
}

UpgradeService::State UpgradeService::state() const
{
    return m_state;
}

int UpgradeService::progress() const
{
    return m_progress;
}

QString UpgradeService::message() const
{
    return m_message;
}

QString UpgradeService::currentVersion() const
{
    return QCoreApplication::applicationVersion();
}

QString UpgradeService::pendingVersion() const
{
    return m_pendingVersion;
}

bool UpgradeService::needsRestart() const
{
    return !m_pendingVersion.isEmpty()
        && m_pendingVersion != QCoreApplication::applicationVersion();
}

// ------------------------------------------------------------------ 周期探测

void UpgradeService::refresh()
{
    const QStringList roots = mediaRoots();

    // 介质集合变化（插/拔/换盘）才重新读清单，避免每 5s 解析一次 JSON。
    // 旧实现用「m_mediaRoot 为空」当重扫条件，可 m_mediaRoot 只在找到包时才赋值，
    // 于是「插着盘但没放包」会每轮都重扫一遍，还顺手把状态刷回 NoMedia。
    const bool mediaChanged = (roots != m_detected);

    if (roots.isEmpty()) {
        const bool hadMedia = !m_detected.isEmpty();
        m_detected.clear();

        // 安装 / 校验 / 回滚进行中不打断：那几个状态由 stepXxx() 的定时器推进，
        // 中途把 m_package 清掉会让步进逻辑读到空的文件表。
        // 拔盘导致的读写失败会由那几步自己的错误分支处理（并触发回滚）。
        if (isBusy())
            return;

        // 盘没了，包也必须作废：否则按钮还停在「可校验」，点下去报一堆
        // 「包内缺少 xxx」，反而看不出真实原因（盘拔了）。
        m_mediaRoot.clear();
        m_package = Package();

        if (hadMedia) {
            setState(NoMedia, tr("U 盘已拔出"));      // 有盘 → 没盘
        } else if (m_state != NoMedia) {
            setState(NoMedia, tr("未检测到 U 盘"));    // 启动时就没插盘
        }
        emitPackageChangedIfChanged();
        publish(DeviceOff, tr("无 U 盘"));
        return;
    }

    publish(DeviceReady, m_mediaRoot.isEmpty() ? roots.join(QStringLiteral(", ")) : m_mediaRoot);

    // 什么时候重扫清单：
    //   · 介质集合变了（插/拔/换盘）；
    //   · 还没扫过；
    //   · 当前手上没有包 —— 盘一直插着、用户才把 hmi-upgrade/ 拷进去的情况，
    //     介质没变但包出现了，必须能自动发现。这一条只是几次 QFileInfo::exists，
    //     5s 一次的开销可以忽略；反过来漏掉它，用户会觉得「拷了包不识别」。
    if (mediaChanged || m_state == Idle || !hasPackage())
        scan();
}

// ------------------------------------------------------------------ 内部

void UpgradeService::setState(State state, const QString &message)
{
    const QString next = message.isEmpty() ? m_message : message;
    // 状态和文案都没变就不要再广播：refresh() 在「插着盘但没有包」时每 5s 重扫一次，
    // 每次都发 stateChanged 会让页面无谓地重建整块文本（800x480 上有肉眼可见的跳字）。
    // 真正需要通知处理方的是「变化」。
    if (state == m_state && next == m_message)
        return;

    m_state = state;
    m_message = next;
    emit stateChanged(state);
}

void UpgradeService::setProgress(int percent, const QString &text)
{
    m_progress = qBound(0, percent, 100);
    emit progressChanged(m_progress, text);
}

// 包信息的指纹：覆盖 UI 上会显示的全部字段。
// 只有指纹变化才需要通知页面重建文本。
QString UpgradeService::packageFingerprint() const
{
    if (!hasPackage())
        return QStringLiteral("-");      // 无包：单一取值，天然去重

    QStringList parts;
    parts << m_package.rootPath
          << m_package.version
          << m_package.notes
          << QString::number(m_package.size)
          << QString::number(m_package.files.size());
    for (const FileEntry &f : m_package.files)
        parts << f.target << f.path << QString::number(f.size);
    return parts.join(QLatin1Char('|'));
}

void UpgradeService::emitPackageChangedIfChanged()
{
    const QString fp = packageFingerprint();
    if (fp == m_lastEmittedFingerprint)
        return;
    m_lastEmittedFingerprint = fp;
    emit packageChanged();          // 唯一真正广播 packageChanged 的地方
}

QString UpgradeService::stateFilePath()
{
#ifdef HMI_DEVICE_TARGET
    return QStringLiteral("/etc/hmi-upgrade-state.json");
#else
    // 桌面 Kit 没有 /etc 写权限，也和文档里「桌面在 exe 同目录」的说法保持一致
    return QCoreApplication::applicationDirPath() + QStringLiteral("/hmi-upgrade-state.json");
#endif
}

bool UpgradeService::writeStateFile(const QString &version, const QString &backupDir)
{
    // 传空版本 = 清除待生效标记（回滚时用）
    if (version.isEmpty()) {
        QFile::remove(stateFilePath());
        return true;
    }

    QJsonObject obj;
    obj.insert(QStringLiteral("version"), version);
    obj.insert(QStringLiteral("installedAt"),
               QDateTime::currentDateTime().toString(Qt::ISODate));
    if (!backupDir.isEmpty())
        obj.insert(QStringLiteral("staging"), backupDir);

    QFile f(stateFilePath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    f.close();
    return true;
}

HMI_REGISTER_SERVICE("upgrade", UpgradeService)
