#include "SysHelper.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcSysHelper, "lerp.syshelper", QtInfoMsg)

namespace LerpSysHelperDetail {

struct PolkitSubject
{
    QString kind;
    QVariantMap details;
};

struct PolkitAuthorizationResult
{
    bool isAuthorized = false;
    bool isChallenge = false;
    QMap<QString, QString> details;
};

QDBusArgument &operator<<(QDBusArgument &arg, const PolkitSubject &subject)
{
    arg.beginStructure();
    arg << subject.kind << subject.details;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PolkitSubject &subject)
{
    arg.beginStructure();
    arg >> subject.kind >> subject.details;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const PolkitAuthorizationResult &result)
{
    arg.beginStructure();
    arg << result.isAuthorized << result.isChallenge << result.details;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PolkitAuthorizationResult &result)
{
    arg.beginStructure();
    arg >> result.isAuthorized >> result.isChallenge >> result.details;
    arg.endStructure();
    return arg;
}

} // namespace LerpSysHelperDetail

Q_DECLARE_METATYPE(LerpSysHelperDetail::PolkitSubject)
Q_DECLARE_METATYPE(LerpSysHelperDetail::PolkitAuthorizationResult)

namespace {

constexpr auto kPolkitService = "org.freedesktop.PolicyKit1";
constexpr auto kPolkitPath = "/org/freedesktop/PolicyKit1/Authority";
constexpr auto kPolkitInterface = "org.freedesktop.PolicyKit1.Authority";
constexpr quint32 kPolkitAllowUserInteraction = 1u;
constexpr int kPolkitTimeoutMs = 120000;
constexpr int kCommandStartTimeoutMs = 5000;
constexpr int kCommandFinishTimeoutMs = 30000;
constexpr qsizetype kMaxBeforeRulesBytes = 256 * 1024;

void ensurePolkitMetaTypesRegistered()
{
    static std::once_flag once;
    std::call_once(once, []() {
        qDBusRegisterMetaType<QMap<QString, QString>>();
        qDBusRegisterMetaType<LerpSysHelperDetail::PolkitSubject>();
        qDBusRegisterMetaType<LerpSysHelperDetail::PolkitAuthorizationResult>();
    });
}

class IdleTimerGuard
{
public:
    IdleTimerGuard(QTimer &timer, int timeoutMs)
        : m_timer(timer)
        , m_timeoutMs(timeoutMs)
    {
        m_timer.stop();
    }

    ~IdleTimerGuard()
    {
        if (m_timeoutMs > 0)
            m_timer.start(m_timeoutMs);
    }

