#pragma once

#include "AsyncTask.h"
#include "KeyedListModel.h"

#include <QDBusObjectPath>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>

// LerpSettingsBackend.AccountsBridge: native D-Bus bridge for org.freedesktop.Accounts
// with /etc/passwd and /etc/group fallback and display-manager auto-login
// detection. All privileged mutations run asynchronously with interactive
// Polkit authorization enabled.
class AccountsBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QAbstractListModel *usersModel READ usersModel CONSTANT)

public:
    explicit AccountsBridge(QObject *parent = nullptr);

    QAbstractListModel *usersModel() const { return m_usersModel; }

    Q_INVOKABLE void subscribe();
    Q_INVOKABLE QVariantMap usersInfo();
    Q_INVOKABLE void refreshUsers();
    Q_INVOKABLE void cancelPending();

    Q_INVOKABLE void createUser(const QString &username, const QString &fullName, bool isAdmin);
    Q_INVOKABLE void deleteUser(qint64 uid, bool removeFiles);
    Q_INVOKABLE void setRealName(qint64 uid, const QString &fullName);
    Q_INVOKABLE void setAccountType(qint64 uid, bool isAdmin);
    Q_INVOKABLE void setIconFile(qint64 uid, const QString &iconPath);

    // Pure parsing and validation helpers exposed for unit tests.
    static bool isValidUsername(const QString &username);
    static bool isValidFullName(const QString &fullName);
    static bool validateIconPath(const QString &iconPath,
                                 QString *canonicalOut = nullptr,
                                 QString *errorOut = nullptr);
    static QSet<QString> readAdminUsersFromGroupFile(
        const QString &groupFile = QStringLiteral("/etc/group"));
    static QVariantList parsePasswdUsers(
        const QString &passwdFile, const QSet<QString> &adminUsers,
        qint64 selfUid, const QString &selfUser,
        const QString &iconsDir = QStringLiteral("/var/lib/AccountsService/icons"));
    static QVariantMap detectAutoLogin(const QString &etcRoot = QStringLiteral("/etc"));

signals:
    void usersChanged();
    void usersReady(const QVariantMap &info);
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onUserAdded(const QDBusObjectPath &path);
    void onUserDeleted(const QDBusObjectPath &path);
    void onUserChanged();

private:
    void ensureSubscribed();
    void sendInteractiveCall(const QString &path, const QString &interface,
                             const QString &method, const QVariantList &args,
                             const QString &op);
    void withUserPath(qint64 uid, const QString &op,
                      const std::function<void(const QString &userPath)> &callback);

    bool m_subscribed = false;
    KeyedListModel *m_usersModel = new KeyedListModel(QStringLiteral("uid"), this);
    LerpAsync::Runner m_async{this};
};
