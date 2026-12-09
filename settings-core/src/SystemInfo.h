#pragma once

#include "AsyncTask.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

// LerpSystem.SystemInfo: native hardware, OS, and audio facts plus PulseAudio/PipeWire helpers.
class SystemInfo : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit SystemInfo(QObject *parent = nullptr);
    ~SystemInfo() override = default;

    Q_INVOKABLE QVariantMap aboutInfo() const;
    Q_INVOKABLE void refreshAboutInfo();
    Q_INVOKABLE QVariantMap soundInfo() const;
    Q_INVOKABLE void refreshSoundInfo();
    Q_INVOKABLE bool setSinkBalance(double balance);
    Q_INVOKABLE bool setChannelVolumes(double left, double right);
    Q_INVOKABLE QVariantMap audioA11yStatus() const;
    Q_INVOKABLE void refreshAudioA11yStatus();
    Q_INVOKABLE bool setMonoAudio(bool enabled);
    Q_INVOKABLE bool setDefaultAudioNode(const QString &nodeName, bool isSource = false);
    Q_INVOKABLE QVariantList xkbLayouts() const;
    Q_INVOKABLE void refreshXkbLayouts();
    Q_INVOKABLE void cancelPending();

    static bool isJunkDmi(const QString &value);
    static QString cleanVendor(const QString &vendor);
    static QString cleanCpuName(const QString &raw);
    static int roundMemTotalGb(quint64 memTotalKiB);
    static QString formatStorageBytes(double bytes);
    static QHash<QString, QString> parseOsRelease(const QString &contents);
    static QString formatSoundLabel(const QString &fileName);
    static QVariantList scanAlertSounds(const QStringList &directories);
    static bool isValidPulseSinkName(const QString &name);
    static QVariantList parseEvdevLayouts(const QString &path);

signals:
    void aboutInfoReady(const QVariantMap &info);
    void soundInfoReady(const QVariantMap &info);
    void audioA11yStatusReady(const QVariantMap &status);
    void xkbLayoutsReady(const QVariantList &layouts);

private:
    LerpAsync::Runner m_async{this};
};
