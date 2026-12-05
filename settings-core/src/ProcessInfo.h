#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

// LerpSystem.ProcessInfo: direct /proc/<pid>/statm RSS lookup without shelling out.
class ProcessInfo : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit ProcessInfo(QObject *parent = nullptr);

    // Returns { "<pid>": rssKiB } for every readable PID in pids.
    Q_INVOKABLE QVariantMap rssKiB(const QVariantList &pids) const;

    static qint64 readRssKiB(qint64 pid, const QString &procRoot = QStringLiteral("/proc"));
    static QVariantMap rssKiBFromRoot(const QVariantList &pids, const QString &procRoot);
};
