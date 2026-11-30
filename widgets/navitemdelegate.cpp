#include "navitemdelegate.h"
#include "navicons.h"

#include <QApplication>
#include <QFontMetrics>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionViewItem>

NavItemDelegate::NavItemDelegate(QObject *parent)
    : QStyledItemDelegate(parent)
    , m_collapsed(false)
    , m_iconSize(18)
    , m_iconGap(8)
{
}

void NavItemDelegate::setCollapsed(bool collapsed)
{
    m_collapsed = collapsed;
}

void NavItemDelegate::setIconSize(int px)
{
    if (px > 0)
        m_iconSize = px;
}

void NavItemDelegate::setIconGap(int px)
{
    m_iconGap = qMax(0, px);
}

QSize NavItemDelegate::sizeHint(const QStyleOptionViewItem &option,
                                const QModelIndex &index) const
{
    // 高度以导航项高度为准（可触摸 ≥44px）；宽度由 MainWindow 通过
    // item->setSizeHint() 指定（收起/展开两种宽度），这里只兜底。
    QSize base = QStyledItemDelegate::sizeHint(option, index);
    if (!base.isValid())
        base = QSize(option.rect.width(), option.rect.height());
    return base;
}

void NavItemDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                            const QModelIndex &index) const
{
    // 底色 / 悬停 / 选中 / 圆角全部仍由 QSS（#navList::item）决定：
    // 先把文字和图标清掉再走一次 CE_ItemViewItem，样式表照常生效，
    // 但不会再画一遍默认排版的文字——本类随后自己把图标与文案摆到位。
    // 这样「视觉规则在 QSS、排版规则在委托」两件事互不重叠。
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    opt.text.clear();
    opt.icon = QIcon();

    QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);

    const QString iconKey = index.data(NavItemDelegate::IconRole).toString();
    const QString label = index.data(Qt::DisplayRole).toString();
    const QRect row = opt.rect;

    const bool selected = opt.state & QStyle::State_Selected;
    const bool hovered = opt.state & QStyle::State_MouseOver;

    // 文字颜色与 style.qss 的 #navList / #navList::item:selected 严格同值：
    // 未选中 #DCE6F5，悬停 #E4ECF5，选中白字。
    // 逐条试过用 palette 取色，但 QSS 给子控件设的 color 不会回填 palette，
    // 所以只能两边各写一份——改主题时两处一起改。
    // 图标与文字同色（设计稿里图标走 currentColor，跟随文字色），
    // 不单独调暗：18px 的细描边再降对比度，在 800x480 屏上会糊成灰点。
    QColor textColor = QColor(QStringLiteral("#DCE6F5"));
    QColor iconColor = textColor;
    if (selected) {
        textColor = QColor(QStringLiteral("#FFFFFF"));
        iconColor = textColor;
    } else if (hovered) {
        textColor = QColor(QStringLiteral("#E4ECF5"));
        iconColor = textColor;
    }

    if (m_collapsed) {
        // 收起态：只留图标，整行居中，不占额外宽度
        if (NavIcons::hasIcon(iconKey)) {
            const QPixmap pm = NavIcons::pixmap(iconKey, m_iconSize, iconColor,
                                                opt.widget ? opt.widget->devicePixelRatioF() : 1.0);
            const QRect target(row.center().x() - m_iconSize / 2,
                               row.center().y() - m_iconSize / 2,
                               m_iconSize, m_iconSize);
            painter->drawPixmap(target, pm);
        }
        return;
    }

    // 展开态：图标贴左，文案跟在后面；宽度不够时省略号截断，不撑开导航栏
    int textLeft = row.left() + 10;
    if (NavIcons::hasIcon(iconKey)) {
        const int iconTop = row.center().y() - m_iconSize / 2;
        const QPixmap pm = NavIcons::pixmap(iconKey, m_iconSize, iconColor,
                                            opt.widget ? opt.widget->devicePixelRatioF() : 1.0);
        painter->drawPixmap(QRect(row.left() + 10, iconTop, m_iconSize, m_iconSize), pm);
        textLeft = row.left() + 10 + m_iconSize + m_iconGap;
    }

    QFont f = opt.font;
    f.setPixelSize(opt.font.pixelSize() > 0 ? opt.font.pixelSize() : 17);
    const QFontMetrics fm(f);
    const QRect textRect(textLeft, row.top(),
                         qMax(0, row.right() - textLeft - 6), row.height());

    painter->save();
    painter->setFont(f);
    painter->setPen(textColor);
    painter->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
                      fm.elidedText(label, Qt::ElideRight, textRect.width()));
    painter->restore();
}
