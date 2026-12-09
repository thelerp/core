#pragma once

#include "AsyncTask.h"
#include "KeyedListModel.h"

#include <QAbstractListModel>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>
#include <memory>

class QThread;

// LerpSettingsBackend.PrintersBridge: direct local-socket CUPS IPP client, native
// paper-size preference manager, and async libsane scanner discovery. Avoids
// cupsGetDests() so zero-printer hosts never stall on Avahi/mDNS discovery.
class PrintersBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QVariantList scanners READ scanners NOTIFY scannersChanged)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(QAbstractListModel *queuesModel READ queuesModel CONSTANT)

public:
    explicit PrintersBridge(QObject *parent = nullptr);
    ~PrintersBridge() override;

    QVariantList scanners() const;
    bool scanning() const;
    QAbstractListModel *queuesModel() const { return m_queuesModel; }

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE void refreshStatus();
    Q_INVOKABLE QVariantList jobs(const QString &queueName);
    Q_INVOKABLE void refreshJobs(const QString &queueName);
    Q_INVOKABLE QString detectPaperSize();
    Q_INVOKABLE void refreshScanners();
    Q_INVOKABLE void cancelPending();

    Q_INVOKABLE void setPaperSize(const QString &size);
    Q_INVOKABLE void setDefaultPrinter(const QString &queueName);
    Q_INVOKABLE void setPrinterPaused(const QString &queueName, bool paused);
    Q_INVOKABLE void cancelAllJobs(const QString &queueName);

    // Pure parsing and validation helpers exposed for unit testing.
    static QString normalizePaperSize(const QString &raw);
    static bool isValidQueueName(const QString &queueName);
    static QString formatScannerName(const QString &vendor,
                                     const QString &model,
                                     const QString &type,
                                     const QString &device);
    static bool updateUserLpoptions(const QString &defaultQueue,
                                    const QString &mediaValue,
                                    QString *errorOut = nullptr);

signals:
    void printersChanged();
    void statusReady(const QVariantMap &info);
    void jobsReady(const QString &queueName, const QVariantList &jobs);
    void scannersChanged();
    void scanningChanged();
    void operationFinished(const QString &op, bool ok, const QString &error);

private:
    struct ShutdownGuard;

    void runAsyncOperation(const QString &op, std::function<bool(QString *errorOut)> work);

    LerpAsync::Runner m_async{this};
    KeyedListModel *m_queuesModel = new KeyedListModel(QStringLiteral("name"), this);
    std::shared_ptr<ShutdownGuard> m_shutdown;
    QList<QPointer<QThread>> m_workers;
    QVariantList m_scanners;
    bool m_scanning = false;
};
