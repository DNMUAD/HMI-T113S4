// U 盘升级模块的离线自检入口。
//
// 两组用例：
//   1) 挂载点识别 —— 把 /proc/mounts 的内容喂给 parseMountTable()，
//      验证 /mnt/usb/sda1 这类挂载点能被认出来、系统分区不会被误认。
//      这一组是本次修 bug 的核心：旧实现完全不认识 /mnt/usb/<dev> 这个约定。
//   2) 热插拔状态机 —— 用临时目录模拟 U 盘，在「空盘 / 拷入包 / 拔盘」
//      三个阶段打桩 refresh()，验证状态迁移和「不拔插也能发现新包」。
//
// 全部在桌面上跑，不需要板子和真 U 盘。
// 用法：bash tools/upgrade-tests/run-tests.sh
#include "appsettings.h"
#include "upgradeservice.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <cstdio>

namespace {

int g_failures = 0;

void checkList(const char *what, const QStringList &got, const QStringList &want)
{
    const bool ok = (got == want);
    printf("%s %-30s got=[%s] want=[%s]\n", ok ? "OK  " : "FAIL", what,
           qPrintable(got.join(QStringLiteral(", "))),
           qPrintable(want.join(QStringLiteral(", "))));
    if (!ok)
        ++g_failures;
}

void checkBool(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "OK  " : "FAIL", what);
    if (!ok)
        ++g_failures;
}

// ---------------------------------------------------------------- 第 1 组

// 板端实测：两块 U 盘 + 内部 SDNAND 用户分区
const char *kBoardMounts =
    "rootfs / rootfs rw 0 0\n"
    "/dev/root / ext4 rw,relatime 0 0\n"
    "proc /proc proc rw,relatime 0 0\n"
    "sysfs /sys sysfs rw,relatime 0 0\n"
    "devtmpfs /dev devtmpfs rw,relatime 0 0\n"
    "tmpfs /tmp tmpfs rw,relatime 0 0\n"
    "/dev/by-name/UDISK /mnt/UDISK vfat rw,relatime 0 0\n"
    "/dev/sda1 /mnt/usb/sda1 vfat rw,noatime,async,errors=continue 0 0\n"
    "/dev/sdb1 /mnt/usb/sdb1 vfat rw,noatime,async,errors=continue 0 0\n";

const char *kNoUsb =
    "/dev/root / ext4 rw,relatime 0 0\n"
    "/dev/by-name/UDISK /mnt/UDISK vfat rw,relatime 0 0\n"
    "devtmpfs /dev devtmpfs rw,relatime 0 0\n";

// 板端最多同时插 3 个 U 盘：内核按接入顺序给 sda/sdb/sdc。
// 判定必须用前缀匹配 /dev/sd，而不是枚举 sda1/sdb1——枚举漏一块就少认一块盘。
const char *kThreeUsb =
    "/dev/root / ext4 rw,relatime 0 0\n"
    "/dev/by-name/UDISK /mnt/UDISK vfat rw,relatime 0 0\n"
    "/dev/sda1 /mnt/usb/sda1 vfat rw,noatime,async,errors=continue 0 0\n"
    "/dev/sdb1 /mnt/usb/sdb1 vfat rw,noatime,async,errors=continue 0 0\n"
    "/dev/sdc1 /mnt/usb/sdc1 vfat rw,noatime,async,errors=continue 0 0\n";

// 第三块盘既不是 sda 也不是 sdb：验证「只有 sdc1 带包」时能定位到它。
const char *kOnlyThirdHasPkg =
    "/dev/sda1 /mnt/usb/sda1 vfat rw,noatime 0 0\n"
    "/dev/sdb1 /mnt/usb/sdb1 vfat rw,noatime 0 0\n"
    "/dev/sdc1 /mnt/usb/sdc1 vfat rw,noatime 0 0\n";

// 挂载点带空格时 /proc/mounts 会写成 \040
const char *kSpaced =
    "/dev/sda1 /mnt/usb/My\\040Disk vfat rw 0 0\n"
    "/dev/sdb1 /mnt/usb/Other\\040Stick vfat rw 0 0\n";

// TF 卡：卡里装的是系统镜像，不是升级包介质，必须完全排除。
// 这几条覆盖三种可能的挂载位置（/mnt/sdcard、/media、/mnt 直挂），
// 都在 /dev/mmcblk 设备上，一个都不能被当成升级源。
const char *kTfCard =
    "/dev/mmcblk1p1 /mnt/sdcard/mmcblk1p1 vfat rw 0 0\n"
    "/dev/mmcblk1p2 /media/mmcblk1p2 ext4 rw 0 0\n"
    "/dev/mmcblk0p1 /mnt/UDISK vfat rw 0 0\n"
    "/dev/mmcblk0p2 /mnt/mmcblk0p2 vfat rw 0 0\n";

// 同一设备既挂在 U 盘位置又 bind 到 /boot：/boot 必须被排除
const char *kBootBind =
    "/dev/sda1 /mnt/usb/sda1 vfat rw 0 0\n"
    "/dev/sda1 /boot vfat rw 0 0\n";

