#include "PortalDialogs.h"
#include "DBusHelpers.h"
#include "PosixHelpers.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#ifdef LERP_HAVE_GIO
#undef signals
#undef slots
#include <gio/gio.h>
#ifdef LERP_HAVE_GIO_UNIX
#include <gio/gdesktopappinfo.h>
#endif
#endif

Q_LOGGING_CATEGORY(lcPortalDialogs, "lerp.portal.dialogs", QtInfoMsg)

namespace {

constexpr auto kDefaultService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kChooserIface = "org.freedesktop.portal.FileChooser";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";
constexpr auto kResponseSignal = "Response";
constexpr int kOpenFileCallTimeoutMs = 5000;
constexpr qsizetype kMaxDesktopFileBytes = 256 * 1024;
constexpr qsizetype kMaxMimeCacheBytes = 4 * 1024 * 1024;

QString portalServiceName()
{
    const QString override = qEnvironmentVariable("LERP_PORTAL_SERVICE");
    return override.isEmpty() ? QString::fromLatin1(kDefaultService) : override;
}

QString expectedRequestPath(const QDBusConnection &bus, const QString &token)
{
    QString sender = bus.baseService();
    if (sender.startsWith(QLatin1Char(':')))
        sender.remove(0, 1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    if (sender.isEmpty())
        return {};
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
}

QVariantMap unpackVariantMap(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QVariantMap map;
        value.value<QDBusArgument>() >> map;
        return map;
    }
    return value.toMap();
}

QStringList unpackStringList(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QStringList list;
        value.value<QDBusArgument>() >> list;
        return list;
    }
    return value.toStringList();
}

QStringList applicationDirs()
{
    QStringList dirs;
    dirs.append(LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share"))
                + QStringLiteral("/applications"));
    const QString xdgDirs = qEnvironmentVariable("XDG_DATA_DIRS");
    const QString rawDirs =
        xdgDirs.isEmpty() ? QStringLiteral("/usr/local/share:/usr/share") : xdgDirs;
    for (const QString &d : rawDirs.split(QLatin1Char(':'), Qt::SkipEmptyParts))
        dirs.append(d + QStringLiteral("/applications"));
    return dirs;
}

QString findDesktopFile(const QString &id)
{
    if (id.isEmpty() || LerpPosix::hasParentTraversalSegment(id) || id.contains(QLatin1Char('/')))
        return {};

    const QStringList dirs = applicationDirs();
    for (const QString &dir : dirs) {
        const QString cand = dir + QLatin1Char('/') + id;
        if (QFileInfo(cand).isFile())
            return cand;
    }
    if (id.contains(QLatin1Char('-'))) {
        QString slashed = id;
        slashed.replace(QLatin1Char('-'), QLatin1Char('/'));
        for (const QString &dir : dirs) {
            const QString cand = dir + QLatin1Char('/') + slashed;
            if (QFileInfo(cand).isFile())
                return cand;
        }
    }
    return {};
}

