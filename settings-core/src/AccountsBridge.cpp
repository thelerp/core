#include "AccountsBridge.h"
#include "DBusHelpers.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

Q_LOGGING_CATEGORY(lcAccountsBridge, "lerp.system.accounts", QtInfoMsg)

namespace {

constexpr int kQueryTimeoutMs = 1500;
constexpr int kLookupTimeoutMs = 3000;
constexpr int kInteractiveTimeoutMs = 120000;

constexpr auto kAccountsPath = "/org/freedesktop/Accounts";
constexpr auto kAccountsInterface = "org.freedesktop.Accounts";
constexpr auto kAccountsUserInterface = "org.freedesktop.Accounts.User";

QDBusConnection::BusType accountsBusType()
{
    if (qEnvironmentVariable("LERP_ACCOUNTS_BUS") == QLatin1String("session"))
        return QDBusConnection::SessionBus;
    return QDBusConnection::SystemBus;
}

QDBusConnection accountsBus()
{
    return accountsBusType() == QDBusConnection::SessionBus
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();
}

QString accountsService()
{
    const QString override = qEnvironmentVariable("LERP_ACCOUNTS_SERVICE");
    return override.isEmpty() ? QStringLiteral("org.freedesktop.Accounts") : override;
}

QString etcRootPath()
{
    const QString override = qEnvironmentVariable("LERP_ETC_ROOT");
    return override.isEmpty() ? QStringLiteral("/etc") : override;
}

bool isRegularUserUid(qint64 uid)
{
    return uid >= 1000 && uid < 65534;
}

bool hasImageMagic(const unsigned char *buf, qsizetype len)
{
    if (len >= 8 && buf[0] == 0x89 && buf[1] == 0x50 && buf[2] == 0x4E && buf[3] == 0x47
        && buf[4] == 0x0D && buf[5] == 0x0A && buf[6] == 0x1A && buf[7] == 0x0A) {
        return true;
    }
    if (len >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF)
        return true;
    if (len >= 12 && std::memcmp(buf, "RIFF", 4) == 0 && std::memcmp(buf + 8, "WEBP", 4) == 0)
        return true;
    if (len >= 6
        && (std::memcmp(buf, "GIF87a", 6) == 0 || std::memcmp(buf, "GIF89a", 6) == 0)) {
        return true;
    }
    if (len >= 2 && buf[0] == 'B' && buf[1] == 'M')
        return true;
    return false;
}

QString currentUserName(qint64 uid)
{
    if (const struct passwd *pw = ::getpwuid(static_cast<uid_t>(uid))) {
        if (pw->pw_name && pw->pw_name[0] != '\0')
            return QString::fromLocal8Bit(pw->pw_name);
    }
    return qEnvironmentVariable("USER");
}

bool isReadableFile(const QString &path)
{
    if (path.isEmpty())
        return false;
    const QFileInfo info(path);
    return info.exists() && info.isFile() && info.isReadable();
}

QString resolveUserIcon(const QString &accountsIcon, const QString &home,
                        const QString &login, const QString &iconsDir)
{
    if (isReadableFile(accountsIcon))
        return accountsIcon;
    if (!home.isEmpty()) {
        const QString face = home + QStringLiteral("/.face");
        if (isReadableFile(face))
            return face;
        const QString faceIcon = home + QStringLiteral("/.face.icon");
        if (isReadableFile(faceIcon))
            return faceIcon;
    }
    if (!login.isEmpty() && !iconsDir.isEmpty()) {
        const QString svcIcon = iconsDir + QLatin1Char('/') + login;
        if (isReadableFile(svcIcon))
            return svcIcon;
    }
    return {};
}

bool isNoLoginShell(const QString &shell)
{
    return shell.endsWith(QLatin1String("nologin")) || shell.endsWith(QLatin1String("false"));
}

QSet<QString> readNssAdminUsers()
{
    QSet<QString> admins;
    static const char *const kAdminGroups[] = {"wheel", "sudo", "adm"};

    long bufSize = ::sysconf(_SC_GETGR_R_SIZE_MAX);
    if (bufSize <= 0)
        bufSize = 16384;
    std::vector<char> buffer(static_cast<std::size_t>(bufSize));

    for (const char *groupName : kAdminGroups) {
        struct group grp{};
        struct group *result = nullptr;
        if (::getgrnam_r(groupName, &grp, buffer.data(), buffer.size(), &result) == 0 && result
            && result->gr_mem) {
            for (char **m = result->gr_mem; *m != nullptr; ++m) {
                const QString member = QString::fromLocal8Bit(*m).trimmed();
                if (!member.isEmpty())
                    admins.insert(member);
            }
        }
    }
    return admins;
}

void sortUserList(QVariantList &users)
{
    std::sort(users.begin(), users.end(), [](const QVariant &a, const QVariant &b) {
        const QVariantMap ma = a.toMap();
        const QVariantMap mb = b.toMap();
        const bool selfA = ma.value(QStringLiteral("isSelf")).toBool();
        const bool selfB = mb.value(QStringLiteral("isSelf")).toBool();
        if (selfA != selfB)
            return selfA;
        return ma.value(QStringLiteral("user")).toString()
            < mb.value(QStringLiteral("user")).toString();
    });
}

QString stripInlineComment(const QString &value)
{
    const qsizetype hash = value.indexOf(QLatin1Char('#'));
    const QString cleaned = hash >= 0 ? value.left(hash) : value;
    return cleaned.trimmed();
}

QString stripQuotes(const QString &value)
{
    QString s = value.trimmed();
    if (s.size() >= 2
        && ((s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"')))
            || (s.startsWith(QLatin1Char('\'')) && s.endsWith(QLatin1Char('\''))))) {
        return s.mid(1, s.size() - 2);
    }
    return s;
}

QString parseGdmAutoLogin(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    bool enabled = false;
    QString user;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))
            || line.startsWith(QLatin1Char('['))) {
            continue;
        }
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        const QString val = stripInlineComment(line.mid(eq + 1));
        if (key.compare(QLatin1String("AutomaticLoginEnable"), Qt::CaseInsensitive) == 0) {
            const QString lower = val.toLower();
            if (lower == QLatin1String("true") || lower == QLatin1String("1")
                || lower == QLatin1String("yes")) {
                enabled = true;
            }
        } else if (key.compare(QLatin1String("AutomaticLogin"), Qt::CaseInsensitive) == 0
                   && user.isEmpty() && !val.isEmpty()) {
            user = val.section(QLatin1Char(' '), 0, 0).section(QLatin1Char('\t'), 0, 0);
        }
    }
    return enabled ? user : QString();
}

