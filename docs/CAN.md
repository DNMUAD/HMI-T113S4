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
pages/canpage.*          界面：接口 / 位速率 / 过滤器 / 帧 / 收发显示
        ↓ 只调方法、只连信号
services/canservice.*    GUI 线程门面：枚举接口、跑 ip 命令、汇总状态
        ↓ 信号（跨线程排队）
services/canworker.*     工作线程：socket fd 的全部读写、收 / 发 / 周期发送
        ↓ 内核 CAN 子系统（drivers/net/can/）
/sys/class/net/awlink0、awlink1
services/canframe.h      值对象：CanFrame / CanFilterRule（两个线程共用）
```

应用层**不碰 netlink**。链路配置（位速率 / UP / 回环）是 rtnl 操作，
一律交给 `ip` 命令经 `ProcessRunner` 执行 —— 和以太网页的做法一致；
收发是纯 socket 读写，自己持套接字，不经任何第三方库。

**为什么收发放到工作线程**：`write()` 不是无阻塞的。sunxi-awlink 的
`ndo_start_xmit` 里有 200 次 `udelay(50)` 的轮询等 TBUF 就绪
（`sunxi_awlink.c:277-293`），最长约 10ms 卡住调用线程；TX 队列满时内核
还会再排队。留在 GUI 线程，连发几帧就是肉眼可见的顿挫。
按 qt-general-dev 的「业务不能卡界面」，fd 的整个生命周期（建、读、写、关）
都收在 `CanWorker` 那条线程里 —— 谁创建谁使用，不需要锁。

`--can-selftest` 对此有可回归断言：`open()` / `sendFrame()` / `setFilters()`
从 GUI 线程返回必须 <10ms（实测 173µs / 0µs / 4µs），且 worker 所在线程
必须不等于 GUI 线程。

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

### 关键：`ip link set awlink0 up` 会当场抢走触摸，而且**不可逆**

这是容易忽略的一条，也是在板子上实测到的现象：
「awlink0 一 up，触摸失效，CAN0 却也不通」。

**为什么 up 就会抢脚**：`sunxi_awlink_open()`（`sunxi_awlink.c:565`）在
`ndo_open` 里**无条件**调用

```c
awlink_asm_fun0(priv->num, priv->awlink_pin);   /* :588 */
awlink_asm_fun1(priv->num);
awlink_asm_fun2(priv->num);
```

这三个都走 `__arm_smccc_smc`，由**固件**去把 PB2–PB5 配成 CAN 功能。
驱动侧不看 J14 在哪个位置，也无法判断用户到底要不要触摸 —— 只要你把接口
拉起来，固件就把脚切过去。触摸驱动的 `irq` 从此收不到边沿，触摸表现为失效。

**为什么 CAN0 照样不通**：J14 若仍短接在触摸一侧（1–2 / 4–5），
PB2/PB3 在**物理上**连的是触摸的 `CTP RST` / `CTP INT`，不是 CAN 收发器。
于是 pinmux 切到 CAN、线却还接着触摸控制器 —— 两头落空。

**为什么 down 回来也没用**：`sunxi_awlink_stop()`（`:224`）只做两件事 ——
进复位模式、`writel(0, ...INTEN...)` 关中断，**没有任何 pinmux 逆操作**。
引脚是 `ndo_open` 里经 SMC 配的，关闭路径里没有对应的「还回去」调用。
（`awlink_asm_fun3` / `fun4` 在头文件里声明了，但 `sunxi_awlink.c` **从未调用**，
推测本来是留给固件恢复用的，现在没接上。）

**所以：awlink0 一旦启动过，PB2/PB3 就停在 CAN 模式，触摸不会因为
`ip link set awlink0 down` 而恢复，只能重启板子。** 界面上「关闭」按钮
只关套接字，同样不碰 pinmux —— tooltip 里写了这一句，避免有人以为点了就能救回触摸。

**操作建议**：J14 走触摸就只用 CAN1，页面里也不要选 awlink0。
选到 awlink0 时页面提示条会变成警告色文案，就是在拦这件事。

> 一处**未验证**的边界（管理员提的，没有板端佐证）：`awlink_asm_probe` 通过 SMC 拿到的
> IRQ 号是运行时取的，看不到具体值。若那个号恰好落在 PB3 对应的 GPIO-B 中断上，
> 触摸驱动在 `late_initcall` 里 `request_irq` 时可能拿到 `-EBUSY`。
> 要确认只能上板看 `cat /proc/interrupts | grep -iE "awlink|gt9xx|goodix"`
> 与 `dmesg | grep -iE "wakeup gpio_request|GTP"`。

---

## 三·五、CAN 基础速览（给第一次接触的人）

### 一帧长什么样

| 字段 | 含义 |
|---|---|
| **ID** | 11 位（标准帧）或 29 位（扩展帧）。**不是地址**，是「这条消息叫什么」 |
| **DLC** | 数据长度，0~8 字节（CAN 2.0 的上限） |
| **数据** | 0~8 字节，纯字节流，含义由上层协议（CANopen / J1939 / 自有）定义 |
| RTR | 标记这是「远程请求帧」，见下 |
| CRC / ACK | 硬件自动生成与校验，应用层不用管 |

所以本模块页面上要填的就是 **ID + 数据**，其余都是驱动与控制器的事。

### ID 不是地址，是「消息名 + 优先级」

这是 CAN 和以太网最根本的区别：

- **没有源地址、没有目的地址**。发出去的帧，总线上所有节点都能收到（广播）。
- **ID 同时承担两件事**：标识「这是什么消息」，以及决定**仲裁优先级**。
  ID 数值越小优先级越高。两个节点同时开口时，ID 小的那个赢，另一个自动退让重发。
  这就是 CAN 不需要冲突检测、却能确定性地仲裁的原因。
- 因此「发给谁」这件事，CAN 本身不提供。要么所有节点都收、各自按 ID 判断要不要理会，
  要么在上层协议的 8 字节里自己编地址。

### 标准帧 vs 扩展帧

| | 标准帧（CAN 2.0A） | 扩展帧（CAN 2.0B） |
|---|---|---|
| ID 位宽 | 11 位 | 29 位 |
| 范围 | `0x000`~`0x7FF` | `0x00000000`~`0x1FFFFFFF` |
| 显示习惯（candump） | `123` | `18FEF100` |

两者可以在同一条总线上共存，靠 ID 里的一个标志位区分。
**它们共用同一个接收队列**，所以过滤器必须指明按哪种位宽比对
（见下一节 `CAN_EFF_FLAG` 的说明）。

### RTR：远程请求帧

同一个 ID 有**两种**帧：

- **数据帧**：本节点把 0~8 字节发出去。绝大多数场景都是这个。
- **远程请求帧**（RTR, Remote Transmission Request）：**不带数据**，
  相当于在总线上问「这个 ID 的数据谁有？请发一下」。持有该数据的节点据此回复一个
  同 ID 的数据帧。

页面上那个 `RTR` 勾选框就是发这种帧。它是个**老式设计**，问题在于：

- 没有寻址能力，多个节点持有同一 ID 时会同时应答，撞在一起；
- 请求-响应的时序由人保证，容易和周期广播打架。

现代 CAN 应用（CANopen、J1939 等）基本改用**周期广播**——发送方按固定周期
无条件发，接收方超时未收到就报错。所以这个勾选框**平时不用勾**，
勾了也只是发一个 DLC 表示请求长度、但没有数据段的帧。

勾上后数据输入框会被禁用，因为远程帧本来就没有数据段。

### 回环（loopback）是干什么的

没有第二个 CAN 节点时，怎么验证自己的收发链路是通的？用回环：

驱动把发出的帧**在控制器内部直接送进接收路径**（awlink 是写 `SELF_RCV_REQ`
而不是 `TRANS_REQ`，`sunxi_awlink.c:318-320`），帧不真的上总线。
所以只有你自己能收到，别人收不到。

判据很简单：勾回环 → 发送 → 接收区出现自己发的那一帧 = 链路通了。
这是不接任何线就能做的自检。

### 位速率为什么必须所有节点一致

CAN 没有独立的时钟线，靠**所有节点用同一个位速率**来对齐采样点。
两边不一致时，接收方会在错误的时刻采样，表现是：

- 帧一条都收不到；
- 或 `ip -d link show` 里 `berr-counter tx` 飞快增长；
- 或驱动报一堆 `格式错误 / 填充错误`（见本模块日志里的错误帧翻译）。

这不是「配错了会报错」，而是**静默不通**——所以排查「收不到」时，
位速率是第一个要核对的。

---

## 三·六、过滤器（CAN 最需要先理解的一件事）

### 为什么 CAN 需要过滤器

CAN 是**广播总线**：没有目的地地址，也没有握手。总线上任何一个节点发出的帧，
**所有节点都能收到**。以太网靠 MAC 地址决定「这帧是不是给我的」，CAN 没有这层。

于是「我只关心里面一部分帧」这件事，只能由接收方自己筛 —— 这就是过滤器。

### 判定式只有一个

```
(收到的 ID & mask) == (规则 ID & mask)      ← 成立才算命中
```

`mask`（掩码）里某一位写 **1** 表示「这一位要严格相等」，写 **0** 表示「这一位我不在乎」。
同一套机制既能做精确匹配，也能做分组匹配：

| 想做的事 | 规则 | 含义 |
|---|---|---|
| 只收 0x123 这一帧 | `id=0x123  mask=0x7FF` | 11 位全比 |
| 收 0x100~0x1FF 这一组 | `id=0x100  mask=0x700` | 高 3 位比，低 8 位随意 |
| 全部接收 | `id=0      mask=0` | 一位都不比 → 恒成立 |

这就是 CAN 里常说的**验收滤波**。它替代了「给每个节点分配地址」的做法，
靠 ID 的位段划分来实现「谁能收到什么」。代价是：同一 ID 的帧无法只发给某一个节点，
想做点对点必须靠上层协议自己编地址。

### 真正的价值在内核里完成

不命中的帧**在内核收到时就丢掉**，不会拷进你的 socket 缓冲区、不会唤醒你的读循环。
总线满载时这一点是决定性的：250kbps 上大约每秒 2000 帧，如果每帧都要
「进用户态 → 判断 → 丢弃」，CPU 会被白白吃掉一大块。

### 标准帧 / 扩展帧不能混着比

标准帧 ID 11 位，扩展帧 29 位，**两者共用同一个接收队列**。所以过滤器必须
明确帧格式，否则判据会错：

- 过滤扩展帧时，`can_id` 与 `can_mask` 都要把最高位 `CAN_EFF_FLAG`(0x80000000) 置上，
  否则内核按 11 位去比，扩展帧永远不命中；
- 只想收标准帧，就把 mask 的 `CAN_EFF_FLAG` 位置 1、id 的该位清 0。

`CanFilterRule` 用 `extended` 字段把这层细节挡在调用方之外，
`applyFilters()` 里统一处理（见 `canworker.cpp`）。

### 多条规则之间是「或」

`setsockopt(SOL_CAN_RAW, CAN_RAW_FILTER, ...)` 可以一次传一个 `struct can_filter`
数组（上限 512 条，`CAN_RAW_FILTER_MAX`），**任一条命中就收**。
内核实现是把每条规则各注册一次接收回调（`raw_enable_filters` → `can_rx_register`）。

清空过滤器要传 `nullptr/0`（本模块的做法），不要传一对 `{0,0}`：
后者虽然等价于「全收」，但语义上仍是「挂了一条规则」，排查时容易看错。

### 踩过的坑：「全收」不能传 nullptr/0

这是本模块真实发生过、并导致「打开了接口却一帧都收不到」的 bug，记清楚：

```cpp
// ❌ 错的：以为是「复位成不限制」
setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FILTER, nullptr, 0);

