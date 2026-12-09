#include "A11yBridge.h"
#include "DBusHelpers.h"
#include "GSettingsBridge.h"
#include "HyprIpcHelpers.h"
#include "PosixHelpers.h"

#include <QByteArrayList>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalSocket>
#include <QMetaObject>
#include <QPair>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <limits>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr qsizetype kMaxEnvFileBytes = 64 * 1024;
constexpr int kTtsVoiceQueryTimeoutMs = 1500;
constexpr int kSsipTimeoutMs = 1500;
constexpr qint64 kMaxSsipLineBytes = 16 * 1024;
constexpr qint64 kMaxSsipReplyBytes = 256 * 1024;
constexpr int kWlPasteTimeoutMs = 1500;
constexpr qint64 kMaxSelectionBytes = 256 * 1024;
constexpr int kMaxVoices = 12;

bool isValidHelperPath(const QString &path)
{
    if (path.isEmpty() || LerpDBus::hasControlChars(path)
        || !QDir::isAbsolutePath(path)
        || LerpPosix::hasParentTraversalSegment(path)) {
        return false;
    }
    const QFileInfo fi(QDir::cleanPath(path));
    return fi.fileName() == QLatin1String("a11y-hypr.sh") && fi.isFile();
}

bool isValidAssetsDir(const QString &path)
{
    if (path.isEmpty() || LerpDBus::hasControlChars(path)
        || !QDir::isAbsolutePath(path)
        || LerpPosix::hasParentTraversalSegment(path)) {
        return false;
    }
    return QFileInfo(QDir::cleanPath(path)).isDir();
}

QString lerpStateDir()
{
    return LerpPosix::xdgDir("XDG_STATE_HOME", QStringLiteral(".local/state"))
        + QStringLiteral("/lerp");
}

QString stateFilePath(const QString &fileName)
{
    return lerpStateDir() + QLatin1Char('/') + fileName;
}

QString envValueOrDefault(const QHash<QString, QString> &env, const QString &key,
                          const QString &fallback)
{
    const QString value = env.value(key);
    return value.isEmpty() ? fallback : value;
}

bool writeEnvValues(const QString &fileName, const QList<QPair<QString, QString>> &updates)
{
    if (updates.isEmpty())
        return true;

    QSet<QString> updatedKeys;
    for (const auto &pair : updates) {
        if (pair.first.isEmpty() || pair.first.contains(QLatin1Char('='))
            || LerpDBus::hasControlChars(pair.first) || LerpDBus::hasControlChars(pair.second)) {
            return false;
        }
        updatedKeys.insert(pair.first);
    }

    const QString path = stateFilePath(fileName);
    QStringList keptLines;
    if (const auto existingBytes = LerpPosix::readFileBoundedNoFollow(path, kMaxEnvFileBytes, true)) {
        const QString text = QString::fromUtf8(*existingBytes);
        const QStringList lines = text.split(QLatin1Char('\n'));
        for (QString line : lines) {
            if (line.endsWith(QLatin1Char('\r')))
                line.chop(1);
            if (line.isEmpty())
                continue;
            const qsizetype eq = line.indexOf(QLatin1Char('='));
            if (eq > 0 && updatedKeys.contains(line.left(eq)))
                continue;
            keptLines.append(line);
        }
    } else {
        struct stat st{};
        const QByteArray nativePath = QFile::encodeName(path);
        if (::lstat(nativePath.constData(), &st) == 0 || errno != ENOENT)
            return false;
    }

    for (const auto &pair : updates)
        keptLines.append(pair.first + QLatin1Char('=') + pair.second);

    QByteArray payload;
    for (const QString &line : keptLines) {
        payload.append(line.toUtf8());
        payload.append('\n');
    }

    constexpr QFileDevice::Permissions kMode0600 =
        QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    return LerpPosix::writeAtomicFile(path, payload, 0700, kMode0600);
}

bool isHyprAvailable()
{
    const auto reply = LerpHypr::request(QByteArrayLiteral("j/getoption cursor:zoom_factor"));
    if (!reply.has_value() || reply->isEmpty())
        return false;
    return QJsonDocument::fromJson(*reply).isObject();
}

QString shellQuote(const QString &arg)
{
    QString escaped = arg;
    escaped.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + escaped + QLatin1Char('\'');
}

QString resolveDefaultAssetsDir()
{
    const QString dataHome = LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share"));
    const QStringList candidates = {
        dataHome + QStringLiteral("/lerp/qml/LerpCore/assets"),
        QStringLiteral("/usr/share/lerp/qml/LerpCore/assets"),
        QStringLiteral("/opt/lerp/current/qml/LerpCore/assets"),
    };
    for (const QString &dir : candidates) {
        if (QFileInfo(dir).isDir())
            return dir;
    }
    return candidates.first();
}

QString resolveDefaultHelperPath()
{
    return resolveDefaultAssetsDir() + QStringLiteral("/a11y-hypr.sh");
}

QStringList defaultShortcutItems()
{
    return {
        QStringLiteral("screen-reader"),
        QStringLiteral("zoom"),
        QStringLiteral("invert"),
        QStringLiteral("sticky-keys"),
        QStringLiteral("slow-keys"),
        QStringLiteral("mouse-keys"),
        QStringLiteral("high-contrast"),
        QStringLiteral("reduce-transparency"),
        QStringLiteral("show-borders"),
        QStringLiteral("reduce-motion"),
        QStringLiteral("mono-audio"),
    };
}

QString readTrimmedSmallFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(256)).trimmed();
}

QList<pid_t> findOwnedPidsByComm(const QString &commName,
                                 const QString &procRoot = QStringLiteral("/proc"))
{
    QList<pid_t> pids;
    if (commName.isEmpty())
        return pids;

    const uid_t myUid = ::geteuid();
    QDir root(procRoot);
    const QStringList entries =
        root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);

    for (const QString &entry : entries) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok || pid <= 0 || pid > static_cast<qint64>(std::numeric_limits<pid_t>::max()))
            continue;

        const QString pidDir = procRoot + QLatin1Char('/') + entry;
        struct stat st{};
        const QByteArray nativeDir = QFile::encodeName(pidDir);
        if (::stat(nativeDir.constData(), &st) != 0 || st.st_uid != myUid)
            continue;

        if (readTrimmedSmallFile(pidDir + QStringLiteral("/comm")) == commName)
            pids.append(static_cast<pid_t>(pid));
    }
    return pids;
}