QString parseIniSectionKey(const QString &path, const QString &targetSection,
                           const QString &targetKey, bool unquote)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    bool inSection = targetSection.isEmpty();
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))
            || line.startsWith(QLatin1Char(';'))) {
            continue;
        }
        if (line.startsWith(QLatin1Char('['))) {
            inSection = targetSection.isEmpty() || (line == targetSection);
            continue;
        }
        if (!inSection)
            continue;
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        if (key != targetKey)
            continue;
        QString val = stripInlineComment(line.mid(eq + 1));
        if (unquote)
            val = stripQuotes(val);
        if (!val.isEmpty())
            return val;
    }
    return {};
}

QVariantMap queryUsersInfoOnBus(const QDBusConnection &bus, const QString &svc,
                                const QString &etcRoot, qint64 selfUid,
                                qint64 selfEuid, const QString &selfUser)
{
    QSet<QString> adminUsers =
        AccountsBridge::readAdminUsersFromGroupFile(etcRoot + QStringLiteral("/group"));
    if (etcRoot == QLatin1String("/etc"))
        adminUsers.unite(readNssAdminUsers());

    const QVariantMap autoLogin = AccountsBridge::detectAutoLogin(etcRoot);
    QString autoLoginUser = autoLogin.value(QStringLiteral("autoLoginUser")).toString();
    QString autoLoginSrc = autoLogin.value(QStringLiteral("autoLoginSrc")).toString();

    bool accountsAvailable = false;
    QVariantList users;

    if (bus.isConnected()) {
        QDBusMessage msg = QDBusMessage::createMethodCall(
            svc, QString::fromLatin1(kAccountsPath),
            QString::fromLatin1(kAccountsInterface), QStringLiteral("ListCachedUsers"));
        const QDBusMessage reply = bus.call(msg, QDBus::Block, kQueryTimeoutMs);

        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            accountsAvailable = true;
            QList<QDBusObjectPath> userPaths;
            const QVariant arg = reply.arguments().at(0);
            if (arg.canConvert<QDBusArgument>()) {
                const QDBusArgument dbusArg = arg.value<QDBusArgument>();
                dbusArg >> userPaths;
            } else {
                userPaths = arg.value<QList<QDBusObjectPath>>();
            }

            const QString iconsDir = QStringLiteral("/var/lib/AccountsService/icons");
            for (const QDBusObjectPath &objPath : userPaths) {
                const auto propsOpt = LerpDBus::getAllProperties(
                    bus, svc, objPath.path(), QString::fromLatin1(kAccountsUserInterface),
                    kQueryTimeoutMs);
                if (!propsOpt)
                    continue;
                const QVariantMap &props = *propsOpt;

                const QString login = props.value(QStringLiteral("UserName")).toString();
                if (login.isEmpty())
                    continue;

                const qint64 uid = props.value(QStringLiteral("Uid")).toLongLong();
                const bool isSelf = (uid == selfUid) || (!selfUser.isEmpty() && login == selfUser);
                const bool systemAccount = props.value(QStringLiteral("SystemAccount")).toBool();
                if (systemAccount && !isSelf)
                    continue;

                const int accountType = props.value(QStringLiteral("AccountType")).toInt();
                const bool isAdmin = (accountType == 1) || adminUsers.contains(login);
                const QString fullName = props.value(QStringLiteral("RealName")).toString();
                const QString home = props.value(QStringLiteral("HomeDirectory")).toString();
                const QString shell = props.value(QStringLiteral("Shell")).toString();
                const QString rawIcon = props.value(QStringLiteral("IconFile")).toString();
                const bool locked = props.value(QStringLiteral("Locked")).toBool();
                const bool autoLoginFlag = props.value(QStringLiteral("AutomaticLogin")).toBool();

                if (autoLoginFlag && autoLoginUser.isEmpty()) {
                    autoLoginUser = login;
                    autoLoginSrc = QStringLiteral("AccountsService");
                }

                QVariantMap entry;
                entry.insert(QStringLiteral("isSelf"), isSelf);
                entry.insert(QStringLiteral("user"), login);
                entry.insert(QStringLiteral("uid"), uid);
                entry.insert(QStringLiteral("fullName"), fullName);
                entry.insert(QStringLiteral("isAdmin"), isAdmin);
                entry.insert(QStringLiteral("home"), home);
                entry.insert(QStringLiteral("shell"), shell);
                entry.insert(QStringLiteral("icon"),
                             resolveUserIcon(rawIcon, home, login, iconsDir));
                entry.insert(QStringLiteral("locked"), locked);
                entry.insert(QStringLiteral("automaticLogin"), autoLoginFlag);
                entry.insert(QStringLiteral("accountType"), isAdmin ? 1 : 0);
                entry.insert(QStringLiteral("systemAccount"), systemAccount);
                users.append(entry);
            }
            sortUserList(users);
        }
    }

    if (!accountsAvailable) {
        users = AccountsBridge::parsePasswdUsers(etcRoot + QStringLiteral("/passwd"), adminUsers,
                                                 selfUid, selfUser);
    }

    QVariantMap result;
    result.insert(QStringLiteral("accountsServiceAvailable"), accountsAvailable);
    result.insert(QStringLiteral("self"), selfUser);
    result.insert(QStringLiteral("selfUid"), selfUid);
    result.insert(QStringLiteral("selfEuid"), selfEuid);
    result.insert(QStringLiteral("autoLoginUser"), autoLoginUser);
    result.insert(QStringLiteral("autoLoginSrc"), autoLoginSrc);
    result.insert(QStringLiteral("users"), users);
    return result;
}

} // namespace