// ✅ 对的：下发一条 mask=0 的规则
struct can_filter all = { 0, 0 };
setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FILTER, &all, sizeof(all));
```

原因在 `net/can/raw.c` 的 `CAN_RAW_FILTER` 分支：

```c
count = optlen / sizeof(struct can_filter);     // optlen=0 → count=0
if (ro->bound) {
    raw_enable_filters(..., filter, count);     // count=0 → 空循环，不注册任何东西
    raw_disable_filters(..., ro->filter, ro->count);  // 却把原有规则全注销
}
ro->filter = filter;  ro->count = count;        // → NULL / 0
```

净效果是 socket 上**一条接收规则都不剩**，`raw_rcv()` 再也不会被调用。
而 `setsockopt` 返回 0、内核不打任何日志、应用层看不到任何异常 ——
表现就是「接口打开了、发送也成功、接收区永远是空的」。

正确的一条 `{0,0}` 会在 `can_rcv_list_find()` 里走
`if (!(*mask)) return &dev_rcv_lists->rx[RX_ALL];`，进 RX_ALL 队列，
接收时不做任何 ID 判断。内核 `raw_init()` 给的默认过滤器也正是这一条
（`raw.c:321` 的 `dfilter.can_mask = MASK_ALL`，而 `raw.c:65` 是 `#define MASK_ALL 0`）。