QString firstExecBinary(const QString &execLine)
{
    static const QRegularExpression kEnvAssign(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*="));
    const QStringList tokens = execLine.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    for (QString tok : tokens) {
        if ((tok.startsWith(QLatin1Char('"')) && tok.endsWith(QLatin1Char('"')))
            || (tok.startsWith(QLatin1Char('\'')) && tok.endsWith(QLatin1Char('\'')))) {
            if (tok.size() >= 2)
                tok = tok.mid(1, tok.size() - 2);
            else
                tok.clear();
        }
        if (tok.isEmpty() || tok == QLatin1String("env"))
            continue;
        if (kEnvAssign.match(tok).hasMatch())
            continue;
        const qsizetype slash = tok.lastIndexOf(QLatin1Char('/'));
        return slash >= 0 ? tok.mid(slash + 1) : tok;
    }
    return {};
}

const QSet<QString> &terminalCommandBlacklist()
{
    static const QSet<QString> kBlacklist = {
        QStringLiteral("kitty"),          QStringLiteral("alacritty"),
        QStringLiteral("foot"),           QStringLiteral("footclient"),
        QStringLiteral("wezterm"),        QStringLiteral("wezterm-gui"),
        QStringLiteral("ghostty"),        QStringLiteral("konsole"),
        QStringLiteral("xterm"),          QStringLiteral("urxvt"),
        QStringLiteral("rxvt"),           QStringLiteral("terminator"),
        QStringLiteral("tilix"),          QStringLiteral("ptyxis"),
        QStringLiteral("gnome-terminal"), QStringLiteral("xfce4-terminal"),
        QStringLiteral("st"),             QStringLiteral("ranger"),
        QStringLiteral("yazi"),           QStringLiteral("nnn"),
        QStringLiteral("lf"),             QStringLiteral("mc"),
        QStringLiteral("vifm"),
    };
    return kBlacklist;
}

bool launchDesktopForPath(const QString &desktopFilePath, const QString &targetPath)
{
#if defined(LERP_HAVE_GIO) && defined(LERP_HAVE_GIO_UNIX)
    const QByteArray nativeDesktop = QFile::encodeName(desktopFilePath);
    GDesktopAppInfo *appInfo = g_desktop_app_info_new_from_filename(nativeDesktop.constData());
    if (!appInfo)
        return false;

    bool ok = false;
    if (targetPath.isEmpty()) {
        ok = g_app_info_launch(G_APP_INFO(appInfo), nullptr, nullptr, nullptr) != FALSE;
    } else {
        const QByteArray uri = QUrl::fromLocalFile(targetPath).toEncoded();
        GList uris{};
        uris.data = const_cast<char *>(uri.constData());
        uris.next = nullptr;
        uris.prev = nullptr;
        ok = g_app_info_launch_uris(G_APP_INFO(appInfo), &uris, nullptr, nullptr) != FALSE;
    }
    g_object_unref(appInfo);
    return ok;
#else
    Q_UNUSED(desktopFilePath)
    Q_UNUSED(targetPath)
    return false;
#endif
}

bool openUriWithSystem(const QString &localPath)
{
    const QUrl url = QUrl::fromLocalFile(localPath);
#ifdef LERP_HAVE_GIO
    const QByteArray uriBytes = url.toEncoded();
    if (!uriBytes.isEmpty()
        && g_app_info_launch_default_for_uri(uriBytes.constData(), nullptr, nullptr) != FALSE) {
        return true;
    }
#endif
    return QDesktopServices::openUrl(url);
}

QString defaultDirectoryDesktopId()
{
#ifdef LERP_HAVE_GIO
    GAppInfo *def = g_app_info_get_default_for_type("inode/directory", FALSE);
    if (def) {
        const char *rawId = g_app_info_get_id(def);
        const QString id = rawId ? QString::fromUtf8(rawId) : QString();
        g_object_unref(def);
        if (!id.isEmpty())
            return id;
    }
#endif
    return {};
}

} // namespace

PortalDialogs::PortalDialogs(QObject *parent)
    : QObject(parent)
{
}

PortalDialogs::~PortalDialogs()
{
    const auto pending = m_pending;
    m_pending.clear();
    m_pathToId.clear();
    for (const PendingRequest &req : pending)
        unsubscribe(req);
}

bool PortalDialogs::isNonTerminalDesktopEntry(const QString &desktopFilePath, bool requireFileManager)
{
    // Follow symlinks and allow root-owned system entries under $XDG_DATA_DIRS.
    const auto raw = LerpPosix::readFileBounded(desktopFilePath, kMaxDesktopFileBytes, true, false);
    if (!raw.has_value())
        return false;

    bool inEntry = false;
    bool isTerminal = false;
    bool hasFileManager = false;
    QString execLine;

    const QString text = QString::fromUtf8(*raw);
    for (QString line : text.split(QLatin1Char('\n'))) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#')))
            continue;
        if (trimmed == QLatin1String("[Desktop Entry]")) {
            inEntry = true;
            continue;
        }
        if (trimmed.startsWith(QLatin1Char('['))) {
            if (inEntry)
                break;
            continue;
        }
        if (!inEntry)
            continue;

        const qsizetype eq = trimmed.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = trimmed.left(eq).trimmed();
        const QString val = trimmed.mid(eq + 1).trimmed();

        if (key == QLatin1String("Terminal")) {
            if (val.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0 || val == QLatin1String("1"))
                isTerminal = true;
        } else if (key == QLatin1String("Categories")) {
            for (const QString &cat : val.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const QString c = cat.trimmed();
                if (c == QLatin1String("TerminalEmulator"))
                    isTerminal = true;
                else if (c == QLatin1String("FileManager"))
                    hasFileManager = true;
            }
        } else if (key == QLatin1String("Exec")) {
            execLine = val;
        }
    }

    if (isTerminal)
        return false;
    if (requireFileManager && !hasFileManager)
        return false;

    if (!execLine.isEmpty()) {
        const QString bin = firstExecBinary(execLine);
        if (!bin.isEmpty() && terminalCommandBlacklist().contains(bin))
            return false;
    }
    return true;
}