QString resolveSpeechdSocketPath()
{
    if (qEnvironmentVariableIsSet("LERP_SPEECHD_SOCKET")) {
        const QString overridePath = qEnvironmentVariable("LERP_SPEECHD_SOCKET");
        return LerpPosix::isOwnedSocketFile(overridePath) ? overridePath : QString();
    }

    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty() || !QDir::isAbsolutePath(runtimeDir))
        return {};

    const QString spdDir = QDir::cleanPath(runtimeDir) + QStringLiteral("/speech-dispatcher");
    struct stat dirSt{};
    const QByteArray nativeDir = QFile::encodeName(spdDir);
    if (::lstat(nativeDir.constData(), &dirSt) != 0
        || !S_ISDIR(dirSt.st_mode)
        || dirSt.st_uid != ::geteuid()) {
        return {};
    }

    const QString candidate = spdDir + QStringLiteral("/speechd.sock");
    return LerpPosix::isOwnedSocketFile(candidate) ? candidate : QString();
}

bool isSsipFinalLine(const QByteArray &line)
{
    return line.size() >= 4
        && line[0] >= '0' && line[0] <= '9'
        && line[1] >= '0' && line[1] <= '9'
        && line[2] >= '0' && line[2] <= '9'
        && line[3] == ' ';
}

bool ssipExchange(QLocalSocket &sock, const QByteArray &cmd,
                  QByteArrayList *linesOut = nullptr, int timeoutMs = kSsipTimeoutMs)
{
    if (linesOut)
        linesOut->clear();

    QElapsedTimer timer;
    timer.start();
    auto remainingMs = [&timer, timeoutMs]() -> int {
        const qint64 rem = static_cast<qint64>(timeoutMs) - timer.elapsed();
        return rem > 0 ? static_cast<int>(rem) : 0;
    };

    if (!cmd.isEmpty()) {
        if (sock.write(cmd) != cmd.size())
            return false;
        sock.flush();
        while (sock.bytesToWrite() > 0) {
            const int rem = remainingMs();
            if (rem <= 0 || !sock.waitForBytesWritten(rem))
                return false;
        }
    }

    qint64 totalBytes = 0;
    while (true) {
        while (sock.canReadLine()) {
            QByteArray line = sock.readLine(kMaxSsipLineBytes);
            totalBytes += line.size();
            if (totalBytes > kMaxSsipReplyBytes || !line.endsWith('\n'))
                return false;
            line.chop(1);
            if (line.endsWith('\r'))
                line.chop(1);
            if (linesOut)
                linesOut->append(line);
            if (isSsipFinalLine(line))
                return line[0] == '2';
        }

        if (sock.bytesAvailable() >= kMaxSsipLineBytes)
            return false;
        if (sock.state() == QLocalSocket::UnconnectedState)
            return false;

        const int rem = remainingMs();
        if (rem <= 0)
            return false;
        if (!sock.waitForReadyRead(rem)) {
            if (sock.canReadLine())
                continue;
            return false;
        }
    }
}

std::optional<QStringList> ssipListVoices(const QString &socketPath)
{
    if (socketPath.isEmpty())
        return std::nullopt;

    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(kSsipTimeoutMs))
        return std::nullopt;

    if (!ssipExchange(sock, QByteArrayLiteral("SET SELF CLIENT_NAME lerp:settings:a11y\r\n"))) {
        sock.abort();
        return std::nullopt;
    }

    QByteArrayList lines;
    const bool listed = ssipExchange(sock, QByteArrayLiteral("LIST SYNTHESIS_VOICES\r\n"), &lines);
    ssipExchange(sock, QByteArrayLiteral("QUIT\r\n"), nullptr, 250);
    sock.disconnectFromServer();

    if (!listed)
        return std::nullopt;

    QStringList voices;
    for (const QByteArray &line : std::as_const(lines)) {
        if (!line.startsWith("249-"))
            continue;
        const QByteArray body = line.mid(4);
        const qsizetype tab = body.indexOf('\t');
        const QString name =
            QString::fromUtf8(tab >= 0 ? body.left(tab) : body).trimmed();
        if (!name.isEmpty() && !LerpDBus::hasControlChars(name) && !voices.contains(name)) {
            voices.append(name);
            if (voices.size() >= kMaxVoices)
                break;
        }
    }
    return voices;
}

bool ssipSpeak(const QString &socketPath, const QString &text, int wpmRate, const QString &voice,
               QString *errorOut = nullptr)
{
    if (socketPath.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("Speech Dispatcher socket is unavailable.");
        return false;
    }

    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(kSsipTimeoutMs)) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to connect to Speech Dispatcher.");
        return false;
    }

    if (!ssipExchange(sock, QByteArrayLiteral("SET SELF CLIENT_NAME lerp:settings:a11y\r\n"))) {
        if (errorOut)
            *errorOut = QStringLiteral("Speech Dispatcher rejected CLIENT_NAME.");
        sock.abort();
        return false;
    }

    const int ssipRate = A11yBridge::mapWpmToSsipRate(wpmRate);
    const QByteArray rateCmd =
        QByteArrayLiteral("SET SELF RATE ") + QByteArray::number(ssipRate) + QByteArrayLiteral("\r\n");
    if (!ssipExchange(sock, rateCmd)) {
        if (errorOut)
            *errorOut = QStringLiteral("Speech Dispatcher rejected RATE.");
        sock.abort();
        return false;
    }

    if (!voice.isEmpty() && voice != QLatin1String("default")
        && !LerpDBus::hasControlChars(voice)) {
        QByteArrayList voiceLines;
        const QByteArray voiceCmd = QByteArrayLiteral("SET SELF SYNTHESIS_VOICE ")
            + voice.toUtf8() + QByteArrayLiteral("\r\n");
        if (!ssipExchange(sock, voiceCmd, &voiceLines)) {
            if (voiceLines.isEmpty() || !isSsipFinalLine(voiceLines.last())) {
                if (errorOut)
                    *errorOut = QStringLiteral("Speech Dispatcher connection lost.");
                sock.abort();
                return false;
            }
        }
    }

    QByteArrayList speakLines;
    if (!ssipExchange(sock, QByteArrayLiteral("SPEAK\r\n"), &speakLines)
        || speakLines.isEmpty()
        || !speakLines.last().startsWith("230 ")) {
        if (errorOut)
            *errorOut = QStringLiteral("Speech Dispatcher rejected SPEAK.");
        sock.abort();
        return false;
    }

    const QByteArray payload =
        A11yBridge::dotStuffSsipText(text) + QByteArrayLiteral("\r\n.\r\n");
    QByteArrayList dataLines;
    if (!ssipExchange(sock, payload, &dataLines)
        || dataLines.isEmpty()
        || !dataLines.last().startsWith("225 ")) {
        if (errorOut)
            *errorOut = QStringLiteral("Speech Dispatcher failed to queue speech.");
        sock.abort();
        return false;
    }

    ssipExchange(sock, QByteArrayLiteral("QUIT\r\n"), nullptr, 250);
    sock.disconnectFromServer();
    return true;
}