**同类错误的判据**：任何「用空参数表达某个含义」的 setsockopt/ioctl 都要查内核源码
确认净效果，因为「没报错」不等于「按你想的做了」。

### 「接口就绪」和「套接字已打开」是两件事

这是最容易混淆、也最容易写出回归的一处，所以单独说清：

| | 接口 UP | 套接字已打开 |
|---|---|---|
| 由谁完成 | `ip link set <if> up`（rtnl） | `socket(PF_CAN)` + `bind()` |
| 谁做 | `CanService::applyConfig()` | `CanService::open()` → `CanWorker` |
| 含义 | 内核开始处理这条 CAN 链路的总线电平 | **本程序**才能收到帧、发出帧 |
| 收得到帧吗 | 收不到（没人订阅） | 能 |

**两者没有先后强依赖，但缺后者一定用不了。** 位速率必须在内核 UP 之前设好，
所以 `applyConfig` 的序列是 `down → type can bitrate <n> → up`；而 socket
可以在接口 UP 之后任何时候建。

历史 bug（用户实测）：

> 点「应用配置」→ 接口自动启动了、看着一切正常 → 点「发送一帧」
> → 提示「CAN 未打开，发送取消」。必须点「关闭」再点「打开接口」才行。

根因是**两个概念被同一个状态码顶替**：

