#include "PowerBridge.h"
#include "DBusHelpers.h"
#include "PosixHelpers.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDir>
#include <QFile>
#include <QLoggingCategory>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QVariantList>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <vector>

Q_LOGGING_CATEGORY(lcPowerBridge, "lerp.system.powerbridge", QtInfoMsg)

namespace {

constexpr int kQueryTimeoutMs = 2500;
constexpr int kDevicePropsTimeoutMs = 1500;
constexpr int kMutationTimeoutMs = 15000;
constexpr int kInteractiveTimeoutMs = 120000;

constexpr auto kPropsInterface = "org.freedesktop.DBus.Properties";

constexpr auto kUPowerService = "org.freedesktop.UPower";
constexpr auto kUPowerDeviceInterface = "org.freedesktop.UPower.Device";

constexpr auto kSysHelperService = "org.lerp.SysHelper";
constexpr auto kSysHelperPath = "/org/lerp/SysHelper";
constexpr auto kSysHelperInterface = "org.lerp.SysHelper";

constexpr quint32 kHistoryTimespanSec = 864000U;
constexpr quint32 kHistoryResolution = 4000U;

struct HistoryEntry
{
    quint32 ts = 0;
    double pct = 0.0;
    quint32 state = 0;
};

struct ProfileEndpoint
{
    const char *service;
    const char *path;
    const char *interface;
};

constexpr ProfileEndpoint kPrimaryEndpoint = {
    "org.freedesktop.UPower.PowerProfiles",
    "/org/freedesktop/UPower/PowerProfiles",
    "org.freedesktop.UPower.PowerProfiles",
};

constexpr ProfileEndpoint kFallbackEndpoint = {
    "net.hadess.PowerProfiles",
    "/net/hadess/PowerProfiles",
    "net.hadess.PowerProfiles",
};

QDBusConnection::BusType powerBusType()
{
    if (qEnvironmentVariable("LERP_POWER_BUS") == QLatin1String("session"))
        return QDBusConnection::SessionBus;
    return QDBusConnection::SystemBus;
}

QDBusConnection powerBus()
{
    if (powerBusType() == QDBusConnection::SessionBus)
        return QDBusConnection::sessionBus();
    return QDBusConnection::systemBus();
}

QString powerSupplyRoot()
{
    const QString override = qEnvironmentVariable("LERP_POWER_SUPPLY_ROOT").trimmed();
    return override.isEmpty() ? QStringLiteral("/sys/class/power_supply") : override;
}

QString readSysfsTrimmed(const QString &filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(4096)).trimmed();
}

QString sanitizeDBusSegment(const QString &name)
{
    QString out;
    out.reserve(name.size());
    for (const QChar ch : name) {
        const char16_t u = ch.unicode();
        const bool ok = (u >= 'A' && u <= 'Z')
            || (u >= 'a' && u <= 'z')
            || (u >= '0' && u <= '9')
            || u == '_';
        out.append(ok ? ch : QLatin1Char('_'));
    }
    return out;
}

QString upowerBatteryPath(const QString &batteryName)
{
    return QStringLiteral("/org/freedesktop/UPower/devices/battery_")
        + sanitizeDBusSegment(batteryName);
}

QVariantList fetchUPowerHistory(const QDBusConnection &bus, const QString &batteryName)
{
    if (batteryName.isEmpty())
        return {};

    if (!bus.isConnected())
        return {};

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kUPowerService),
        upowerBatteryPath(batteryName),
        QString::fromLatin1(kUPowerDeviceInterface),
        QStringLiteral("GetHistory"));
    msg << QStringLiteral("charge") << kHistoryTimespanSec << kHistoryResolution;

    const QDBusMessage reply = bus.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return {};

    std::vector<HistoryEntry> entries;
    const QVariant raw = LerpDBus::unwrapVariant(reply.arguments().constFirst());
    if (raw.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = raw.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::ArrayType) {
            arg.beginArray();
            while (!arg.atEnd()) {
                HistoryEntry item;
                arg.beginStructure();
                arg >> item.ts >> item.pct >> item.state;
                arg.endStructure();
                if (std::isfinite(item.pct))
                    entries.push_back(item);
            }
            arg.endArray();
        }
    }

    std::stable_sort(entries.begin(), entries.end(),
                     [](const HistoryEntry &a, const HistoryEntry &b) {
                         return a.ts < b.ts;
                     });

    QVariantList history;
    history.reserve(static_cast<qsizetype>(entries.size()));
    for (const HistoryEntry &item : entries) {
        history.append(QVariantMap{
            {QStringLiteral("ts"), item.ts},
            {QStringLiteral("pct"), item.pct},
            {QStringLiteral("state"), item.state},
        });
    }
    return history;
}

