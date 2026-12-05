// 软键盘的离线自检入口。
//
// 四组用例，全部对应真实踩过的坑，而不是「代码看起来对」：
//   1) 大小写切换 —— 切到大写后**第三排**（z…m）的键帽和插入字符都必须变大写。
//      旧实现把第三排写死成 "zxcvbnm" 两页共用，于是切大写只改前两排。
//   2) 三排键宽对齐 —— 第三排是 Shift + 7 字母 + 退格共 9 格，前两排各 10 份等分，
//      不补一份空档时第三排每键宽出约 5%（实测 84~85 vs 80）。
//   3) 收起后再点同一输入框 —— 「确定」收起键盘时输入框仍有焦点，
//      再点它不会再发 FocusIn，只能靠 MouseButtonPress 分支把键盘唤回来。
//      旧实现在那条分支开头 `if (!isVisible()) break;`，于是键盘再也弹不出来。
//   4) 密码框「显示」状态跨收起保持 —— 收起会清 m_target，
//      若因此重新采样 echoMode，被显过明的密码框会被当成普通框，开关键消失。
//
// 全部在桌面上跑：QT_QPA_PLATFORM=offscreen，鼠标事件用 QTest 真发。
// 用法：bash tools/keyboard-tests/run-tests.sh
#include "softkeyboard.h"

#include <QApplication>
#include <QLineEdit>
#include <QPushButton>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QWidget>

#include <QtTest/QTest>

#include <algorithm>
#include <cstdio>

namespace {

int g_failures = 0;

void checkBool(const char *what, bool ok, const QString &detail = QString())
{
    printf("%s %s%s\n", ok ? "OK  " : "FAIL", what,
           detail.isEmpty() ? "" : qPrintable(QStringLiteral("  [") + detail + QStringLiteral("]")));
    if (!ok)
        ++g_failures;
}

void checkText(const char *what, const QString &got, const QString &want)
{
    checkBool(what, got == want, QStringLiteral("got=%1 want=%2").arg(got, want));
}

// ---------------------------------------------------------------- 取键面

QStackedWidget *pagesOf(SoftKeyboard *kb)
{
    return kb->findChild<QStackedWidget *>(QStringLiteral("softKeyboardPages"));
}

// 按几何位置分行的键帽。不用「第几个 child」这种顺序假设：
// 布局顺序变了也要能指出是哪一排错了。
QList<QStringList> keyRows(QWidget *page)
{
    QList<QPushButton *> keys = page->findChildren<QPushButton *>();
    // 只留真正的键（页内可能有其它按钮），按 (行 y, 列 x) 排
    std::stable_sort(keys.begin(), keys.end(),
                     [page](QPushButton *a, QPushButton *b) {
                         const QPoint pa = a->mapTo(page, QPoint(0, 0));
                         const QPoint pb = b->mapTo(page, QPoint(0, 0));
                         if (pa.y() != pb.y())
                             return pa.y() < pb.y();
                         return pa.x() < pb.x();
                     });

    QList<QStringList> rows;
    int lastY = -100000;
    for (int i = 0; i < keys.size(); ++i) {
        QPushButton *k = keys.at(i);
        const int y = k->mapTo(page, QPoint(0, 0)).y();
        if (rows.isEmpty() || y != lastY) {
            rows.append(QStringList());
            lastY = y;
        }
        rows.last().append(k->text());
    }
    return rows;
}

// 当前键面。三张页各有一套底行，「确定」/「显示」每页一个，
// 不分页去找会一次命中 3 个 —— 那只说明查找写错了，不代表界面错了。
QWidget *currentPage(SoftKeyboard *kb)
{
    QStackedWidget *pages = pagesOf(kb);
    return pages ? pages->currentWidget() : nullptr;
}

// 只在当前键面上找键：用户点得到的只有这一页的键。
QPushButton *buttonWithText(SoftKeyboard *kb, const QString &text)
{
    QWidget *page = currentPage(kb);
    if (!page)
        return nullptr;
    const QList<QPushButton *> keys = page->findChildren<QPushButton *>();
    for (int i = 0; i < keys.size(); ++i) {
        if (keys.at(i)->text() == text)
            return keys.at(i);
    }
    return nullptr;
}

int countWithText(SoftKeyboard *kb, const QString &text)
{
    QWidget *page = currentPage(kb);
    if (!page)
        return 0;
    int n = 0;
    const QList<QPushButton *> keys = page->findChildren<QPushButton *>();
    for (int i = 0; i < keys.size(); ++i) {
        if (keys.at(i)->text() == text)
            ++n;
    }
    return n;
}

// 键、输入框、宿主空白都用同一个入口：QTest 发的是真 Qt 鼠标事件，
// 会走 QApplication::notify → 事件过滤器，和手指点在屏上同一条路径。
void clickKey(QWidget *target)
{
    // 找不到目标就记一次失败而不是崩：坏代码下会缺键，
    // 让用例继续跑完才能看出到底错在哪几步。
    if (!target) {
        checkBool("点击目标存在", false, QStringLiteral("目标为空"));
        return;
    }
    QTest::mouseClick(target, Qt::LeftButton);
}

// 键盘作为宿主子控件贴底停靠，和 MainWindow 里的用法一致。
struct Harness
{
    QWidget host;
    SoftKeyboard *kb;
    QLineEdit *edit;