- 配置完成时发的是 `m_lastInfo.up ? DeviceReady : DeviceOff`；
- 页面又用 `m_open = (status.state == DeviceReady)` 反推「能发送」。

于是接口 UP → 状态变 `DeviceReady` → 发送按钮亮起 → 按下去被
`CanService::sendFrame()` 里的 `if (!m_open)` 拦掉（`m_open` 只在
`onWorkerOpened()` 里才置真，此时 worker 压根没建 socket）。

两处一起改掉：

1. **状态码不再冒充**：配置完成后不推断「已打开」，而是顺手调用
   `open()`，让状态完全由套接字的真实结果决定
   （`open` → `DeviceBusy`，worker 回来 → `DeviceReady` 或 `DeviceError`）。
   这样「应用配置」这一个动作就达到「配好即可用」。
   若位速率对上了但接口没起来，则明确报错，不去 bind 一个收不到帧的 DOWN 接口；
2. **页面不再反推**：`m_open = CanService::instance()->isOpen()`，
   「能不能发送」只认服务自己的 `isOpen()`，不认任何状态码。

> 这条不变量已固化成断言：往 `StatusBus` 投一个 `DeviceReady` 而服务并未
> 打开时，发送按钮**必须**保持禁用。

### 两路接口是独立配置的（选哪路就只动哪路）

页面上「接口 / 位速率 / 回环 / 应用配置」这一行是**一组**：下拉框选中谁，
这条 `down → type can bitrate → up` 序列就只作用于谁，绝不顺带碰另一路。

这一点在 AWLINK 上不是体验问题而是硬约束 —— 见上一节：
awlink0 一旦 UP 就会抢走触摸的 PB2/PB3 且不可逆。所以「应用 awlink1 时
顺手把 awlink0 也配一下」这种实现是绝对不能有的。

历史 bug（用户首次上板报到）：

> 选 awlink1 → 点「应用配置」→ 状态栏提示「**awlink0** 尚未设置位速率」，
> 配置看起来没生效。

根因两层，都不是 `ip` 命令拼错：

1. `CanService::applyConfig()` 收到了 `name` 参数，但**从没存下来**。
   状态行用的 `m_iface` 只在 `open()` 里才被赋值 —— 而
   「选接口 → 点应用配置 → 还没打开套接字」正是首次使用最常见的顺序。
   此时 `m_iface` 仍是空串，`onDetailFinished()` 就退回 `list.first()`，
   也就是 awlink0（板载候选按 awlink0/awlink1 补入）。
   **命令实际动的是 awlink1，只是状态行看错了对象。**