struct ChargeThresholdProps
{
    bool supported = false;
    bool enabled = false;
    int startThreshold = -1;
    int endThreshold = -1;
};

ChargeThresholdProps fetchUPowerChargeThreshold(const QDBusConnection &bus,
                                                const QString &batteryName)
{
    ChargeThresholdProps out;
    if (batteryName.isEmpty())
        return out;

    const auto propsOpt = LerpDBus::getAllProperties(
        bus, QString::fromLatin1(kUPowerService), upowerBatteryPath(batteryName),
        QString::fromLatin1(kUPowerDeviceInterface), kDevicePropsTimeoutMs);
    if (!propsOpt)
        return out;

    const QVariantMap &props = *propsOpt;
    out.supported = props.value(QStringLiteral("ChargeThresholdSupported")).toBool();
    out.enabled = props.value(QStringLiteral("ChargeThresholdEnabled")).toBool();

    auto parseThreshold = [](const QVariant &v) -> int {
        if (!v.isValid())
            return -1;
        bool ok = false;
        const qint64 val = v.toLongLong(&ok);
        return (ok && val >= 0 && val <= 100) ? static_cast<int>(val) : -1;
    };

    out.startThreshold = parseThreshold(props.value(QStringLiteral("ChargeStartThreshold")));
    out.endThreshold = parseThreshold(props.value(QStringLiteral("ChargeEndThreshold")));
    return out;
}

QStringList extractProfileNames(const QVariant &raw)
{
    QStringList out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);

    auto appendProfile = [&out](const QString &name) {
        const QString trimmed = name.trimmed();
        if (!trimmed.isEmpty() && !out.contains(trimmed))
            out.append(trimmed);
    };

    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::ArrayType) {
            arg.beginArray();
            while (!arg.atEnd()) {
                arg.beginMap();
                while (!arg.atEnd()) {
                    QString key;
                    QDBusVariant val;
                    arg.beginMapEntry();
                    arg >> key >> val;
                    arg.endMapEntry();
                    if (key == QLatin1String("Profile"))
                        appendProfile(val.variant().toString());
                }
                arg.endMap();
            }
            arg.endArray();
        }
    } else if (unwrapped.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : unwrapped.toList()) {
            const QVariantMap map = LerpDBus::unpackVariantMap(item);
            appendProfile(map.value(QStringLiteral("Profile")).toString());
        }
    }

    return out;
}

bool queryProfileEndpoint(const QDBusConnection &bus, const ProfileEndpoint &ep,
                          QVariantMap *propsOut, QDBusError *errorOut)
{
    const QString service = QString::fromLatin1(ep.service);
    const QString path = QString::fromLatin1(ep.path);
    const QString iface = QString::fromLatin1(ep.interface);

    QDBusMessage getAll = QDBusMessage::createMethodCall(
        service, path, QString::fromLatin1(kPropsInterface), QStringLiteral("GetAll"));
    getAll << iface;

    const QDBusMessage reply = bus.call(getAll, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
        *propsOut = LerpDBus::unpackVariantMap(reply.arguments().constFirst());
        return true;
    }

    const QDBusError getAllErr(reply);
    if (getAllErr.name() == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod")) {
        QDBusMessage getActive = QDBusMessage::createMethodCall(
            service, path, QString::fromLatin1(kPropsInterface), QStringLiteral("Get"));
        getActive << iface << QStringLiteral("ActiveProfile");

        const QDBusMessage activeReply = bus.call(getActive, QDBus::Block, kQueryTimeoutMs);
        if (activeReply.type() == QDBusMessage::ReplyMessage && !activeReply.arguments().isEmpty()) {
            QVariantMap props;
            props.insert(QStringLiteral("ActiveProfile"),
                         LerpDBus::unwrapVariant(activeReply.arguments().constFirst()));
            if (const auto profiles = LerpDBus::getProperty(
                    bus, service, path, iface, QStringLiteral("Profiles"), kQueryTimeoutMs)) {
                props.insert(QStringLiteral("Profiles"), *profiles);
            }
            *propsOut = props;
            return true;
        }
        if (errorOut)
            *errorOut = QDBusError(activeReply);
        return false;
    }

    if (errorOut)
        *errorOut = getAllErr;
    return false;
}

