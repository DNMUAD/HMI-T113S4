#include "sysinfobar.h"
#include "uimetrics.h"

#include <QFontMetrics>
#include <QPainter>
#include <QStyle>
#include <QStyleOption>

namespace {

// 阈值分色：和 style.qss 的令牌一致。
// 占用类指标到 80% 变警告橙、90% 变错误红 —— 温度用另外一组阈值，
// 因为 SoC 70°C 已经算热，90°C 才是真要降频。
const QColor kValueColor(QStringLiteral("#2C3A4B"));
const QColor kWarnColor(QStringLiteral("#B06000"));
const QColor kErrorColor(QStringLiteral("#C62828"));
const QColor kCaptionColor(QStringLiteral("#6B7A8D"));
const QColor kSeparatorColor(QStringLiteral("#C3CEDA"));
const QColor kIdleColor(QStringLiteral("#96A2B2"));

QColor usageColor(double percent)
{
    if (percent >= 90.0)
        return kErrorColor;
    if (percent >= 80.0)
        return kWarnColor;
    return kValueColor;
}

QColor temperatureColor(double celsius)
{
    if (celsius >= 85.0)
        return kErrorColor;
    if (celsius >= 70.0)
        return kWarnColor;
    return kValueColor;
}

// 百分比统一取整显示：一屏 6 段，小数点会让宽度抖动，读数也没这个精度需求。
QString percentText(double percent)
{
    return QStringLiteral("%1%").arg(qBound(0, qRound(percent), 100));
}

} // namespace

SysInfoBar::SysInfoBar(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("sysInfoBar"));
    // 自己画 QSS 背景（PE_Widget）时，QWidget 子类默认不带样式底，
    // 打开这个属性后 #sysInfoBar 的 background/border 才会生效。
    setAttribute(Qt::WA_StyledBackground, true);
    QFont f = font();
    f.setPixelSize(UiMetrics::TextPixelSize);
    setFont(f);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void SysInfoBar::setVersion(const QString &version)
{
    if (m_version == version)
        return;
    m_version = version;
    update();
}

void SysInfoBar::setSnapshot(const SysInfoSnapshot &snapshot)
{
    m_snapshot = snapshot;
    update();
}

QList<SysInfoBar::Segment> SysInfoBar::buildSegments() const
{
    QList<Segment> segs;

    // 版本
    segs.append({ tr("版本"), m_version.isEmpty() ? tr("未知") : m_version, kValueColor });

    // 温度
    if (m_snapshot.temperatureValid) {
        segs.append({ tr("温度"),
                      QString::number(m_snapshot.temperatureC, 'f', 1) + QStringLiteral("°C"),
                      temperatureColor(m_snapshot.temperatureC) });
    } else {
        segs.append({ tr("温度"), tr("不可用"), kIdleColor });
    }

    // 内存：百分比 + 实际用量，光有百分比看不出 228MB 的板子还剩多少
    if (m_snapshot.memoryValid) {
        segs.append({ tr("内存"), percentText(m_snapshot.memoryPercent),
                      usageColor(m_snapshot.memoryPercent) });
    } else {
        segs.append({ tr("内存"), tr("不可用"), kIdleColor });
    }

    // CPU
    if (m_snapshot.cpuValid) {
        segs.append({ tr("CPU"), percentText(m_snapshot.cpuPercent),
                      usageColor(m_snapshot.cpuPercent) });
    } else {
        segs.append({ tr("CPU"), tr("不可用"), kIdleColor });
    }

    // 磁盘
    if (m_snapshot.diskValid) {
        segs.append({ tr("磁盘"), percentText(m_snapshot.diskPercent),
                      usageColor(m_snapshot.diskPercent) });
    } else {
        segs.append({ tr("磁盘"), tr("不可用"), kIdleColor });
    }

    // 运行时长
    if (m_snapshot.uptimeValid) {
        const qint64 sec = m_snapshot.uptimeSec;
        const qint64 days = sec / 86400;
        const qint64 hours = (sec % 86400) / 3600;
        const qint64 mins = (sec % 3600) / 60;
        QString up;
        if (days > 0)
            up = tr("%1天%2时").arg(days).arg(hours);
        else if (hours > 0)
            up = tr("%1时%2分").arg(hours).arg(mins);
        else
            up = tr("%1分").arg(mins);
        segs.append({ tr("运行"), up, kValueColor });
    } else {
        segs.append({ tr("运行"), tr("未知"), kIdleColor });
    }

    return segs;
}