2. 只有一份 `m_lastInfo`，两路的位速率/回环会互相覆盖，切接口时读到的
   是上一路的值。

改法：

- 新增 `m_configIface` 记住配置目标，并与 `selectInterface()` 同步 ——
  页面切换下拉框、点应用配置时都会告诉服务「现在关注谁」；
- 新增 `m_infos`（`QHash<QString, CanInterface>`），**每一路各存一份读数**，
  页面上切到哪路就读哪路自己的位速率/回环，不再串台；
- 下拉框默认值是 `awlink1`，且在 `connect` **之前**就设好了，信号不会发 ——
  于是「不碰下拉框、直接点应用配置」时服务仍收不到通知（这一条是写测试时
  才发现的真实漏点）。现在 `buildContent()` 末尾主动同步一次当前值。

**顺带修掉的误导性结论**：配置命令跑完不等于配上了。`ip link set` 在驱动
不接受某个参数时**仍然 exit 0**，所以现在的流程是「下发 → 回读校验」：
配完立刻读 `ip -d link`，拿内核实际位速率/回环与期望值比对，不一致就明确报
「配置未生效：位速率期望 X，实际 Y」，而不是拿命令的退出码当结论。

### 过滤器的四个常见误解

**⓪ 填了 `5AB` 还是收到 `123`，且 `888` 也没有任何提示 —— 输入根本没被提交。**

这不是过滤规则算错，是**页面上那条提交链路没走通**。板端没有物理键盘、
也没有 Enter 键，所有输入都靠软键盘，而软键盘的「确定」发出的是
`editingFinished`（`widgets/softkeyboard.cpp` 的 `finish()`）；
而 `applyFilter()` 原来只接在 `returnPressed` 上。

后果是实机上这条链路**一次都没执行过**：
规则没下发 → socket 一直是内核默认的全收 → 填 `5AB` 照样收到 `123`；
连「`888` 超限」的提示也不会出现，因为压根没走到解析那一步。

两个症状一起出现，正是这个原因的指纹：**如果只是规则算错，
`888` 的报错分支应该是能走到的**。

修法是把提交入口换成 `editingFinished` —— 桌面按回车时两个信号都会发
（实测 `returnPressed` 紧跟 `editingFinished`），所以回车照样生效，
同时把软键盘「确定」也覆盖上。

判据（`--can-selftest` 已固化为断言）：改完文本框内容、发一个
`editingFinished`，`CanService::filters()` 里就该出现对应规则。

**回归成本**：这类 bug 在纯服务层测试里看不见（`canworker` 的过滤逻辑一条没错），
必须从页面控件出发走真实信号路径。见 `tools/can-tests/filter-ui-e2e.cpp`。

**① 填 `888` 没反应，帧照样全收 —— 因为 888 不是合法标准帧 ID。**

标准帧 ID 只有 **11 位**，上限 `0x7FF` = 2047。输入框按十六进制解析，
`888` = `0x888` = 2184 > 2047，解析失败，**过滤器根本没下发**，
于是保持全收 —— 看起来就像「过滤器不生效」。

```
输入 888  标准帧: ok=0  err=标准帧 ID 上限 7FF，888 需要按扩展帧填写
输入 888  扩展帧: ok=1  rule=00000888/1FFFFFFF   ← 切到扩展帧就合法了
```

这个坑在界面上的表现特别容易误判，所以现在做了两件事：
解析失败时输入框**标红**、状态行**持续显示错误原因**（不会被 RX 计数刷新盖掉）。

**② `1xx` 的范围比直觉大：它包含 `0x123`。**

`1xx` 的 mask 是 `0x700`，只比高 3 位（十六进制的第一位）：

```
0x123 & 0x700 = 0x100   规则 0x100 & 0x700 = 0x100  → 命中
0x1AB & 0x700 = 0x100                               → 命中
0x5AB & 0x700 = 0x500                               → 不命中
```

所以「过滤设成 `1xx`，发 `123` 还能收到」是**正确的**——`123` 确实在 `1xx` 里。
真要只收 `0x123` 单帧，填 `123`（不带 x），它会自动变成 `123/7FF`。