bool isServiceUnavailableError(const QDBusError &err)
{
    if (LerpDBus::isServiceUnavailable(err))
        return true;
    const QString name = err.name();
    return name == QLatin1String("org.freedesktop.DBus.Error.UnknownProperty")
        || name == QLatin1String("org.freedesktop.DBus.Error.NoReply");
}

bool isValidChargeLimitPathImpl(const QString &path, bool allowEnvOverride)
{
    if (path.isEmpty() || path.contains(QChar::Null) || LerpDBus::hasControlChars(path))
        return false;
    if (!QDir::isAbsolutePath(path) || LerpPosix::hasParentTraversalSegment(path))
        return false;
    if (path != QDir::cleanPath(path))
        return false;

    static const QRegularExpression reRel(
        QStringLiteral("\\A([A-Za-z0-9._][A-Za-z0-9._-]*)/(charge_control_end_threshold|charge_stop_threshold)\\z"));

    auto matchesRoot = [&](const QString &root) -> bool {
        if (root.isEmpty() || root == QLatin1String("/"))
            return false;
        const QString prefix = root + QLatin1Char('/');
        if (!path.startsWith(prefix))
            return false;
        const QString rel = path.mid(prefix.size());
        const QRegularExpressionMatch m = reRel.match(rel);
        if (!m.hasMatch())
            return false;
        const QString bat = m.captured(1);
        return bat != QLatin1String(".") && bat != QLatin1String("..");
    };

    bool matched = matchesRoot(QStringLiteral("/sys/class/power_supply"));
    if (!matched && allowEnvOverride) {
        const QString envRoot = qEnvironmentVariable("LERP_POWER_SUPPLY_ROOT").trimmed();
        if (!envRoot.isEmpty()
            && !envRoot.contains(QChar::Null)
            && !LerpDBus::hasControlChars(envRoot)
            && QDir::isAbsolutePath(envRoot)
            && !LerpPosix::hasParentTraversalSegment(envRoot)) {
            matched = matchesRoot(QDir::cleanPath(envRoot));
        }
    }
    if (!matched)
        return false;

    const QByteArray native = QFile::encodeName(path);
    struct stat st{};
    if (::lstat(native.constData(), &st) != 0)
        return false;
    return S_ISREG(st.st_mode);
}

QVariantMap queryBatteryInfo(const QDBusConnection &bus, const QString &supplyRoot)
{
    QVariantMap info = PowerBridge::parseSysfsBattery(supplyRoot);
    if (!info.value(QStringLiteral("present")).toBool())
        return info;

    const QString batName = info.value(QStringLiteral("name")).toString();
    info.insert(QStringLiteral("history"), fetchUPowerHistory(bus, batName));

    const ChargeThresholdProps ct = fetchUPowerChargeThreshold(bus, batName);
    info.insert(QStringLiteral("chargeThresholdSupported"), ct.supported);
    info.insert(QStringLiteral("chargeThresholdEnabled"), ct.enabled);
    info.insert(QStringLiteral("chargeStartThreshold"), ct.startThreshold);
    info.insert(QStringLiteral("chargeEndThreshold"), ct.endThreshold);

    const int sysfsLimit = info.value(QStringLiteral("limit"), -1).toInt();
    if (sysfsLimit < 0 && ct.supported && ct.enabled && ct.endThreshold > 0)
        info.insert(QStringLiteral("limit"), ct.endThreshold);

    return info;
}

