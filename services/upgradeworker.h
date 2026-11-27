#ifndef HMI_SERVICES_UPGRADEWORKER_H
#define HMI_SERVICES_UPGRADEWORKER_H

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

// U 盘升级的工作线程宿主：所有「读 U 盘 / 算 SHA-256 / 复制落盘」都在
// UpgradeService 建的那条 QThread 上跑，GUI 线程只收发信号。
//
// 为什么需要它（实测数据）：
//   · SHA-256 单个 1.38MB 主程序在 x86 上 ~1ms，A7 估算 7–13ms —— 现在不成问题；
//   · 但同一个接口喂 60MB 文件时 SHA-256 要 293ms（x86），板上按 8–15 倍算
//     就是 2.3–4.4 秒的同步阻塞。主程序以后长到十几 MB 就会真的卡界面。
//   · 规范要求 file work 不得在 UI 线程做，所以这里按文件粒度整体挪出去，
//     不再依赖「包小所以看不出来」。
//
// 参考 services/btworker.* 的做法：worker 无 parent、moveToThread、
// 线程 finished 时 deleteLater。区别是这里没有硬件 SDK 的线程亲和约束，
// 每次动作都是「一件事做完回一个结果」，不需要长期持有设备句柄。
//
// 事件方向：
//   GUI --(queued)--> worker 槽 --(queued)--> GUI 结果信号
// 每个槽都只做一件事：要么回一个 result，要么回一个 error，绝不两个都发。
class UpgradeWorker : public QObject
{
    Q_OBJECT
public:
    explicit UpgradeWorker(QObject *parent = nullptr);

public slots:
    // 算单个文件的 SHA-256。只返回十六进制串；空串 = 读失败。
    void hashFile(const QString &path);

    // 先复制到 <dst>.new，再按需设可执行权限，再备份 dst -> <dst>.bak，最后 rename。
    // 任一步失败即返回 error，并由调用方决定回滚。
    void installFile(const QString &src, const QString &dst, bool executable, bool backupOld);

    // 用 .bak 恢复：dst 先删、bak rename 回 dst。返回是否成功。
    void restoreFile(const QString &dst, const QString &bak);

signals:
    void hashFinished(const QString &hexDigest);          // 空串 = 失败
    void installFinished(bool ok, const QString &error);  // ok=false 时 error 有内容
    void restoreFinished(bool ok);

private:
    // 递归 mkpath + 设权限的小工具都放这里，槽只负责串流程
    static bool makeParentDir(const QString &dst);
};

#endif // HMI_SERVICES_UPGRADEWORKER_H