// 常见发行版的挂载约定 + 必须排除的系统目录
const char *kDistroConventions =
    "/dev/sda1 / ext4 rw 0 0\n"
    "/dev/sda2 /usr ext4 rw 0 0\n"
    "/dev/sdc1 /media/user/USB\\040STICK vfat rw 0 0\n"
    "/dev/sdd1 /run/media/user/EFI ntfs rw 0 0\n"
    "/dev/sde1 /mnt/sde1 vfat rw 0 0\n"
    "/dev/sdf1 /mnt/wslg/distro ext4 rw 0 0\n"
    "/dev/mmcblk0p1 /mnt/UDISK vfat rw 0 0\n"
    "tmpfs /run/user/1000 tmpfs rw 0 0\n";

// 设备名像 U 盘，但文件系统不是存储卷
const char *kNoFsName =
    "/dev/sda1 /mnt/usb/sda1 squashfs ro 0 0\n";

void testMountTable()
{
    printf("\n=== 第 1 组：挂载点识别 ===\n");

    checkList("板端两块U盘",
              UpgradeService::parseMountTable(QString::fromUtf8(kBoardMounts)),
              QStringList() << QStringLiteral("/mnt/usb/sda1")
                            << QStringLiteral("/mnt/usb/sdb1"));

    // 板端上限 3 个 U 盘：第三块是 sdc1，前缀匹配必须自动覆盖，不能靠枚举
    checkList("板端三块U盘(sda/sdb/sdc)",
              UpgradeService::parseMountTable(QString::fromUtf8(kThreeUsb)),
              QStringList() << QStringLiteral("/mnt/usb/sda1")
                            << QStringLiteral("/mnt/usb/sdb1")
                            << QStringLiteral("/mnt/usb/sdc1"));

    checkList("三块盘按sda→sdb→sdc排序",
              UpgradeService::parseMountTable(QString::fromUtf8(kOnlyThirdHasPkg)),
              QStringList() << QStringLiteral("/mnt/usb/sda1")
                            << QStringLiteral("/mnt/usb/sdb1")
                            << QStringLiteral("/mnt/usb/sdc1"));

    checkList("无U盘时不报介质",
              UpgradeService::parseMountTable(QString::fromUtf8(kNoUsb)),
              QStringList());

    checkList("路径含空格还原\\040",
              UpgradeService::parseMountTable(QString::fromUtf8(kSpaced)),
              QStringList() << QStringLiteral("/mnt/usb/My Disk")
                            << QStringLiteral("/mnt/usb/Other Stick"));

    // TF 卡是系统镜像卡，不是升级包介质：任何挂载位置都不能被识别
    checkList("TF卡(系统镜像)一律排除",
              UpgradeService::parseMountTable(QString::fromUtf8(kTfCard)),
              QStringList());

    checkList("U盘与TF卡同插时只报U盘",
              UpgradeService::parseMountTable(
                  QString::fromUtf8(kBoardMounts) + QString::fromUtf8(kTfCard)),
              QStringList() << QStringLiteral("/mnt/usb/sda1")
                            << QStringLiteral("/mnt/usb/sdb1"));

    checkList("U盘优先于boot bind挂载",
              UpgradeService::parseMountTable(QString::fromUtf8(kBootBind)),
              QStringList() << QStringLiteral("/mnt/usb/sda1"));

    checkList("发行版约定位置，排除系统目录",
              UpgradeService::parseMountTable(QString::fromUtf8(kDistroConventions)),
              QStringList() << QStringLiteral("/media/user/USB STICK")
                            << QStringLiteral("/run/media/user/EFI")
                            << QStringLiteral("/mnt/sde1"));

    checkList("排除非存储文件系统",
              UpgradeService::parseMountTable(QString::fromUtf8(kNoFsName)),
              QStringList());
}

// ---------------------------------------------------------------- 第 2 组