AccountsBridge::AccountsBridge(QObject *parent)
    : QObject(parent)
{
}

void AccountsBridge::subscribe()
{
    ensureSubscribed();
}

void AccountsBridge::ensureSubscribed()
{
    if (m_subscribed)
        return;

    QDBusConnection bus = accountsBus();
    if (!bus.isConnected()) {
        qCInfo(lcAccountsBridge) << "system bus is not available";
        return;
    }

    m_subscribed = true;
    const QString svc = accountsService();

    bus.connect(svc, QString::fromLatin1(kAccountsPath),
                QString::fromLatin1(kAccountsInterface), QStringLiteral("UserAdded"),
                this, SLOT(onUserAdded(QDBusObjectPath)));

    bus.connect(svc, QString::fromLatin1(kAccountsPath),
                QString::fromLatin1(kAccountsInterface), QStringLiteral("UserDeleted"),
                this, SLOT(onUserDeleted(QDBusObjectPath)));

    bus.connect(svc, QString(),
                QString::fromLatin1(kAccountsUserInterface), QStringLiteral("Changed"),
                this, SLOT(onUserChanged()));
}

void AccountsBridge::onUserAdded(const QDBusObjectPath &path)
{
    Q_UNUSED(path)
    emit usersChanged();
}

void AccountsBridge::onUserDeleted(const QDBusObjectPath &path)
{
    Q_UNUSED(path)
    emit usersChanged();
}

