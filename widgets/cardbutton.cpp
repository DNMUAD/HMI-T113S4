#include "cardbutton.h"
#include "navicons.h"
#include "uimetrics.h"

#include <QFontMetrics>
#include <QPainter>
#include <QPen>

CardButton::CardButton(const QString &text, const QString &description, QWidget *parent)
    : QPushButton(text, parent)
    , m_description(description)
    , m_iconKey()
    , m_accent(false)
    , m_navMode(false)
    , m_highlighted(false)
{
    setObjectName(QStringLiteral("cardButton"));
    setMinimumHeight(m_description.isEmpty() ? UiMetrics::ButtonHeight
                                             : UiMetrics::ButtonHeightTwoLine);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    // 触摸屏不需要键盘焦点框；点完不留焦点高亮，避免和左侧导航的选中态打架
    setFocusPolicy(Qt::NoFocus);
}

QString CardButton::description() const
{
    return m_description;
}

void CardButton::setDescription(const QString &text)
{
    m_description = text;
    setMinimumHeight(m_description.isEmpty() ? UiMetrics::ButtonHeight
                                             : UiMetrics::ButtonHeightTwoLine);
    updateGeometry();
    update();
}

void CardButton::setAccent(bool accent)
{
    m_accent = accent;
    update();
}

void CardButton::setNavMode(bool navMode)
{
    m_navMode = navMode;
    update();
}

void CardButton::setHighlighted(bool highlighted)
{
    if (m_highlighted == highlighted)
        return;
    m_highlighted = highlighted;
    update();
}

void CardButton::setIconKey(const QString &key)
{
    if (m_iconKey == key)
        return;
    m_iconKey = key;
    update();
}

QSize CardButton::sizeHint() const
{
    return QSize(200, m_description.isEmpty() ? UiMetrics::ButtonHeight
                                              : UiMetrics::ButtonHeightTwoLine);
}

QSize CardButton::minimumSizeHint() const
{
    return QSize(UiMetrics::ButtonMinWidth,
                 m_description.isEmpty() ? UiMetrics::ButtonHeight
                                         : UiMetrics::ButtonHeightTwoLine);
}