bool PortalDialogs::isTrustedDesktopFile(const QString &desktopFilePath)
{
    if (desktopFilePath.isEmpty())
        return false;

    const QFileInfo fi(desktopFilePath);
    if (!fi.isFile())
        return false;
    if (fi.isExecutable())
        return true;

#ifdef LERP_HAVE_GIO
    const QByteArray nativePath = QFile::encodeName(fi.absoluteFilePath());
    GFile *gf = g_file_new_for_path(nativePath.constData());
    if (gf) {
        GFileInfo *info = g_file_query_info(gf, "metadata::trusted", G_FILE_QUERY_INFO_NONE, nullptr, nullptr);
        bool trusted = false;
        if (info) {
            const char *val = g_file_info_get_attribute_string(info, "metadata::trusted");
            trusted = val && qstrcmp(val, "true") == 0;
            g_object_unref(info);
        }
        g_object_unref(gf);
        if (trusted)
            return true;
    }
#endif
    return false;
}

bool PortalDialogs::openFolder(const QString &dir)
{
    if (dir.isEmpty())
        return false;

    const QFileInfo info(dir);
    if (!info.isDir()) {
        qCInfo(lcPortalDialogs) << "openFolder: not a directory:" << dir;
        return false;
    }
    const QString targetDir = info.absoluteFilePath();

    const QString defaultId = defaultDirectoryDesktopId();
    if (!defaultId.isEmpty()) {
        const QString desktopPath = findDesktopFile(defaultId);
        if (!desktopPath.isEmpty()
            && isNonTerminalDesktopEntry(desktopPath, false)
            && launchDesktopForPath(desktopPath, targetDir)) {
            return true;
        }
    }

    for (const QString &appDir : applicationDirs()) {
        const QString cachePath = appDir + QStringLiteral("/mimeinfo.cache");
        const auto cacheRaw = LerpPosix::readFileBounded(cachePath, kMaxMimeCacheBytes, true, false);
        if (!cacheRaw.has_value())
            continue;

        const QString text = QString::fromUtf8(*cacheRaw);
        for (const QString &line : text.split(QLatin1Char('\n'))) {
            if (!line.startsWith(QLatin1String("inode/directory=")))
                continue;
            const QString handlers = line.mid(16);
            for (const QString &id : handlers.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const QString desktopPath = findDesktopFile(id.trimmed());
                if (!desktopPath.isEmpty()
                    && isNonTerminalDesktopEntry(desktopPath, true)
                    && launchDesktopForPath(desktopPath, targetDir)) {
                    return true;
                }
            }
            break;
        }
    }

    static constexpr const char *kFileManagers[] = {
        "dolphin", "nautilus", "thunar", "nemo", "pcmanfm-qt", "pcmanfm", "caja", "spacefm",
    };
    for (const char *fm : kFileManagers) {
        const QString exe = QStandardPaths::findExecutable(QString::fromLatin1(fm));
        if (!exe.isEmpty() && QProcess::startDetached(exe, {targetDir}))
            return true;
    }

    if (openUriWithSystem(targetDir))
        return true;

    qCInfo(lcPortalDialogs) << "openFolder: no graphical file manager found for" << targetDir;
    return false;
}