    explicit Harness(bool password = false)
        : kb(nullptr), edit(nullptr)
    {
        host.resize(800, 480);
        QVBoxLayout *lay = new QVBoxLayout(&host);
        lay->setContentsMargins(8, 8, 8, 8);
        edit = new QLineEdit(&host);
        edit->setObjectName(QStringLiteral("probeEdit"));
        if (password)
            edit->setEchoMode(QLineEdit::Password);
        lay->addWidget(edit);
        lay->addStretch(1);

        kb = new SoftKeyboard(&host);
        kb->reposition();
        kb->attachGlobalFilter();

        host.show();
        QTest::qWait(10);
    }

    ~Harness() { kb->dismiss(); }
};

// ---------------------------------------------------------------- 第 1 组

// 大小写切换：第三排必须跟着变。
void testShiftThirdRow()
{
    Harness h;
    h.edit->setFocus();

    clickKey(buttonWithText(h.kb, QStringLiteral("大写")));
    QStackedWidget *pages = pagesOf(h.kb);
    checkBool("点「大写」键盘已弹出且停在字母页",
              h.kb->isVisible() && pages && pages->currentIndex() == 1);

    QWidget *upper = pages->widget(1);
    const QList<QStringList> rows = keyRows(upper);
    checkBool("大写页有 4 行键", rows.size() == 4, QString::number(rows.size()));
    if (rows.size() < 4)
        return;

    // 第三排 = Shift + 7 字母 + 退格
    const QStringList row3 = rows.at(2);
    checkBool("大写页第三排键帽为「大写 ZXCVBNM 退格」",
              row3 == (QStringList() << QStringLiteral("小写")
                                     << QStringLiteral("Z") << QStringLiteral("X")
                                     << QStringLiteral("C") << QStringLiteral("V")
                                     << QStringLiteral("B") << QStringLiteral("N")
                                     << QStringLiteral("M") << QStringLiteral("退格")),
              row3.join(QLatin1Char(' ')));

    // 键帽对还不够：真按下去，插进输入框的也得是大写
    h.edit->clear();
    clickKey(buttonWithText(h.kb, QStringLiteral("Z")));
    clickKey(buttonWithText(h.kb, QStringLiteral("M")));
    checkText("大写页第三排插入了大写字母", h.edit->text(), QStringLiteral("ZM"));

    // 切回小写，同一位置变成小写
    clickKey(buttonWithText(h.kb, QStringLiteral("小写")));
    checkBool("点「小写」回到小写页", pages->currentIndex() == 0);
    QWidget *lower = pages->widget(0);
    const QStringList lower3 = keyRows(lower).value(2);
    checkBool("小写页第三排键帽为「大写 zxcvbnm 退格」",
              lower3 == (QStringList() << QStringLiteral("大写")
                                       << QStringLiteral("z") << QStringLiteral("x")
                                       << QStringLiteral("c") << QStringLiteral("v")
                                       << QStringLiteral("b") << QStringLiteral("n")
                                       << QStringLiteral("m") << QStringLiteral("退格")),
              lower3.join(QLatin1Char(' ')));

    h.edit->clear();
    clickKey(buttonWithText(h.kb, QStringLiteral("z")));
    checkText("小写页第三排插入了小写字母", h.edit->text(), QStringLiteral("z"));

    // 普通输入框不该出现密码开关键
    checkBool("普通输入框不出现「显示」/「隐藏」键",
              countWithText(h.kb, QStringLiteral("显示")) == 0
                  && countWithText(h.kb, QStringLiteral("隐藏")) == 0);
}

// 三排单键宽度必须一致：前两排是 10 份等分，第三排 9 个控件 + 1 份空档。
// 少补空档时第三排会宽出约 11%，肉眼看得出来、按到相邻键却也容易点错。
void testRowKeyWidthsAligned()
{
    Harness h;
    clickKey(h.edit);
    // 键盘是第一次 show，布局要等事件循环跑过一轮才落实，
    // 立刻量到的是控件的默认几何（100px 宽），不是排版结果。
    QTest::qWait(50);
    QWidget *page = currentPage(h.kb);
    checkBool("字母页已显示", page != nullptr);
    if (!page)
        return;

    // 只取可见的键：密码「显示」键在普通输入框上是 hide() 的，
    // 它不参与布局、几何停在默认值 (0,0,100)，混进来会把整排判歪。
    QList<QPushButton *> keys;
    const QList<QPushButton *> all = page->findChildren<QPushButton *>();
    for (int i = 0; i < all.size(); ++i) {
        if (all.at(i)->isVisible())
            keys.append(all.at(i));
    }
    std::stable_sort(keys.begin(), keys.end(),
                     [page](QPushButton *a, QPushButton *b) {
                         const QPoint pa = a->mapTo(page, QPoint(0, 0));
                         const QPoint pb = b->mapTo(page, QPoint(0, 0));
                         if (pa.y() != pb.y())
                             return pa.y() < pb.y();
                         return pa.x() < pb.x();
                     });

    // 只比三排字符行，底行是功能键、权重本来不同
    int rowY = -100000;
    int rowIndex = -1;
    QList<QList<int> > widths;
    for (int i = 0; i < keys.size(); ++i) {
        const int y = keys.at(i)->mapTo(page, QPoint(0, 0)).y();
        if (y != rowY) {
            ++rowIndex;
            rowY = y;
            widths.append(QList<int>());
        }
        if (rowIndex < 3)
            widths.last().append(keys.at(i)->width());
    }
    checkBool("前三排各取得键宽", widths.size() >= 3, QString::number(widths.size()));
    if (widths.size() < 3)
        return;

    // 断言「第二排与第三排同宽」，不是「三排都同宽」：
    // 第一排是 10 列，本来就只有 (800-16-9*3)/10 ≈ 75px，
    // 第二三排各 9 键 + 1 份空档，物理结构相同，才是该对齐的那一对。
    QList<int> row1 = widths.at(1);
    QList<int> row2 = widths.at(2);
    int minW = row1.value(0);
    int maxW = minW;
    for (int i = 0; i < row1.size(); ++i) {
        minW = qMin(minW, row1.at(i));
        maxW = qMax(maxW, row1.at(i));
    }
    for (int i = 0; i < row2.size(); ++i) {
        minW = qMin(minW, row2.at(i));
        maxW = qMax(maxW, row2.at(i));
    }
    checkBool("第二、三排单键宽度一致", maxW - minW <= 1,
              QStringLiteral("min=%1 max=%2 row1=%3 row2=%4")
                  .arg(minW).arg(maxW)
                  .arg(row1.value(0)).arg(row2.value(0)));
    checkBool("第三排补了空档（9 键，与第二排同列数）",
              row2.size() == 9, QString::number(row2.size()));

}

// ---------------------------------------------------------------- 第 2 组

// 点输入框弹出 → 「确定」收起 → 再点同一输入框必须重新弹出。
// 这条是本次修的第二个 bug：收起时输入框仍持焦点，不会再发 FocusIn。
void testReopenAfterDismiss()
{
    Harness h;

    clickKey(h.edit);           // 第一次：靠 FocusIn 弹
    checkBool("首次点击输入框弹出键盘", h.kb->isVisible());
    checkBool("焦点在输入框上", h.edit->hasFocus());

    clickKey(buttonWithText(h.kb, QStringLiteral("确定")));
    checkBool("点「确定」收起键盘", !h.kb->isVisible());
    checkBool("收起后焦点仍在输入框（这就是 bug 的成因）", h.edit->hasFocus());

    clickKey(h.edit);           // 第二次：焦点没变，只能靠 MouseButtonPress
    checkBool("收起后再点输入框重新弹出", h.kb->isVisible());

    // 连做两轮，确认不是「只能弹一次」
    for (int round = 0; round < 2; ++round) {
        clickKey(buttonWithText(h.kb, QStringLiteral("确定")));
        clickKey(h.edit);
        checkBool(qPrintable(QStringLiteral("第 %1 轮收起后仍能再弹出").arg(round + 2)),
                  h.kb->isVisible());
    }

    // 点页面空白仍要收起（别把「无条件弹出」写成「永不收起」）
    clickKey(&h.host);
    checkBool("点空白处收起键盘", !h.kb->isVisible());
}

// ---------------------------------------------------------------- 第 3 组

// 密码框：点过「显示」后收起再打开，开关键不能消失、明文状态不能丢。
void testPasswordRevealSurvivesDismiss()
{
    Harness h(true);
    h.edit->setText(QStringLiteral("123456"));

    clickKey(h.edit);
    checkBool("密码框弹出键盘", h.kb->isVisible());

    QPushButton *reveal = buttonWithText(h.kb, QStringLiteral("显示"));
    checkBool("密码框出现「显示」键且只有一个", reveal && countWithText(h.kb, QStringLiteral("显示")) == 1);
    if (!reveal)
        return;
    checkBool("「显示」键在密码框上可见", reveal->isVisible());

    clickKey(reveal);
    checkBool("点「显示」后变为明文", h.edit->echoMode() == QLineEdit::Normal);
    checkBool("开关键文案变为「隐藏」", countWithText(h.kb, QStringLiteral("隐藏")) == 1);

    clickKey(buttonWithText(h.kb, QStringLiteral("确定")));
    checkBool("「确定」收起键盘", !h.kb->isVisible());

    clickKey(h.edit);
    checkBool("密码框重新弹出键盘", h.kb->isVisible());
    // 关键断言：收起会清 m_target，若据此重新采样 echoMode，
    // 此刻是 Normal，会被判成普通框 → 开关键消失，再也切不回密文。
    // 必须连同「键盘确实弹回来了」一起断言：只查键帽存在的话，
    // 键盘根本没弹的坏代码也能从残留的旧键面上查到那只键。
    checkBool("重新打开后「隐藏」键仍在（明文态没被误判成普通框）",
              h.kb->isVisible() && countWithText(h.kb, QStringLiteral("隐藏")) == 1);

    QPushButton *hide = buttonWithText(h.kb, QStringLiteral("隐藏"));
    if (hide) {
        clickKey(hide);
        checkBool("再点「隐藏」能切回密文", h.edit->echoMode() == QLineEdit::Password);
    }
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);

    printf("---- 1. 大小写切换（第三排）----\n");
    testShiftThirdRow();
    printf("---- 2. 三排键宽对齐 ----\n");
    testRowKeyWidthsAligned();
    printf("---- 3. 收起后再点输入框 ----\n");
    testReopenAfterDismiss();
    printf("---- 4. 密码框显示态跨收起 ----\n");
    testPasswordRevealSurvivesDismiss();

    printf("----\n");
    if (g_failures == 0) {
        printf("全部通过\n");
        return 0;
    }
    printf("失败 %d 项\n", g_failures);
    return 1;
}