QString runWlPaste(const QString &wlPasteBin, const QStringList &args)
{
    QProcess proc;
    proc.start(wlPasteBin, args);
    if (!proc.waitForStarted(kWlPasteTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(100);
        return {};
    }

    QElapsedTimer timer;
    timer.start();
    auto remainingMs = [&timer]() -> int {
        const qint64 rem = static_cast<qint64>(kWlPasteTimeoutMs) - timer.elapsed();
        return rem > 0 ? static_cast<int>(rem) : 0;
    };

    QByteArray out;
    bool exceeded = false;

    auto drain = [&]() {
        while (proc.bytesAvailable() > 0) {
            const qint64 room = kMaxSelectionBytes - out.size();
            if (room <= 0) {
                if (!proc.read(1).isEmpty()) {
                    exceeded = true;
                    proc.kill();
                    return;
                }
                break;
            }
            const QByteArray chunk = proc.read(room + 1);
            if (chunk.isEmpty())
                break;
            if (out.size() + chunk.size() > kMaxSelectionBytes) {
                out.append(chunk.constData(), static_cast<qsizetype>(room));
                exceeded = true;
                proc.kill();
                return;
            }
            out.append(chunk);
        }
    };

    while (proc.state() != QProcess::NotRunning) {
        drain();
        if (exceeded)
            break;
        const int rem = remainingMs();
        if (rem <= 0) {
            proc.kill();
            proc.waitForFinished(100);
            return {};
        }
        if (!proc.waitForReadyRead(rem)) {
            drain();
            if (exceeded)
                break;
            if (proc.state() != QProcess::NotRunning) {
                const int finishRem = remainingMs();
                if (finishRem <= 0 || !proc.waitForFinished(finishRem)) {
                    proc.kill();
                    proc.waitForFinished(100);
                    return {};
                }
            }
            break;
        }
    }

    if (exceeded) {
        proc.waitForFinished(100);
        return QString::fromUtf8(out);
    }

    drain();
    if (exceeded) {
        proc.waitForFinished(100);
        return QString::fromUtf8(out);
    }

    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};
    return QString::fromUtf8(out);
}

QString readWaylandSelection(const QStringList &pathDirs)
{
    const QString wlPasteBin = QStandardPaths::findExecutable(QStringLiteral("wl-paste"), pathDirs);
    if (wlPasteBin.isEmpty())
        return {};

    QString text = runWlPaste(wlPasteBin,
                              {QStringLiteral("--primary"), QStringLiteral("--no-newline"),
                               QStringLiteral("--type"), QStringLiteral("text/plain")});
    if (text.trimmed().isEmpty()) {
        text = runWlPaste(wlPasteBin,
                          {QStringLiteral("--no-newline"), QStringLiteral("--type"),
                           QStringLiteral("text/plain")});
    }
    return text.trimmed().isEmpty() ? QString() : text;
}

QString stripNuls(const QString &text)
{
    if (!text.contains(QChar::Null))
        return text;
    QString cleaned;
    cleaned.reserve(text.size());
    for (QChar ch : text) {
        if (ch != QChar::Null)
            cleaned.append(ch);
    }
    return cleaned;
}