void AccountsBridge::onUserChanged()
{
    emit usersChanged();
}

bool AccountsBridge::isValidUsername(const QString &username)
{
    if (username.isEmpty() || username.size() > 32)
        return false;

    const ushort first = username.at(0).unicode();
    if (!((first >= 'a' && first <= 'z') || first == '_'))
        return false;

    for (qsizetype i = 1; i < username.size(); ++i) {
        const ushort u = username.at(i).unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-';
        if (!ok)
            return false;
    }

    if (username.startsWith(QLatin1String("systemd-")))
        return false;

    static const QSet<QString> kReservedNames = {
        QStringLiteral("root"),     QStringLiteral("nobody"),   QStringLiteral("daemon"),
        QStringLiteral("bin"),      QStringLiteral("sys"),      QStringLiteral("sync"),
        QStringLiteral("shutdown"), QStringLiteral("halt"),     QStringLiteral("operator"),
        QStringLiteral("dbus"),     QStringLiteral("polkitd"),  QStringLiteral("avahi"),
        QStringLiteral("sshd"),     QStringLiteral("mail"),     QStringLiteral("ftp"),
        QStringLiteral("http"),     QStringLiteral("www-data"),
    };
    return !kReservedNames.contains(username);
}

bool AccountsBridge::isValidFullName(const QString &fullName)
{
    if (fullName.size() > 128 || LerpDBus::hasControlChars(fullName))
        return false;
    for (const QChar ch : fullName) {
        if (ch == QLatin1Char(':') || ch == QLatin1Char(',') || ch == QLatin1Char('='))
            return false;
    }
    return true;
}

bool AccountsBridge::validateIconPath(const QString &iconPath,
                                      QString *canonicalOut,
                                      QString *errorOut)
{
    if (canonicalOut)
        canonicalOut->clear();
    auto fail = [errorOut](const QString &message) {
        if (errorOut)
            *errorOut = message;
        return false;
    };

    const QString trimmed = iconPath.trimmed();
    if (trimmed.isEmpty())
        return fail(QStringLiteral("Icon path cannot be empty."));

    if (LerpDBus::hasControlChars(trimmed))
        return fail(QStringLiteral("Icon path contains invalid control characters."));

    const QString canonical = QFileInfo(trimmed).canonicalFilePath();
    if (canonical.isEmpty())
        return fail(QStringLiteral("Icon file does not exist or cannot be resolved."));

    static const QStringList kDisallowedPrefixes = {
        QStringLiteral("/etc/"),
        QStringLiteral("/proc/"),
        QStringLiteral("/sys/"),
        QStringLiteral("/dev/"),
        QStringLiteral("/run/"),
    };
    for (const QString &prefix : kDisallowedPrefixes) {
        if (canonical.startsWith(prefix))
            return fail(QStringLiteral("Icon path points to a restricted system directory."));
    }

    const QByteArray nativePath = QFile::encodeName(canonical);
    struct stat lst{};
    if (::lstat(nativePath.constData(), &lst) != 0 || !S_ISREG(lst.st_mode))
        return fail(QStringLiteral("Icon path must be an existing regular file."));

    const int fd = ::open(nativePath.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return fail(QStringLiteral("Icon file is not readable."));

    struct stat fst{};
    if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        ::close(fd);
        return fail(QStringLiteral("Icon path must be a regular file."));
    }

    constexpr qint64 kMaxIconBytes = 10 * 1024 * 1024;
    if (fst.st_size < 1 || fst.st_size > kMaxIconBytes) {
        ::close(fd);
        return fail(QStringLiteral("Icon file size must be between 1 byte and 10 MiB."));
    }

    unsigned char header[16] = {};
    qsizetype totalRead = 0;
    while (totalRead < static_cast<qsizetype>(sizeof(header))) {
        const ssize_t n = ::read(fd, header + totalRead,
                                 sizeof(header) - static_cast<std::size_t>(totalRead));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return fail(QStringLiteral("Could not read icon file."));
        }
        if (n == 0)
            break;
        totalRead += static_cast<qsizetype>(n);
    }
    ::close(fd);

    if (!hasImageMagic(header, totalRead))
        return fail(QStringLiteral("Icon file must be a PNG, JPEG, WebP, GIF, or BMP image."));

    if (canonicalOut)
        *canonicalOut = canonical;
    if (errorOut)
        errorOut->clear();
    return true;
}

