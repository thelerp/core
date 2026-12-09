#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <memory>

class QThread;

// LerpSystem.UpdatesBridge: native OS/kernel, systemd timer, libalpm, libflatpak,
// and Lerp updater probes plus parallel asynchronous refresh for Software Update.
class UpdatesBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit UpdatesBridge(QObject *parent = nullptr);
    ~UpdatesBridge() override;

    // Granular native probes (also usable directly for tests and micro-benchmarks).
    Q_INVOKABLE QVariantMap osAndKernel() const;
    Q_INVOKABLE QVariantMap systemdAutoTimer() const;
    Q_INVOKABLE QVariantMap alpmUpdates() const;
    Q_INVOKABLE QVariantMap flatpakUpdates() const;
    Q_INVOKABLE QVariantMap lerpStatus() const;

    // Parallel asynchronous checks emitting checkFinished / desktopCheckFinished on the GUI thread.
    Q_INVOKABLE void checkAll(bool syncPacman = false);
    Q_INVOKABLE void checkDesktop();

    // Pure parsing helper exposed for unit testing.
    static QStringList parsePacmanConfRepos(const QString &content);

signals:
    void checkFinished(const QVariantMap &result);
    void desktopCheckFinished(const QVariantMap &result);

private:
    struct ShutdownGuard;

    std::shared_ptr<ShutdownGuard> m_shutdown;
    QList<QPointer<QThread>> m_workers;
};
