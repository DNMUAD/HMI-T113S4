# CAN 模块（awlink0 / awlink1 两路）

目标板：全志 T113-S4（100ask T113s4-SdNand，Tina 5.x + Linux 5.4）。
本文记录**为什么这么写**，以及从 SDK 源码、数据手册和原理图核对出来的行为。
结论都标了出处：SDK 路径相对 `~/t113-tin5-v1.2/`，原理图为
`t113s4-sdNand/RS485&CAN.pdf`，数据手册为 `~/Qt/T113-S3_datasheet_v1.6.docx`
（T113-S3 与 T113-S4 只差内存容量，其余模块相同；该文件是 docx，所以
按章节名引用，不给行号）。

---

## 一、分层与职责

```
pages/canpage.*        界面：选接口 / 位速率 / 帧 ID 与数据 / 收发显示
        ↓ 只调方法、只连信号
services/canservice.*  PF_CAN 原始套接字收发 + `ip` 命令配链路 + 状态上报
        ↓ 内核 CAN 子系统（drivers/net/can/）
/sys/class/net/awlink0、awlink1
```

应用层**不碰 netlink**。链路配置（位速率 / UP / 回环）是 rtnl 操作，
一律交给 `ip` 命令经 `ProcessRunner` 执行 —— 和以太网页的做法一致；
收发是纯 socket 读写，自己持套接字，不经任何第三方库。

---

## 二、为什么不用 Qt SerialBus

`.pro` 里曾经预留过 `qmake CONFIG+=hmi_can`（`QT += serialbus` + `HMI_HAVE_CAN`），
本轮已删除。三个具体原因，都能在 buildroot 的 qt5serialbus 源码里读到：

| 问题 | 出处 |
|---|---|
| **只列 IFF_UP 的接口**。`interfaces()` 枚举 `/sys/class/net` 后对每项查 `flags`，`!(flags & DeviceIsActive)` 就 `continue` | `buildroot/buildroot/build/` `qt5serialbus-5.15.2/src/plugins/canbus/socketcan/socketcanbackend.cpp:145` |
| **设位速率永远返回 false**。`BitRateKey` 分支只调 `libSocketCan->setBitrate()`，**没有** `success = true`，而 `connectSocket()` 里凭 `success` 决定是否打警告 | 同文件 `:349-354`（分支）与 `:404-411`（检查） |
| **枚举还依赖接口已 UP 才拿得到 type** | 同文件 `:131-155` |

awlink0/awlink1 开机是 `DOWN`（`board.dts` 只给 `status = "okay"`，没人 `set up`），
所以走 Qt 插件时页面上**一个接口都列不出来**。这个坑不解决，「用 Qt 现成的」
反而要多写一层绕过代码，不如直接用 socketcan 原生接口。

### 现在的做法

- 枚举：读 `/sys/class/net/*/type`，等于 280（`ARPHRD_CAN`，`include/uapi/linux/if_arp.h:56`，
  内核在 `drivers/net/can/dev.c:628` 设 `dev->type`）就是 CAN 接口，**不看 UP**；
- 打开：`socket(PF_CAN, SOCK_RAW, CAN_RAW)` + `bind()` 到 `ifindex`；
- 读写：`write()` / `recv(MSG_DONTWAIT)`，配 `QSocketNotifier` 拿可读通知，
  与 `i2cservice` / `gpadcservice` 的 POSIX 写法同源；
- 错误帧：`setsockopt(SOL_CAN_RAW, CAN_RAW_ERR_FILTER, ...)` 订阅，
  单独翻成中文进日志，不混进数据帧列表；
- 链路配置：`ip link set <接口> down / type can bitrate <n> loopback on|off / up`。

零额外运行期依赖 —— 结论对部署有直接影响：**rootfs 里可以不装
`libQt5SerialBus` 与 `plugins/canbus/`**，省两个包。

---

## 三、接口名与引脚

