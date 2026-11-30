#include "navicons.h"

#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QtMath>

namespace {

// 设计稿的坐标系：24×24 网格、描边 1.8、圆角端点。
// 所有几何都按这个坐标系写，缩放交给 painter，改尺寸不用重画。
const qreal kGrid = 24.0;
const qreal kStroke = 1.8;

// 页面 id → 图标键。
//
// 大多数页面两者同名（wifi/bt/i2c…），但「U盘升级」不是：页面 id 是
// HMI_REGISTER_PAGE("upgrade", ...) 里的 "upgrade"，设计稿的 symbol 叫
// ic-usb。两者没有对应关系时，图标会退化成兜底方块（表现为该条目不显示图标）。
// 这类不一致只在这一处兜，不要求调用方知道「页面 id 与设计稿 id 不同名」。
QString iconKeyForPage(const QString &pageId)
{
    if (pageId == QLatin1String("upgrade"))
        return QStringLiteral("usb");
    return pageId;
}

void strokePen(QPainter &p, const QColor &color)
{
    QPen pen(color, kStroke);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
}

void fillPen(QPainter &p, const QColor &color)
{
    p.setPen(Qt::NoPen);
    p.setBrush(color);
}

// 圆弧有点位：以 (cx, cy) 为圆心、半径 r，从 t0 度扫到 t1 度（屏幕坐标，y 向下）。
// 用点位折线而不是 arcTo，是因为 SVG 的 a 弧给的是两点+半径，
// 换算成 Qt 的 arcTo 起止角容易差半圈，点位法一眼能核对端点。
QPainterPath arcPath(qreal cx, qreal cy, qreal r, qreal t0, qreal t1)
{
    const qreal step = 3.0;
    QPainterPath path;
    for (qreal t = t0; t <= t1 + 0.001; t += step) {
        const qreal rad = qDegreesToRadians(t);
        const QPointF pt(cx + r * qCos(rad), cy - r * qSin(rad));
        // 注意不能用 path.isEmpty() 判断首点：QPainterPath 在「只有 MoveTo」时
        // 也算 empty，于是每一轮都走 moveTo，最后只剩一个点（WiFi 弧线画不出来的坑）。
        if (path.elementCount() == 0)
            path.moveTo(pt);
        else
            path.lineTo(pt);
    }
    return path;
}

// 按设计稿逐条描出图标几何。p 已缩放到 24×24 逻辑坐标。
void paintIcon(QPainter &p, const QString &key, const QColor &color)
{
    if (key == QLatin1String("home") || key == QLatin1String("dash")) {
        // 总览：2×2 仪表盘方块
        strokePen(p, color);
        p.drawRoundedRect(QRectF(3, 3, 7.5, 8), 1.2, 1.2);
        p.drawRoundedRect(QRectF(13.5, 3, 7.5, 5), 1.2, 1.2);
        p.drawRoundedRect(QRectF(13.5, 11, 7.5, 10), 1.2, 1.2);
        p.drawRoundedRect(QRectF(3, 14, 7.5, 7), 1.2, 1.2);
        return;
    }

    if (key == QLatin1String("wifi")) {
        // 三段同心弧 + 底部圆点。圆心与半径由「两端点 + 半径」反算：
        // 第 n 段端点 (12∓w, y)、半径 r，则圆心 y = y + sqrt(r² - w²)。
        strokePen(p, color);
        p.drawPath(arcPath(12.0, 20.10, 15.0, 50.7, 129.3));   // (2.5,8.5)-(21.5,8.5)
        p.drawPath(arcPath(12.0, 20.25, 10.5, 51.8, 128.2));   // (5.5,12)-(18.5,12)
        p.drawPath(arcPath(12.0, 19.98, 5.5, 54.4, 125.6));    // (8.8,15.5)-(15.2,15.5)
        fillPen(p, color);
        p.drawEllipse(QPointF(12, 19), 1.1, 1.1);
        return;
    }

    if (key == QLatin1String("bt")) {
        // 蓝牙：竖直中线 + 两个对折的三角
        strokePen(p, color);
        QPainterPath bt;
        bt.moveTo(8, 7);
        bt.lineTo(16, 17);
        bt.lineTo(12, 20);
        bt.lineTo(12, 4);
        bt.lineTo(16, 7);
        bt.lineTo(8, 17);
        p.drawPath(bt);
        return;
    }

    if (key == QLatin1String("media")) {
        strokePen(p, color);
        p.drawEllipse(QPointF(12, 12), 9, 9);
        fillPen(p, color);
        QPainterPath tri;
        tri.moveTo(10.0, 8.2);
        tri.lineTo(16.0, 12.0);
        tri.lineTo(10.0, 15.8);
        tri.closeSubpath();
        p.drawPath(tri);
        return;
    }

    if (key == QLatin1String("i2c")) {
        strokePen(p, color);
        p.drawRoundedRect(QRectF(6, 6, 12, 12), 2, 2);
        p.drawRoundedRect(QRectF(9.5, 9.5, 5, 5), 1, 1);
        p.drawLine(QPointF(9, 3), QPointF(9, 6));
        p.drawLine(QPointF(15, 3), QPointF(15, 6));
        p.drawLine(QPointF(9, 18), QPointF(9, 21));
        p.drawLine(QPointF(15, 18), QPointF(15, 21));
        p.drawLine(QPointF(3, 9), QPointF(6, 9));
        p.drawLine(QPointF(3, 15), QPointF(6, 15));
        p.drawLine(QPointF(18, 9), QPointF(21, 9));
        p.drawLine(QPointF(18, 15), QPointF(21, 15));
        return;
    }

    if (key == QLatin1String("rs485")) {
        strokePen(p, color);
        p.drawRoundedRect(QRectF(2.5, 6, 12, 12), 2, 2);
        p.drawEllipse(QPointF(6, 10), 1, 1);
        p.drawEllipse(QPointF(10, 10), 1, 1);
        p.drawEllipse(QPointF(6, 14), 1, 1);
        p.drawEllipse(QPointF(10, 14), 1, 1);
        p.drawLine(QPointF(14.5, 9), QPointF(21, 9));
        p.drawLine(QPointF(14.5, 15), QPointF(21, 15));
        return;
    }

    if (key == QLatin1String("can")) {
        strokePen(p, color);
        p.drawEllipse(QPointF(12, 4.5), 2, 2);
        p.drawEllipse(QPointF(5, 19), 2, 2);
        p.drawEllipse(QPointF(19, 19), 2, 2);
        QPainterPath bus;
        bus.moveTo(12, 6.5);
        bus.lineTo(12, 11);
        bus.lineTo(5, 11);
        bus.lineTo(5, 17);
        bus.moveTo(12, 11);
        bus.lineTo(19, 11);
        bus.lineTo(19, 17);
        p.drawPath(bus);
        return;
    }

    if (key == QLatin1String("gpadc")) {
        strokePen(p, color);
        p.drawRoundedRect(QRectF(2.5, 5.5, 5.5, 8), 1.6, 1.6);
        p.drawRoundedRect(QRectF(9.25, 5.5, 5.5, 8), 1.6, 1.6);
        p.drawRoundedRect(QRectF(16, 5.5, 5.5, 8), 1.6, 1.6);
        p.drawLine(QPointF(5.25, 13.5), QPointF(5.25, 17));
        p.drawLine(QPointF(12.0, 13.5), QPointF(12.0, 17));
        p.drawLine(QPointF(18.75, 13.5), QPointF(18.75, 17));
        p.drawLine(QPointF(2.5, 17), QPointF(21.5, 17));
        return;
    }

    if (key == QLatin1String("eth")) {
        // 地球：外圆 + 赤道 + 两条经线
        strokePen(p, color);
        p.drawEllipse(QPointF(12, 12), 9, 9);
        p.drawLine(QPointF(3, 12), QPointF(21, 12));
        QPainterPath m1;
        m1.moveTo(12, 3);
        m1.cubicTo(14.5, 5.5, 15.8, 8.6, 15.8, 12);
        m1.cubicTo(15.8, 15.4, 14.5, 18.5, 12, 21);
        p.drawPath(m1);
        QPainterPath m2;
        m2.moveTo(12, 3);
        m2.cubicTo(9.5, 5.5, 8.2, 8.6, 8.2, 12);
        m2.cubicTo(8.2, 15.4, 9.5, 18.5, 12, 21);
        p.drawPath(m2);
        return;
    }

    if (key == QLatin1String("adb")) {
        // 终端窗口：方框 + >_ 提示符
        strokePen(p, color);
        p.drawRoundedRect(QRectF(2.5, 4, 19, 16), 2, 2);
        QPainterPath cmd;
        cmd.moveTo(6.5, 9);
        cmd.lineTo(9.5, 12);
        cmd.lineTo(6.5, 15);
        cmd.moveTo(12, 15);
        cmd.lineTo(17, 15);
        p.drawPath(cmd);
        return;
    }

    if (key == QLatin1String("web")) {
        // 文件夹 + 两条内容线
        strokePen(p, color);
        QPainterPath folder;
        folder.moveTo(5, 5);
        folder.lineTo(9, 5);
        folder.lineTo(11, 7);
        folder.lineTo(19, 7);
        folder.quadTo(21, 7, 21, 9);
        folder.lineTo(21, 18);
        folder.quadTo(21, 20, 19, 20);
        folder.lineTo(5, 20);
        folder.quadTo(3, 20, 3, 18);
        folder.lineTo(3, 7);
        folder.quadTo(3, 5, 5, 5);
        folder.closeSubpath();
        p.drawPath(folder);
        p.drawLine(QPointF(8, 13), QPointF(16, 13));
        p.drawLine(QPointF(8, 16), QPointF(13, 16));
        return;
    }

    if (key == QLatin1String("usb")) {
        // U 盘：本体 + 插头 + 向下箭头
        strokePen(p, color);
        p.drawRoundedRect(QRectF(7, 9, 10, 12), 2, 2);
        QPainterPath cap;
        cap.moveTo(10, 9);
        cap.lineTo(10, 3.5);
        cap.lineTo(14, 3.5);
        cap.lineTo(14, 9);
        p.drawPath(cap);
        QPainterPath arrow;
        arrow.moveTo(12, 17.5);
        arrow.lineTo(12, 13);
        arrow.moveTo(9.8, 15.2);
        arrow.lineTo(12, 13);
        arrow.lineTo(14.2, 15.2);
        p.drawPath(arrow);
        return;
    }

    // 未登记的页面：退回一个中性圆角方块，宁可朴素也不画错。
    strokePen(p, color);
    p.drawRoundedRect(QRectF(5, 5, 14, 14), 2.5, 2.5);
}

QString cacheKey(const QString &key, int size, const QColor &color, qreal dpr)
{
    return QStringLiteral("%1|%2|%3|%4")
        .arg(key)
        .arg(size)
        .arg(color.rgba())
        .arg(QString::number(dpr, 'f', 2));
}

} // namespace