QSet<QString> AccountsBridge::readAdminUsersFromGroupFile(const QString &groupFile)
{
    QSet<QString> admins;
    QFile file(groupFile);
    if (!file.open(QIODevice::ReadOnly))
        return admins;

    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const QStringList fields = line.split(QLatin1Char(':'));
        if (fields.size() < 4)
            continue;
        const QString groupName = fields.at(0);
        if (groupName != QLatin1String("wheel") && groupName != QLatin1String("sudo")
            && groupName != QLatin1String("adm")) {
            continue;
        }
        const QStringList members = fields.at(3).split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &member : members) {
            const QString trimmed = member.trimmed();
            if (!trimmed.isEmpty())
                admins.insert(trimmed);
        }
    }
    return admins;
}

QVariantList AccountsBridge::parsePasswdUsers(const QString &passwdFile,
                                              const QSet<QString> &adminUsers,
                                              qint64 selfUid, const QString &selfUser,
                                              const QString &iconsDir)
{
    QVariantList users;
    QFile file(passwdFile);
    if (!file.open(QIODevice::ReadOnly))
        return users;

    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const QStringList fields = line.split(QLatin1Char(':'));
        if (fields.size() < 7)
            continue;

        bool uidOk = false;
        const qint64 uid = fields.at(2).toLongLong(&uidOk);
        if (!uidOk || uid < 1000 || uid >= 65534)
            continue;

        const QString shell = fields.at(6);
        if (isNoLoginShell(shell))
            continue;

        const QString login = fields.at(0);
        const QString fullName = fields.at(4).section(QLatin1Char(','), 0, 0);
        const QString home = fields.at(5);
        const bool isAdmin = adminUsers.contains(login);
        const bool isSelf = (uid == selfUid) || (!selfUser.isEmpty() && login == selfUser);

        QVariantMap entry;
        entry.insert(QStringLiteral("isSelf"), isSelf);
        entry.insert(QStringLiteral("user"), login);
        entry.insert(QStringLiteral("uid"), uid);
        entry.insert(QStringLiteral("fullName"), fullName);
        entry.insert(QStringLiteral("isAdmin"), isAdmin);
        entry.insert(QStringLiteral("home"), home);
        entry.insert(QStringLiteral("shell"), shell);
        entry.insert(QStringLiteral("icon"), resolveUserIcon(QString(), home, login, iconsDir));
        entry.insert(QStringLiteral("locked"), false);
        entry.insert(QStringLiteral("automaticLogin"), false);
        entry.insert(QStringLiteral("accountType"), isAdmin ? 1 : 0);
        entry.insert(QStringLiteral("systemAccount"), false);
        users.append(entry);
    }

    sortUserList(users);
    return users;
}

QVariantMap AccountsBridge::detectAutoLogin(const QString &etcRoot)
{
    QString user;
    QString src;

    const QStringList gdmFiles = {
        etcRoot + QStringLiteral("/gdm/custom.conf"),
        etcRoot + QStringLiteral("/gdm3/custom.conf"),
    };
    for (const QString &f : gdmFiles) {
        user = parseGdmAutoLogin(f);
        if (!user.isEmpty()) {
            src = QStringLiteral("GDM");
            break;
        }
    }

    if (user.isEmpty()) {
        QStringList sddmFiles = {etcRoot + QStringLiteral("/sddm.conf")};
        const QDir sddmDir(etcRoot + QStringLiteral("/sddm.conf.d"));
        if (sddmDir.exists()) {
            const QStringList confs =
                sddmDir.entryList({QStringLiteral("*.conf")}, QDir::Files, QDir::Name);
            for (const QString &c : confs)
                sddmFiles.append(sddmDir.filePath(c));
        }
        for (const QString &f : sddmFiles) {
            user = parseIniSectionKey(f, QStringLiteral("[Autologin]"),
                                      QStringLiteral("User"), false);
            if (!user.isEmpty()) {
                src = QStringLiteral("SDDM");
                break;
            }
        }
    }

    if (user.isEmpty()) {
        user = parseIniSectionKey(etcRoot + QStringLiteral("/lightdm/lightdm.conf"),
                                  QString(), QStringLiteral("autologin-user"), false);
        if (!user.isEmpty())
            src = QStringLiteral("LightDM");
    }

    if (user.isEmpty()) {
        user = parseIniSectionKey(etcRoot + QStringLiteral("/greetd/config.toml"),
                                  QStringLiteral("[initial_session]"),
                                  QStringLiteral("user"), true);
        if (!user.isEmpty())
            src = QStringLiteral("greetd");
    }

    QVariantMap out;
    out.insert(QStringLiteral("autoLoginUser"), user);
    out.insert(QStringLiteral("autoLoginSrc"), src);
    return out;
}