QStringList querySpdVoices(const QString &spdBin)
{
    QProcess proc;
    proc.start(spdBin, {QStringLiteral("-L")});
    if (!proc.waitForFinished(kTtsVoiceQueryTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(100);
        return {};
    }

    QStringList voices;
    const QStringList lines =
        QString::fromUtf8(proc.readAllStandardOutput()).split(QLatin1Char('\n'));
    for (qsizetype i = 1; i < lines.size() && voices.size() < kMaxVoices; ++i) {
        const QStringList parts =
            lines.at(i).trimmed().split(QRegularExpression(QStringLiteral("\\s+")),
                                        Qt::SkipEmptyParts);
        if (!parts.isEmpty() && !voices.contains(parts.first()))
            voices.append(parts.first());
    }
    return voices;
}

QStringList queryEspeakVoicesCliFallback(const QString &espeakBin)
{
    QProcess proc;
    proc.start(espeakBin, {QStringLiteral("--voices=en")});
    if (!proc.waitForFinished(kTtsVoiceQueryTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(100);
        return {};
    }

    QStringList voices;
    const QStringList lines =
        QString::fromUtf8(proc.readAllStandardOutput()).split(QLatin1Char('\n'));
    for (qsizetype i = 1; i < lines.size() && voices.size() < kMaxVoices; ++i) {
        const QStringList parts =
            lines.at(i).trimmed().split(QRegularExpression(QStringLiteral("\\s+")),
                                        Qt::SkipEmptyParts);
        if (parts.size() >= 2 && parts.at(1) != QLatin1String("variant")) {
            const QString lang = parts.at(1).toLower();
            if (!voices.contains(lang))
                voices.append(lang);
        }
    }
    return voices;
}

std::optional<QByteArray> hyprRequestWithSocket(const QString &sockPath,
                                                const QByteArray &command,
                                                int timeoutMs = LerpHypr::kDefaultIpcTimeoutMs)
{
    if (sockPath.isEmpty())
        return std::nullopt;

    QLocalSocket sock;
    QElapsedTimer timer;
    timer.start();

    sock.connectToServer(sockPath);
    if (!sock.waitForConnected(timeoutMs))
        return std::nullopt;

    if (sock.write(command) != command.size())
        return std::nullopt;
    const int writeRem = std::max(1, timeoutMs - static_cast<int>(timer.elapsed()));
    if (!sock.waitForBytesWritten(writeRem))
        return std::nullopt;

    QByteArray reply;
    while (reply.size() < LerpHypr::kMaxIpcReplyBytes) {
        if (sock.bytesAvailable() > 0) {
            const qsizetype room = LerpHypr::kMaxIpcReplyBytes - reply.size();
            reply.append(sock.read(room));
            if (reply.size() >= LerpHypr::kMaxIpcReplyBytes)
                break;
        }
        if (sock.state() == QLocalSocket::UnconnectedState)
            break;
        const int rem = timeoutMs - static_cast<int>(timer.elapsed());
        if (rem <= 0)
            break;
        sock.waitForReadyRead(std::min(rem, 50));
    }
    if (sock.bytesAvailable() > 0 && reply.size() < LerpHypr::kMaxIpcReplyBytes)
        reply.append(sock.read(LerpHypr::kMaxIpcReplyBytes - reply.size()));

    sock.disconnectFromServer();
    return reply;
}

QVariantMap buildHyprStatus(const QString &a11yEnvPath, const QString &hyprSocketPath)
{
    const QHash<QString, QString> env = A11yBridge::parseEnvFile(a11yEnvPath);

    const bool zoomKbd = envValueOrDefault(env, QStringLiteral("zoom_kbd"), QStringLiteral("0"))
        == QLatin1String("1");
    const bool zoomScroll =
        envValueOrDefault(env, QStringLiteral("zoom_scroll"), QStringLiteral("0"))
        == QLatin1String("1");
    const QString zoomMod =
        envValueOrDefault(env, QStringLiteral("zoom_mod"), QStringLiteral("CTRL"));
    QString invertMode =
        envValueOrDefault(env, QStringLiteral("invert_mode"), QStringLiteral("smart"));
    bool invert =
        envValueOrDefault(env, QStringLiteral("invert"), QStringLiteral("0"))
        == QLatin1String("1");
    bool showBorders =
        envValueOrDefault(env, QStringLiteral("show_borders"), QStringLiteral("0"))
        == QLatin1String("1");

    bool cursorSizeOk = false;
    int cursorSize = GSettingsBridge::readKey(QStringLiteral("org.gnome.desktop.interface"),
                                              QStringLiteral("cursor-size"), 24)
                         .toInt(&cursorSizeOk);
    if (!cursorSizeOk || cursorSize <= 0)
        cursorSize = 24;
    QString cursorTheme = GSettingsBridge::readKey(QStringLiteral("org.gnome.desktop.interface"),
                                                   QStringLiteral("cursor-theme"),
                                                   QStringLiteral("Adwaita"))
                              .toString()
                              .trimmed();
    if (cursorTheme.isEmpty())
        cursorTheme = QStringLiteral("Adwaita");

    bool hypr = false;
    double zoom = 1.0;
    bool zoomRigid =
        envValueOrDefault(env, QStringLiteral("zoom_rigid"), QStringLiteral("0"))
        == QLatin1String("1");
    QString shader;
    int borderSize = 1;

    const auto zfReply =
        hyprRequestWithSocket(hyprSocketPath, QByteArrayLiteral("j/getoption cursor:zoom_factor"));
    if (zfReply.has_value() && QJsonDocument::fromJson(*zfReply).isObject()) {
        hypr = true;
        const QVariant zfVal = A11yBridge::parseHyprOptionJson(*zfReply, QStringLiteral("float"));
        if (zfVal.isValid()) {
            const double parsed = zfVal.toDouble();
            if (std::isfinite(parsed))
                zoom = parsed;
        }

        zoomRigid = false;
        const auto zrReply =
            hyprRequestWithSocket(hyprSocketPath, QByteArrayLiteral("j/getoption cursor:zoom_rigid"));
        if (zrReply.has_value()) {
            const QVariant zrVal = A11yBridge::parseHyprOptionJson(*zrReply, QStringLiteral("bool"));
            if (zrVal.isValid())
                zoomRigid = zrVal.toBool();
        }

        const auto shReply = hyprRequestWithSocket(
            hyprSocketPath, QByteArrayLiteral("j/getoption decoration:screen_shader"));
        if (shReply.has_value()) {
            const QVariant shVal = A11yBridge::parseHyprOptionJson(*shReply, QStringLiteral("str"));
            if (shVal.isValid())
                shader = shVal.toString();
        }

        const auto bsReply =
            hyprRequestWithSocket(hyprSocketPath, QByteArrayLiteral("j/getoption general:border_size"));
        if (bsReply.has_value()) {
            const QVariant bsVal = A11yBridge::parseHyprOptionJson(*bsReply, QStringLiteral("int"));
            if (bsVal.isValid())
                borderSize = bsVal.toInt();
        }

        if (shader.endsWith(QLatin1String("a11y-invert-smart.glsl"))) {
            invert = true;
            invertMode = QStringLiteral("smart");
        } else if (shader.endsWith(QLatin1String("a11y-invert.glsl"))) {
            invert = true;
            invertMode = QStringLiteral("classic");
        } else if (shader.isEmpty() || shader == QLatin1String("[[EMPTY]]")) {
            invert = false;
        }

        showBorders = (borderSize >= 2);
    }

    return {
        {QStringLiteral("hypr"), hypr},
        {QStringLiteral("zoom"), zoom},
        {QStringLiteral("zoomRigid"), zoomRigid},
        {QStringLiteral("shader"), shader},
        {QStringLiteral("borderSize"), borderSize},
        {QStringLiteral("zoomKbd"), zoomKbd},
        {QStringLiteral("zoomScroll"), zoomScroll},
        {QStringLiteral("zoomMod"), zoomMod},
        {QStringLiteral("invert"), invert},
        {QStringLiteral("invertMode"), invertMode},
        {QStringLiteral("showBorders"), showBorders},
        {QStringLiteral("cursorSize"), cursorSize},
        {QStringLiteral("cursorTheme"), cursorTheme},
    };
}

QVariantMap buildShortcutStatus(const QString &shortcutsEnvPath)
{
    const QHash<QString, QString> env = A11yBridge::parseEnvFile(shortcutsEnvPath);

    QStringList items;
    if (env.contains(QStringLiteral("items"))) {
        const QString raw = env.value(QStringLiteral("items"));
        if (!raw.isEmpty())
            items = raw.split(QLatin1Char(','), Qt::SkipEmptyParts);
    } else {
        items = defaultShortcutItems();
    }

    const bool speak =
        envValueOrDefault(env, QStringLiteral("speak"), QStringLiteral("0"))
        == QLatin1String("1");

    return {
        {QStringLiteral("items"), items},
        {QStringLiteral("speak"), speak},
    };
}

struct SpeechContext
{
    QString speechEnvPath;
    QString speechdSocket;
    QStringList pathDirs;
};

SpeechContext captureSpeechContext()
{
    return {
        stateFilePath(QStringLiteral("a11y-speech.env")),
        resolveSpeechdSocketPath(),
        qEnvironmentVariable("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts),
    };
}

QVariantMap buildSpeechStatus(const SpeechContext &ctx)
{
    const QString orcaBin = QStandardPaths::findExecutable(QStringLiteral("orca"), ctx.pathDirs);
    const QString spdBin = QStandardPaths::findExecutable(QStringLiteral("spd-say"), ctx.pathDirs);
    const QString espeakBin = QStandardPaths::findExecutable(QStringLiteral("espeak-ng"), ctx.pathDirs);

    const bool hasOrca = !orcaBin.isEmpty();
    const bool orcaRunning = hasOrca && !findOwnedPidsByComm(QStringLiteral("orca")).isEmpty();
    const std::optional<QStringList> ssipVoices = ssipListVoices(ctx.speechdSocket);
    const bool hasSsip = ssipVoices.has_value();
    const bool hasSpd = hasSsip || !spdBin.isEmpty();
    const bool hasEspeak = !espeakBin.isEmpty();

    bool screenReader =
        GSettingsBridge::readKey(QStringLiteral("org.gnome.desktop.a11y.applications"),
                                 QStringLiteral("screen-reader-enabled"), false)
            .toBool();
    if (orcaRunning)
        screenReader = true;

    QString engine;
    QStringList voices;
    if (hasSpd) {
        engine = QStringLiteral("speech-dispatcher");
        if (hasSsip) {
            voices = *ssipVoices;
        } else if (!spdBin.isEmpty()) {
            voices = querySpdVoices(spdBin);
        }
    } else if (hasEspeak) {
        engine = QStringLiteral("espeak-ng");
        voices = A11yBridge::parseEspeakLangDir(QStringLiteral("/usr/share/espeak-ng-data/lang/gmw"));
        if (voices.isEmpty()) {
            voices = A11yBridge::parseEspeakLangDir(
                QStringLiteral("/usr/lib/x86_64-linux-gnu/espeak-ng-data/lang/gmw"));
        }
        if (voices.isEmpty())
            voices = queryEspeakVoicesCliFallback(espeakBin);
    }
    if (voices.isEmpty())
        voices = {QStringLiteral("default")};

    const QHash<QString, QString> env = A11yBridge::parseEnvFile(ctx.speechEnvPath);
    const bool speakSelection =
        envValueOrDefault(env, QStringLiteral("speak_selection"), QStringLiteral("0"))
        == QLatin1String("1");

    int rate = 175;
    {
        bool ok = false;
        const int parsed =
            envValueOrDefault(env, QStringLiteral("rate"), QStringLiteral("175")).toInt(&ok);
        if (ok)
            rate = parsed;
    }

    const QString voice =
        envValueOrDefault(env, QStringLiteral("voice"), QStringLiteral("default"));

    return {
        {QStringLiteral("hasOrca"), hasOrca},
        {QStringLiteral("orcaRunning"), orcaRunning},
        {QStringLiteral("screenReader"), screenReader},
        {QStringLiteral("hasSpd"), hasSpd},
        {QStringLiteral("hasEspeak"), hasEspeak},
        {QStringLiteral("engine"), engine},
        {QStringLiteral("voices"), voices},
        {QStringLiteral("speakSelection"), speakSelection},
        {QStringLiteral("rate"), rate},
        {QStringLiteral("voice"), voice},
    };
}

} // namespace

A11yBridge::A11yBridge(QObject *parent)
    : QObject(parent)
{
}

A11yBridge::~A11yBridge()
{
    m_async.cancelAll();
    for (const QPointer<QThread> &worker : std::as_const(m_workers)) {
        if (worker && worker->isRunning())
            worker->wait();
    }
}

void A11yBridge::cancelPending()
{
    m_async.cancelAll();
}

int A11yBridge::mapWpmToSsipRate(int wpm)
{
    const qint64 scaled = (static_cast<qint64>(wpm) - 175) * 100 / 145;
    return static_cast<int>(std::clamp<qint64>(scaled, -100, 100));
}

QByteArray A11yBridge::dotStuffSsipText(const QString &text)
{
    const QByteArray utf8 = text.toUtf8();
    QByteArray out;
    out.reserve(utf8.size() + 16);

    bool atLineStart = true;
    bool prevWasCr = false;
    for (qsizetype i = 0; i < utf8.size(); ++i) {
        const char ch = utf8.at(i);
        if (ch == '\0')
            continue;

        if (ch == '\r') {
            out.append("\r\n");
            atLineStart = true;
            prevWasCr = true;
            continue;
        }
        if (ch == '\n') {
            if (!prevWasCr) {
                out.append("\r\n");
                atLineStart = true;
            }
            prevWasCr = false;
            continue;
        }

        prevWasCr = false;
        if (atLineStart && ch == '.')
            out.append('.');
        out.append(ch);
        atLineStart = false;
    }
    return out;
}

QHash<QString, QString> A11yBridge::parseEnvFile(const QString &path)
{
    QHash<QString, QString> out;
    const auto bytes = LerpPosix::readFileBoundedNoFollow(path, kMaxEnvFileBytes);
    if (!bytes.has_value())
        return out;

    const QString text = QString::fromUtf8(*bytes);
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (QString line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        out.insert(line.left(eq), line.mid(eq + 1));
    }
    return out;
}

QVariant A11yBridge::parseHyprOptionJson(const QByteArray &json, const QString &field)
{
    if (json.isEmpty())
        return {};

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};

    const QJsonObject obj = doc.object();
    if (field == QLatin1String("bool")) {
        const QJsonValue boolVal = obj.value(QStringLiteral("bool"));
        if (boolVal.isBool())
            return boolVal.toBool();
        const QJsonValue intVal = obj.value(QStringLiteral("int"));
        if (intVal.isDouble())
            return intVal.toInt() != 0;
        return {};
    }
    if (field == QLatin1String("float")) {
        const QJsonValue floatVal = obj.value(QStringLiteral("float"));
        if (floatVal.isDouble())
            return floatVal.toDouble();
        return {};
    }
    if (field == QLatin1String("int")) {
        const QJsonValue intVal = obj.value(QStringLiteral("int"));
        if (intVal.isDouble())
            return intVal.toInt();
        return {};
    }
    if (field == QLatin1String("str")) {
        const QJsonValue strVal = obj.value(QStringLiteral("str"));
        if (strVal.isString())
            return strVal.toString();
        return {};
    }
    if (!field.isEmpty()) {
        if (!obj.contains(field))
            return {};
        return obj.value(field).toVariant();
    }

    if (obj.value(QStringLiteral("bool")).isBool())
        return obj.value(QStringLiteral("bool")).toBool();
    if (obj.value(QStringLiteral("float")).isDouble())
        return obj.value(QStringLiteral("float")).toDouble();
    if (obj.value(QStringLiteral("int")).isDouble())
        return obj.value(QStringLiteral("int")).toInt();
    if (obj.value(QStringLiteral("str")).isString())
        return obj.value(QStringLiteral("str")).toString();
    return {};
}

QStringList A11yBridge::parseEspeakLangDir(const QString &dirPath)
{
    QDir dir(dirPath);
    if (!dir.exists())
        return {};

    const QStringList files = dir.entryList({QStringLiteral("en*")},
                                            QDir::Files | QDir::Readable,
                                            QDir::Name);
    if (files.isEmpty())
        return {};

    struct Entry
    {
        QString voice;
        int priority = 5;
    };

    QHash<QString, int> seenPriority;
    for (const QString &fileName : files) {
        QFile file(dir.filePath(fileName));
        if (!file.open(QIODevice::ReadOnly))
            continue;

        QString voice;
        int priority = 5;
        const QString content = QString::fromUtf8(file.read(4096));
        const QStringList lines = content.split(QLatin1Char('\n'));
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (!line.startsWith(QLatin1String("language")))
                continue;
            const QStringList parts =
                line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
            if (parts.size() >= 2 && parts.first() == QLatin1String("language")) {
                voice = parts.at(1).toLower();
                if (parts.size() >= 3) {
                    bool ok = false;
                    const int p = parts.at(2).toInt(&ok);
                    if (ok && p >= 0)
                        priority = p;
                }
                break;
            }
        }

        if (voice.isEmpty())
            voice = fileName.toLower();

        auto it = seenPriority.find(voice);
        if (it == seenPriority.end() || priority < it.value())
            seenPriority.insert(voice, priority);
    }

    QList<Entry> entries;
    entries.reserve(seenPriority.size());
    for (auto it = seenPriority.cbegin(); it != seenPriority.cend(); ++it)
        entries.append({it.key(), it.value()});

    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return a.voice < b.voice;
    });

    QStringList voices;
    const qsizetype limit = std::min<qsizetype>(entries.size(), kMaxVoices);
    voices.reserve(limit);
    for (qsizetype i = 0; i < limit; ++i)
        voices.append(entries.at(i).voice);
    return voices;
}