void testHotplug()
{
    printf("\n=== 第 2 组：热插拔状态机 ===\n");

    const QString base = QStringLiteral("/tmp/hmi-upgrade-hotplug");
    const QString usb  = base + QStringLiteral("/usb");
    QDir(base).removeRecursively();
    QDir().mkpath(usb);

    // 用 ini 把「U 盘」指到临时目录（桌面调试的标准做法）
    QFile cfg(base + QStringLiteral("/hmi.ini"));
    if (cfg.open(QIODevice::WriteOnly)) {
        cfg.write("[upgrade]\nroots=" + usb.toLocal8Bit() + "\n");
        cfg.close();
    }
    AppSettings::instance()->load(base + QStringLiteral("/hmi.ini"));

    UpgradeService *svc = UpgradeService::instance();

    // --- 阶段 1：插着盘但盘里没有包 ---
    svc->refresh();
    printf("  空盘：state=%d detected=[%s] hasPkg=%d\n", int(svc->state()),
           qPrintable(svc->detectedMedia().join(QStringLiteral(","))),
           int(svc->hasPackage()));
    checkBool("空盘报 NoPackage 而不是 NoMedia", svc->state() == UpgradeService::NoPackage);
    checkBool("空盘时仍能报出介质路径", !svc->detectedMedia().isEmpty());
    checkBool("空盘时 mediaPath 为空（没有包）", svc->mediaPath().isEmpty());

    // --- 阶段 2：盘一直插着，用户后补拷入升级包 ---
    // 这是旧实现的另一个盲点：它只在「找到包」时记介质，
    // 重扫条件也依赖那个字段，于是拷进来的包要拔插一次才认。
    QDir().mkpath(usb + QStringLiteral("/hmi-upgrade"));
    QFile m(usb + QStringLiteral("/hmi-upgrade/manifest.json"));
    if (m.open(QIODevice::WriteOnly)) {
        m.write("{\"product\":\"HMI-T113S4\",\"version\":\"9.9.9\","
                "\"files\":[{\"target\":\"config\",\"path\":\"hmi.ini\",\"size\":0,\"sha256\":\"\"}]}");
        m.close();
    }
    svc->refresh();
    printf("  拷入包：state=%d media=[%s] hasPkg=%d\n", int(svc->state()),
           qPrintable(svc->mediaPath()), int(svc->hasPackage()));
    checkBool("不拔插也能发现新拷入的包", svc->state() == UpgradeService::PackageFound);
    checkBool("发现包后 mediaPath 指向该盘", svc->mediaPath() == usb);

    // --- 阶段 3：拔盘 ---
    QDir(usb).removeRecursively();
    svc->refresh();
    printf("  拔盘：state=%d detected=[%s] hasPkg=%d\n", int(svc->state()),
           qPrintable(svc->detectedMedia().join(QStringLiteral(","))),
           int(svc->hasPackage()));
    checkBool("拔盘后回到 NoMedia", svc->state() == UpgradeService::NoMedia);
    checkBool("拔盘后包被清掉", !svc->hasPackage());

    QDir(base).removeRecursively();
}

// ---------------------------------------------------------------- 第 3 组

// 三个 U 盘同时插着，只有第三块（sdc1）里有升级包。
// 板端上限就是 3 个，这个场景必须能定位到第三个而不是「只认前两个」。
void testThreeDrives()
{
    printf("\n=== 第 3 组：三盘同时插入 ===\n");

    const QString base = QStringLiteral("/tmp/hmi-upgrade-three");
    QDir(base).removeRecursively();

    QStringList roots;
    for (int i = 0; i < 3; ++i) {
        const QString dir = base + QStringLiteral("/sdc%1").arg(i + 1);
        QDir().mkpath(dir);
        roots << dir;
    }

    // 只有第三块盘带包
    const QString pkgDir = roots.at(2) + QStringLiteral("/hmi-upgrade");
    QDir().mkpath(pkgDir);
    QFile m(pkgDir + QStringLiteral("/manifest.json"));
    if (m.open(QIODevice::WriteOnly)) {
        m.write("{\"product\":\"HMI-T113S4\",\"version\":\"3.1.0\","
                "\"files\":[{\"target\":\"config\",\"path\":\"hmi.ini\",\"size\":0,\"sha256\":\"\"}]}");
        m.close();
    }

    QFile cfg(base + QStringLiteral("/hmi.ini"));
    if (cfg.open(QIODevice::WriteOnly)) {
        const QString body = QStringLiteral("[upgrade]\nroots=")
                             + roots.join(QLatin1Char(',')) + QLatin1Char('\n');
        cfg.write(body.toUtf8());
        cfg.close();
    }
    AppSettings::instance()->load(base + QStringLiteral("/hmi.ini"));

    // 这一组同时守住一个 QSettings 的坑：INI 后端把「逗号」当列表分隔符，
    // 写三个路径时 value() 变成 QStringList，用 toString() 读会得到空串。
    // 曾因此让「ini 里配了多个挂载点，程序当没配」悄悄失效。
    const QString rawRoots = AppSettings::instance()->value(QStringLiteral("upgrade/roots"));
    checkBool("ini 三个路径都能读回（QSettings 逗号坑）",
              rawRoots.split(QLatin1Char(','), Qt::SkipEmptyParts).size() == 3);

    UpgradeService *svc = UpgradeService::instance();
    svc->scan();
    printf("  state=%d detected=%d 块 media=[%s] hasPkg=%d\n", int(svc->state()),
           int(svc->detectedMedia().size()), qPrintable(svc->mediaPath()),
           int(svc->hasPackage()));

    checkBool("三块盘都被探测到", svc->detectedMedia().size() == 3);
    checkBool("选中有包的第三块盘", svc->mediaPath() == roots.at(2));
    checkBool("找到升级包", svc->state() == UpgradeService::PackageFound);

    QDir(base).removeRecursively();
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    printf("U 盘升级模块离线自检\n");
    testMountTable();
    testHotplug();
    testThreeDrives();

    printf("\n%s：失败 %d 项\n", g_failures == 0 ? "通过" : "失败", g_failures);
    return g_failures == 0 ? 0 : 1;
}
