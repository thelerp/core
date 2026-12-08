#pragma once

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

    Q_INVOKABLE QVariantMap aboutInfo() const;
    Q_INVOKABLE QVariantMap soundInfo() const;
    Q_INVOKABLE bool setSinkBalance(double balance);
    Q_INVOKABLE bool setChannelVolumes(double left, double right);
    Q_INVOKABLE QVariantMap audioA11yStatus() const;
    Q_INVOKABLE bool setMonoAudio(bool enabled);
    Q_INVOKABLE bool setDefaultAudioNode(const QString &nodeName, bool isSource = false);

    static bool isJunkDmi(const QString &value);
    static QString cleanVendor(const QString &vendor);
    static QString cleanCpuName(const QString &raw);
    static int roundMemTotalGb(quint64 memTotalKiB);
    static QString formatStorageBytes(double bytes);
    static QHash<QString, QString> parseOsRelease(const QString &contents);
    static QString formatSoundLabel(const QString &fileName);
    static QVariantList scanAlertSounds(const QStringList &directories);
    static bool isValidPulseSinkName(const QString &name);
};