QVariantMap AccountsBridge::usersInfo()
{
    ensureSubscribed();

    const qint64 selfUid = static_cast<qint64>(::getuid());
    const qint64 selfEuid = static_cast<qint64>(::geteuid());
    const QString selfUser = currentUserName(selfUid);

    const QVariantMap info = queryUsersInfoOnBus(
        accountsBus(), accountsService(), etcRootPath(), selfUid, selfEuid, selfUser);
    m_usersModel->update(info.value(QStringLiteral("users")).toList());
    return info;
}

void AccountsBridge::refreshUsers()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = accountsBusType();
    const QString svc = accountsService();
    const QString etcRoot = etcRootPath();
    const qint64 selfUid = static_cast<qint64>(::getuid());
    const qint64 selfEuid = static_cast<qint64>(::geteuid());
    const QString selfUser = currentUserName(selfUid);

    m_async.run(
        QStringLiteral("users"),
        [busType, svc, etcRoot, selfUid, selfEuid, selfUser]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-accounts-async");
            return queryUsersInfoOnBus(scoped.connection(), svc, etcRoot,
                                       selfUid, selfEuid, selfUser);
        },
        [this](QVariantMap info) {
            m_usersModel->update(info.value(QStringLiteral("users")).toList());
            emit usersReady(info);
        });
}

void AccountsBridge::cancelPending()
{
    m_async.cancelAll();
}

void AccountsBridge::sendInteractiveCall(const QString &path, const QString &interface,
                                         const QString &method, const QVariantList &args,
                                         const QString &op)
{
    ensureSubscribed();
    LerpDBus::callAsyncInteractive(
        this, accountsBus(), accountsService(), path, interface, method, args,
        [this, op](const QDBusMessage &) {
            emit usersChanged();
            emit operationFinished(op, true, QString());
        },
        [this, op](const QDBusError &dbusErr) {
            const QString err = LerpDBus::formatError(dbusErr);
            qCInfo(lcAccountsBridge) << op << "failed:" << err;
            emit operationFinished(op, false, err);
        },
        kInteractiveTimeoutMs);
}

void AccountsBridge::withUserPath(qint64 uid, const QString &op,
                                  const std::function<void(const QString &userPath)> &callback)
{
    ensureSubscribed();

    QDBusConnection bus = accountsBus();
    if (!bus.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("System D-Bus is not available."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        accountsService(), QString::fromLatin1(kAccountsPath),
        QString::fromLatin1(kAccountsInterface), QStringLiteral("FindUserById"));
    msg << uid;

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, kLookupTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, callback](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
                    const QString err =
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("User not found."));
                    qCInfo(lcAccountsBridge) << op << "FindUserById failed:" << err;
                    emit operationFinished(op, false, err);
                    return;
                }

                const QString userPath =
                    reply.arguments().at(0).value<QDBusObjectPath>().path();
                if (userPath.isEmpty()) {
                    emit operationFinished(op, false,
                                           QStringLiteral("AccountsService returned empty user path."));
                    return;
                }
                callback(userPath);
            });
}

void AccountsBridge::createUser(const QString &username, const QString &fullName, bool isAdmin)
{
    const QString trimmed = username.trimmed();
    const QString name = fullName.trimmed();
    const QString op = QStringLiteral("createUser");
    if (trimmed.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Username cannot be empty."));
        return;
    }
    if (!isValidUsername(trimmed)) {
        emit operationFinished(op, false, QStringLiteral("Invalid or reserved username."));
        return;
    }
    if (!isValidFullName(name)) {
        emit operationFinished(
            op, false,
            QStringLiteral("Full name contains invalid characters or exceeds 128 characters."));
        return;
    }

    const qint32 accountType = isAdmin ? 1 : 0;
    sendInteractiveCall(QString::fromLatin1(kAccountsPath),
                        QString::fromLatin1(kAccountsInterface),
                        QStringLiteral("CreateUser"),
                        {trimmed, name, accountType}, op);
}

