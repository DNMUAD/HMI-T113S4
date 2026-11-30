#include "statusdot.h"
#include "uimetrics.h"

#include <QFontMetrics>
#include <QPainter>

StatusDot::StatusDot(const QString &label, QWidget *parent)
    : QWidget(parent)
    , m_label(label)
    , m_level(Off)
{
    setObjectName(QStringLiteral("statusDot"));
    setMinimumHeight(28);
}

void StatusDot::setLevel(Level level)
{
    if (m_level == level)
        return;
    m_level = level;
    update();
    emit stateChanged(m_level);
}

StatusDot::Level StatusDot::level() const
{
    return m_level;
}

void StatusDot::setText(const QString &text)
{
    m_text = text;
    updateGeometry();
    update();
}

QString StatusDot::text() const
{
    return m_text;
}

QSize StatusDot::sizeHint() const
{
    QFont f = font();
    f.setPixelSize(UiMetrics::ClockPixelSize);
    const QFontMetrics fm(f);
    const int w = 24 + fm.horizontalAdvance(m_label + QStringLiteral("  ") + m_text) + 16;
    return QSize(qMax(90, w), 30);
}

void StatusDot::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);

    // 状态灯配色与 style.qss 的令牌一致（成功 / 强调 / 警告 / 错误）
    QColor color(QStringLiteral("#9AA5B1"));   // Off
    switch (m_level) {
    case On:    color = QColor(QStringLiteral("#1E8E3E")); break;
    case Busy:  color = QColor(QStringLiteral("#3B82F6")); break;
    case Warn:  color = QColor(QStringLiteral("#E8A317")); break;
    case Error: color = QColor(QStringLiteral("#C62828")); break;
    default: break;
    }

    const int r = 10;
    const int cy = height() / 2;
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    p.drawEllipse(QPointF(8 + r / 2.0, cy), r / 2.0, r / 2.0);

    QFont f = font();
    f.setPixelSize(UiMetrics::ClockPixelSize);
    p.setFont(f);
    // 状态栏是浅底，文字用主色；QSS 的 color 不回填 palette，这里显式给值
    p.setPen(QColor(QStringLiteral("#44536A")));
    const QString line = m_text.isEmpty() ? m_label : m_label + QStringLiteral(": ") + m_text;
    const QFontMetrics fm(f);
    p.drawText(QRect(8 + r + 8, 0, width() - r - 16, height()), Qt::AlignVCenter | Qt::AlignLeft,
               fm.elidedText(line, Qt::ElideRight, width() - r - 16));
}
