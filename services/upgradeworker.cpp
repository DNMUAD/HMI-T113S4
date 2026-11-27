#include "upgradeworker.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cstdio>

UpgradeWorker::UpgradeWorker(QObject *parent)
    : QObject(parent)
{
}

bool UpgradeWorker::makeParentDir(const QString &dst)
{
    const QString parent = QFileInfo(dst).absolutePath();
    if (parent.isEmpty())
        return true;
    return QDir().mkpath(parent);
}

void UpgradeWorker::hashFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        emit hashFinished(QString());
        return;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f)) {
        emit hashFinished(QString());
        return;
    }
    emit hashFinished(QString::fromLatin1(hash.result().toHex()));
}

void UpgradeWorker::installFile(const QString &src, const QString &dst,
                                bool executable, bool backupOld)
{
    if (!makeParentDir(dst)) {
        emit installFinished(false,
                             QObject::tr("%1 无法创建目标目录").arg(dst));
        return;
    }

    // ① 复制到同目录的 .new —— 必须同目录，换目录 rename 会跨设备（EXDEV）
    const QString stage = dst + QStringLiteral(".new");
    QFile::remove(stage);
    if (!QFile::copy(src, stage)) {
        emit installFinished(false, QObject::tr("%1 复制失败").arg(src));
        return;
    }

    // ② 可执行位在主程序上是必须的；丢了就是「升级成功但开机起不来」
    if (executable
        && !QFile::setPermissions(stage, QFile::ReadOwner | QFile::WriteOwner
                                         | QFile::ExeOwner | QFile::ReadGroup
                                         | QFile::ExeGroup | QFile::ReadOther
                                         | QFile::ExeOther)) {
        QFile::remove(stage);
        emit installFinished(false, QObject::tr("%1 设置可执行权限失败").arg(stage));
        return;
    }

    // ③ 覆盖前备份，供失败回滚
    if (backupOld && QFileInfo::exists(dst)) {
        const QString bak = dst + QStringLiteral(".bak");
        QFile::remove(bak);
        if (!QFile::rename(dst, bak)) {
            QFile::remove(stage);
            emit installFinished(false, QObject::tr("%1 备份失败").arg(dst));
            return;
        }
    }

    // ④ rename 原子替换：Linux 允许替换正在运行的可执行文件，
    //    直接 cp 覆盖会 ETXTBSY（"Text file busy"）。
    const bool moved = (std::rename(QFile::encodeName(stage).constData(),
                                    QFile::encodeName(dst).constData()) == 0);
    if (!moved) {
        QFile::remove(stage);
        emit installFinished(false, QObject::tr("%1 替换失败").arg(dst));
        return;
    }

    emit installFinished(true, QString());
}

void UpgradeWorker::restoreFile(const QString &dst, const QString &bak)
{
    if (!QFileInfo::exists(bak)) {
        emit restoreFinished(false);
        return;
    }
    QFile::remove(dst);
    emit restoreFinished(QFile::rename(bak, dst));
}
