#ifndef HMI_WIDGETS_UIMETRICS_H
#define HMI_WIDGETS_UIMETRICS_H

// 界面尺寸的唯一来源（板端 800x480，桌面调试 1024x600，96dpi）。
//
// 之前这些数字散落在 mainwindow.cpp / cardbutton.cpp / basepage.cpp / style.qss 里，
// 各改各的：导航 180 + 内容区 minimumWidth 844 + 边距 16 = 1040 > 1024，
// 窗口被硬撑开，控件比例整体失调。现在代码侧统一引用这里，
// style.qss 里对应的 px 值在文件头列了对照表，改尺寸记得两边一起改。
namespace UiMetrics {

// ---- 左导航 ----
const int NavWidth        = 168;
const int NavListWidth    = 152;  // 展开态列表控件宽度（面板 168 - 左右边距 16）
const int NavCollapsedWidth = 56; // 收起后的窄条：只留 ☰ 与图标（18px 居中）
const int NavItemHeight  = 44;    // ≥44px，仍是可触摸的最小目标
const int NavItemGap     = 2;

// 导航列表自带一条窄滚动条（11 项在 480 高屏上放不下）。
// 它占掉列表可视宽度，算项宽时必须扣掉，否则收起态图标会被挤偏、
// 展开态高亮底色会滑到滚动条底下。
const int NavScrollBarWidth = 6;
// 收起态左右边距故意不对称：右侧不留边，滚动条 6px 直接贴面板右缘，
// 于是 48 宽的列表里项区剩 42，图标中心落在 8 + 21 = 29（≈ 面板中线 28）。
const int NavCollapsedMargin    = 8;
const int NavCollapsedMarginR   = 0;
const int NavCollapsedListWidth = NavCollapsedWidth - NavCollapsedMargin - NavCollapsedMarginR;

// 导航图标：24×24 设计网格缩到 18px 绘制（见 widgets/navicons.h）。
// 图标画在项内左侧，文案跟在其后；收起态只画图标并整行居中，
// 因此图标 + 间距必须容得下 NavListWidth - 左右内边距（152 - 20 = 132）。
// 收起态 56px 面板 = 左右边距 8 + 图标 18 + 右侧余量 30，放得下。
const int NavIconSize    = 18;
const int NavIconGap     = 8;    // 图标与文案的间距
const int NavTextInset   = 10;   // 项内左内边距（展开态图标起点）

// ---- 页面内容 ----
// 800x480 下每一页都必须「标题 + 提示 + 状态 + 内容」一屏放得下：
// 放不下时滚动区会把最下面一排按钮切掉一半（GPADC / U 盘升级实测各差 20~25px）。
// 这几项是为此收紧的，别再单独调大某一项。
const int PageMarginH    = 14;
const int PageMarginTop  = 8;
const int PageMarginBot  = 6;
const int PageSpacing    = 6;

// ---- 控件 ----
const int ButtonHeight        = 42;   // 单行按钮 / 输入框
const int ButtonHeightTwoLine = 54;   // 标题 + 说明两行（仍 ≥44px 可触摸下限）
const int ButtonMinWidth      = 120;
const int StatusHeight        = 24;   // 页面状态行最小高度

// ---- 字号（px）----
// 板端 800x480 是固定分辨率的嵌入式屏，字号必须用像素锚定：
// 用 pt 时 Qt 会按物理 DPI 换算（7 寸屏约 130-190dpi，14pt ≈ 37px），
// 而按钮/导航高度是固定 px，文字会直接撑破控件。改用 px 后两边同一坐标系。
const int TitlePixelSize  = 22;   // 页面标题
const int TextPixelSize   = 17;   // 正文 / 按钮标题
const int DescPixelSize   = 12;   // 按钮副标题
const int HintPixelSize   = 15;   // 常驻提示条
const int StatusPixelSize = 16;   // 页面状态行
const int LogPixelSize    = 12;   // 日志正文
const int NavPixelSize    = 17;   // 导航项
const int ClockPixelSize  = 14;   // 状态栏时钟与状态灯

// 旧名保留一处引用点（verify.py 校验 TitlePointSize 存在）
const int TitlePointSize  = TitlePixelSize;

// ---- 软键盘 ----
// 800x480 屏：4 行键（3 行字符 + 1 行功能键）占 185px，约 38% 屏高，
// 剩下的画布仍能看到输入框本身。键高 40px 略小于按钮 42px，
// 因为键盘一次要排 10 列，横向单键只剩 (800-16)/10 ≈ 78px，等比缩小更好看。
const int SoftKeyHeight   = 40;
const int SoftKeySpacing  = 3;
const int SoftKeyMargin   = 8;
const int SoftKeyColumns  = 10;          // 字符行固定 10 列，所有布局按此对齐
const int SoftKeyboardHeight = SoftKeyHeight * 4 + SoftKeySpacing * 3 + SoftKeyMargin * 2;

// ---- 日志 / 状态栏 ----
// 800x480 一屏要同时放下功能区和日志。114 高时页面底部按钮会被切掉，
// 80 又看不到几行命令输出——桌面 104 / 480 高屏 80，两者差的就是
// 那一排被裁掉的按钮（applyCompactMetrics 按窗口高度切换）。
const int LogHeight       = 104;
const int LogHeightCompact = 80;  // 480 高的屏幕上日志让位给功能区
const int LogButtonHeight = 26;   // 日志条上的「清空」按钮，非高频操作，可以小
const int StatusBarHeight = 28;

// ---- 窗口 ----
const int MinWindowWidth  = 800;  // 板端显示屏实际分辨率的下限
const int MinWindowHeight = 480;
const int AutoCollapseBelow = 900; // 窗口宽度低于此值，导航默认收起

} // namespace UiMetrics

#endif // HMI_WIDGETS_UIMETRICS_H
