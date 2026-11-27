# U 盘升级

通过插入 U 盘、读取升级包、覆盖主程序 / 翻译 / 配置并重启完成升级。

## 设计来源

Qt 官方有 `qt/qtotaupdate`（Embedded Linux OTA Update），但它**不是可复用的 C++ 升级库**：
它的部署与回滚能力来自 **ostree**（`qt-ostree/` 是 Python/shell 调 `ostree admin deploy`），
外加 `dracut` 的 initramfs 钩子和 systemd 服务。要照搬，板端得先有一套 ostree 仓库镜像。

目标板是直接铺文件（`/QtApplication` + `/usr/share/hmi/i18n` + `/etc/hmi.ini`），
没有 ostree，因此**借用它的流程而不是代码**：

```
版本清单 → 完整性校验 → 落入 staging → 原子替换 → 失败回滚 → 重启生效
```

和 ostree 的区别只在"原子替换"的实现：ostree 靠只读快照 + 符号链接切换，
这里靠同目录 `.new` 文件 + `rename()`（POSIX 下 rename 原子且可替换正在运行的可执行文件）。

## 升级包格式

放在 U 盘根目录（目录名可用 `[upgrade] packageDir` 改）：

```
<U盘>/hmi-upgrade/
├── manifest.json
├── QtApplication
├── i18n/HMI-T113S4_zh_CN.qm
└── hmi.ini
```

`manifest.json`：

```json
{
  "product": "HMI-T113S4",
  "version": "1.1.0",
  "notes": "修复界面比例与导航跳转",
  "files": [
    { "target": "bin",    "path": "QtApplication",            "sha256": "…", "size": 665088, "mode": "0755" },
    { "target": "i18n",   "path": "i18n/HMI-T113S4_zh_CN.qm", "sha256": "…", "size": 156 },
    { "target": "config", "path": "hmi.ini",                  "sha256": "…", "size": 1504 }
  ]
}
```

| 字段 | 说明 |
|---|---|
| `product` | 必须等于 `HMI-T113S4`（留空则不校验），防止刷错产品的包 |
| `version` | 显示用；不强制单调递增，现场允许重刷同版本 |
| `files[].target` | 只认 `bin` / `i18n` / `config` 三类 |
| `files[].path` | 包内相对路径，**禁止** `..`、绝对路径、盘符 |
| `files[].sha256` | 留空则只校验存在性与大小 |
| `files[].mode` | 含 `755` 时给可执行权限（主程序必须） |

`target` 决定落盘位置，包无法指定任意路径：

| target | 板端 | 桌面调试 |
|---|---|---|
| `bin` | **`/QtApplication`（首选）**，可配成 `/usr/bin/QtApplication` | `<exe目录>/_upgrade_target/QtApplication` |
| `i18n` | `/usr/share/hmi/i18n/` | `<exe目录>/_upgrade_target/i18n/` |
| `config` | `/etc/hmi.ini` | `<exe目录>/_upgrade_target/hmi.ini` |

### 主程序为什么装到根目录 `/QtApplication`

开机脚本 `/etc/init.d/S70launcher` 按这个顺序找程序，用**第一个存在的可执行文件**：

```sh
for candidate in /QtApplication /usr/bin/QtApplication /usr/bin/Launcher; do
    if [ -x "$candidate" ]; then APP="$candidate"; break; fi
done
```

本板 SDK 的 rootfs 里实际存在的是 **`/QtApplication`**，`/usr/bin/QtApplication` 并不存在。
所以升级只往 `/usr/bin` 写会出现「页面显示安装成功、重启后还是旧程序」——
新文件写了，但 launcher 根本没看那个位置。装到 `/QtApplication` 才是重启即生效。

需要另一种布局（该板 rootfs 没有 `/QtApplication`，或有意走第二候选）时，
在 `/etc/hmi.ini` 里改，不用重编：

