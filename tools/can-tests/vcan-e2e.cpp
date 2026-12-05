// 端到端：CanService 收「对端」发来的帧（独立 socket 发，模拟总线上的另一个节点）
#include "canservice.h"
#include <QApplication>
#include <QEventLoop>
#include <QTimer>
#include <QThread>
#include <cstdio>
#include <unistd.h>
#include <net/if.h>
#include <sys/socket.h>
#include <linux/can.h>
#include <linux/can/raw.h>

static void pump(int ms){ QEventLoop l; QTimer::singleShot(ms,&l,&QEventLoop::quit); l.exec(); }

static int g_txSock = -1;
static bool peerSend(quint32 id){
    if (g_txSock < 0) {
        g_txSock = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
        sockaddr_can a{}; a.can_family=AF_CAN; a.can_ifindex=if_nametoindex("vcan0");
        if (::bind(g_txSock,(sockaddr*)&a,sizeof(a))<0) return false;
    }
    can_frame f{}; f.can_id=id; f.can_dlc=2; f.data[0]=0x11; f.data[1]=0x22;
    return ::write(g_txSock,&f,sizeof(f)) == (ssize_t)sizeof(f);
}

int main(int argc,char**argv){
    QApplication app(argc,argv);
    CanService *svc = CanService::instance();
    int received = 0;
    QObject::connect(svc,&CanService::frameReceived,&app,[&](const CanFrame &f){
        ++received;
        printf("  收到: %s [%d] %s\n", qPrintable(f.idText()), f.dlc(), qPrintable(f.dataText()));
    });
    QObject::connect(svc,&CanService::opened,&app,[](const QString &i,bool ok,const QString &e){
        printf("  opened(%s) ok=%d %s\n", qPrintable(i), int(ok), qPrintable(e));
    });

    printf("打开 vcan0（无过滤器，应全收）...\n");
    svc->open(QStringLiteral("vcan0"));
    pump(600);

    printf("对端发 123 ...\n");
    peerSend(0x123); pump(500);
    const int r1 = received;
    printf("=> 收到 %d 帧  %s\n\n", r1, r1>0 ? "OK" : "★ 失败：就是你说的现象 ★");

    int before = received;
    printf("设置过滤器 1xx ...\n");
    CanFilterRule rule; QString err;
    CanFilterRule::parse(QStringLiteral("1xx"),false,&rule,&err);
    QList<CanFilterRule> rules; rules<<rule;
    svc->setFilters(rules); pump(400);

    printf("对端发 1AB（应命中）...\n"); peerSend(0x1AB); pump(500);
    const int hit = received - before;
    printf("对端发 5AB（不应命中）...\n"); peerSend(0x5AB); pump(500);
    const int miss = received - before - hit;
    printf("=> 命中 %d、未命中 %d  %s\n\n", hit, miss,
           (hit>=1 && miss==0) ? "OK 过滤器生效" : "★ 过滤器不对 ★");

    printf("恢复全收...\n");
    svc->setFilters(QList<CanFilterRule>()); pump(400);
    const int b2 = received;
    peerSend(0x5AB); pump(500);
    printf("=> 恢复后收到 %d 帧  %s\n", received-b2,
           (received-b2)>=1 ? "OK 已恢复全收" : "★ 恢复失败 ★");

    int failures = 0;
    if (r1 <= 0) { printf("FAIL 基础收发\n"); ++failures; }
    if (hit <= 0) { printf("FAIL 过滤器未命中\n"); ++failures; }
    if (miss != 0) { printf("FAIL 过滤器漏过了不该收的\n"); ++failures; }
    if (received-b2 <= 0) { printf("FAIL 恢复全收\n"); ++failures; }
    printf("\n失败 %d 项\n", failures);
    return failures;
}