QVariantMap A11yBridge::hyprStatus() const
{
    return buildHyprStatus(stateFilePath(QStringLiteral("a11y.env")),
                           LerpHypr::resolveSocketPath());
}

void A11yBridge::refreshHyprStatus()
{
    const QString envPath = stateFilePath(QStringLiteral("a11y.env"));
    const QString hyprSocket = LerpHypr::resolveSocketPath();
    m_async.run(
        QStringLiteral("hyprStatus"),
        [envPath, hyprSocket]() { return buildHyprStatus(envPath, hyprSocket); },
        [this](QVariantMap status) { emit hyprStatusReady(status); });
}

bool A11yBridge::setZoom(double factor)
{
    if (!std::isfinite(factor))
        return false;
    const double clamped = std::clamp(factor, 1.0, 8.0);
    const QString formatted = QString::number(clamped, 'f', 2);
    return LerpHypr::eval(
        QStringLiteral("hl.config({ cursor = { zoom_factor = %1 } })").arg(formatted));
}

bool A11yBridge::setZoomRigid(bool rigid)
{
    if (!writeEnvValues(QStringLiteral("a11y.env"),
                        {{QStringLiteral("zoom_rigid"),
                          rigid ? QStringLiteral("1") : QStringLiteral("0")}})) {
        return false;
    }

    if (!isHyprAvailable())
        return true;

    const QString boolLit = rigid ? QStringLiteral("true") : QStringLiteral("false");
    return LerpHypr::eval(
        QStringLiteral("hl.config({ cursor = { zoom_rigid = %1 } })").arg(boolLit));
}

