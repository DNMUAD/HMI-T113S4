#ifndef HMI_WIDGETS_NAVITEMDELEGATE_H
#define HMI_WIDGETS_NAVITEMDELEGATE_H

#include <QStyledItemDelegate>

// 左侧导航项绘制：图标 + 文案。
//
// 为什么不用 QListWidgetItem::setIcon()：
//  · 默认委托永远把图标贴在左边、文案紧跟其后，收起态只想留一个居中的图标，
//    默认排版做不到「只剩图标时居中」；
//  · 收起/展开切换时逐项改文本会触发列表重排，还会把「首字」这种临时文案
//    写进 item（可被保存、被翻译、被误当成真实名称）。
//
// 背景、圆角、选中色仍然交给 QSS（#navList::item），本委托只负责把
// 图标和文字画在正确的位置，不重画底色——两套视觉规则不会互相打架。
class NavItemDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    // 图标键（"wifi"/"bt"/…，见 widgets/navicons.h）。
    // 存在 item 的自定义 role 里，收起/展开都不用改这个值。
    enum { IconRole = Qt::UserRole + 2 };

    explicit NavItemDelegate(QObject *parent = nullptr);

    void setCollapsed(bool collapsed);
    void setIconSize(int px);            // 正方形边长
    void setIconGap(int px);             // 图标与文案的间距

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option,
                   const QModelIndex &index) const override;

private:
    bool m_collapsed;
    int  m_iconSize;
    int  m_iconGap;
};

#endif // HMI_WIDGETS_NAVITEMDELEGATE_H
