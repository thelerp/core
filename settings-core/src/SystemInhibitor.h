#pragma once

#include <QDBusUnixFileDescriptor>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QtQml/qqmlregistration.h>

// LerpSystem.SystemInhibitor: logind idle/sleep inhibitor over D-Bus.
// LERP_LOGIND_BUS=session selects the session bus for tests.
class SystemInhibitor : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool active READ isActive WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)

public:
    explicit SystemInhibitor(QObject *parent = nullptr);
    ~SystemInhibitor() override;

    bool isActive() const { return m_active; }
    QString error() const { return m_error; }

    // The descriptor logind returned, or -1 when nothing is held.
    int fileDescriptor() const { return m_fd.fileDescriptor(); }

    void setActive(bool active);

    static QString what();
    static QString who();
    static QString why();

signals:
    void activeChanged();
    void errorChanged();

private:
    void acquire();
    void sendInhibit(const QString &whatLocks, quint64 requestId, bool allowFallback);
    void drop();
    void fail(const QString &message);

    bool m_active = false;
    bool m_desiredActive = false;
    quint64 m_requestId = 0;
    QString m_error;
    QDBusUnixFileDescriptor m_fd;
};
