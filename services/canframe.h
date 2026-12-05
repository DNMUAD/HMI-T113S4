#ifndef CANFRAME_H
#define CANFRAME_H

#include <QByteArray>
#include <QMetaType>
#include <QString>

// CAN 模块的两个值对象。
//
// 放在单独的头文件而不是塞进 canservice.h / canworker.h 的原因：
//   CanService（GUI 线程）与 CanWorker（工作线程）都要用它们，
//   而 worker 必须被 service 包含、service 又不该被 worker 反向依赖。
//   单独一个头文件让两边都只依赖它，不会绕成环。
//
// 角色与 core/btdevice.h 相同（观察者链上流动的事件对象），
// 但没有上提到 core/ —— 目前只有 services/ 与 pages/ 用，models/ 不参与。

// ── 一帧 CAN 报文 ────────────────────────────────────────────────
struct CanFrame
{
    quint32    id;          // 11 位标准帧 或 29 位扩展帧，都不带标志位
    bool       extended;    // true = 扩展帧（29 位 ID）
    bool       remote;      // true = 远程请求帧（RTR），data 恒为空
    QByteArray data;        // 0–8 字节

    CanFrame();
    CanFrame(quint32 frameId, bool isExtended, const QByteArray &payload,
             bool isRemote = false);

    int     dlc() const;            // data.size()，CAN2.0 上限 8
    bool    isValid() const;        // ID 落在对应位宽内、数据 ≤8
    QString idText() const;         // "123" / "18FEF100"（大写十六进制，不带 0x）
    QString dataText() const;       // "11 22 33"，远程帧返回空串

    // 与 can-utils 的 cansend 语法对齐："123#1122334455" / "18FEF100#22"
    // 远程帧用 "123#R"（candump 也用 R 表示），便于和板端命令行工具对照。
    QString toCanSendText() const;
};

// ── 一条规则在内核里的样子 ───────────────────────────────────────
//
// 与 Linux 的 struct can_filter 逐字段对应。单独抽出来是为了能离线自检：
// 这里最容易犯的错是「以为全收要传 nullptr/0，其实要传一条 {0,0}」，
// 而错了的内核表现是「一帧都收不到」——setsockopt 返回 0、不打任何日志，
// 现场极难定位。所以这个编码必须可回归。
struct CanFilterWire
{
    quint32 canId;
    quint32 canMask;

    CanFilterWire();
    CanFilterWire(quint32 id, quint32 mask);

    bool equal(const CanFilterWire &other) const;
};

// ── 一条接收过滤规则 ─────────────────────────────────────────────
//
// 过滤器是 CAN 里最需要先理解的概念，所以完整说明放在 canworker.h 的
// CanFilterRule 上方（那一节解释「广播总线 → 按 ID 位段筛选」的由来）。
// 这里只给数据形状，避免两个头文件互相抄一遍。
//
// 判定式：命中当且仅当  (收到的 ID & mask) == (规则 id & mask)
//   mask 该位为 1 = 要求相等；为 0 = 不在乎（通配）。
//   mask == 0 时两边恒等 → 全收。
struct CanFilterRule
{
    quint32 id;          // 11 位或 29 位，不带任何标志位
    quint32 mask;        // 与 id 同宽度；全 0 表示全收
    bool    extended;    // 按 11 位还是 29 位比

    CanFilterRule();
    CanFilterRule(quint32 filterId, quint32 filterMask, bool isExtended);

    // 人读的形式："123/7FF"、"1FFFFFFF/1FFFFFFF 扩展"、"全收"
    QString text() const;
    bool    isMatchAll() const { return mask == 0; }
    bool    isValid() const;

    // 编码成内核要的形式（含帧格式位处理）。
    // matchAll 时返回**一条** {0,0} —— 不是「没有规则」。
    // 传 nullptr/0 给 setsockopt 的净效果是把接收规则清空、一帧都收不到，
    // 原因见 canworker.cpp applyFilters() 里的注释。
    CanFilterWire toWire() const;
    static QList<CanFilterWire> encode(const QList<CanFilterRule> &rules);

    // 页面输入 → 规则。接受三种写法：
    //   "123"        精确匹配这一帧（mask 自动取全宽）
    //   "123/7FF"    ID 与 mask 都显式给出
    //   "1xx"        末尾的 x 是通配，等价于 123/700
    // 位宽由 extended 参数决定（11 位 0x7FF 或 29 位 0x1FFFFFFF）。
    static bool parse(const QString &text, bool extended, CanFilterRule *rule,
                      QString *error);
};

Q_DECLARE_METATYPE(CanFrame)
Q_DECLARE_METATYPE(CanFilterRule)
Q_DECLARE_METATYPE(QList<CanFilterRule>)

#endif // CANFRAME_H