QVariantMap queryPowerProfileStatus(const QDBusConnection &bus)
{
    auto unavailable = [](const QString &error) {
        return QVariantMap{
            {QStringLiteral("available"), false},
            {QStringLiteral("activeProfile"), QString()},
            {QStringLiteral("profiles"), QStringList{}},
            {QStringLiteral("error"), error},
        };
    };

    const QString notAvailableMsg = QStringLiteral("Power profiles are not available on this system.");
    if (!bus.isConnected())
        return unavailable(notAvailableMsg);

    QVariantMap props;
    QDBusError lastErr;
    if (!queryProfileEndpoint(bus, kPrimaryEndpoint, &props, &lastErr)
        && !queryProfileEndpoint(bus, kFallbackEndpoint, &props, &lastErr)) {
        return unavailable(isServiceUnavailableError(lastErr)
                               ? notAvailableMsg
                               : LerpDBus::formatError(lastErr, notAvailableMsg));
    }

    const QString activeProfile = props.value(QStringLiteral("ActiveProfile")).toString().trimmed();
    const QStringList profiles = extractProfileNames(props.value(QStringLiteral("Profiles")));
    const bool available = !activeProfile.isEmpty();

    return QVariantMap{
        {QStringLiteral("available"), available},
        {QStringLiteral("activeProfile"), activeProfile},
        {QStringLiteral("profiles"), profiles},
        {QStringLiteral("error"), available ? QString() : QStringLiteral("The power profile could not be read.")},
    };
}

} // namespace

PowerBridge::PowerBridge(QObject *parent)
    : QObject(parent)
{
}

bool PowerBridge::isValidPowerProfile(const QString &profile)
{
    return profile == QLatin1String("power-saver")
        || profile == QLatin1String("balanced")
        || profile == QLatin1String("performance");
}

bool PowerBridge::isValidChargeLimitPath(const QString &path)
{
    return isValidChargeLimitPathImpl(path, /*allowEnvOverride=*/true);
}

QVariantMap PowerBridge::parseSysfsBattery(const QString &rootDir)
{
    const QString cleanedRoot = QDir::cleanPath(rootDir);
    QDir dir(cleanedRoot);

    bool acOnline = false;
    QString batDir;
    QString batName;

    if (dir.exists()) {
        const QStringList entries = dir.entryList(
            QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);

        for (const QString &entry : entries) {
            const QString entryPath = cleanedRoot + QLatin1Char('/') + entry;
            const QString type = readSysfsTrimmed(entryPath + QStringLiteral("/type"));
            if (type.isEmpty())
                continue;

            if (type == QLatin1String("Mains") || type.startsWith(QLatin1String("USB"))) {
                if (readSysfsTrimmed(entryPath + QStringLiteral("/online")) == QLatin1String("1"))
                    acOnline = true;
                continue;
            }

            if (batDir.isEmpty() && type == QLatin1String("Battery")) {
                const QString scope = readSysfsTrimmed(entryPath + QStringLiteral("/scope"));
                if (scope == QLatin1String("Device"))
                    continue;
                const QString presentStr = readSysfsTrimmed(entryPath + QStringLiteral("/present"));
                if (presentStr == QLatin1String("0"))
                    continue;
                batDir = entryPath;
                batName = entry;
            }
        }
    }

    if (batDir.isEmpty()) {
        return QVariantMap{
            {QStringLiteral("present"), false},
            {QStringLiteral("ac"), acOnline},
            {QStringLiteral("history"), QVariantList{}},
        };
    }

    bool pctOk = false;
    const int percent = readSysfsTrimmed(batDir + QStringLiteral("/capacity")).toInt(&pctOk);
    const QString status = readSysfsTrimmed(batDir + QStringLiteral("/status"));
    const QString technology = readSysfsTrimmed(batDir + QStringLiteral("/technology"));
    const QString cycles = readSysfsTrimmed(batDir + QStringLiteral("/cycle_count"));

    QString fullStr = readSysfsTrimmed(batDir + QStringLiteral("/energy_full"));
    QString designStr = readSysfsTrimmed(batDir + QStringLiteral("/energy_full_design"));
    if (fullStr.isEmpty() || designStr.isEmpty()) {
        fullStr = readSysfsTrimmed(batDir + QStringLiteral("/charge_full"));
        designStr = readSysfsTrimmed(batDir + QStringLiteral("/charge_full_design"));
    }

    int health = -1;
    bool fullOk = false;
    bool designOk = false;
    const qint64 fullVal = fullStr.toLongLong(&fullOk);
    const qint64 designVal = designStr.toLongLong(&designOk);
    if (fullOk && designOk && fullVal >= 0 && designVal > 0)
        health = static_cast<int>((fullVal * 100) / designVal);

    int limit = -1;
    QString limitPath;
    const QStringList thresholdSuffixes = {
        QStringLiteral("/charge_control_end_threshold"),
        QStringLiteral("/charge_stop_threshold"),
    };
    for (const QString &suffix : thresholdSuffixes) {
        const QString thresholdFile = batDir + suffix;
        QFile limitReader(thresholdFile);
        if (limitReader.open(QIODevice::ReadOnly)) {
            limitPath = thresholdFile;
            bool limitOk = false;
            const int parsed = QString::fromUtf8(limitReader.read(128)).trimmed().toInt(&limitOk);
            if (limitOk)
                limit = parsed;
            break;
        }
    }

    return QVariantMap{
        {QStringLiteral("present"), true},
        {QStringLiteral("ac"), acOnline},
        {QStringLiteral("name"), batName},
        {QStringLiteral("device"), upowerBatteryPath(batName)},
        {QStringLiteral("percent"), pctOk ? percent : 0},
        {QStringLiteral("status"), status},
        {QStringLiteral("technology"), technology},
        {QStringLiteral("cycles"), cycles},
        {QStringLiteral("health"), health},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("limitPath"), limitPath},
        {QStringLiteral("history"), QVariantList{}},
    };
}