| 环节 | 位置 | 说明 |
|---|---|---|
| 设备树节点 | `device/config/chips/t113_s4/configs/100ask/linux-5.4/board.dts:215/223` | `awlink0` / `awlink1`，`compatible = "allwinner,sun8i-awlink"`，`id = <0>` / `<1>` |
| 接口名 | `kernel/linux-5.4/drivers/net/can/sunxi_awlink.c:647、691` | `char *dev_name = "awlink%d"` + `strcpy(dev->name, dev_name)`；`%d` 取自节点的 `id` 属性 |
| 驱动开关 | 同上，`Kconfig` | `CONFIG_AWLINK_SUN8I`，依赖 `CONFIG_CAN` |

所以两路就是 **`awlink0`** 与 **`awlink1`**，编号来自 dts 的 `id`，不是 probe 顺序。

引脚复用**完全不经过 Linux pinctrl**：驱动里没有任何 `pinctrl_get` / `devm_pinctrl` /
`gpio_request` 调用（对整个 `sunxi_awlink.c` grep 零命中），声明的
`struct pinctrl *awlink_pinctrl`（`:56`）是死字段、从未被赋值。
实际动作由 T113 固件在 SMCCC 里完成（`awlink_asm_fun0` → `__arm_smccc_smc`，
`sunxi_awlink_asm.S` 共 8 处）。所以 `/sys/kernel/debug/pinctrl` 里看不到 awlink
的占用是正常的 —— 它根本不是 pinctrl 消费者。这一点在第四节「不是 pinctrl 抢脚」
里和 J14 跳线一起展开。

### 数据手册对得上

`T113-S3_datasheet_v1.6.docx` §4.3 Table 4-3（GPIO Multiplex Function）：

| 引脚 | Function7 | 用途 |
|---|---|---|
| PB2 | `CAN0_TX0` | CAN0 发送 |
| PB3 | `CAN0_RX0` | CAN0 接收 |
| PB4 | `CAN1_TX0` | CAN1 发送 |
| PB5 | `CAN1_RX0` | CAN1 接收 |

表 §2「Signal Description」里也单列了 `CAN_TX` / `CAN_RX` 两个信号，说明这是
SoC 原生 CAN 控制器，不是 SPI 转 CAN 的桥片。

> 注意：内核 pinctrl 表 `drivers/pinctrl/sunxi/pinctrl-sun8iw20.c` 的
> PB2–PB5 **没有** `can` 这一项（只有 `twi0`/`lcd0`/`uart4` 等）。
> 这与上面的结论一致：awlink 的引脚不复用走 pinctrl，所以那里查不到是正常的，
> 不代表硬件不支持。

### 引脚选择针 J14（**必须确认**）

原理图右下「CAN/RS485/CSI/PHY/TFT/KEY 接口选择」：

| J14 脚 | 网络 | 对应 |
|---|---|---|
| 1–2 | PB2 | `CAN0 TX` / `CTP RST` 二选一 |
| 3 | `CAN0 TX` | |
| 4–5 | PB3 | `CAN0 RX` / `CTP INT` 二选一 |
| 6 | `CAN0 RX` | |
| 7–8 | PB4 | `CAN1 TX` / `USER KEY` 二选一 |
| 9 | `CAN1 TX` | |
| 10–11 | PB5 | `CAN1 RX` / `DC CTRL` 二选一 |
| 12 | `CAN1 RX` | |

**2-3 短接**（即把 PB 脚接到右侧的 `CANn TX/RX`）才能收到 CAN 收发器；
短接在 1-2 一侧则是触摸复位/中断与按键。这与代码无关，是跳线，
但**是本模块最容易「软件全对、一个字节也不通」的原因**，所以写进页面的提示。

### 这不是 pinctrl 抢脚

容易误判成「awlink 和触摸驱动抢 PB2/PB3，谁先 probe 谁赢」。**不是。**
四条证据：

1. `board.dts` 的 `awlink0`/`awlink1` 节点（`:215-232`）只有
   `#address-cells` / `#size-cells` / `compatible` / `device_type` / `id` / `status`
   六个属性 —— **没有 `pinctrl-names`、没有 `pinctrl-0`**，连 `reg` 和 `interrupts` 都没有；
2. `grep -nE "gpiod_|devm_gpio|of_get_named_gpio|gpio_request|pinctrl_get|devm_pinctrl|gpio_direction"
   drivers/net/can/sunxi_awlink.c` → **零命中**。声明的 `struct pinctrl *awlink_pinctrl`（`:56`）
   从头到尾没被赋值，是死字段；