namespace NavIcons {

bool hasIcon(const QString &key)
{
    static const char *const keys[] = {
        "home", "dash", "wifi", "bt", "media", "i2c", "rs485",
        "can", "gpadc", "eth", "adb", "web", "usb"
    };
    // 先按页面 id 翻成图标键再查：传入 "upgrade" 要能命中的是 "usb"。
    const QString mapped = iconKeyForPage(key);
    for (const char *k : keys) {
        if (mapped == QLatin1String(k))
            return true;
    }
    return false;
}

QPixmap pixmap(const QString &key, int size, const QColor &color, qreal dpr)
{
    if (size <= 0)
        return QPixmap();
    if (dpr <= 0)
        dpr = 1.0;

    // 缓存：导航每次重绘（悬停/选中/收起切换）都会要同一张图，
    // 重画一遍的成本没必要反复付。键里带颜色和尺寸，三态各自一张。
    // 用映射后的图标键做缓存键：页面 id 与图标键不同名时（upgrade/usb）
    // 才不会各存一份相同的图。
    static QHash<QString, QPixmap> cache;
    const QString k = cacheKey(iconKeyForPage(key), size, color, dpr);
    const QHash<QString, QPixmap>::const_iterator hit = cache.constFind(k);
    if (hit != cache.constEnd())
        return hit.value();

    QPixmap pm(qRound(size * dpr), qRound(size * dpr));
    pm.fill(Qt::transparent);
    pm.setDevicePixelRatio(dpr);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.scale(size / kGrid, size / kGrid);   // 24 网格 → 目标像素，描边跟着等比缩放

    QColor c = color;
    if (!c.isValid())
        c = QColor(QStringLiteral("#A9B7C6"));
    paintIcon(p, iconKeyForPage(key), c);
    p.end();

    cache.insert(k, pm);
    return pm;
}

} // namespace NavIcons