void PowerBridge::subscribe()
{
    ensureSubscribed();
}

QVariantMap PowerBridge::batteryInfo()
{
    ensureSubscribed();
    return queryBatteryInfo(powerBus(), powerSupplyRoot());
}

void PowerBridge::refreshBattery()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = powerBusType();
    const QString supplyRoot = powerSupplyRoot();

    m_async.run(
        QStringLiteral("battery"),
        [busType, supplyRoot]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-power-bat");
            return queryBatteryInfo(scoped.connection(), supplyRoot);
        },
        [this](QVariantMap info) { emit batteryReady(info); });
}

void PowerBridge::setChargeThreshold(int limitPercent)
{
    const QString op = QStringLiteral("setChargeThreshold");
    if (limitPercent < 50 || limitPercent > 100) {
        emit operationFinished(op, false,
                               QStringLiteral("Charge limit must be between 50% and 100%."));
        return;
    }

    const QVariantMap bat = parseSysfsBattery(powerSupplyRoot());
    if (!bat.value(QStringLiteral("present")).toBool()) {
        emit operationFinished(op, false, QStringLiteral("No system battery detected."));
        return;
    }

    const QString batName = bat.value(QStringLiteral("name")).toString();
    const ChargeThresholdProps ct = fetchUPowerChargeThreshold(powerBus(), batName);

    // Prefer UPower's native D-Bus toggle when it matches the requested threshold.
    const bool canUseUPower = ct.supported
        && (limitPercent == 100 || (ct.endThreshold > 0 && limitPercent == ct.endThreshold));
    if (canUseUPower) {
        const bool enable = (limitPercent != 100);
        LerpDBus::callAsyncInteractive(
            this, powerBus(), QString::fromLatin1(kUPowerService),
            upowerBatteryPath(batName), QString::fromLatin1(kUPowerDeviceInterface),
            QStringLiteral("EnableChargeThreshold"), {enable},
            [this, op](const QDBusMessage &) {
                emit batteryChanged();
                emit operationFinished(op, true, QString());
            },
            [this, op](const QDBusError &err) {
                const QString msgText = LerpDBus::formatError(
                    err, QStringLiteral("Charge limit could not be updated."));
                qCInfo(lcPowerBridge) << "setChargeThreshold failed:" << msgText;
                emit operationFinished(op, false, msgText);
            },
            kMutationTimeoutMs);
        return;
    }

    // Fallback for arbitrary percentages or older UPower: never honor LERP_POWER_SUPPLY_ROOT under SysHelper/pkexec.
    const QString limitPath = bat.value(QStringLiteral("limitPath")).toString();
    const QString sysfsPrefix = QStringLiteral("/sys/class/power_supply/");
    if (!limitPath.startsWith(sysfsPrefix)
        || !isValidChargeLimitPathImpl(limitPath, /*allowEnvOverride=*/false)) {
        emit operationFinished(
            op, false, QStringLiteral("Battery charge thresholds are not supported on this device."));
        return;
    }

    const QString rel = limitPath.mid(sysfsPrefix.size());
    const qsizetype slashIdx = rel.indexOf(QLatin1Char('/'));
    const QString batteryName = (slashIdx > 0) ? rel.left(slashIdx) : QString();
    if (batteryName.isEmpty()) {
        emit operationFinished(
            op, false, QStringLiteral("Battery charge thresholds are not supported on this device."));
        return;
    }

    LerpDBus::callAsyncInteractive(
        this, powerBus(),
        QString::fromLatin1(kSysHelperService),
        QString::fromLatin1(kSysHelperPath),
        QString::fromLatin1(kSysHelperInterface),
        QStringLiteral("SetChargeThreshold"),
        {batteryName, static_cast<uint>(limitPercent)},
        [this, op](const QDBusMessage &) {
            emit batteryChanged();
            emit operationFinished(op, true, QString());
        },
        [this, limitPath, limitPercent, op](const QDBusError &err) {
            if (LerpDBus::isServiceUnavailable(err)) {
                runPkexecChargeThreshold(limitPath, limitPercent, op);
                return;
            }
            const QString msgText = LerpDBus::formatError(
                err, QStringLiteral("Charge limit could not be updated."));
            qCInfo(lcPowerBridge) << "setChargeThreshold SysHelper failed:" << msgText;
            emit operationFinished(op, false, msgText);
        },
        kInteractiveTimeoutMs);
}