```ini
[upgrade]
; 默认 root = /QtApplication；写 usrbin 则装到 /usr/bin/QtApplication
binTarget=usrbin
```

当前生效的落点会显示在升级页「安装到：…」一行，`--upgrade-selftest` 也会打印
`[selftest] bin ...`。现场怀疑升级没生效时，先看这两个地方。

桌面调试之所以换到沙箱目录：普通用户没有 `/usr/bin`、`/etc` 的写权限，
而且 `--upgrade-selftest` 会真的覆盖文件，不该动开发机的系统目录；
换路径后复制 / 备份 / 回滚的完整逻辑仍能跑通并被验证。
（判据是编译宏 `HMI_DEVICE_TARGET`，即 `.pro` 里 `contains(QT_ARCH, arm)` 的交叉编译分支。）

## 安装流程

1. **扫描**：先认介质，再找包。
   - 板端读 `/proc/mounts`，只收「设备名是 U 盘（`/dev/sd*`）+ 文件系统是存储卷（vfat/exfat/ntfs/ext2-4/iso9660/udf）+ 挂载点落在已知介质目录」的条目；
   - 已知介质目录：`/mnt/usb/<dev>`（U 盘）、`/mnt/udisk`、`/media/*`、`/run/media/*`，外加 `/mnt/<dev>` 这种名字像 U 盘设备节点的直接子目录；
   - **排除 TF 卡**：不认 `/dev/mmcblk*`，也不认 `/mnt/sdcard/*`。TF 卡槽里插的是**系统镜像卡**，不是升级包介质；纳入识别会有误刷风险，也会在「只插了 TF 卡」时错误地报「已插入介质」；
   - **排除** `/mnt/UDISK`（`S60mount_udisk` 挂的内部 SDNAND 用户分区）、`/`、`/boot*`；
   - **板端最多同时插 3 个 U 盘**：内核按接入顺序给 `sda`/`sdb`/`sdc`，分区即 `sda1`/`sdb1`/`sdc1`，挂载点 `/mnt/usb/sda1` 等。设备名判定用**前缀** `/dev/sd` 而不是枚举具体盘符，所以第三块、甚至更多都能自动覆盖；
   - 多个 U 盘同时插着时按 `sda → sdb → sdc` 顺序，先扫到带包的那块胜出；
   - 在 `<挂载点>/hmi-upgrade/` 找 `manifest.json`
2. **校验**：逐文件比对大小与 SHA-256，任一不符即中止，**不会**动目标文件
3. **安装**（逐文件，每步一个事件循环 tick，界面不卡）：
   - 复制到 `<目标>.new`（同目录，保证 rename 不跨设备）
   - 已有目标 → 先 `rename` 成 `<目标>.bak`
   - `.new` → 目标（POSIX `rename`，原子且可替换运行中的二进制；直接 `cp` 覆盖会 `ETXTBSY`）
   - 任一步失败 → 按 `.bak` 逆序回滚
4. **记录**：写 `upgrade-state.json`（板端 `/etc/`，桌面在 exe 同目录），
   页面据此显示"待生效版本"
5. **重启**：`sync; sleep 1; reboot`（板端）；桌面只提示不重启

## 「插了盘」和「盘里有包」是两件事

这两个状态分开上报，不要混：

| 情况 | 页面「介质」一行 | 状态 |
|---|---|---|
| 没插盘 | `介质：未检测到 U 盘` | `NoMedia` |
| 插了盘、但没放 `hmi-upgrade/` | `介质：/mnt/usb/sda1（未找到升级包）` | `NoPackage`，状态行提示「U 盘里没有 hmi-upgrade/manifest.json，请把升级包拷到盘根目录」 |
| 插了盘、包也合法 | `介质：/mnt/usb/sda1` | `PackageFound` |

旧版把两者混成一个 `mediaPath()`（只在真找到清单时才赋值），于是「盘插着但没放包」
也显示「未检测到 U 盘」，现场很容易误判成挂载点读错。