**③ 过滤器管收，不管发。**

过滤器只影响「哪些进来的帧会被递交给你的程序」。发送不受任何影响，
你总能发任何 ID 的帧。这一点和「订阅」类语义一致。

### 页面上怎么用

「应用过滤」输入框接受三种写法（都由 `CanFilterRule::parse()` 解析）：

| 写法 | 等价规则 | 说明 |
|---|---|---|
| 留空 | mask=0 | 全收。默认值 |
| `123` | `123/7FF` | 只收这一帧（自动取满 mask） |
| `1xx` | `100/700` | 末尾 x 是通配，等价于手册上按位段划分的记法 |
| `123/7FF` | 原样 | 显式给出 mask，以它为准 |

留空即可恢复全收。**过滤器立即生效，不需要重开接口**（对应
`CAN_RAW_FILTER` 的运行时语义）。

> 排查提示：「打开了接口但收不到某个 ID」时，第一件事就是看这里是不是
> 还挂着一条件过滤器 —— 这也是把它摆在界面上、不藏进配置文件的原因。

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
| `CanWorker::open()`（工作线程） | `if_nametoindex()` → `socket(PF_CAN, SOCK_RAW, CAN_RAW)` → `bind()` → 订阅错误帧 → `CanFilterRule` 下发 → 挂 `QSocketNotifier` |
| `CanService::open()`（GUI 线程） | 只 `emit requestOpen(...)`；结果由 `opened` 信号带回，`isOpen()` 随之更新 |
| `CanWorker::sendFrame()` | `write(struct can_frame)`；`ENETDOWN` 与 `ENOBUFS` 分别给出「接口未 UP」与「发送队列满」的中文原因 |
| 接收 | `recv(MSG_DONTWAIT)` 循环读到 `EAGAIN`（上限 256 帧/批）；`CAN_ERR_FLAG` 的帧翻成中文经信号回 GUI 记日志，不当数据帧上报 |
| 周期发送 | `QTimer` 在工作线程；**离开页面自动停**（`CanPage::onLeave()`），套接字不关 |
| 过滤器 | `applyFilters()`：空规则传 `nullptr/0` 复位为全收；否则组 `can_filter` 数组一次下发，帧格式位进 mask |
| 计数 | 在 worker 里 ++，每批 RX 推一次 `countersChanged`；`resetCounters()` 也投递到 worker 执行，避免与 RX 回调竞争 |
| 文本解析 | `parseFrameId` / `parseFrameData` 是纯函数，`--can-selftest` 直接回归 |
| 离线自检 | `./HMI-T113S4 --can-selftest`：102 项断言覆盖帧 ID/数据解析、`ip -d link show` 解析（含 lo 段串台、`state UNKNOWN` 两处坑）、cansend 文本一致性，以及**页面层**的四条链路：过滤器提交（改文本 → `editingFinished` → 规则真的进了 `CanService`）、RTR 勾选框的数据框联动、**接口选择隔离**（选 awlink1 就只认 awlink1，不会退回 awlink0）、**「接口就绪」不等于「套接字已打开」**（投一个 DeviceReady 不会点亮发送按钮）。退出码 0 = 通过；不需要板子 |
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

## 五·五、vcan 端到端回归（桌面可跑，不需要板子）

```sh
bash tools/can-tests/run-tests.sh
```

脚本跑**两组**测试，任一组失败都会非零退出。

### 第一组 `vcan-e2e.cpp` —— 服务层（CanService / CanWorker）

1. 打开 `vcan0`（无过滤器）→ 由**独立 socket** 扮演对端发包 → 必须收到；
2. 设过滤器 `1xx` → 发 `0x1AB` 必须收到；
3. 发 `0x5AB` 必须**收不到**（过滤器真的在内核里拦住了）；
4. 清空过滤器 → 再发 `0x5AB` 必须又能收到（「恢复全收」这条路是对的）。

为什么值得单独一个测试：上面第 1 步和第 4 步正是「全收传 nullptr/0」这个 bug
的唯一暴露方式 —— 它不报错、不影响发送、只看静态代码也看不出来，
只有在真接口上收发一次才会发现接收区是空的。

### 第二组 `filter-ui-e2e.cpp` —— 页面层（CanPage）