3. 引脚复位、mux、IRQ 号都走固件：`sunxi_awlink_asm.S` 里 `awlink_asm_probe` / `fun0` /
   `fun1` / `fun2` / `fun5` 共 8 处 `__arm_smccc_smc`，Linux 侧不参与；
4. 反过来触摸驱动确实抓脚：`drivers/input/init-input.c` 里 `gpio_request(data->wakeup_gpio.gpio)`
   取 PB2、`ctp_int_port` 取 PB3 当中断。

所以**不存在** `pin PE2 already requested` 那类 `-EINVAL` 冲突 —— awlink 压根不进 Linux 的
`pin_request()`。J14 切到 CAN 侧时，PB2/PB3 在物理上断开触摸控制器；触摸驱动的
`gpio_request` 照样成功（没人跟它抢），但它驱动的是一根接到 CAN 收发器 TXD 的线、
读的是 `CAN0 RXD`，所以**触摸不工作是必然的，原因在跳线，不在 dts**。

**结论：不要为了 CAN 去改 `ctp@14`。** 关掉它既不能修好 CAN（CAN 不需要 Linux 让脚），
也没有必要。

> 一处**未验证**的边界（管理员提的，没有板端佐证）：`awlink_asm_probe` 通过 SMC 拿到的
> IRQ 号是运行时取的，看不到具体值。若那个号恰好落在 PB3 对应的 GPIO-B 中断上，
> 触摸驱动在 `late_initcall` 里 `request_irq` 时可能拿到 `-EBUSY`。
> 要确认只能上板看 `cat /proc/interrupts | grep -iE "awlink|gt9xx|goodix"`
> 与 `dmesg | grep -iE "wakeup gpio_request|GTP"`。

---

## 四、电路（TJA1044GTK/3Z 收发器）

### CAN0 这一路（CAN1 完全对称，编号对应 `CAN1 TX/RX`、U9、R120/R130/R131）

| 网络 | 连接点 |
|---|---|
| `CAN0 TX`（PB2） | 经 R31 22R 串到 U14 的 TXD(1) |
| `CAN0 RX`（PB3） | 经 R28 22R 串到 U14 的 RXD(4)，同时回 SoC |
| U14 STB(8) | R121 4.7K 接地 → **正常模式**（低电平 = 使能发送/接收） |
| U14 SPLIT(5) | R133 60.4R → C41 47nF → GND，同时 R132 60.4R 接 `CAN0 L`；R133 的另一端接 `CAN0 H` |
| VCC(3)、VIO(5) | VCC_5V / VCC_3V3，各带 10uF + 100nF 去耦 |
| 保护 | D37 PESD1CAN（双二极管阵列到 GND） |
| 端接 | **分裂端接**：`CAN0 H` — R133 60.4R — C41 47nF — GND — R132 60.4R — `CAN0 L`（两段各 60.4R，串联约 120R，中点经 47nF 交流接地） |

要点：

- **没有待机控制脚**：STB 固定经 4.7K 下拉到地，收发器一直在正常工作模式。
  应用层不做任何模式切换 —— 这跟 RS485 那两路「硬件自动方向」是同一类设计；
- **端接板上已有**，且是分裂端接（AC 端接的一种，兼顾共模抑制与直流偏置）。
  所以两个板子对接时**不需要外接 120R**，也不要在两端之外再加；
- **J3 端子对外**：`CAN0 H` = 8 脚、`CAN0 L` = 9 脚，`CAN1 H` = 6 脚、
  `CAN1 L` = 7 脚（KF2EDGKRH-3.81-2*5P，第 5 脚是 GND）。旁边还有一路
  `RS485 B2/A2/B1/A1`（1–4 脚），同一颗排针上。

### 对应用层的结论

驱动已经处理了全部电气细节，应用层只管帧：

1. 位速率必须**先设再 up**。内核 `can_changelink()` 在位速率与 ctrlmode
   两处都有 `if (dev->flags & IFF_UP) return -EBUSY;`
   （`drivers/net/can/dev.c:937` 与 `:978`）；
