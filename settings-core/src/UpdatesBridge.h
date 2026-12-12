#pragma once

#include <QByteArray>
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
    // Pure snapshot of detected Lerp installation markers for testable mode/channel classification.
    struct LerpInstallProbe {
        bool hasLedger = false;
        QString ledgerChannel;
        QString ledgerVersion;
        QString lerpUpPath;
        bool hasNativeInstall = false;
        QString nativeVersion;
        QString pacmanPackage;
        QString rpmRelease;
        QString debVersion;
        bool isSuse = false;
        bool isNix = false;
        QString preferredAurHelper;
        QString lerpUpdatePath;
        QString gitChannel;
    };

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

    // Pure parsing helpers exposed for unit testing.
    static QStringList parsePacmanConfRepos(const QString &content);
    static QString parseLedgerChannel(const QByteArray &jsonBytes);
    static QString parseLedgerVersion(const QByteArray &jsonBytes);
    static QVariantMap classifyLerpInstall(const LerpInstallProbe &probe);

signals:
    void checkFinished(const QVariantMap &result);
    void desktopCheckFinished(const QVariantMap &result);

private:
    struct ShutdownGuard;

    std::shared_ptr<ShutdownGuard> m_shutdown;
    QList<QPointer<QThread>> m_workers;
};
