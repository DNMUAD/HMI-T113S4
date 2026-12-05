// 端到端（界面链路）：验证「接口/链路就绪」与「套接字已打开」没有被混为一谈。
//
// 用户实测报的回归：
//   点「应用配置」→ 接口自动启动了，看起来一切正常 → 点「发送一帧」
//   → 提示「CAN 未打开，发送取消」。必须点「关闭」再点「打开接口」才能发。
//
// 根因是两个不同层面的概念被同一个状态码顶替：
//   · 接口 UP      = `ip link set up` 成功，内核开始收发总线电平；
//   · 套接字已打开 = socket(PF_CAN) + bind 成功，程序才真能收帧、发帧。
// 上一版把「接口已 UP」当成 DeviceReady 发出去，页面又从 DeviceReady
// 反推「已打开」，于是发送按钮亮着、按下去却被 CanService::sendFrame() 拦掉。
//
// 本测试不去跑 applyConfig（vcan 不支持 type can bitrate，跑不通），
// 而是直接盯那条被破坏的不变量：
//
//   页面认为「能发送」，必须且只能以 CanService::isOpen() 为准。
//
// 做法：在服务并未打开的情况下，手工往 StatusBus 里投一个 DeviceReady
// （模拟旧代码「配置成功」时发的那个状态），然后看发送按钮会不会被误点亮。
// 旧代码会亮 → 用户点它就撞上「CAN 未打开」；新代码不会亮。
// 最后再用真实的 open() 验证一遍「打开了就真能发上总线」。
#include "canpage.h"
#include "canservice.h"
#include "cardbutton.h"
#include "statusbus.h"

#include <QApplication>
#include <QEventLoop>
#include <QTimer>

#include <cstdio>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <cstring>
#include <net/if.h>
#include <sys/socket.h>
#include <linux/can.h>
#include <linux/can/raw.h>

static void pump(int ms)
{
    QEventLoop l;
    QTimer::singleShot(ms, &l, &QEventLoop::quit);
    l.exec();
}

static int g_peer = -1;
static int peerOpen()
{
    if (g_peer >= 0)
        return g_peer;
    g_peer = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (g_peer < 0)
        return -1;
    sockaddr_can a{};
    a.can_family = AF_CAN;
    a.can_ifindex = if_nametoindex("vcan0");
    if (::bind(g_peer, (sockaddr *)&a, sizeof(a)) < 0) {
        ::close(g_peer);
        g_peer = -1;
        return -1;
    }
    // 非阻塞：vcan 的 read() 无数据时会一直阻塞，直接 read 会把测试挂死
    const int flags = ::fcntl(g_peer, F_GETFL, 0);
    ::fcntl(g_peer, F_SETFL, flags | O_NONBLOCK);
    return g_peer;
}

static bool peerRead(quint32 *id, int timeoutMs)
{
    if (peerOpen() < 0)
        return false;
    for (int waited = 0; waited < timeoutMs; waited += 20) {
        can_frame f{};
        const ssize_t n = ::read(g_peer, &f, sizeof(f));
        if (n == (ssize_t)sizeof(f)) {
            if (id)
                *id = f.can_id & CAN_EFF_MASK;
            return true;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            printf("  peer read 出错: %s\n", strerror(errno));
            return false;
        }
        pump(20);
    }
    return false;
}

static CardButton *findButton(CanPage &page, const QString &text)
{
    const QList<CardButton *> btns = page.findChildren<CardButton *>();
    for (int i = 0; i < btns.size(); ++i) {
        if (btns.at(i)->text().contains(text))
            return btns.at(i);
    }
    return nullptr;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    CanService *svc = CanService::instance();

    CanPage page;
    page.initialize();

    CardButton *sendBtn = findButton(page, QStringLiteral("发送一帧"));
    CardButton *openBtn = findButton(page, QStringLiteral("打开接口"));
    if (!sendBtn || !openBtn) {
        printf("★ 找不到发送/打开按钮\n");
        return 1;
    }

    // 前提：此刻服务确实没打开
    printf("初始 isOpen() = %s\n", svc->isOpen() ? "true" : "false");
    const bool initiallyClosed = !svc->isOpen();

    // ---- 1) 核心回归：服务没打开，但收到一个 DeviceReady 状态 ----
    // 这正是旧代码在「配置完成」时发的那个状态。页面不该因此认为能发送。
    printf("\n往 StatusBus 投一个 DeviceReady（模拟旧代码「配置完成」时的状态）...\n");
    StatusBus::instance()->publish(DeviceStatus(QStringLiteral("can"), DeviceReady,
                                                QStringLiteral("vcan0 已配置 500000 bps")));
    pump(300);

    const bool sendEnabledAfterFakeReady = sendBtn->isEnabled();
    printf("=> 发送按钮启用：%s  %s\n",
           sendEnabledAfterFakeReady ? "是" : "否",
           sendEnabledAfterFakeReady ? "★ 会和「CAN 未打开」撞上 ★" : "OK 没被误点亮");

    // 真的点一下，确认不会弹出「未打开」—— 按钮禁用时 click() 不触发
    bool sawNotOpen = false;
    QObject::connect(svc, &CanService::sendFailed, &app, [&](const QString &reason) {
        printf("  sendFailed: %s\n", qPrintable(reason));
        if (reason.contains(QStringLiteral("未打开")))
            sawNotOpen = true;
    });
    sendBtn->click();
    pump(300);
    printf("=> 点下去是否报「未打开」：%s\n", sawNotOpen ? "是 ★" : "否 OK");

    // ---- 2) 真打开之后，必须真能发上总线 ----
    printf("\n真实打开 vcan0 ...\n");
    peerOpen();                 // 对端先就位
    svc->open(QStringLiteral("vcan0"));
    pump(1200);
    const bool reallyOpen = svc->isOpen();
    printf("=> isOpen() = %s\n", reallyOpen ? "true" : "false");
    printf("=> 发送按钮启用：%s\n", sendBtn->isEnabled() ? "是" : "否");

    printf("\n发送一帧 123 ...\n");
    svc->sendFrame(CanFrame(0x123, false, QByteArray::fromHex("1122"), false));
    pump(600);
    quint32 got = 0;
    const bool peerSaw = peerRead(&got, 1500);
    printf("=> 对端收到：%s%s\n", peerSaw ? "是" : "否",
           peerSaw ? qPrintable(QStringLiteral("（ID %1）").arg(got, 0, 16)) : "");

    int failures = 0;
    if (!initiallyClosed) {
        printf("FAIL 测试前提不成立：开始时服务已是打开状态\n");
        ++failures;
    }
    if (sendEnabledAfterFakeReady) {
        printf("FAIL DeviceReady 把发送按钮误点亮了（页面又用状态码反推「已打开」）\n");
        ++failures;
    }
    if (sawNotOpen) {
        printf("FAIL 发送报「CAN 未打开」\n");
        ++failures;
    }
    if (!reallyOpen) {
        printf("FAIL 真实 open() 之后 isOpen() 仍是 false\n");
        ++failures;
    }
    if (!sendBtn->isEnabled()) {
        printf("FAIL 真打开之后发送按钮却是禁用的\n");
        ++failures;
    }
    if (!peerSaw) {
        printf("FAIL 帧没有真的发到总线上\n");
        ++failures;
    }

    printf("\n失败 %d 项\n", failures);
    return failures;
}