bool A11yBridge::setZoomBinds(bool kbd, bool scroll, const QString &mod,
                              const QString &helperPath)
{
    if (mod != QLatin1String("CTRL")
        && mod != QLatin1String("ALT")
        && mod != QLatin1String("SUPER")) {
        return false;
    }

    const QString resolvedHelper =
        helperPath.isEmpty() ? resolveDefaultHelperPath() : helperPath;
    if (!helperPath.isEmpty() || kbd || scroll) {
        if (!isValidHelperPath(resolvedHelper))
            return false;
    }

    const bool persisted = writeEnvValues(QStringLiteral("a11y.env"), {
        {QStringLiteral("zoom_kbd"), kbd ? QStringLiteral("1") : QStringLiteral("0")},
        {QStringLiteral("zoom_scroll"), scroll ? QStringLiteral("1") : QStringLiteral("0")},
        {QStringLiteral("zoom_mod"), mod},
    });
    if (!persisted)
        return false;

    if (!isHyprAvailable())
        return true;

    bool allOk = true;
    static const QStringList kKbdBinds = {
        QStringLiteral("ALT + SUPER + 8"),
        QStringLiteral("ALT + SUPER + equal"),
        QStringLiteral("ALT + SUPER + minus"),
    };
    for (const QString &bind : kKbdBinds)
        allOk = LerpHypr::eval(QStringLiteral("hl.unbind(\"%1\")").arg(bind)) && allOk;

    static const QStringList kMods = {
        QStringLiteral("CTRL"),
        QStringLiteral("ALT"),
        QStringLiteral("SUPER"),
    };
    for (const QString &m : kMods) {
        allOk = LerpHypr::eval(QStringLiteral("hl.unbind(\"%1 + mouse_up\")").arg(m)) && allOk;
        allOk = LerpHypr::eval(QStringLiteral("hl.unbind(\"%1 + mouse_down\")").arg(m)) && allOk;
    }

    const QString helperEsc = LerpHypr::luaEscape(shellQuote(QDir::cleanPath(resolvedHelper)));

    if (kbd) {
        allOk = LerpHypr::eval(QStringLiteral(
                                   "hl.bind(\"ALT + SUPER + 8\", hl.dsp.exec_cmd(\"sh %1 zoom-toggle\"))")
                                   .arg(helperEsc))
            && allOk;
        allOk = LerpHypr::eval(QStringLiteral(
                                   "hl.bind(\"ALT + SUPER + equal\", hl.dsp.exec_cmd(\"sh %1 zoom-step 0.5\"))")
                                   .arg(helperEsc))
            && allOk;
        allOk = LerpHypr::eval(QStringLiteral(
                                   "hl.bind(\"ALT + SUPER + minus\", hl.dsp.exec_cmd(\"sh %1 zoom-step -0.5\"))")
                                   .arg(helperEsc))
            && allOk;
    }
    if (scroll) {
        allOk = LerpHypr::eval(QStringLiteral(
                                   "hl.bind(\"%1 + mouse_up\", hl.dsp.exec_cmd(\"sh %2 zoom-step 0.25\"))")
                                   .arg(mod, helperEsc))
            && allOk;
        allOk = LerpHypr::eval(QStringLiteral(
                                   "hl.bind(\"%1 + mouse_down\", hl.dsp.exec_cmd(\"sh %2 zoom-step -0.25\"))")
                                   .arg(mod, helperEsc))
            && allOk;
    }
    return allOk;
}

