#ifndef HMI_WIDGETS_NAVICONS_H
#define HMI_WIDGETS_NAVICONS_H

#include <QColor>
#include <QPixmap>
#include <QString>

// 左侧导航的线性图标集（设计稿：24×24 网格、1.8px 描边、圆角端点）。
//
// 不用 QSvgRenderer / 图片资源，直接用 QPainter 按设计稿坐标绘制：
//  · 板端 rootfs 不保证装了 qsvg 图片插件，少一条运行期依赖；
//  · 颜色是绘制参数（相当于网页里的 currentColor），
//    普通/悬停/选中三态共用同一份几何，不必为每种颜色出图；
//  · 任意像素尺寸都清晰，不需要按 DPI 备多套 png。
// 绘制在 24×24 的逻辑坐标里完成，再由 painter.scale() 缩放到目标像素，
// 因此描边宽度也随尺寸等比缩放，18px 时视觉粗细与设计稿一致。
namespace NavIcons {

// 按页面 id（或设计稿的图标键）判断有没有图标。
// 两者大多数同名（wifi/bt/i2c…），例外见 navicons.cpp 的 iconKeyForPage()：
// 页面 id 是 "upgrade"（HMI_REGISTER_PAGE 里登记的名字），
// 设计稿的 symbol 却是 ic-usb，这种不一致在 iconKeyForPage() 里统一兜住。
bool hasIcon(const QString &key);

// 取指定颜色、指定像素边长的图标位图（内部按 key+尺寸+颜色 缓存）。
// 传页面 id 或图标键都可以，两者都先过 iconKeyForPage()。
// dpr 为设备像素比，桌面 Qt 默认 1，板端固定 1。
QPixmap pixmap(const QString &key, int size, const QColor &color, qreal dpr = 1.0);

} // namespace NavIcons

#endif // HMI_WIDGETS_NAVICONS_H