2. `open_candev()` 在位速率为 0 时直接 `-EINVAL`（同文件 `:809`、`:814` 的 `bit-timing not yet defined`），
   所以**没设位速率就 `ip link set up` 一定失败**。这就是教程里那句
   「需要设置完成 awlink 接口速度才能使能 awlink 接口」的内核原因，
   页面因此把「应用配置」做成一次性完成 down → bitrate → up 的组合命令；
3. awlink 真正把 bittiming 写进寄存器是在 `ndo_open()`
   （`sunxi_awlink.c:206-208`：`awlink_asm_start()` → `set_bittiming()`），
   `set_bittiming()` 的注释写明 `bittiming is called in reset_mode only`（`:165`）。
   也就是说**必须在 UP 的那一刻设**，中途改不了。

---

## 五、代码行为

| 位置 | 行为 |
|---|---|
| `CanService::listInterfaces()` | `/sys/class/net` 里 `type == 280` 的设备，**不看 UP**；再把 `awlink0`/`awlink1` 无条件补到最前（板载固定两路，驱动没加载时也要能看见「应该有而没有」）。补进来的名字标 `present = false`，页面的结论据此区分「接口在」与「只是候选」 |
| `CanService::parseLinkDetail()` | `ip -d link show` 的输出按段切，再取 `can ` 那一行的 ctrlmode / state / berr-counter，以及续行的 `bitrate` |
| `CanService::applyConfig()` | 组一条 `CommandSequence`：`down` → `type can bitrate <n> loopback on/off` → `up`，交 `CommandInvoker` 串行执行 |
| `CanService::open()` | `if_nametoindex()` → `socket(PF_CAN, SOCK_RAW, CAN_RAW)` → `bind()` → 订阅错误帧 → 挂 `QSocketNotifier` |
| `CanService::sendFrame()` | `write(struct can_frame)`；`ENETDOWN` 与 `ENOBUFS` 分别给出「接口未 UP」与「发送队列满」的中文原因 |
| 接收 | `recv(MSG_DONTWAIT)` 循环读到 `EAGAIN`；`CAN_ERR_FLAG` 的帧翻成中文进日志，不当数据帧上报 |
| 周期发送 | `QTimer` 在服务里；**离开页面自动停**（`CanPage::onLeave()`），套接字不关 |
| 文本解析 | `parseFrameId` / `parseFrameData` 是纯函数，`--can-selftest` 直接回归 |
| 离线自检 | `./HMI-T113S4 --can-selftest`：43 项断言覆盖帧 ID/数据解析、`ip -d link show` 解析（含 lo 段串台、`state UNKNOWN` 两处坑）、cansend 文本一致性。退出码 0 = 通过；不需要板子 |
| 计数 | RX/TX 计数并进页面状态行，不单独占一行 |

### `ip -d link show` 解析的两个坑

这两条都是实测踩到的，`--can-selftest` 里有对应用例：

1. **`state` 有两处**。接口头那行是 netdev 的 `state UNKNOWN`（operstate），
   CAN 控制器状态在下面以 `can ` 开头那一行的 `state ERROR-ACTIVE`。
   用整段正则去捞 `state` 会先命中 `UNKNOWN`，自检里明明写着
   `ERROR-ACTIVE` 却判失败 —— 必须先定位到 `can ` 行再解析；
2. **`UP` 会被 `LOWER_UP` 命中**。flags 段是 `<NOARP,UP,LOWER_UP>` 这种串，
   `contains("UP")` 对 `DOWN` 的接口也可能为真（只要带 `LOWER_UP`）。
   必须按逗号切开逐项比。

### 位速率那行为什么可能不存在

内核 `can_fill_info()` 只在 `priv->bittiming.bitrate` 非 0 时才填
`IFLA_CAN_BITTIMING`（`drivers/net/can/dev.c:1135-1137`），iproute2 对应的
打印也就整行缺失。所以「解析不到 bitrate」是正常状态（还没配），
不是解析失败 —— 页面据此显示「尚未设置位速率」而不是 `0 bps`。

---

## 六、上板验证

### 0. 先确认内核开了 CAN