bool A11yBridge::setShader(const QString &mode, const QString &assetsDir)
{
    if (mode != QLatin1String("smart")
        && mode != QLatin1String("classic")
        && mode != QLatin1String("off")) {
        return false;
    }

    QString shaderPath;
    QList<QPair<QString, QString>> updates;
    if (mode == QLatin1String("off")) {
        if (!assetsDir.isEmpty() && !isValidAssetsDir(assetsDir))
            return false;
        updates.append({QStringLiteral("invert"), QStringLiteral("0")});
    } else {
        const QString rawDir = assetsDir.isEmpty() ? resolveDefaultAssetsDir() : assetsDir;
        if (!isValidAssetsDir(rawDir))
            return false;
        const QString resolvedDir = QDir::cleanPath(rawDir);

        if (mode == QLatin1String("smart")) {
            updates.append({QStringLiteral("invert"), QStringLiteral("1")});
            updates.append({QStringLiteral("invert_mode"), QStringLiteral("smart")});
            shaderPath = resolvedDir + QStringLiteral("/a11y-invert-smart.glsl");
        } else {
            updates.append({QStringLiteral("invert"), QStringLiteral("1")});
            updates.append({QStringLiteral("invert_mode"), QStringLiteral("classic")});
            shaderPath = resolvedDir + QStringLiteral("/a11y-invert.glsl");
        }
    }

    if (!writeEnvValues(QStringLiteral("a11y.env"), updates))
        return false;

    if (!isHyprAvailable())
        return true;

    const QString shaderEsc = LerpHypr::luaEscape(shaderPath);
    return LerpHypr::eval(QStringLiteral("hl.config({ decoration = { screen_shader = \"%1\" } })")
                              .arg(shaderEsc));
}

bool A11yBridge::setBorders(bool on)
{
    if (!writeEnvValues(QStringLiteral("a11y.env"),
                        {{QStringLiteral("show_borders"),
                          on ? QStringLiteral("1") : QStringLiteral("0")}})) {
        return false;
    }

    if (!isHyprAvailable())
        return true;

    if (on) {
        return LerpHypr::eval(QStringLiteral(
            "hl.config({ general = { border_size = 2, "
            "[\"col.active_border\"] = \"rgba(ffffffcc)\", "
            "[\"col.inactive_border\"] = \"rgba(ffffff55)\" } })"));
    }
    return LerpHypr::eval(QStringLiteral(
        "hl.config({ general = { border_size = 1, "
        "[\"col.active_border\"] = \"rgba(ffffff2a)\", "
        "[\"col.inactive_border\"] = \"rgba(ffffff1c)\" } })"));
}

bool A11yBridge::setCursorSize(int size)
{
    const int clamped = std::clamp(size, 16, 96);
    const bool gsOk = GSettingsBridge::writeKey(QStringLiteral("org.gnome.desktop.interface"),
                                                QStringLiteral("cursor-size"), clamped);

    QString theme = GSettingsBridge::readKey(QStringLiteral("org.gnome.desktop.interface"),
                                             QStringLiteral("cursor-theme"),
                                             QStringLiteral("Adwaita"))
                        .toString()
                        .trimmed();
    static const QRegularExpression kWhitespaceRe(QStringLiteral("\\s"));
    if (theme.isEmpty() || LerpDBus::hasControlChars(theme) || theme.contains(kWhitespaceRe))
        theme = QStringLiteral("Adwaita");

    bool hyprOk = false;
    if (isHyprAvailable()) {
        const auto reply =
            LerpHypr::request(QStringLiteral("setcursor %1 %2").arg(theme).arg(clamped).toUtf8());
        hyprOk = reply.has_value() && reply->trimmed() == QLatin1String("ok");
    }
    return gsOk || hyprOk;
}

QVariantMap A11yBridge::shortcutStatus() const
{
    return buildShortcutStatus(stateFilePath(QStringLiteral("a11y-shortcuts.env")));
}

