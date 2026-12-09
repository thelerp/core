#pragma once

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <sys/types.h>

// LerpSystem.RecorderBridge: screen-recording controller backed by
// gpu-screen-recorder or wf-recorder. Performs Linux getxattr capability
// inspection, in-process libavcodec encoder probing, /proc + pidfd orphan and
// stop management, PR_SET_PDEATHSIG child supervision, and async D-Bus
// desktop notifications.
class RecorderBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(bool running READ running NOTIFY runningChanged)

public:
    explicit RecorderBridge(QObject *parent = nullptr);
    ~RecorderBridge() override;

    bool running() const;

    Q_INVOKABLE bool hasCapSysAdmin(const QString &binaryPath) const;
    Q_INVOKABLE QVariantMap probeBestEncoder(bool forceSoftware = false);
    Q_INVOKABLE int cleanupOrphans();
    Q_INVOKABLE bool stopRecording();
    Q_INVOKABLE bool startRecording(const QString &targetPath,
                                    const QStringList &outputs,
                                    bool audio,
                                    bool allOutputs);
    Q_INVOKABLE void sendNotification(const QString &title, const QString &body) const;

    // Pure parsing and validation helpers exposed for unit testing.
    static bool parseVfsCapHasSysAdmin(const QByteArray &raw);
    static bool isValidTargetPath(const QString &targetPath);
    static bool isRecorderComm(const QString &comm);
    static pid_t parseProcStatPpid(const QByteArray &statContent);

signals:
    void runningChanged();
    void recordingFinished(bool ok, const QString &message);

private:
    struct TrackedProcess
    {
        QProcess *process = nullptr;
        QString outputFile;
        bool done = false;
        bool failedToStart = false;
    };

    struct GsrFlags
    {
        QString binaryPath;
        bool probed = false;
        bool hasFallbackCpuEncoding = false;
    };

    struct WfFlags
    {
        QString binaryPath;
        bool probed = false;
        bool hasFramerate = false;
        bool hasAudio = false;
    };

    void ensureGsrFlags(const QString &gsrBin);
    void ensureWfFlags(const QString &wfBin);
    void onTrackedProcessDone(quint64 sessionId, QProcess *proc, bool failedToStart);
    void finalizeSession();
    void stopStalePidfileProcesses(const QString &pidFile) const;
    QString readFailureBody() const;
    void setRunning(bool value);

    QList<TrackedProcess> m_processes;
    QStringList m_expectedFiles;
    QString m_targetPath;
    QString m_pidFile;
    QString m_logFile;
    quint64 m_sessionId = 0;
    int m_pendingProcesses = 0;
    bool m_running = false;
    bool m_allOutputs = false;
    bool m_launching = false;
    bool m_hadLaunchError = false;

    bool m_hasCachedHwProbe = false;
    QVariantMap m_cachedHwProbe;
    bool m_hasCachedSwProbe = false;
    QVariantMap m_cachedSwProbe;

    GsrFlags m_gsrFlags;
    WfFlags m_wfFlags;
};