void AccountsBridge::deleteUser(qint64 uid, bool removeFiles)
{
    const QString op = QStringLiteral("deleteUser");
    if (uid <= 0 || !isRegularUserUid(uid)) {
        emit operationFinished(op, false, QStringLiteral("Cannot delete root or system accounts."));
        return;
    }
    if (uid == static_cast<qint64>(::getuid())) {
        emit operationFinished(op, false,
                               QStringLiteral("Cannot delete the currently logged-in user."));
        return;
    }

    const QVariantList users = usersInfo().value(QStringLiteral("users")).toList();
    bool targetIsAdmin = false;
    int adminCount = 0;
    for (const QVariant &entry : users) {
        const QVariantMap u = entry.toMap();
        if (u.value(QStringLiteral("isAdmin")).toBool()) {
            ++adminCount;
            if (u.value(QStringLiteral("uid")).toLongLong() == uid)
                targetIsAdmin = true;
        }
    }
    if (targetIsAdmin && adminCount <= 1) {
        emit operationFinished(op, false,
                               QStringLiteral("Cannot delete the last administrator account."));
        return;
    }

    sendInteractiveCall(QString::fromLatin1(kAccountsPath),
                        QString::fromLatin1(kAccountsInterface),
                        QStringLiteral("DeleteUser"),
                        {uid, removeFiles}, op);
}

void AccountsBridge::setRealName(qint64 uid, const QString &fullName)
{
    const QString op = QStringLiteral("setRealName");
    if (!isRegularUserUid(uid)) {
        emit operationFinished(op, false, QStringLiteral("Cannot modify root or system accounts."));
        return;
    }
    const QString name = fullName.trimmed();
    if (!isValidFullName(name)) {
        emit operationFinished(
            op, false,
            QStringLiteral("Full name contains invalid characters or exceeds 128 characters."));
        return;
    }
    withUserPath(uid, op, [this, name, op](const QString &userPath) {
        sendInteractiveCall(userPath, QString::fromLatin1(kAccountsUserInterface),
                            QStringLiteral("SetRealName"), {name}, op);
    });
}

void AccountsBridge::setAccountType(qint64 uid, bool isAdmin)
{
    const QString op = QStringLiteral("setAccountType");
    if (!isRegularUserUid(uid)) {
        emit operationFinished(op, false, QStringLiteral("Cannot modify root or system accounts."));
        return;
    }
    if (!isAdmin) {
        const QVariantList users = usersInfo().value(QStringLiteral("users")).toList();
        bool targetIsAdmin = false;
        int adminCount = 0;
        for (const QVariant &entry : users) {
            const QVariantMap u = entry.toMap();
            if (u.value(QStringLiteral("isAdmin")).toBool()) {
                ++adminCount;
                if (u.value(QStringLiteral("uid")).toLongLong() == uid)
                    targetIsAdmin = true;
            }
        }
        if (targetIsAdmin && adminCount <= 1) {
            emit operationFinished(op, false,
                                   QStringLiteral("Cannot demote the last administrator account."));
            return;
        }
    }

    const qint32 accountType = isAdmin ? 1 : 0;
    withUserPath(uid, op, [this, accountType, op](const QString &userPath) {
        sendInteractiveCall(userPath, QString::fromLatin1(kAccountsUserInterface),
                            QStringLiteral("SetAccountType"), {accountType}, op);
    });
}

void AccountsBridge::setIconFile(qint64 uid, const QString &iconPath)
{
    const QString op = QStringLiteral("setIconFile");
    if (!isRegularUserUid(uid)) {
        emit operationFinished(op, false, QStringLiteral("Cannot modify root or system accounts."));
        return;
    }
    QString canonical;
    QString error;
    if (!validateIconPath(iconPath, &canonical, &error)) {
        emit operationFinished(op, false, error);
        return;
    }
    withUserPath(uid, op, [this, canonical, op](const QString &userPath) {
        sendInteractiveCall(userPath, QString::fromLatin1(kAccountsUserInterface),
                            QStringLiteral("SetIconFile"), {canonical}, op);
    });
}