void A11yBridge::refreshShortcutStatus()
{
    const QString envPath = stateFilePath(QStringLiteral("a11y-shortcuts.env"));
    m_async.run(
        QStringLiteral("shortcutStatus"),
        [envPath]() { return buildShortcutStatus(envPath); },
        [this](QVariantMap status) { emit shortcutStatusReady(status); });
}

bool A11yBridge::setShortcutItems(const QStringList &items)
{
    QStringList cleaned;
    cleaned.reserve(items.size());
    for (const QString &item : items) {
        if (item.isEmpty())
            continue;
        if (LerpDBus::hasControlChars(item) || item.contains(QLatin1Char(',')))
            return false;
        cleaned.append(item);
    }
    return writeEnvValues(QStringLiteral("a11y-shortcuts.env"),
                          {{QStringLiteral("items"), cleaned.join(QLatin1Char(','))}});
}

bool A11yBridge::setShortcutSpeak(bool speak)
{
    return writeEnvValues(QStringLiteral("a11y-shortcuts.env"),
                          {{QStringLiteral("speak"),
                            speak ? QStringLiteral("1") : QStringLiteral("0")}});
}

QVariantMap A11yBridge::speechStatus() const
{
    return buildSpeechStatus(captureSpeechContext());
}

void A11yBridge::refreshSpeechStatus()
{
    const SpeechContext ctx = captureSpeechContext();
    m_async.run(
        QStringLiteral("speechStatus"),
        [ctx]() { return buildSpeechStatus(ctx); },
        [this](QVariantMap status) { emit speechStatusReady(status); });
}

bool A11yBridge::saveSpeech(const QString &key, const QString &value)
{
    if (key != QLatin1String("speak_selection")
        && key != QLatin1String("rate")
        && key != QLatin1String("voice")) {
        return false;
    }
    if (LerpDBus::hasControlChars(value))
        return false;

    return writeEnvValues(QStringLiteral("a11y-speech.env"), {{key, value}});
}

bool A11yBridge::setOrca(bool enabled)
{
    GSettingsBridge::writeKey(QStringLiteral("org.gnome.desktop.a11y.applications"),
                              QStringLiteral("screen-reader-enabled"), enabled);

    const QString orcaBin = QStandardPaths::findExecutable(QStringLiteral("orca"));
    if (orcaBin.isEmpty())
        return !enabled;

    if (enabled) {
        if (!findOwnedPidsByComm(QStringLiteral("orca")).isEmpty())
            return true;
        return QProcess::startDetached(orcaBin, {});
    }

    const QList<pid_t> pids = findOwnedPidsByComm(QStringLiteral("orca"));
    for (pid_t pid : pids) {
        const QString commPath =
            QStringLiteral("/proc/") + QString::number(static_cast<qint64>(pid))
            + QStringLiteral("/comm");
        LerpPosix::sendSignalViaPidfd(pid, SIGTERM, [&commPath]() {
            return readTrimmedSmallFile(commPath) == QLatin1String("orca");
        });
    }
    return true;
}

void A11yBridge::speak(const QString &mode)
{
    if (m_speaking.exchange(true))
        return;

    const SpeechContext ctx = captureSpeechContext();
    QPointer<A11yBridge> self(this);
    QThread *thread = QThread::create([self, mode, ctx]() {
        const QHash<QString, QString> env = A11yBridge::parseEnvFile(ctx.speechEnvPath);

        int rate = 175;
        {
            bool ok = false;
            const int parsed =
                envValueOrDefault(env, QStringLiteral("rate"), QStringLiteral("175")).toInt(&ok);
            if (ok)
                rate = std::clamp(parsed, 80, 320);
        }
        const QString voice =
            envValueOrDefault(env, QStringLiteral("voice"), QStringLiteral("default"));

        bool ok = false;
        QString error;

        QString text;
        if (mode == QLatin1String("selection")) {
            text = readWaylandSelection(ctx.pathDirs);
            if (text.isEmpty())
                error = QStringLiteral("No text is currently selected.");
        } else {
            text = QStringLiteral("Lerp Read and Speak voice preview.");
        }

        if (!text.isEmpty()) {
            QString ssipError;
            if (ssipSpeak(ctx.speechdSocket, text, rate, voice, &ssipError)) {
                ok = true;
            } else {
                const bool useVoice = !voice.isEmpty()
                    && voice != QLatin1String("default")
                    && !LerpDBus::hasControlChars(voice);
                const QString cleanText = stripNuls(text);

                const QString spdSay =
                    QStandardPaths::findExecutable(QStringLiteral("spd-say"), ctx.pathDirs);
                if (!spdSay.isEmpty()) {
                    QStringList args = {
                        QStringLiteral("-r"),
                        QString::number(A11yBridge::mapWpmToSsipRate(rate)),
                    };
                    if (useVoice)
                        args << QStringLiteral("-y") << voice;
                    args << QStringLiteral("--") << cleanText;
                    ok = QProcess::startDetached(spdSay, args);
                    if (!ok)
                        error = QStringLiteral("Failed to start spd-say.");
                } else {
                    const QString espeak =
                        QStandardPaths::findExecutable(QStringLiteral("espeak-ng"), ctx.pathDirs);
                    if (!espeak.isEmpty()) {
                        QStringList args = {
                            QStringLiteral("-s"),
                            QString::number(rate),
                        };
                        if (useVoice)
                            args << QStringLiteral("-v") << voice;
                        args << QStringLiteral("--") << cleanText;
                        ok = QProcess::startDetached(espeak, args);
                        if (!ok)
                            error = QStringLiteral("Failed to start espeak-ng.");
                    } else {
                        error = QStringLiteral(
                            "Install speech-dispatcher (spd-say) or espeak-ng to speak text.");
                    }
                }
            }
        }

        QMetaObject::invokeMethod(
            self,
            [self, ok, error]() {
                if (!self)
                    return;
                self->m_speaking.store(false);
                emit self->speakFinished(ok, error);
            },
            Qt::QueuedConnection);
    });

    if (!thread) {
        m_speaking.store(false);
        return;
    }

    m_workers.append(thread);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread]() {
        m_workers.removeAll(thread);
    });
    thread->start();
}