> **状态（2026-12-02 16:55 已修，out/ 待重编）。**
>
> 板级配置 `device/config/chips/t113_s4/configs/100ask/linux-5.4/config-5.4`
> 原本第 855 行是 `# CONFIG_CAN is not set`，而当时 `out/` 下的编译产物里
> `CONFIG_CAN=y` / `CONFIG_AWLINK_SUN8I=y`（`out/t113_s4/kernel/build/.config:855-871`），
> `drivers/net/can/sunxi_awlink.o` 已编出、`vmlinux` 里有 94 处 awlink 符号 ——
> **产物可用但不可复现**：从 config-5.4 重建会把 CAN 编掉。
>
> 已由「Tina SDK管理员」把该行替换成五行（现 `:855-859`，文件 4746 → 4750 行，
> 备份在 `/tmp/config-5.4.bak-20261202-can`，diff 确认只此一处变化）：
> ```
> CONFIG_CAN=y
> CONFIG_CAN_RAW=y
> CONFIG_CAN_DEV=y
> CONFIG_CAN_CALC_BITTIMING=y
> CONFIG_AWLINK_SUN8I=y
> ```
> 他做过一次真实 kconfig 生成验证（把改后的 config 当 defconfig 跑一次
> `make defconfig`，生成的 CAN 段 40 行与现有 `out/.config` 逐字节相同），
> 不是肉眼推断。`CAN_BCM` / `CAN_GW` 不用写：`net/can/Kconfig:33` 与 `:45`
> 都是 `default y`，开了 `CONFIG_CAN` 就自动出来。
>
> **`out/` 尚未重编**：`config-5.4` 的 mtime 是 16:55，比 `out/.config`（14:34）新，
> 按 `build/mkkernel.sh:144` 的 `${LICHEE_KERN_DEFCONF_ABSOLUTE} -nt $BUILD_OUT_DIR/.config`
> 判定，下次 `./build.sh kernel` 会重新 defconfig —— 正是要的「可复现」。
>
> **一处与 CAN 无关的既有漂移**（重编前知晓即可）：`out/.config` 与 config-5.4 还差三行，
> `CONFIG_INOTIFY_USER`（out 是 `=y`，config-5.4 是 `not set`）、
> `CONFIG_FSNOTIFY`（out 有 `=y`，config-5.4 没有）、`CONFIG_NFSD`（out 是 `not set`）。
> 这处漂移在 CAN 之前就存在（`out/.config.old` 里也是 `INOTIFY_USER=y`），
> 成因不明。所以「重编后的镜像」与「当前镜像」在这一点上会不同。
>
> 重编前先核对：
> ```sh
> grep -E "^CONFIG_(CAN|CAN_RAW|CAN_DEV|CAN_CALC_BITTIMING|AWLINK_SUN8I)=" \
>     out/t113_s4/kernel/build/.config
> ```

板端确认：

```sh
ls /sys/class/net/                          # 应有 awlink0 / awlink1
cat /sys/class/net/awlink0/type             # 280
dmesg | grep -i awlink                     # "awlink driver probe ok"
```

### 1. 配位速率并起来（必须先设位速率）

```sh
ip link set awlink0 down
ip link set awlink0 type can bitrate 500000
ip link set awlink0 up
ip -d link show dev awlink0
```

最后一条应看到：

```
    can <BERR-REPORTING> state ERROR-ACTIVE (berr-counter tx 0 rx 0)
       bitrate 500000 sample-point 0.875
```

`state ERROR-ACTIVE` 是正常；`STOPPED` 表示接口还没 up。

### 2. 两路互测（用板上自带的端接，两根杜邦线）

按教程的做法，把 **CAN0 H 接 CAN1 H、CAN0 L 接 CAN1 L**（同极性，不要交叉）：

```sh
ip link set awlink1 down
ip link set awlink1 type can bitrate 500000
ip link set awlink1 up

candump awlink1 &                 # 一边收
cansend awlink0 123#1122334455667788
```

`candump` 应打印 `awlink1  123   [8]  11 22 33 44 55 66 77 88`。

