#include "basepage.h"
#include "cardbutton.h"
#include "uimetrics.h"

#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QVBoxLayout>

BasePage::BasePage(const QString &title, QWidget *parent)
    : QWidget(parent)
    , m_status(nullptr)
    , m_body(nullptr)
    , m_title(title)
    , m_hint(nullptr)
    , m_scroll(nullptr)
    , m_initialized(false)
    , m_statusAutoHide(false)
{
    setObjectName(QStringLiteral("basePage"));

    QVBoxLayout *root = new QVBoxLayout(this);
    root->setContentsMargins(UiMetrics::PageMarginH, UiMetrics::PageMarginTop,
                             UiMetrics::PageMarginH, UiMetrics::PageMarginBot);
    root->setSpacing(UiMetrics::PageSpacing);

    // 标题行：左侧 4px 强调竖条 + 标题文字。
    // 竖条单独做成一个部件（而不是给标题加 border-left），是为了让标题文字
    // 与下方提示条、按钮保持同一条左边缘——border-left 会把文字整体右推。
    QWidget *titleRow = new QWidget(this);
    QHBoxLayout *titleLayout = new QHBoxLayout(titleRow);
    titleLayout->setContentsMargins(0, 0, 0, 0);
    titleLayout->setSpacing(8);

    QFrame *bar = new QFrame(titleRow);
    bar->setObjectName(QStringLiteral("pageTitleBar"));
    bar->setFixedWidth(4);
    bar->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    titleLayout->addWidget(bar);

    QLabel *titleLabel = new QLabel(m_title, titleRow);
    titleLabel->setObjectName(QStringLiteral("pageTitle"));
    QFont f = titleLabel->font();
    f.setPixelSize(UiMetrics::TitlePixelSize);
    f.setBold(true);
    titleLabel->setFont(f);           // 只改字号/粗细，字体族交 fontconfig
    titleLayout->addWidget(titleLabel);
    titleLayout->addStretch(1);
    root->addWidget(titleRow);

    m_hint = new QLabel(this);
    m_hint->setObjectName(QStringLiteral("pageHint"));
    m_hint->setWordWrap(true);
    m_hint->hide();
    root->addWidget(m_hint);

    m_status = new QLabel(tr("就绪"), this);
    m_status->setObjectName(QStringLiteral("pageStatus"));
    m_status->setWordWrap(true);
    m_status->setMinimumHeight(UiMetrics::StatusHeight);
    root->addWidget(m_status);

    QWidget *body = new QWidget(this);
    m_body = new QVBoxLayout(body);
    m_body->setContentsMargins(0, 0, 0, 0);
    m_body->setSpacing(UiMetrics::PageSpacing);

    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidget(body);
    root->addWidget(m_scroll, 1);
}

QString BasePage::title() const
{
    return m_title;
}

void BasePage::initialize()
{
    if (m_initialized)
        return;
    m_initialized = true;
    buildContent();      // 子类钩子（虚函数，此时对象已完整构造，能正确派发）

    // 内容末尾补一个弹性占位：否则 QVBoxLayout 会把剩余高度均摊给各控件，
    // 让一个普通 QLabel 撑成一大块空白（I2C 页的「尚未扫描」就是这样）。
    // 加在 buildContent 之后，保证它永远是最后一项。
    m_body->addStretch(1);
}

bool BasePage::isInitialized() const
{
    return m_initialized;
}

void BasePage::buildContent()
{
}

void BasePage::onEnter()
{
}

void BasePage::onLeave()
{
}

void BasePage::setHint(const QString &text)
{
    m_hint->setText(text);
    m_hint->setVisible(!text.isEmpty());
}

void BasePage::setStatus(const QString &text)
{
    m_status->setText(text);
    m_statusHasMessage = !text.trimmed().isEmpty();
    syncStatusVisibility();

    // 状态行按「说得通的最坏情况」上色，而不是一律绿色：
    //   · 明确的失败（失败 / 错误 / 拒绝 / 不存在）→ 错误红
    //   · 未就绪 / 未发现（未连接 / 未检测到 / 未上电 / 尚未 / 超时）→ 警告橙
    //   · 明确的成功结论（完成 / 通过 / 运行中）→ 成功绿
    //   · 其余（就绪 / 一般提示）→ 中性深灰
    // 之前所有页面都固定绿色，于是「未连接」「未检测到 U 盘」也绿着显示，
    // 现场读起来像一切正常。
    // 「未连接 / 未检测到」归橙色而不是红色：这两个在桌面调试和未插外设时
    // 是正常状态，用红色会让首屏长期挂着一条红字。
    QString color = QStringLiteral("#3C4457");
    if (text.contains(tr("失败")) || text.contains(tr("错误"))
            || text.contains(tr("不存在")) || text.contains(tr("拒绝"))) {
        color = QStringLiteral("#C62828");
    } else if (text.contains(tr("未连接")) || text.contains(tr("未检测到"))
               || text.contains(tr("未上电")) || text.contains(tr("尚未"))
               || text.contains(tr("暂无")) || text.contains(tr("超时"))
               || text.contains(tr("未获取")) || text.contains(tr("未启动"))
               || text.contains(tr("未发现")) || text.contains(tr("无输出"))) {
        color = QStringLiteral("#B06000");
    } else if (text.contains(tr("完成")) || text.contains(tr("通过"))
               || text.contains(tr("已检测到")) || text.contains(tr("运行中"))) {
        color = QStringLiteral("#1E8E3E");
    }

    m_status->setStyleSheet(QStringLiteral("color: %1;").arg(color));
}

void BasePage::setStatusAutoHide(bool enabled)
{
    m_statusAutoHide = enabled;
    // 打开时若还没有任何消息（构造期那句默认「就绪」不算消息），
    // 就先把状态行收起来；之后 setStatus() 一有内容它自己会浮回来。
    syncStatusVisibility();
}

void BasePage::syncStatusVisibility()
{
    if (!m_status)
        return;
    if (!m_statusAutoHide) {
        m_status->setMinimumHeight(UiMetrics::StatusHeight);
        m_status->show();
        return;
    }
    const bool show = m_statusHasMessage;
    // 收起时连最小高度一起清零：只 hide() 的话布局仍按 24px 占位，
    // 白省不出高度来。
    m_status->setMinimumHeight(show ? UiMetrics::StatusHeight : 0);
    m_status->setVisible(show);
}

void BasePage::addWidget(QWidget *widget)
{
    if (widget)
        m_body->addWidget(widget);
}

QGridLayout *BasePage::addGrid()
{
    QWidget *holder = new QWidget(this);
    QGridLayout *grid = new QGridLayout(holder);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(UiMetrics::PageSpacing);
    grid->setColumnStretch(0, 1);       // 两列等宽，卡片边界沿同一条线对齐
    grid->setColumnStretch(1, 1);
    m_body->addWidget(holder);
    return grid;
}

void BasePage::ensureVisible(QWidget *widget)
{
    if (widget && m_scroll)
        m_scroll->ensureWidgetVisible(widget, 0, 0);
}

CardButton *BasePage::newButton(const QString &text, const std::function<void()> &fn,
                                const QString &description, bool accent)
{
    CardButton *btn = new CardButton(text, description, this);
    btn->setAccent(accent);
    if (fn)
        connect(btn, &QPushButton::clicked, this, fn);
    return btn;
}

CardButton *BasePage::addButton(const QString &text, const std::function<void()> &fn,
                                const QString &description, bool accent)
{
    CardButton *btn = newButton(text, fn, description, accent);
    m_body->addWidget(btn);
    return btn;
}