bool PortalDialogs::openPath(const QString &path)
{
    if (path.isEmpty())
        return false;

    const QFileInfo fi(path);
    if (!fi.exists()) {
        LerpDBus::sendDesktopNotification(QStringLiteral("Can't open"),
                                          path + QStringLiteral(" no longer exists"));
        return false;
    }

    if (fi.isDir()) {
        if (!openFolder(path)) {
            LerpDBus::sendDesktopNotification(QStringLiteral("Can't open folder"), path);
            return false;
        }
        return true;
    }

    const QString lower = path.toLower();
    if (lower.endsWith(QLatin1String(".appimage"))) {
        if (fi.isExecutable()) {
            const QString absPath = fi.absoluteFilePath();
            QProcess proc;
            proc.setProgram(absPath);
            proc.setWorkingDirectory(fi.absolutePath());
            if (QStandardPaths::findExecutable(QStringLiteral("fusermount3")).isEmpty()
                && QStandardPaths::findExecutable(QStringLiteral("fusermount")).isEmpty()) {
                QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
                env.insert(QStringLiteral("APPIMAGE_EXTRACT_AND_RUN"), QStringLiteral("1"));
                proc.setProcessEnvironment(env);
            }
            if (proc.startDetached())
                return true;
            LerpDBus::sendDesktopNotification(QStringLiteral("Can't run AppImage"),
                                              path + QStringLiteral(" exited unexpectedly"));
            return false;
        }
        if (openUriWithSystem(fi.absoluteFilePath()))
            return true;
        LerpDBus::sendDesktopNotification(QStringLiteral("Can't run AppImage"),
                                          path + QStringLiteral(" is not marked executable"));
        return false;
    }

    if (lower.endsWith(QLatin1String(".desktop"))) {
        if (isTrustedDesktopFile(path)) {
            if (launchDesktopForPath(fi.absoluteFilePath(), {}))
                return true;
            LerpDBus::sendDesktopNotification(QStringLiteral("Can't launch"), path);
            return false;
        }
    }

    const QString absPath = fi.absoluteFilePath();
    if (openUriWithSystem(absPath))
        return true;

    if (openFolder(fi.absolutePath())) {
        LerpDBus::sendDesktopNotification(QStringLiteral("No app found for this file"),
                                          QStringLiteral("Opened its folder instead"));
        return true;
    }

    LerpDBus::sendDesktopNotification(QStringLiteral("Can't open"), path);
    return false;
}

QString PortalDialogs::localPathFromPortalResults(uint response, const QVariantMap &results,
                                                  bool *ok)
{
    if (ok)
        *ok = false;
    if (response != 0)
        return {};

    const QStringList uris = unpackStringList(results.value(QStringLiteral("uris")));
    if (uris.isEmpty())
        return {};

    const QString first = uris.first();
    const QUrl url(first);
    QString path;
    if (url.isLocalFile())
        path = url.toLocalFile();
    else if (first.startsWith(QLatin1Char('/')))
        path = first;

    if (path.isEmpty())
        return {};
    if (ok)
        *ok = true;
    return path;
}