从 `CanPage` 的真实控件出发，走**真实信号路径**：

1. 空过滤器 → 必须全收；
2. 填入 `5AB`，发一个 `editingFinished`（= 软键盘点「确定」）→
   发 `0x123` 收不到、发 `0x5AB` 收得到；
3. 填 `888`（超标准帧上限）→ 输入框必须标红；
4. 非法输入不得下发新规则（`5AB` 那条仍然生效）；
5. 清空 → 恢复全收。

为什么必须两组：worker 的过滤逻辑可以在没有界面的情况下测通，但
「规则有没有从界面送下去」是另一条链路，坏了两者症状**完全一样**
（都是「过滤器不生效」）。本轮就踩在第二条上 —— `applyFilter()` 只接了
`returnPressed`，而板端唯一的输入设备是软键盘、它发的是 `editingFinished`，
过滤逻辑一条没错却在实机上从未执行过。第一组测试对这个 bug 完全无感。

用 user namespace 自建 netns 跑，**不需要 root**：

```sh
unshare -Ur -n bash -c 'ip link add dev vcan0 type vcan; ip link set vcan0 up; ...'
```

> 注意 vcan 的 `recv_own_msgs` 默认是 0：**自己发的帧不会回给自己**。
> 所以测试必须用两个 socket（一个发、一个收），否则会误判成「收不到」。
> 真实 awlink 开了 `IFF_ECHO`，行为不同（自己的发帧会在本地收到一份），
> 这一点见第四节。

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
cat /sys/class/net/awlink1/type             # 280
dmesg | grep -i awlink                     # "awlink driver probe ok"
```

### 1. 配位速率并起来（必须先设位速率）

下面用 `awlink1`（本板常态那一路，见第 2 节）；换 `awlink0` 时命令完全一样。

```sh
ip link set awlink1 down
ip link set awlink1 type can bitrate 500000
ip link set awlink1 up
ip -d link show dev awlink1
```

最后一条应看到：

```
    can <BERR-REPORTING> state ERROR-ACTIVE (berr-counter tx 0 rx 0)
       bitrate 500000 sample-point 0.875