    IdleTimerGuard(const IdleTimerGuard &) = delete;
    IdleTimerGuard &operator=(const IdleTimerGuard &) = delete;

private:
    QTimer &m_timer;
    int m_timeoutMs;
};

QString findTrustedExecutable(std::initializer_list<const char *> candidates)
{
    for (const char *path : candidates) {
        const QString qpath = QString::fromLatin1(path);
        const QFileInfo fi(qpath);
        if (fi.exists() && fi.isFile() && fi.isExecutable())
            return qpath;
    }
    return {};
}

QString findUfwBinary()
{
    return findTrustedExecutable({"/usr/bin/ufw", "/usr/sbin/ufw"});
}

QString findSystemctlBinary()
{
    return findTrustedExecutable({"/usr/bin/systemctl", "/bin/systemctl"});
}

QProcessEnvironment sanitizedRootEnvironment()
{
    QProcessEnvironment env;
    env.insert(QStringLiteral("PATH"), QStringLiteral("/usr/sbin:/usr/bin:/sbin:/bin"));
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    return env;
}

bool runFixedCommand(const QString &program,
                     const QStringList &args,
                     QString *errorOut,
                     int timeoutMs = kCommandFinishTimeoutMs)
{
    QProcess proc;
    proc.setProcessEnvironment(sanitizedRootEnvironment());
    proc.start(program, args, QIODevice::ReadOnly);
    if (!proc.waitForStarted(kCommandStartTimeoutMs)) {
        if (errorOut) {
            const QString err = proc.errorString().trimmed();
            *errorOut = err.isEmpty()
                ? QStringLiteral("Failed to start %1.").arg(program)
                : QStringLiteral("Failed to start %1: %2").arg(program, err);
        }
        return false;
    }

    if (!proc.waitForFinished(timeoutMs)) {
        proc.kill();
        proc.waitForFinished(2000);
        if (errorOut)
            *errorOut = QStringLiteral("Command timed out: %1").arg(program);
        return false;
    }

    if (proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0)
        return true;

    if (errorOut) {
        QString detail = QString::fromUtf8(proc.readAllStandardError()).simplified();
        if (detail.isEmpty())
            detail = QString::fromUtf8(proc.readAllStandardOutput()).simplified();
        *errorOut = detail.isEmpty()
            ? QStringLiteral("%1 exited with code %2.").arg(program).arg(proc.exitCode())
            : detail;
    }
    return false;
}

QFileDevice::Permissions modeToQFilePermissions(mode_t mode)
{
    QFileDevice::Permissions perms;
    if (mode & S_IRUSR)
        perms |= QFileDevice::ReadOwner;
    if (mode & S_IWUSR)
        perms |= QFileDevice::WriteOwner;
    if (mode & S_IXUSR)
        perms |= QFileDevice::ExeOwner;
    if (mode & S_IRGRP)
        perms |= QFileDevice::ReadGroup;
    if (mode & S_IWGRP)
        perms |= QFileDevice::WriteGroup;
    if (mode & S_IXGRP)
        perms |= QFileDevice::ExeGroup;
    if (mode & S_IROTH)
        perms |= QFileDevice::ReadOther;
    if (mode & S_IWOTH)
        perms |= QFileDevice::WriteOther;
    if (mode & S_IXOTH)
        perms |= QFileDevice::ExeOther;
    return perms;
}

bool updateUfwBeforeRulesFile(bool stealth, QString *errorOut)
{
    const QString path = QStringLiteral("/etc/ufw/before.rules");
    const QByteArray native = QFile::encodeName(path);

    int fd = -1;
    do {
        fd = ::open(native.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        if (errno == ENOENT)
            return true;
        if (errorOut) {
            *errorOut = QStringLiteral("Could not open %1: %2")
                            .arg(path, QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        if (errorOut)
            *errorOut = QStringLiteral("%1 is not a regular file.").arg(path);
        return false;
    }

    const mode_t origMode = (st.st_mode & 0777) != 0
        ? static_cast<mode_t>(st.st_mode & 0777)
        : static_cast<mode_t>(0640);
    const uid_t origUid = st.st_uid;
    const gid_t origGid = st.st_gid;

    QByteArray content;
    if (st.st_size > 0) {
        if (st.st_size > kMaxBeforeRulesBytes) {
            ::close(fd);
            if (errorOut)
                *errorOut = QStringLiteral("%1 exceeds maximum supported size.").arg(path);
            return false;
        }
        content.reserve(static_cast<qsizetype>(st.st_size));
    }

    char buf[4096];
    const qsizetype readCap = kMaxBeforeRulesBytes + 1;
    while (content.size() < readCap) {
        const std::size_t chunk = static_cast<std::size_t>(
            std::min<qsizetype>(static_cast<qsizetype>(sizeof(buf)), readCap - content.size()));
        ssize_t n = -1;
        do {
            n = ::read(fd, buf, chunk);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            const int err = errno;
            ::close(fd);
            if (errorOut) {
                *errorOut = QStringLiteral("Could not read %1: %2")
                                .arg(path, QString::fromLocal8Bit(std::strerror(err)));
            }
            return false;
        }
        if (n == 0)
            break;
        content.append(buf, static_cast<qsizetype>(n));
    }
    ::close(fd);

    if (content.size() > kMaxBeforeRulesBytes) {
        if (errorOut)
            *errorOut = QStringLiteral("%1 exceeds maximum supported size.").arg(path);
        return false;
    }

    const QByteArray updated = SysHelper::rewriteUfwBeforeRules(content, stealth);
    if (updated == content)
        return true;

    struct stat targetSt{};
    if (::lstat(native.constData(), &targetSt) != 0 || !S_ISREG(targetSt.st_mode)) {
        if (errorOut)
            *errorOut = QStringLiteral("%1 is not a regular file.").arg(path);
        return false;
    }

    QSaveFile save(path);
    save.setDirectWriteFallback(false);
    if (!save.open(QIODevice::WriteOnly)) {
        if (errorOut) {
            *errorOut = QStringLiteral("Could not open temporary file for %1: %2")
                            .arg(path, save.errorString());
        }
        return false;
    }

    if (!save.setPermissions(modeToQFilePermissions(origMode))) {
        save.cancelWriting();
        if (errorOut)
            *errorOut = QStringLiteral("Could not preserve permissions on %1.").arg(path);
        return false;
    }

    if (save.handle() >= 0) {
        const int chownRc = ::fchown(save.handle(), origUid, origGid);
        Q_UNUSED(chownRc)
    }

    if (save.write(updated) != updated.size()) {
        save.cancelWriting();
        if (errorOut) {
            *errorOut = QStringLiteral("Could not write %1: %2")
                            .arg(path, save.errorString());
        }
        return false;
    }

    if (!save.commit()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Could not commit %1: %2")
                            .arg(path, save.errorString());
        }
        return false;
    }

    return true;
}

} // namespace

SysHelper::SysHelper(QObject *parent)
    : SysHelper(defaultBus(), parent)
{
}

SysHelper::SysHelper(const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_bus(bus)
{
    ensurePolkitMetaTypesRegistered();
    initIdleTimer();
}

void SysHelper::initIdleTimer()
{
    m_idleTimer.setSingleShot(true);
    m_idleTimer.setInterval(m_idleTimeoutMs);
    connect(&m_idleTimer, &QTimer::timeout, this, []() {
        qCInfo(lcSysHelper) << "Idle timeout reached; exiting.";
        QCoreApplication::quit();
    });
    if (m_idleTimeoutMs > 0)
        m_idleTimer.start();
}

QDBusConnection SysHelper::defaultBus()
{
    if (qEnvironmentVariable("LERP_SYSHELPER_BUS") == QLatin1String("session"))
        return QDBusConnection::sessionBus();
    return QDBusConnection::systemBus();
}

void SysHelper::setIdleTimeoutMs(int timeoutMs)
{
    m_idleTimeoutMs = timeoutMs;
    m_idleTimer.stop();
    if (m_idleTimeoutMs > 0) {
        m_idleTimer.setInterval(m_idleTimeoutMs);
        m_idleTimer.start();
    }
}

void SysHelper::resetIdleTimer()
{
    m_idleTimer.stop();
    if (m_idleTimeoutMs > 0)
        m_idleTimer.start(m_idleTimeoutMs);
}

bool SysHelper::isValidBatteryName(const QString &name)
{
    if (name.isEmpty() || name.size() > 255)
        return false;
    if (name == QLatin1String(".") || name == QLatin1String(".."))
        return false;

    for (qsizetype i = 0; i < name.size(); ++i) {
        const char16_t u = name.at(i).unicode();
        const bool isAlnum = (u >= 'A' && u <= 'Z')
            || (u >= 'a' && u <= 'z')
            || (u >= '0' && u <= '9');
        const bool ok = isAlnum || u == '.' || u == '_' || (i > 0 && u == '-');
        if (!ok)
            return false;
    }
    return true;
}

QByteArray SysHelper::rewriteUfwBeforeRules(const QByteArray &content, bool stealth)
{
    static const QRegularExpression kEchoRuleRe(QStringLiteral(
        "\\A(\\s*-A\\s+ufw-before-input\\s+-p\\s+icmp\\s+--icmp-type\\s+echo-request\\s+-j\\s+)(ACCEPT|DROP)((?:\\s.*)?\\z)"));

    const QByteArray target = stealth ? QByteArrayLiteral("DROP") : QByteArrayLiteral("ACCEPT");
    QByteArray out;
    out.reserve(content.size() + 16);

    qsizetype pos = 0;
    const qsizetype len = content.size();
    while (pos < len) {
        const qsizetype nl = content.indexOf('\n', pos);
        const bool hasNl = (nl >= 0);
        const qsizetype lineEnd = hasNl ? nl : len;
        const bool hasCr = (lineEnd > pos && content.at(lineEnd - 1) == '\r');
        const qsizetype bodyEnd = hasCr ? (lineEnd - 1) : lineEnd;
        const QByteArray line = content.mid(pos, bodyEnd - pos);

        const QByteArray trimmed = line.trimmed();
        bool replaced = false;
        if (!trimmed.isEmpty() && !trimmed.startsWith('#')) {
            const QString lineStr = QString::fromUtf8(line);
            const QRegularExpressionMatch match = kEchoRuleRe.match(lineStr);
            if (match.hasMatch()) {
                out.append(match.captured(1).toUtf8());
                out.append(target);
                out.append(match.captured(3).toUtf8());
                replaced = true;
            }
        }
        if (!replaced)
            out.append(line);
        if (hasCr)
            out.append('\r');
        if (hasNl)
            out.append('\n');

        pos = hasNl ? (nl + 1) : len;
    }

    return out;
}

bool SysHelper::checkPolkitAuth(const QString &actionId)
{
    ensurePolkitMetaTypesRegistered();

    auto deny = [this]() {
        if (calledFromDBus()) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("Not authorized."));
        }
        return false;
    };

    if (!calledFromDBus() || !m_bus.isConnected())
        return deny();

    const QString callerService = message().service();
    static const QRegularExpression kUniqueBusNameRe(
        QStringLiteral("\\A:[A-Za-z0-9_-]+(?:\\.[A-Za-z0-9_-]+)+\\z"));
    if (callerService.isEmpty() || !kUniqueBusNameRe.match(callerService).hasMatch())
        return deny();

    LerpSysHelperDetail::PolkitSubject subject;
    subject.kind = QStringLiteral("system-bus-name");
    subject.details.insert(QStringLiteral("name"), callerService);

    const QMap<QString, QString> emptyDetails;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPolkitService),
        QString::fromLatin1(kPolkitPath),
        QString::fromLatin1(kPolkitInterface),
        QStringLiteral("CheckAuthorization"));
    msg << QVariant::fromValue(subject)
        << actionId
        << QVariant::fromValue(emptyDetails)
        << kPolkitAllowUserInteraction
        << QString();

    const QDBusMessage reply = m_bus.call(msg, QDBus::Block, kPolkitTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        qCWarning(lcSysHelper) << "Polkit CheckAuthorization failed for" << actionId
                               << ":" << reply.errorName() << reply.errorMessage();
        return deny();
    }

    LerpSysHelperDetail::PolkitAuthorizationResult result;
    const QVariant first = reply.arguments().constFirst();
    if (first.userType() == qMetaTypeId<LerpSysHelperDetail::PolkitAuthorizationResult>()) {
        result = first.value<LerpSysHelperDetail::PolkitAuthorizationResult>();
    } else if (first.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = first.value<QDBusArgument>();
        if (arg.currentType() != QDBusArgument::StructureType)
            return deny();
        arg >> result;
    } else {
        return deny();
    }

    if (!result.isAuthorized)
        return deny();

    return true;
}