void PowerBridge::runPkexecChargeThreshold(const QString &limitPath, int limitPercent, const QString &op)
{
    const QString pkexecPath = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
    if (pkexecPath.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("pkexec is not installed."));
        return;
    }
    const QString teePath = QStandardPaths::findExecutable(QStringLiteral("tee"));
    if (teePath.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("tee is not installed."));
        return;
    }

    auto *proc = new QProcess(this);
    auto completed = std::make_shared<bool>(false);
    const QByteArray payload = QByteArray::number(limitPercent) + '\n';
    const QString fallbackErr = QStringLiteral("Charge limit could not be updated.");

    connect(proc, &QProcess::started, this, [proc, payload]() {
        proc->write(payload);
        proc->closeWriteChannel();
    });

    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, completed, op, fallbackErr](QProcess::ProcessError procErr) {
                if (*completed)
                    return;
                if (procErr == QProcess::FailedToStart) {
                    *completed = true;
                    const QString err = proc->errorString().trimmed().isEmpty()
                        ? fallbackErr
                        : proc->errorString().trimmed();
                    proc->deleteLater();
                    emit operationFinished(op, false, err);
                }
            });

    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, completed, op, fallbackErr](int exitCode, QProcess::ExitStatus status) {
                if (*completed)
                    return;
                *completed = true;
                const QString stderrText = QString::fromUtf8(proc->readAllStandardError());
                proc->deleteLater();

                if (status == QProcess::NormalExit && exitCode == 0) {
                    emit batteryChanged();
                    emit operationFinished(op, true, QString());
                    return;
                }

                const QString err = LerpDBus::formatPkexecError(exitCode, stderrText, fallbackErr);
                qCInfo(lcPowerBridge) << "setChargeThreshold pkexec failed:" << exitCode << err;
                emit operationFinished(op, false, err);
            });

    proc->start(pkexecPath, QStringList{teePath, QStringLiteral("--"), limitPath});
}

QVariantMap PowerBridge::powerProfileStatus()
{
    ensureSubscribed();
    return queryPowerProfileStatus(powerBus());
}

void PowerBridge::refreshPowerProfile()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = powerBusType();

    m_async.run(
        QStringLiteral("powerProfile"),
        [busType]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-power-prof");
            return queryPowerProfileStatus(scoped.connection());
        },
        [this](QVariantMap info) { emit powerProfileReady(info); });
}

void PowerBridge::cancelPending()
{
    m_async.cancelAll();
}

void PowerBridge::setPowerProfile(const QString &profile)
{
    if (!isValidPowerProfile(profile)) {
        emit operationFinished(QStringLiteral("setPowerProfile"), false,
                               QStringLiteral("Invalid power profile."));
        return;
    }

    ensureSubscribed();
    sendSetPowerProfile(profile, false);
}

