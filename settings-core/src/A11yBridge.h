#pragma once

#include "AsyncTask.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <atomic>

class QThread;

// LerpSystem.A11yBridge: native Hyprland IPC, state files, GSettings, and Orca/TTS helpers.
class A11yBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit A11yBridge(QObject *parent = nullptr);
    ~A11yBridge() override;

    Q_INVOKABLE QVariantMap hyprStatus() const;
    Q_INVOKABLE void refreshHyprStatus();
    Q_INVOKABLE bool setZoom(double factor);
    Q_INVOKABLE bool setZoomRigid(bool rigid);
    Q_INVOKABLE bool setZoomBinds(bool kbd, bool scroll, const QString &mod,
                                  const QString &helperPath = QString());
    Q_INVOKABLE bool setShader(const QString &mode, const QString &assetsDir = QString());
    Q_INVOKABLE bool setBorders(bool on);
    Q_INVOKABLE bool setCursorSize(int size);

    Q_INVOKABLE QVariantMap shortcutStatus() const;
    Q_INVOKABLE void refreshShortcutStatus();
    Q_INVOKABLE bool setShortcutItems(const QStringList &items);
    Q_INVOKABLE bool setShortcutSpeak(bool speak);

    Q_INVOKABLE QVariantMap speechStatus() const;
    Q_INVOKABLE void refreshSpeechStatus();
    Q_INVOKABLE bool saveSpeech(const QString &key, const QString &value);
    Q_INVOKABLE bool setOrca(bool enabled);
    Q_INVOKABLE void speak(const QString &mode = QStringLiteral("sample"));
    Q_INVOKABLE void cancelPending();

    static QHash<QString, QString> parseEnvFile(const QString &path);
    static QVariant parseHyprOptionJson(const QByteArray &json,
                                        const QString &field = QString());
    static QStringList parseEspeakLangDir(
        const QString &dirPath = QStringLiteral("/usr/share/espeak-ng-data/lang/gmw"));
    static int mapWpmToSsipRate(int wpm);
    static QByteArray dotStuffSsipText(const QString &text);

signals:
    void hyprStatusReady(const QVariantMap &status);
    void shortcutStatusReady(const QVariantMap &status);
    void speechStatusReady(const QVariantMap &status);
    void speakFinished(bool ok, const QString &error);

private:
    LerpAsync::Runner m_async{this};
    QList<QPointer<QThread>> m_workers;
    std::atomic<bool> m_speaking{false};
};