另：盘一直插着、用户后补拷贝 `hmi-upgrade/` 进去的情况，轮询会重新扫描清单
（介质没变但包出现了），不需要拔插。

## 制作升级包

板端（交叉编译产物）——注意用 **`python3`**，位置参数顺序是 `<输出目录> <版本号>`：

```bash
python3 tools/make-upgrade-package.py /tmp/hmi-usb 1.0.0 \
    --bin ~/Qt/qtProgram/build-HMI-T113S4-Device-Release/QtApplication \
    --ini etc/hmi.ini \
    --notes "本次改动说明"
```

桌面版：

```bash
python3 tools/make-upgrade-package.py D:/hmi-usb 1.1.0 \
    --bin dist/win/HMI-T113S4.exe \
    --ini etc/hmi.ini \
    --notes "本次改动说明"
```

脚本会算 SHA-256 并写好 manifest，把生成的 `hmi-upgrade/` 整个目录拷到 U 盘根目录即用。

### 脚本的几个行为

| 项 | 说明 |
|---|---|
| Python 版本 | 需要 **Python 3**。用 `python` 跑会明确提示，不再抛 `SyntaxError: Non-ASCII character`（本机 `python` 是 2.7） |
| `<版本号>` | **必填位置参数**，少了会报 `the following arguments are required: version` |
| 路径解析 | 相对路径先按当前目录、再按仓库根解析，所以从仓库根或从 `tools/` 里执行都能跑 |
| `--qm` 省略 | 自动查找：优先与 `--bin` 同构建目录的 `.qm/`，其次 `resources/i18n/*.qm`，再次仓库旁的 `build*/.qm/`（优先 Device Kit）。找不到则**只警告并跳过翻译文件**，包仍生成 |
| `--qm` 指定但不存在 | 硬错误，退出码 2 —— 显式指定了就该按显式执行 |
| `--bin` 不存在 | 硬错误，退出码 2，并提示板端该指向哪个路径 |
| 非 UTF-8 locale | `LANG=C` 下中文提示退化成 `?`，但不会崩，包照常生成 |

只看包内容、不生成文件的话：`python3 tools/make-upgrade-package.py --help`。

> FIXME（待确认）：`tools/make-upgrade-package.py` 只往清单里写 `sha256` 和 `size`，
> 而 `UpgradeService::checkEntry()` 逻辑是「清单 `size` 为空/0 或 `sha256` 为空则跳过该项校验」。
> 也就是说**清单里这两项缺失时校验会被跳过**，与本文档「任一不符即中止」的承诺不一致。
> 目前生成脚本两项都写全，所以正常路径没问题；但手写清单漏字段时会静默放行。
> 要不要改成「清单缺校验和就拒绝安装」需要产品确认——现场手工改包是真实场景。

## 无 U 盘时怎么测

在 exe 同目录放 `hmi.ini`，把任意目录当"U 盘"：

```ini
[upgrade]
roots=/home/user/hmi-usb
```

`[upgrade] roots` 一旦填写就**完全接管**介质探测：只认这里列出的目录，
不去读 `/proc/mounts`。所以现场想写死挂载点时也用它。

然后跑无人值守自检（扫描 → 校验 → 安装 → 回滚，退出码 0 表示全链路通过）：

```bash
./HMI-T113S4 --upgrade-selftest
```

自检装完会立即回滚，不留下改动，适合反复跑。
`--upgrade-selftest` 在桌面 Kit 下写的是 `<exe目录>/_upgrade_target/`，
不碰系统目录。

## 已验证的边界

下表是改完挂载点识别后在桌面 Kit 上的实测结果（Qt 5.15.2，Linux x86_64）：