namespace {

// 绘制参数：字号与间距随可用宽度收缩，目的是让「版本·温度·内存·CPU·磁盘·运行」
// 始终落在同一行里。导航展开时内容区只剩约 600px，17px 放不下六段，缩到 15px
// 正好；连 12px 都放不下才退化成末尾省略号。
struct LayoutParams
{
    int pixelSize;
    int gapCaption;
    int gapSeparator;
};

const int kLeftPad = 12;
const int kRightPad = 12;
// 段间分隔点用中点（U+00B7）。写成 QChar 而不是字面量，避免源文件编码差异。
const ushort kSeparatorCode = 0x00B7;

// 整条信息所需宽度（含左右留白）。判定与绘制必须共用这一份计算，
// 否则会出现「判定放得下、实际却画出界」的错位。
int totalWidth(const QList<SysInfoBar::Segment> &segs, const QFont &baseFont,
               const LayoutParams &lp)
{
    QFont f = baseFont;
    f.setPixelSize(lp.pixelSize);
    const QFontMetrics fmBase(f);
    QFont fb = f;
    fb.setBold(true);
    const QFontMetrics fmBold(fb);
    const int sepW = fmBase.horizontalAdvance(QChar(kSeparatorCode));

    int w = kLeftPad + kRightPad;
    for (int i = 0; i < segs.size(); ++i) {
        w += fmBase.horizontalAdvance(segs.at(i).caption + QLatin1Char(' '))
             + lp.gapCaption + fmBold.horizontalAdvance(segs.at(i).value);
        if (i > 0)
            w += sepW + lp.gapSeparator * 2;
    }
    return w;
}

} // namespace

QSize SysInfoBar::sizeHint() const
{
    // 高度只跟字号有关；宽度给个下限，实际宽度由布局拉伸决定。
    // 上下各留 9px，让控件高度不随文字基线抖动。
    QFont f = font();
    f.setPixelSize(UiMetrics::TextPixelSize);
    const QFontMetrics fm(f);
    return QSize(320, fm.height() + 18);
}

void SysInfoBar::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);

    // 先让样式表把底色与描边画出来（#sysInfoBar），文字自己画在上面。
    QStyleOption opt;
    opt.initFrom(this);
    style()->drawPrimitive(QStyle::PE_Widget, &opt, &p, this);

    const QList<Segment> segs = buildSegments();

    // 从设计字号逐档收缩，取第一个放得下的组合。
    // 下限 12px 与日志正文同号，再小在 7 寸屏上就认不清了。
    static const int kSizes[] = { 17, 16, 15, 14, 13, 12 };
    LayoutParams lp = { UiMetrics::TextPixelSize, 5, 12 };
    bool fits = false;
    for (int i = 0; i < int(sizeof(kSizes) / sizeof(kSizes[0])); ++i) {
        lp.pixelSize = kSizes[i];
        // 间距跟字号等比收缩：小字配大间距会显得松散，也更吃宽度。
        lp.gapCaption = qMax(3, kSizes[i] / 3);
        lp.gapSeparator = qMax(5, kSizes[i] * 3 / 5);
        if (totalWidth(segs, font(), lp) <= width()) {
            fits = true;
            break;
        }
    }
    if (!fits) {
        // 窗口被拖到极窄：保持最小字号，靠下面的省略号兜底。
        lp.pixelSize = 12;
        lp.gapCaption = 4;
        lp.gapSeparator = 7;
    }

    QFont base = font();
    base.setPixelSize(lp.pixelSize);
    QFont boldFont = base;
    boldFont.setBold(true);
    const QFontMetrics fmBase(base);
    const QFontMetrics fmBold(boldFont);
    const QChar separator(kSeparatorCode);

    const int bottom = height();
    const int limit = width() - kRightPad;
    int x = kLeftPad;

    for (int i = 0; i < segs.size(); ++i) {
        const Segment &seg = segs.at(i);
        const QString caption = seg.caption + QLatin1Char(' ');
        const int capW = fmBase.horizontalAdvance(caption);
        const int valW = fmBold.horizontalAdvance(seg.value);
        const int sepW = (i == 0) ? 0 : fmBase.horizontalAdvance(separator)
                                          + lp.gapSeparator * 2;

        if (x + sepW + capW + lp.gapCaption + valW > limit) {
            // 兜底：画省略号收尾。宁可明说「还有内容没显示」，也不要把某一段
            // 裁掉半个字——那种读数会看错。
            p.setFont(base);
            p.setPen(kSeparatorColor);
            p.drawText(QRect(x, 0, qMax(0, limit - x), bottom),
                       Qt::AlignVCenter | Qt::AlignLeft, QString(QChar(0x2026)));
            return;
        }

        if (i > 0) {
            p.setFont(base);
            p.setPen(kSeparatorColor);
            p.drawText(QRect(x + lp.gapSeparator, 0, sepW, bottom),
                       Qt::AlignVCenter | Qt::AlignLeft, QString(separator));
            x += sepW;
        }

        p.setFont(base);
        p.setPen(kCaptionColor);
        p.drawText(QRect(x, 0, capW, bottom), Qt::AlignVCenter | Qt::AlignLeft, caption);
        x += capW + lp.gapCaption;

        p.setFont(boldFont);
        p.setPen(seg.valueColor);
        p.drawText(QRect(x, 0, valW, bottom), Qt::AlignVCenter | Qt::AlignLeft, seg.value);
        x += valW;
    }
}
