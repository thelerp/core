#pragma once

#include <QDBusMessage>
#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

class QDBusServiceWatcher;
class QTimer;

// LerpSystem.ImeBridge: lazy session D-Bus client for org.fcitx.Fcitx5
// (/controller, org.fcitx.Fcitx.Controller1). All D-Bus calls run
// asynchronously so the UI thread never blocks.
class ImeBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(bool available READ available NOTIFY availableChanged)
    Q_PROPERTY(QString currentIm READ currentIm NOTIFY currentImChanged)

public:
    explicit ImeBridge(QObject *parent = nullptr);
    ~ImeBridge() override;

    bool available() const { return m_available; }
    QString currentIm() const { return m_currentIm; }

    Q_INVOKABLE void start();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void toggle();
    Q_INVOKABLE void setCurrentIm(const QString &im);

    static bool isValidImName(const QString &im);

signals:
    void availableChanged();
    void currentImChanged();

private slots:
    void onServiceRegistered(const QString &service);
    void onServiceUnregistered(const QString &service);
    void onCurrentImSignal(const QDBusMessage &message);
    void onInputMethodGroupsChanged(const QDBusMessage &message);
    void onStatusNotifierChanged(const QDBusMessage &message);

private:
    QString resolvedService() const;
    void setAvailable(bool available);
    void setCurrentImValue(const QString &im);

    bool m_started = false;
    bool m_available = false;
    QString m_currentIm;
    QString m_service;
    quint64 m_refreshSeq = 0;
    QDBusServiceWatcher *m_watcher = nullptr;
    QTimer *m_statusRefreshTimer = nullptr;
};