int PortalDialogs::pickFolder(const QString &title, const QString &startDir)
{
    int id = ++m_nextId;
    if (id <= 0) {
        m_nextId = 1;
        id = 1;
    }

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCInfo(lcPortalDialogs) << "session bus unavailable for pickFolder";
        QTimer::singleShot(0, this, [this, id]() { emit folderPicked(id, {}, false); });
        return id;
    }

    const QString service = portalServiceName();
    ensureServiceWatcher(service);
    const QString token =
        QStringLiteral("lerp_pick_%1_%2").arg(QCoreApplication::applicationPid()).arg(id);
    const QString predictedPath = expectedRequestPath(bus, token);

    PendingRequest req;
    req.id = id;
    req.service = service;
    req.handlePath = predictedPath;
    m_pending.insert(id, req);

    if (!predictedPath.isEmpty()) {
        m_pathToId.insert(predictedPath, id);
        bus.connect(service, predictedPath, QString::fromLatin1(kRequestIface),
                    QString::fromLatin1(kResponseSignal), this,
                    SLOT(onRequestResponse(QDBusMessage)));
    }

    QVariantMap options;
    options.insert(QStringLiteral("directory"), true);
    options.insert(QStringLiteral("handle_token"), token);
    if (!startDir.isEmpty()) {
        QByteArray encoded = QFile::encodeName(QDir::cleanPath(startDir));
        if (!encoded.isEmpty()) {
            // xdg-desktop-portal requires a NUL-terminated byte array for current_folder.
            encoded.append('\0');
            options.insert(QStringLiteral("current_folder"), encoded);
        }
    }

    QDBusMessage call = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kPortalPath),
        QString::fromLatin1(kChooserIface), QStringLiteral("OpenFile"));
    call << QString() << title << options;

    auto *watcher =
        new QDBusPendingCallWatcher(bus.asyncCall(call, kOpenFileCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, id](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (!m_pending.contains(id))
                    return;

                if (reply.type() != QDBusMessage::ReplyMessage) {
                    qCInfo(lcPortalDialogs) << "FileChooser.OpenFile failed:"
                                            << reply.errorName() << reply.errorMessage();
                    finishRequest(id, {}, false);
                    return;
                }

                const QString actualPath =
                    reply.arguments().value(0).value<QDBusObjectPath>().path();
                if (actualPath.isEmpty()) {
                    finishRequest(id, {}, false);
                    return;
                }

                PendingRequest &current = m_pending[id];
                if (current.handlePath != actualPath) {
                    unsubscribe(current);
                    m_pathToId.remove(current.handlePath);
                    current.handlePath = actualPath;
                    m_pathToId.insert(actualPath, id);
                    QDBusConnection::sessionBus().connect(
                        current.service, actualPath, QString::fromLatin1(kRequestIface),
                        QString::fromLatin1(kResponseSignal), this,
                        SLOT(onRequestResponse(QDBusMessage)));
                }
            });

    return id;
}

void PortalDialogs::onRequestResponse(const QDBusMessage &message)
{
    const QString path = message.path();
    const auto it = m_pathToId.constFind(path);
    if (it == m_pathToId.constEnd())
        return;

    const int id = it.value();
    const QList<QVariant> args = message.arguments();
    bool uintOk = false;
    const uint response = args.value(0).toUInt(&uintOk);
    if (!uintOk) {
        finishRequest(id, {}, false);
        return;
    }

    const QVariantMap results = unpackVariantMap(args.value(1));
    bool pickedOk = false;
    const QString localPath = localPathFromPortalResults(response, results, &pickedOk);
    finishRequest(id, localPath, pickedOk);
}

void PortalDialogs::ensureServiceWatcher(const QString &service)
{
    if (service.isEmpty())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    if (!m_serviceWatcher) {
        m_serviceWatcher = new QDBusServiceWatcher(
            service, bus, QDBusServiceWatcher::WatchForUnregistration, this);
        connect(m_serviceWatcher, &QDBusServiceWatcher::serviceUnregistered,
                this, &PortalDialogs::onPortalServiceUnregistered);
        return;
    }
    if (!m_serviceWatcher->watchedServices().contains(service))
        m_serviceWatcher->addWatchedService(service);
}

void PortalDialogs::onPortalServiceUnregistered(const QString &service)
{
    QList<int> orphanedIds;
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it) {
        if (it.value().service == service)
            orphanedIds.append(it.key());
    }
    for (int id : orphanedIds)
        finishRequest(id, {}, false);
}

void PortalDialogs::unsubscribe(const PendingRequest &req)
{
    if (req.handlePath.isEmpty())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    bus.disconnect(req.service, req.handlePath, QString::fromLatin1(kRequestIface),
                   QString::fromLatin1(kResponseSignal), this,
                   SLOT(onRequestResponse(QDBusMessage)));
}

void PortalDialogs::finishRequest(int requestId, const QString &path, bool ok)
{
    if (!m_pending.contains(requestId))
        return;
    const PendingRequest req = m_pending.take(requestId);
    if (!req.handlePath.isEmpty() && m_pathToId.value(req.handlePath) == requestId)
        m_pathToId.remove(req.handlePath);
    unsubscribe(req);
    emit folderPicked(requestId, path, ok);
}