| 用例 | 期望 | 实测 |
|---|---|---|
| 正常包 | 扫描→校验→安装→回滚全通 | 退出码 0，回滚后文件逐字节恢复为旧内容（含 `.bak`/`.new` 无残留） |
| 包内文件被改 1 字节 | 校验失败不安装 | `hmi.ini 大小不符（期望 2872，实际 2878）`，停在 VerifyFailed，目标目录都没创建 |
| 清单 `path` 写成 `../../evil.bin` | 拒绝 | `清单路径非法：i18n → ../../evil.bin`，停在 NoPackage |
| `product` 改成别的产品名 | 拒绝 | `升级包产品不匹配：OTHER-PRODUCT`，停在 NoPackage |
| 插了盘但没放 `hmi-upgrade/` | 报「已插入」而不是「没插盘」 | `介质：/mnt/usb/sda1（未找到升级包）` + 状态行「请把升级包拷到盘根目录」 |
| 两块盘、只有一块带包 | 选带包的那块 | `media /mnt/usb/sda1, /mnt/usb/sdb1` → 选 `/mnt/usb/sda1` |
| **三块盘、只有 `sdc1` 带包** | 选第三块 | `media /mnt/usb/sda1, /mnt/usb/sdb1, /mnt/usb/sdc1` → 选 `/mnt/usb/sdc1` |
| **只插 TF 卡（系统镜像卡）** | 不当升级源 | 报「未检测到 U 盘」，不认 `/dev/mmcblk*`、不认 `/mnt/sdcard` |
| U 盘与 TF 卡同插 | 只报 U 盘 | TF 卡被排除，`media` 里没有 mmcblk |
| ini 里写多个挂载点（逗号分隔） | 全部读到 | 见下方「QSettings 逗号坑」 |
| 包放在内部 `/mnt/UDISK` | 不当升级源 | 被排除，只报 U 盘 |
| 主程序落点 | 板端默认 `/QtApplication` | `[selftest] bin /QtApplication`；ini 里 `binTarget=usrbin` 则切到 `/usr/bin/QtApplication` |
| 回滚之后 | 待生效标记清除 | `hmi-upgrade-state.json` 被删除，页面不再提示"待生效" |
| 首次安装（目标原本不存在） | 回滚也要清标记 | 以前这里会残留 state 文件，已修 |

挂载点解析另有一组离线用例（`UpgradeService::parseMountTable()`，纯函数，
喂 `/proc/mounts` 文本即可，不需上板）：板端两盘、**三盘（sda/sdb/sdc）**、无盘、
路径含空格（`\040`）、U 盘优先于 boot bind 挂载、
**TF 卡（系统镜像卡）在 `/mnt/sdcard`、`/media`、`/mnt` 三种位置都要被排除**、
U 盘与 TF 卡同插时只报 U 盘、
发行版 `/media` `/run/media` `/mnt/<dev>` 约定、非存储文件系统排除。

### QSettings 逗号坑（已修）

ini 里写 `roots=/mnt/usb/sda1,/mnt/usb/sdb1,/mnt/usb/sdc1` 时，Qt 的 INI 后端把
逗号当作**列表分隔符**，值会变成 `QStringList`；此时 `QVariant::toString()`
返回的是**空字符串**而不是整串。原来的 `AppSettings::load()` 用的就是 `toString()`，
于是「配了多个挂载点」等于「一个都没配」，而且不报任何错。

修法：`core/appsettings.cpp` 的 `readPathList()` 改用 `toStringList()`，
并对单值再按逗号切一层；`m_values` 里遇到 `StringList` 也拼回逗号串，
保证 `AppSettings::value()` 的语义仍是「ini 里写了什么就返回什么」。

`media/roots` 是同一个坑，一并改了。离线用例第 3 组有一项专门守这个回归。

## 板端注意事项