void SysHelper::SetChargeThreshold(const QString &batteryName, uint limitPercent)
{
    IdleTimerGuard guard(m_idleTimer, m_idleTimeoutMs);

    if (!checkPolkitAuth(QString::fromLatin1(kActionChargeThreshold)))
        return;

    if (!isValidBatteryName(batteryName)) {
        sendErrorReply(QDBusError::InvalidArgs, QStringLiteral("Invalid battery name."));
        return;
    }

    if (limitPercent < 50u || limitPercent > 100u) {
        sendErrorReply(QDBusError::InvalidArgs,
                       QStringLiteral("Charge limit must be between 50% and 100%."));
        return;
    }

    const QString batDir = QStringLiteral("/sys/class/power_supply/") + batteryName;
    const QStringList candidates = {
        batDir + QStringLiteral("/charge_control_end_threshold"),
        batDir + QStringLiteral("/charge_stop_threshold"),
    };

    int fd = -1;
    int lastErrno = ENOENT;
    for (const QString &candidate : candidates) {
        const QByteArray native = QFile::encodeName(candidate);
        int tryFd = -1;
        do {
            tryFd = ::open(native.constData(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
        } while (tryFd < 0 && errno == EINTR);

        if (tryFd >= 0) {
            struct stat st{};
            if (::fstat(tryFd, &st) == 0 && S_ISREG(st.st_mode)) {
                fd = tryFd;
                break;
            }
            ::close(tryFd);
            lastErrno = EINVAL;
            break;
        }

        lastErrno = errno;
        if (lastErrno != ENOENT && lastErrno != ENOTDIR)
            break;
    }

    if (fd < 0) {
        if (lastErrno == ENOENT || lastErrno == ENOTDIR) {
            sendErrorReply(
                QDBusError::Failed,
                QStringLiteral("Battery charge thresholds are not supported on this device."));
        } else {
            sendErrorReply(
                QDBusError::Failed,
                QStringLiteral("Could not open charge threshold file: %1")
                    .arg(QString::fromLocal8Bit(std::strerror(lastErrno))));
        }
        return;
    }

    const QByteArray payload = QByteArray::number(limitPercent) + '\n';
    const char *ptr = payload.constData();
    qsizetype remaining = payload.size();
    while (remaining > 0) {
        ssize_t written = -1;
        do {
            written = ::write(fd, ptr, static_cast<std::size_t>(remaining));
        } while (written < 0 && errno == EINTR);

        if (written <= 0) {
            const int err = (written < 0) ? errno : EIO;
            ::close(fd);
            sendErrorReply(
                QDBusError::Failed,
                QStringLiteral("Could not write charge threshold: %1")
                    .arg(QString::fromLocal8Bit(std::strerror(err))));
            return;
        }
        ptr += written;
        remaining -= written;
    }

    if (::close(fd) != 0) {
        const int err = errno;
        sendErrorReply(
            QDBusError::Failed,
            QStringLiteral("Could not finalize charge threshold write: %1")
                .arg(QString::fromLocal8Bit(std::strerror(err))));
    }
}

void SysHelper::SetUfwEnabled(bool enabled)
{
    IdleTimerGuard guard(m_idleTimer, m_idleTimeoutMs);

    if (!checkPolkitAuth(QString::fromLatin1(kActionFirewall)))
        return;

    const QString ufwBin = findUfwBinary();
    if (ufwBin.isEmpty()) {
        sendErrorReply(QDBusError::Failed, QStringLiteral("ufw is not installed."));
        return;
    }

    QString err;
    if (enabled) {
        if (!runFixedCommand(ufwBin, {QStringLiteral("--force"), QStringLiteral("enable")}, &err)) {
            sendErrorReply(QDBusError::Failed, err);
            return;
        }
        const QString systemctlBin = findSystemctlBinary();
        if (!systemctlBin.isEmpty()) {
            QString ignoredErr;
            runFixedCommand(systemctlBin,
                            {QStringLiteral("enable"), QStringLiteral("--now"), QStringLiteral("ufw")},
                            &ignoredErr);
        }
    } else {
        if (!runFixedCommand(ufwBin, {QStringLiteral("disable")}, &err)) {
            sendErrorReply(QDBusError::Failed, err);
            return;
        }
    }
}

QStringList SysHelper::ufwDefaultIncomingArgs(bool blockAll)
{
    return {
        QStringLiteral("default"),
        blockAll ? QStringLiteral("deny") : QStringLiteral("allow"),
        QStringLiteral("incoming"),
    };
}

void SysHelper::SetUfwOptions(bool blockAll, bool stealth, bool logging)
{
    IdleTimerGuard guard(m_idleTimer, m_idleTimeoutMs);

    if (!checkPolkitAuth(QString::fromLatin1(kActionFirewall)))
        return;

    const QString ufwBin = findUfwBinary();
    if (ufwBin.isEmpty()) {
        sendErrorReply(QDBusError::Failed, QStringLiteral("ufw is not installed."));
        return;
    }

    QString err;
    const QStringList defaultArgs = ufwDefaultIncomingArgs(blockAll);
    if (!runFixedCommand(ufwBin, defaultArgs, &err)) {
        sendErrorReply(QDBusError::Failed, err);
        return;
    }

    const QStringList loggingArgs = {
        QStringLiteral("logging"),
        logging ? QStringLiteral("low") : QStringLiteral("off"),
    };
    if (!runFixedCommand(ufwBin, loggingArgs, &err)) {
        sendErrorReply(QDBusError::Failed, err);
        return;
    }

    if (!updateUfwBeforeRulesFile(stealth, &err)) {
        sendErrorReply(QDBusError::Failed, err);
        return;
    }

    if (!runFixedCommand(ufwBin, {QStringLiteral("reload")}, &err)) {
        sendErrorReply(QDBusError::Failed, err);
        return;
    }
}