void CardButton::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);

    // 高亮 = 主操作按钮 或 导航栏里的当前项；两者不能同时为真，
    // 避免用户看到两个蓝色控件而误以为焦点重复。
    const bool highlight = m_accent || m_highlighted;
    const bool disabled = !isEnabled();

    // 配色与 resources/qss/style.qss 的令牌一致：
    //   强调 #3B82F6 / #2563EB，白卡 #FFFFFF / 边 #DDE3EC，主字 #2C3A4B
    //   导航底 #2C3A4B（与 #navPanel 同色，未选中时融进侧栏）
    QColor bg, border, titleColor;
    if (disabled) {
        // 禁用态必须同时降文字色，只把底调灰的话，白字压在浅灰上会看不清
        // （U 盘升级页的「立即升级」未校验时就是这样一片白）。
        bg = QColor(QStringLiteral("#F2F4F8"));
        border = QColor(QStringLiteral("#E4E9F0"));
        titleColor = m_navMode ? QColor(QStringLiteral("#6C7A8C"))
                               : QColor(QStringLiteral("#A7B1C0"));
    } else if (highlight) {
        bg = QColor(QStringLiteral("#3B82F6"));
        border = QColor(QStringLiteral("#2563EB"));
        titleColor = QColor(QStringLiteral("#FFFFFF"));
    } else if (m_navMode) {
        // 未选中的导航项与导航栏底色一致，只有选中才浮出来
        bg = QColor(QStringLiteral("#2C3A4B"));
        border = QColor(QStringLiteral("#2C3A4B"));
        titleColor = QColor(QStringLiteral("#A9B7C6"));
    } else {
        bg = QColor(QStringLiteral("#FFFFFF"));
        border = QColor(QStringLiteral("#DDE3EC"));
        titleColor = QColor(QStringLiteral("#2C3A4B"));
    }

    if (!disabled) {
        if (isDown())
            bg = highlight ? QColor(QStringLiteral("#2563EB"))
                           : (m_navMode ? QColor(QStringLiteral("#36455A"))
                                        : QColor(QStringLiteral("#DCE8FA")));
        else if (underMouse())
            bg = highlight ? QColor(QStringLiteral("#3274E8"))
                           : (m_navMode ? QColor(QStringLiteral("#36455A"))
                                        : QColor(QStringLiteral("#F4F8FF")));
    }

    const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(border, 1));
    p.setBrush(bg);
    // 导航模式用与 #navList::item 相同的 7px 圆角，两处选中块外观一致
    const qreal radius = m_navMode ? 7 : 6;
    p.drawRoundedRect(box, radius, radius);

    // 导航项的左内边距跟列表项对齐（QSS 的 #navList::item 是 10px），
    // 图标才能和列表项里的图标落在同一条竖线上。
    const int padX = m_navMode ? UiMetrics::NavTextInset : 14;
    const QRect area = rect().adjusted(padX, 3, -padX, -3);
    if (area.width() <= 0 || area.height() <= 0)
        return;

    QFont titleFont = font();
    titleFont.setPixelSize(UiMetrics::TextPixelSize);
    titleFont.setBold(true);
    const QFontMetrics tm(titleFont);

    if (m_description.isEmpty()) {
        p.setFont(titleFont);
        p.setPen(titleColor);

        int textLeft = area.left();
        int textWidth = area.width();

        const bool hasIcon = m_navMode && !m_iconKey.isEmpty() && NavIcons::hasIcon(m_iconKey);
        if (hasIcon) {
            const int iconSize = UiMetrics::NavIconSize;
            // 图标与文字同色（设计稿 currentColor 语义），选中/未选中都跟着文字走
            const QColor iconColor = titleColor;
            const QPixmap pm = NavIcons::pixmap(m_iconKey, iconSize, iconColor, devicePixelRatioF());

            // 收起态（文案为空）只留图标并整行居中：不加宽导航栏，
            // 也不靠文字占位，收起后这一列就是纯图标列。
            if (text().isEmpty()) {
                p.drawPixmap(QRect(area.center().x() - iconSize / 2,
                                   area.center().y() - iconSize / 2, iconSize, iconSize), pm);
                return;
            }

            p.drawPixmap(QRect(area.left(), area.center().y() - iconSize / 2,
                               iconSize, iconSize), pm);
            textLeft = area.left() + iconSize + UiMetrics::NavIconGap;
            textWidth = area.right() - textLeft + 1;
        }

        if (textWidth <= 0)
            return;
        p.drawText(QRect(textLeft, area.top(), textWidth, area.height()),
                   Qt::AlignVCenter | Qt::AlignLeft,
                   tm.elidedText(text(), Qt::ElideRight, textWidth));
        return;
    }

    QFont descFont = font();
    descFont.setPixelSize(UiMetrics::DescPixelSize);
    const QFontMetrics dm(descFont);

    // 两行按真实行高居中排布，不再用 height()/2 硬切，避免不同字号下文字互相压边
    const int gap = 2;
    const int total = tm.height() + gap + dm.height();
    const int top = area.top() + (area.height() - total) / 2;

    p.setFont(titleFont);
    p.setPen(titleColor);
    p.drawText(QRect(area.left(), top, area.width(), tm.height()),
               Qt::AlignLeft | Qt::AlignVCenter,
               tm.elidedText(text(), Qt::ElideRight, area.width()));

    p.setFont(descFont);
    if (disabled)
        p.setPen(QColor(QStringLiteral("#BFC7D4")));
    else if (highlight)
        p.setPen(QColor(QStringLiteral("#DCE8FF")));
    else if (m_navMode)
        p.setPen(QColor(QStringLiteral("#8E9DAF")));
    else
        p.setPen(QColor(QStringLiteral("#5A6B7F")));
    p.drawText(QRect(area.left(), top + tm.height() + gap, area.width(), dm.height()),
               Qt::AlignLeft | Qt::AlignVCenter,
               dm.elidedText(m_description, Qt::ElideRight, area.width()));
}