预期的一次成功判据：`candump` 打印出帧，且 `ip -d link show awlink0`
的 `berr-counter tx` 保持 0 —— 非 0 说明总线上没人应答（对端没 up / 线接错 /
位速率不一致）。

### 3. 单板回环（没有对端时）

驱动支持 `CAN_CTRLMODE_LOOPBACK`，发帧时走 `SELF_RCV_REQ` 而不是 `TRANS_REQ`
（`sunxi_awlink.c:318-320`），此时不需要任何外部接线：

```sh
ip link set awlink0 down
ip link set awlink0 type can bitrate 500000 loopback on
ip link set awlink0 up
candump awlink0 &
cansend awlink0 123#1122
```

页面上对应：勾「回环」→「应用配置」→「打开接口」→「发送一帧」，
接收区应出现自己发的那帧。

### 4. 页面操作顺序

1. 选接口（`awlink0`）→ 选位速率 →「应用配置」（失败时看日志里 `ip` 的 stderr）；
2. 「打开接口」；
3. 填帧 ID 与数据 →「发送一帧」或「周期发送」；
4. 接收区按 `ID  [DLC]  数据` 显示，与 `candump` 的列一致，方便对拍。

### 排查表

| 现象 | 原因 |
|---|---|
| 页面状态行报「未发现 CAN 接口」 | 内核没开 `CONFIG_CAN` / `CONFIG_AWLINK_SUN8I`；`ls /sys/class/net` 确认。注意下拉框里仍有 awlink0/1 —— 那是板载候选名，不代表设备存在（`CanInterface::present` 为 false） |
| 有 awlink0 但「应用配置」失败 | 接口已 UP（改不了位速率，`-EBUSY`）；先「关闭」再配，或序列里的 down 失败查日志 |
| `ip link set up` 失败 `Invalid argument` | 位速率为 0，`open_candev()` 拒绝 |
| 打开成功、发出去没人收 | **J14 跳线在 1-2 侧（给触摸）**——这是首位嫌疑；或 CAN0 H/L 与对端接反；或两边位速率不同。注意这与 dts 无关，改 `ctp@14` 不会改善（见第四节） |
| `berr-counter tx` 一直涨 | 总线上没有第二个节点应答（单节点必错，这是 CAN 的正常行为，不是故障） |
| 自己发自己收不到 | 没开回环。awlink 在 `sunxi_awlink.c:694` 设了 `IFF_ECHO`，内核会经 echo_skb 做本地回环，所以这条路是通的 |
| 发送返回 `ENOBUFS` | TX 队列满，通常伴随上面的 tx 错误计数增长 |
| 换了 rootfs 后页面报「未发现 CAN 接口」 | `ip` 命令不在 PATH（本板在 `/sbin/ip`，是 iproute2 不是 busybox）|

---

## 七、以后要扩的时候

1. **两路同时收发**：`CanService` 目前只持一个套接字 + 一个 `m_iface`。
   要并行，改成 `QHash<QString, int>` 存 fd、每个 fd 一个 `QSocketNotifier`，
   **不要**在页面里再 `new` 一个套接字绕开服务；
2. **过滤器**：`setsockopt(SOL_CAN_RAW, CAN_RAW_FILTER, ...)` 传 `struct can_filter`
   数组即可，加在 `open()` 里，页面不用改。高负载总线上必须加，
   否则所有帧都进用户态；
3. **CAN FD**：T113 的 awlink **不支持** FD。`ctrlmode_supported` 里
   （`sunxi_awlink.c:701-704`）只有 `BERR_REPORTING / LISTENONLY / LOOPBACK /
   3_SAMPLES`，没有 `CAN_CTRLMODE_FD`；`alloc_candev()` 的 echo_skb 数量也是 1。
   真要 FD 得换芯片或外挂 SPI-CAN 桥；
4. **收发线程化**：现在 `write()` 是同步的，TX 队列满时会短暂阻塞在
   `sunxi_awlink_start_xmit()` 的 200 次 `udelay(50)` 轮询里（最长约 10ms）。
   高频发送（>1kHz）时应把写操作挪进工作线程，页面只投递帧；
5. 不要恢复 `qmake CONFIG+=hmi_can`，理由见第二节。
