// 端到端（界面链路）：验证「改过滤器 → 软键盘点确定 → 规则真的下发到内核」。
//
// 为什么单独一条：canworker 的过滤逻辑本身是对的（vcan-e2e.cpp 已覆盖），
// 但页面上把 applyFilter() 只接在 returnPressed 上，而板端唯一的输入设备是
// 软键盘、它的「确定」发的是 editingFinished —— 于是实机上过滤器一次都没生效，
// 表现成「填了 5AB 照样收到 123」。这个 bug 在纯 worker 测试里看不见，
// 必须从页面控件出发、走真实的信号路径才能抓到。
#include "canpage.h"
#include "canservice.h"

#include <QApplication>
#include <QComboBox>
#include <QEventLoop>
#include <QLineEdit>
#include <QTimer>

#include <cstdio>
#include <unistd.h>
#include <net/if.h>
#include <sys/socket.h>
#include <linux/can.h>
#include <linux/can/raw.h>

static void pump(int ms) {
    QEventLoop l;
    QTimer::singleShot(ms, &l, &QEventLoop::quit);
    l.exec();
}

static int g_txSock = -1;
static bool peerSend(quint32 id) {
    if (g_txSock < 0) {
        g_txSock = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
        sockaddr_can a{};
        a.can_family = AF_CAN;
        a.can_ifindex = if_nametoindex("vcan0");
        if (g_txSock < 0 || ::bind(g_txSock, (sockaddr *)&a, sizeof(a)) < 0)
            return false;
    }
    can_frame f{};
    f.can_id = id;
    f.can_dlc = 2;
    f.data[0] = 0x11;
    f.data[1] = 0x22;
    return ::write(g_txSock, &f, sizeof(f)) == (ssize_t)sizeof(f);
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    CanService *svc = CanService::instance();
    int received = 0;
    QObject::connect(svc, &CanService::frameReceived, &app, [&](const CanFrame &) { ++received; });

    CanPage page;
    page.initialize();

    QLineEdit *filterEdit = page.findChild<QLineEdit *>(QStringLiteral("filterEdit"));
    if (!filterEdit) {
        printf("★ 找不到过滤器输入框（objectName=filterEdit）\n");
        return 1;
    }

    printf("打开 vcan0（过滤器留空 = 全收）...\n");
    svc->open(QStringLiteral("vcan0"));
    pump(600);

    // ---- 1) 空过滤器：应当全收 ----
    int before = received;
    peerSend(0x123);
    pump(400);
    const bool allPass = (received - before) >= 1;
    printf("=> 空过滤器收到 123：%d 帧  %s\n\n", received - before,
           allPass ? "OK" : "★ 失败 ★");

    // ---- 2) 关键一步：改文本框内容 + 发 editingFinished（= 软键盘点「确定」） ----
    // 不碰 returnPressed：板上根本没有 Enter 键，走这条路才是真实操作路径。
    printf("填入过滤器 5AB，然后发 editingFinished（等价于点软键盘「确定」）...\n");
    filterEdit->setText(QStringLiteral("5AB"));
    emit filterEdit->editingFinished();
    pump(400);

    before = received;
    printf("对端发 123（不应命中）...\n");
    peerSend(0x123);
    pump(500);
    const int miss = received - before;

    before = received;
    printf("对端发 5AB（应命中）...\n");
    peerSend(0x5AB);
    pump(500);
    const int hit = received - before;

    printf("=> 5AB 命中 %d、123 未命中 %d  %s\n\n", hit, miss,
           (hit >= 1 && miss == 0) ? "OK 过滤器生效" : "★ 过滤器没生效（就是本次修的 bug）★");

    // ---- 3) 非法输入 888：必须有可见报错，且不能把已有规则改坏 ----
    printf("标准帧下填 888（超过 7FF）...\n");
    filterEdit->setText(QStringLiteral("888"));
    emit filterEdit->editingFinished();
    pump(300);
    const bool redBorder = filterEdit->styleSheet().contains(QStringLiteral("C62828"));
    printf("=> 输入框标红：%s\n\n", redBorder ? "OK" : "★ 没标红 ★");

    // 非法输入时不应下发新规则：5AB 那条仍应生效
    before = received;
    peerSend(0x123);
    pump(400);
    const int stillBlocked = received - before;
    printf("=> 非法输入后 123 仍被挡住：%d 帧  %s\n\n", stillBlocked,
           stillBlocked == 0 ? "OK 原规则未被破坏" : "★ 原规则被破坏了 ★");

    // ---- 4) 恢复全收 ----
    printf("清空过滤器...\n");
    filterEdit->setText(QString());
    emit filterEdit->editingFinished();
    pump(400);
    before = received;
    peerSend(QStringLiteral("123").toUInt(0, 16));
    pump(500);
    const bool restored = (received - before) >= 1;
    printf("=> 清空后重新收到 123：%s\n\n", restored ? "OK" : "★ 恢复失败 ★");

    int failures = 0;
    if (!allPass)   { printf("FAIL 空过滤器没有全收\n"); ++failures; }
    if (hit <= 0)   { printf("FAIL editingFinished 没让过滤器生效（命中的帧没收到）\n"); ++failures; }
    if (miss != 0)  { printf("FAIL 过滤器漏过了不该收的 123\n"); ++failures; }
    if (!redBorder) { printf("FAIL 非法过滤器 888 没有可见报错\n"); ++failures; }
    if (stillBlocked != 0) { printf("FAIL 非法输入破坏了已有规则\n"); ++failures; }
    if (!restored)  { printf("FAIL 清空后没有恢复全收\n"); ++failures; }

    printf("失败 %d 项\n", failures);
    return failures;
}