```

`state ERROR-ACTIVE` 是正常；`STOPPED` 表示接口还没 up。

### 2. 本板的实际用法：只用 CAN1

> **CAN0 让给触摸。** 板端 J14 把 PB2/PB3 在「CAN0」与「触摸复位/中断」之间二选一，
> 而这两个功能不能同时成立。既然要触摸，就固定用 **CAN1（awlink1）**——
> 它的 PB4/PB5 不受这个跳线影响。
>
> 所以：页面默认选 awlink1，不必再改 CAN0 的配置；`awlink0` 保持 DOWN 即可，
> 应用不会去动它（`applyConfig` / `open` 都只作用在用户选中的那一路）。

单路自测（CAN1 自己回环，不需要对端和接线）：

```sh
ip link set awlink1 down
ip link set awlink1 type can bitrate 500000 loopback on
ip link set awlink1 up
candump awlink1 &
cansend awlink1 123#1122
```

页面对应：接口选 `awlink1` → 勾「回环」→「应用配置」→「打开接口」→「发送一帧」，
接收区应出现自己发的那帧。

### 3. 两路互测（**仅当** J14 在 CAN 侧、放弃触摸时才做）

把 **CAN0 H 接 CAN1 H、CAN0 L 接 CAN1 L**（同极性，不要交叉）。注意这要求 J14 在 CAN 侧，
也就是触摸不工作：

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

### 4. 回环是怎么实现的

驱动侧支持 `CAN_CTRLMODE_LOOPBACK`：发帧时写的是 `SELF_RCV_REQ` 而不是
`TRANS_REQ`（`sunxi_awlink.c:318-320`），控制器的接收端直接取到刚发出的帧，
不需要任何外部接线和对端。第 2 节用的就是这条路。

另外驱动在 `sunxi_awlink.c:694` 设了 `dev->flags |= IFF_ECHO`，
所以即使**不**开回环，内核也会通过 echo_skb 回一份本地副本
（`can_send()` → `can_get_echo_skb()`，`net/can/dev.c`）。
两者区别：

| 方式 | 帧有没有真的上总线 | 用途 |
|---|---|---|
| 回环 ctrlmode | 不上（控制器内部自收） | **验证本机收发链路**，不影响总线 |
| IFF_ECHO 回显 | 上了（对端能收到） | 自己的发帧也会出现在本地接收里 |

所以判读接收区时要注意：如果同一帧收到了两份，那是 echo + 真实对端各一份，
不是发送了两次。

### 5. 页面操作顺序

本板常态（只用 CAN1）：

1. 接口选 `awlink1`（默认就是它）→ 位速率 → 需要自测时勾「回环」→「应用配置」
   （失败时看日志里 `ip` 的 stderr）；
2. 「打开接口」；
3. 填帧 ID 与数据 →「发送一帧」或「周期发送」；
4. 想只听某一段 ID 就在「应用过滤」里填 `1xx` 之类，留空即全收；
5. 接收区按 `ID  [DLC]  数据` 显示，与 `candump` 的列一致，方便对拍。

### 排查表

| 现象 | 原因 |
|---|---|
| 页面状态行报「未发现 CAN 接口」 | 内核没开 `CONFIG_CAN` / `CONFIG_AWLINK_SUN8I`；`ls /sys/class/net` 确认。注意下拉框里仍有 awlink0/1 —— 那是板载候选名，不代表设备存在（`CanInterface::present` 为 false） |
| 选了接口但「应用配置」失败 | 接口已 UP（改不了位速率，`-EBUSY`）；先「关闭」再配，或序列里的 down 失败查日志 |
| `ip link set up` 失败 `Invalid argument` | 位速率为 0，`open_candev()` 拒绝 |
| 用 awlink0 打开成功但发出去没人收 | **J14 跳线在 1-2 侧（给触摸）**——这是首位嫌疑；或 CAN0 H/L 与对端接反；或两边位速率不同。注意这与 dts 无关，改 `ctp@14` 不会改善（见第四节）。本板常态请直接用 awlink1 |
| 打开了接口但收不到某个 ID | 先看过滤器是不是还挂着一条件、且填的 ID 是否超出标准帧 7FF（见第三·六节）；再确认发送端位速率与本端一致 |
| `berr-counter tx` 一直涨 | 总线上没有第二个节点应答（单节点必错，这是 CAN 的正常行为，不是故障） |
| 自己发自己收不到 | 没开回环。awlink 在 `sunxi_awlink.c:694` 设了 `IFF_ECHO`，内核会经 echo_skb 做本地回环，所以这条路是通的 |
| 发送返回 `ENOBUFS` | TX 队列满，通常伴随上面的 tx 错误计数增长 |
| 换了 rootfs 后页面报「未发现 CAN 接口」 | `ip` 命令不在 PATH（本板在 `/sbin/ip`，是 iproute2 不是 busybox）|

---

## 七、以后要扩的时候

1. **两路同时收发**：`CanWorker` 目前只持一个 fd + 一个 `m_iface`。
   要并行，改成 `QHash<QString, int>` 存 fd、每个 fd 一个 `QSocketNotifier`
   （仍在这条工作线程里），**不要**在页面里再 `new` 一个套接字绕开服务。
   本板不需要 —— CAN0 的引脚让给触摸了；
2. **更多过滤规则**：界面现在只能填一条（够日常排查）。要支持多条，
   把 `m_filter` 换成可增删的列表控件，`CanService::setFilters()` 已经是
   收 `QList<CanFilterRule>`，服务与 worker 侧不用改；内核上限 512 条
   （`CAN_RAW_FILTER_MAX`）。
3. **CAN FD**：T113 的 awlink **不支持** FD。`ctrlmode_supported` 里
   （`sunxi_awlink.c:701-704`）只有 `BERR_REPORTING / LISTENONLY / LOOPBACK /
   3_SAMPLES`，没有 `CAN_CTRLMODE_FD`；`alloc_candev()` 的 echo_skb 数量也是 1。
   真要 FD 得换芯片或外挂 SPI-CAN 桥；
4. **更高频的发送**：收发已经在工作线程里了。若以后要 >1kHz 周期发送，
   注意 `QTimer` 的精度（默认 CoarseTimer）与 TX 队列深度，
   可考虑在 worker 内用「一次唤醒补发 N 帧」而不是每帧一个定时器；
5. 不要恢复 `qmake CONFIG+=hmi_can`，理由见第二节。