void PowerBridge::sendSetPowerProfile(const QString &profile, bool useFallback)
{
    const ProfileEndpoint &ep = useFallback ? kFallbackEndpoint : kPrimaryEndpoint;
    LerpDBus::callAsyncInteractive(
        this, powerBus(), QString::fromLatin1(ep.service), QString::fromLatin1(ep.path),
        QString::fromLatin1(kPropsInterface), QStringLiteral("Set"),
        {QString::fromLatin1(ep.interface), QStringLiteral("ActiveProfile"),
         QVariant::fromValue(QDBusVariant(profile))},
        [this](const QDBusMessage &) {
            emit powerProfileChanged();
            emit operationFinished(QStringLiteral("setPowerProfile"), true, QString());
        },
        [this, profile, useFallback](const QDBusError &err) {
            if (!useFallback && isServiceUnavailableError(err)) {
                sendSetPowerProfile(profile, true);
                return;
            }
            const QString msgText = LerpDBus::formatError(
                err, QStringLiteral("The power profile could not be changed."));
            qCInfo(lcPowerBridge) << "setPowerProfile failed:" << msgText;
            emit operationFinished(QStringLiteral("setPowerProfile"), false, msgText);
        },
        kMutationTimeoutMs);
}

void PowerBridge::ensureSubscribed()
{
    QDBusConnection bus = powerBus();
    if (!bus.isConnected())
        return;
    const QString busName = bus.name();
    if (m_subscribedBusName != busName) {
        m_subscribedBusName = busName;
        m_upowerSubscribed = false;

        for (const ProfileEndpoint &ep : {kPrimaryEndpoint, kFallbackEndpoint}) {
            bus.connect(
                QString::fromLatin1(ep.service),
                QString::fromLatin1(ep.path),
                QString::fromLatin1(kPropsInterface),
                QStringLiteral("PropertiesChanged"),
                this,
                SLOT(onPowerProfilePropertiesChanged(QString, QVariantMap, QStringList)));
        }
    }

    if (!m_upowerSubscribed) {
        m_upowerSubscribed = true;
        const QString upowerSvc = QString::fromLatin1(kUPowerService);
        const QString upowerPath = QStringLiteral("/org/freedesktop/UPower");
        bus.connect(
            upowerSvc,
            upowerPath,
            upowerSvc,
            QStringLiteral("DeviceAdded"),
            this,
            SLOT(onUPowerDeviceEvent(QDBusObjectPath)));
        bus.connect(
            upowerSvc,
            upowerPath,
            upowerSvc,
            QStringLiteral("DeviceRemoved"),
            this,
            SLOT(onUPowerDeviceEvent(QDBusObjectPath)));
        bus.connect(
            upowerSvc,
            QString(),
            QString::fromLatin1(kPropsInterface),
            QStringLiteral("PropertiesChanged"),
            this,
            SLOT(onUPowerPropertiesChanged(QString, QVariantMap, QStringList)));
    }
}

void PowerBridge::onPowerProfilePropertiesChanged(const QString &interfaceName,
                                                  const QVariantMap &changed,
                                                  const QStringList &invalidated)
{
    if (interfaceName != QLatin1String(kPrimaryEndpoint.interface)
        && interfaceName != QLatin1String(kFallbackEndpoint.interface)) {
        return;
    }
    if (changed.contains(QStringLiteral("ActiveProfile"))
        || changed.contains(QStringLiteral("Profiles"))
        || invalidated.contains(QStringLiteral("ActiveProfile"))
        || invalidated.contains(QStringLiteral("Profiles"))) {
        emit powerProfileChanged();
    }
}

void PowerBridge::onUPowerDeviceEvent(const QDBusObjectPath &devicePath)
{
    if (devicePath.path().isEmpty())
        return;
    emit batteryChanged();
}

void PowerBridge::onUPowerPropertiesChanged(const QString &interfaceName,
                                            const QVariantMap &changed,
                                            const QStringList &invalidated)
{
    if (interfaceName != QLatin1String(kUPowerDeviceInterface))
        return;
    if (changed.isEmpty() && invalidated.isEmpty())
        return;
    emit batteryChanged();
}