- 程序以 root 运行（init.d 拉起），覆盖 `/`、`/usr/bin` 与 `/etc` 需要该权限
- 升级后 `S70launcher` 重启会自动拉起新版本，无需额外操作
- **主程序装到 `/QtApplication`**（根目录），与 `S70launcher` 的第一候选一致。
  本板 rootfs 里 `\usr/bin/QtApplication` 不存在，所以只写 `/usr/bin` 不会生效。
  要改成 `/usr/bin` 用 `[upgrade] binTarget=usrbin`；当前落点看升级页「安装到：」一行。
- 若 `/etc/hmi.ini` 被覆盖，重启后会按新配置运行；建议包里保留 `web/roots` 等现场配置
- 备份文件 `<目标>.bak` 会一直留在原地，确认新版本稳定后可手动清理
  （根目录下会看到 `/QtApplication.bak`）
- **U 盘挂载点由 rootfs 的 mdev 规则决定**。本板 SDK 的 `/etc/mdev/mdev.conf`
  → `/etc/mdev/udisk_insert` 把 `sd[a-z]([0-9])?` 挂到 `/mnt/usb/$MDEV`。
  板端最多同时插 3 个 U 盘，按接入顺序是 `/mnt/usb/sda1`、`/mnt/usb/sdb1`、
  `/mnt/usb/sdc1`。
  程序已按这个约定扫描，无需额外配置；换 rootfs 后若挂载点不同，
  在 `[upgrade] roots` 里写死即可（多个用逗号分隔）。
- **TF 卡不做升级源**。`/mnt/sdcard/$MDEV` 是 `sdcard_insert` 挂的卡槽，
  里面装的是系统镜像，不是升级包；程序已从识别范围和路径白名单里排除，
  即使卡里有 `hmi-upgrade/` 也不会被当成升级包。
- mdev 是「先 `mkdir -p /mnt/usb/$MDEV` 再 `mount`」，mount 失败时目录会留下。
  因此只判断「目录存在」会把空壳目录当成 U 盘 —— 程序只认 `/proc/mounts` 里
  真实存在的挂载点，不看目录。

## 上板排查

怀疑「没识别到 U 盘」时，按顺序对一遍：

```sh
# 1) 盘挂上了没有（插拔时串口应打印 create /dev/sda1 这类）
grep -E '/dev/sd' /proc/mounts
ls /mnt/usb/          # 最多三个：sda1 sdb1 sdc1

# 2) 挂载点里有没有包（三块盘都要看一眼，选中的是带包的那块）
ls /mnt/usb/*/hmi-upgrade/

# 3) 程序自己怎么认的（会打印介质、落点、以及有没有包）
./QtApplication --upgrade-selftest
```

> 只插了 TF 卡时程序会报「未检测到 U 盘」——这是**预期行为**，
> TF 卡装的是系统镜像，不是升级包介质。

`--upgrade-selftest` 输出示例（三块盘、只有 sdc1 带包）：

```
[selftest] media   /mnt/usb/sda1, /mnt/usb/sdb1, /mnt/usb/sdc1
[selftest] bin     /QtApplication
[selftest] scan    state=3 media=/mnt/usb/sdc1 pkg=1
[selftest] verify  OK    校验通过，可以升级
[selftest] install OK    已安装 v1.2.3，重启后生效
[selftest] rollback 已回滚 3 个文件
```

升级「显示成功但重启后还是旧程序」时，按这个顺序查：

```sh
# 落点对不对（必须和 S70launcher 的第一个匹配项一致）
ls -la /QtApplication /usr/bin/QtApplication 2>&1
grep -A3 'for candidate' /etc/init.d/S70launcher

# 刚装进去的版本有没有落下
ls -la /QtApplication.bak     # 有 .bak 说明确实替换过
```

`state` 对应 `UpgradeService::State`：0=Idle 1=NoMedia 2=NoPackage 3=PackageFound
4=Verifying 5=Verified 6=VerifyFailed 7=Installing 8=Installed 9=InstallFailed
10=RollingBack 11=RolledBack。

自检装完立刻回滚，不改设备最终状态，可反复跑。
