#include "PrintersBridge.h"
#include "DBusHelpers.h"
#include "DlopenHelpers.h"
#include "PosixHelpers.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QUrl>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <langinfo.h>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef LERP_HAVE_CUPS
#include <cups/cups.h>
#endif

#ifdef LERP_HAVE_SANE
#include <sane/sane.h>
#endif

Q_LOGGING_CATEGORY(lcPrintersBridge, "lerp.system.printersbridge", QtInfoMsg)

namespace {

constexpr int kCupsConnectTimeoutMs = 500;
constexpr double kCupsHttpTimeoutSec = 2.0;
constexpr unsigned long kWorkerShutdownWaitMs = 1500;
constexpr qsizetype kMaxLpoptionsBytes = 65536;

QString userHomeDir()
{
    const QString envHome = qEnvironmentVariable("HOME").trimmed();
    if (!envHome.isEmpty()) {
        if (envHome.contains(QChar::Null)
            || LerpDBus::hasControlChars(envHome)
            || !QDir::isAbsolutePath(envHome)
            || LerpPosix::hasParentTraversalSegment(envHome)) {
            return {};
        }
        return QDir::cleanPath(envHome);
    }
    const QString home = QDir::homePath().trimmed();
    if (home.isEmpty() || !QDir::isAbsolutePath(home))
        return {};
    return QDir::cleanPath(home);
}

QString userLpoptionsPath()
{
    const QString home = userHomeDir();
    if (home.isEmpty())
        return {};
    return home + QStringLiteral("/.cups/lpoptions");
}

QStringList splitLpoptionsTokens(const QString &text)
{
    QStringList tokens;
    QString current;
    QChar quote;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (!quote.isNull()) {
            current.append(ch);
            if (ch == quote)
                quote = QChar();
        } else if (ch == QLatin1Char('\'') || ch == QLatin1Char('"')) {
            quote = ch;
            current.append(ch);
        } else if (ch.isSpace()) {
            if (!current.isEmpty()) {
                tokens.append(current);
                current.clear();
            }
        } else {
            current.append(ch);
        }
    }
    if (!current.isEmpty())
        tokens.append(current);
    return tokens;
}

bool parseLpoptionsLine(const QString &line, QString *keywordOut,
                        QString *destOut, QStringList *optionsOut)
{
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#')))
        return false;
    const QStringList tokens = splitLpoptionsTokens(trimmed);
    if (tokens.size() < 2)
        return false;
    const QString &kw = tokens.at(0);
    if (kw.compare(QLatin1String("Default"), Qt::CaseInsensitive) != 0
        && kw.compare(QLatin1String("Dest"), Qt::CaseInsensitive) != 0) {
        return false;
    }
    if (keywordOut)
        *keywordOut = kw;
    if (destOut)
        *destOut = tokens.at(1);
    if (optionsOut)
        *optionsOut = tokens.mid(2);
    return true;
}

QString extractMediaOption(const QStringList &options)
{
    QString media;
    for (const QString &tok : options) {
        if (tok.startsWith(QLatin1String("media="), Qt::CaseInsensitive)) {
            QString val = tok.mid(6);
            if (val.size() >= 2
                && ((val.startsWith(QLatin1Char('"')) && val.endsWith(QLatin1Char('"')))
                    || (val.startsWith(QLatin1Char('\'')) && val.endsWith(QLatin1Char('\''))))) {
                val = val.mid(1, val.size() - 2);
            }
            media = val;
        }
    }
    return media;
}

QStringList upsertMediaOption(const QStringList &options, const QString &mediaValue)
{
    QStringList out;
    out.reserve(options.size() + 1);
    bool replaced = false;
    const QString entry = QStringLiteral("media=") + mediaValue;
    for (const QString &tok : options) {
        if (tok.startsWith(QLatin1String("media="), Qt::CaseInsensitive)) {
            if (!replaced) {
                out.append(entry);
                replaced = true;
            }
        } else {
            out.append(tok);
        }
    }
    if (!replaced)
        out.append(entry);
    return out;
}

QString formatLpoptionsLine(const QString &keyword, const QString &dest,
                            const QStringList &options)
{
    if (options.isEmpty())
        return keyword + QLatin1Char(' ') + dest;
    return keyword + QLatin1Char(' ') + dest + QLatin1Char(' ') + options.join(QLatin1Char(' '));
}

QStringList splitExistingLines(const QByteArray &raw)
{
    if (raw.isEmpty())
        return {};
    QString text = QString::fromUtf8(raw);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    if (text.endsWith(QLatin1Char('\n')))
        text.chop(1);
    if (text.isEmpty())
        return {};
    return text.split(QLatin1Char('\n'));
}

struct UserLpoptions
{
    QString defaultPrinter;
    QString defaultMedia;
    QHash<QString, QString> mediaByQueue;
};

UserLpoptions readUserLpoptions(const QString &lpoptionsPath)
{
    UserLpoptions out;
    if (lpoptionsPath.isEmpty())
        return out;

    const auto raw = LerpPosix::readFileBoundedNoFollow(lpoptionsPath, kMaxLpoptionsBytes);
    if (!raw)
        return out;

    const QStringList lines = splitExistingLines(*raw);
    for (const QString &line : lines) {
        QString kw;
        QString dest;
        QStringList opts;
        if (!parseLpoptionsLine(line, &kw, &dest, &opts))
            continue;

        const qsizetype slashIdx = dest.indexOf(QLatin1Char('/'));
        const QString baseQueue = (slashIdx >= 0) ? dest.left(slashIdx) : dest;
        if (!PrintersBridge::isValidQueueName(baseQueue))
            continue;

        const QString media = extractMediaOption(opts);
        if (slashIdx < 0 && !media.isEmpty())
            out.mediaByQueue.insert(baseQueue, media);

        if (kw.compare(QLatin1String("Default"), Qt::CaseInsensitive) == 0) {
            out.defaultPrinter = baseQueue;
            out.defaultMedia = !media.isEmpty() ? media : out.mediaByQueue.value(baseQueue);
        }
    }
    return out;
}

bool isValidMediaOptionValue(const QString &value)
{
    if (value.isEmpty() || LerpDBus::hasControlChars(value))
        return false;
    for (const QChar ch : value) {
        if (ch.isSpace())
            return false;
    }
    return true;
}

QString paperSizeConfigPath()
{
    return LerpPosix::xdgDir("XDG_CONFIG_HOME", QStringLiteral(".config"))
        + QStringLiteral("/lerp/paper-size");
}

bool isCanonicalPaperSize(const QString &s)
{
    return s == QLatin1String("A4")
        || s == QLatin1String("Letter")
        || s == QLatin1String("Legal");
}

QString readUserPaperSizeFile(const QString &paperSizePath)
{
    const auto raw = LerpPosix::readFileBoundedNoFollow(paperSizePath, 256);
    if (!raw)
        return {};
    const QString text = QString::fromUtf8(*raw).trimmed();
    return isCanonicalPaperSize(text) ? text : QString();
}

QString readEtcPaperSizeFile()
{
    QFile file(QStringLiteral("/etc/papersize"));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray raw = file.read(4096);
    const QList<QByteArray> lines = raw.split('\n');
    for (const QByteArray &lineBytes : lines) {
        QString line = QString::fromUtf8(lineBytes);
        const qsizetype hashIdx = line.indexOf(QLatin1Char('#'));
        if (hashIdx >= 0)
            line = line.left(hashIdx);
        line = line.trimmed();
        if (line.isEmpty())
            continue;
        const QString normalized = PrintersBridge::normalizePaperSize(line);
        if (!normalized.isEmpty())
            return normalized;
        break;
    }
    return {};
}

QString readLocalePaperSize()
{
#if defined(__GLIBC__)
    // On glibc, nl_langinfo(_NL_PAPER_HEIGHT) encodes the integer height in mm
    // directly in the returned pointer value rather than pointing to a C string.
    const auto heightMm = static_cast<unsigned int>(
        reinterpret_cast<std::uintptr_t>(::nl_langinfo(_NL_PAPER_HEIGHT)));
    if (heightMm == 297U)
        return QStringLiteral("A4");
    if (heightMm == 356U)
        return QStringLiteral("Legal");
    if (heightMm == 279U)
        return QStringLiteral("Letter");
#endif
    return {};
}

#ifdef LERP_HAVE_CUPS

struct CupsApi
{
    bool loaded = false;

    decltype(&::httpConnect2) httpConnect2 = nullptr;
    decltype(&::httpClose) httpClose = nullptr;
    decltype(&::httpSetTimeout) httpSetTimeout = nullptr;
    decltype(&::cupsServer) cupsServer = nullptr;
    decltype(&::ippPort) ippPort = nullptr;
    decltype(&::cupsEncryption) cupsEncryption = nullptr;
    decltype(&::cupsDoRequest) cupsDoRequest = nullptr;
    decltype(&::cupsLastError) cupsLastError = nullptr;
    decltype(&::cupsLastErrorString) cupsLastErrorString = nullptr;
    decltype(&::cupsUser) cupsUser = nullptr;
    decltype(&::cupsSetPasswordCB2) cupsSetPasswordCB2 = nullptr;
    decltype(&::ippNewRequest) ippNewRequest = nullptr;
    decltype(&::ippDelete) ippDelete = nullptr;
    decltype(&::ippAddString) ippAddString = nullptr;
    decltype(&::ippAddStrings) ippAddStrings = nullptr;
    decltype(&::ippAddBoolean) ippAddBoolean = nullptr;
    decltype(&::ippGetStatusCode) ippGetStatusCode = nullptr;
    decltype(&::ippErrorString) ippErrorString = nullptr;
    decltype(&::ippFindAttribute) ippFindAttribute = nullptr;
    decltype(&::ippFirstAttribute) ippFirstAttribute = nullptr;
    decltype(&::ippNextAttribute) ippNextAttribute = nullptr;
    decltype(&::ippGetGroupTag) ippGetGroupTag = nullptr;
    decltype(&::ippGetName) ippGetName = nullptr;
    decltype(&::ippGetString) ippGetString = nullptr;
    decltype(&::ippGetInteger) ippGetInteger = nullptr;
};

static const CupsApi &cupsApi()
{
    static const CupsApi api = []() {
        CupsApi a;
        // Process-lifetime lazy dlopen handle: never dlclose() so worker threads
        // cannot race with library teardown.
        void *handle = LerpDlopen::openFirst({"libcups.so.2", "libcups.so"});
        if (!handle) {
            const char *err = ::dlerror();
            qCInfo(lcPrintersBridge) << "libcups not available:" << (err ? err : "unknown error");
            return a;
        }

        const bool ok = LerpDlopen::resolveSym(handle, "httpConnect2", a.httpConnect2)
            && LerpDlopen::resolveSym(handle, "httpClose", a.httpClose)
            && LerpDlopen::resolveSym(handle, "httpSetTimeout", a.httpSetTimeout)
            && LerpDlopen::resolveSym(handle, "cupsServer", a.cupsServer)
            && LerpDlopen::resolveSym(handle, "ippPort", a.ippPort)
            && LerpDlopen::resolveSym(handle, "cupsEncryption", a.cupsEncryption)
            && LerpDlopen::resolveSym(handle, "cupsDoRequest", a.cupsDoRequest)
            && LerpDlopen::resolveSym(handle, "cupsLastError", a.cupsLastError)
            && LerpDlopen::resolveSym(handle, "cupsLastErrorString", a.cupsLastErrorString)
            && LerpDlopen::resolveSym(handle, "cupsUser", a.cupsUser)
            && LerpDlopen::resolveSym(handle, "cupsSetPasswordCB2", a.cupsSetPasswordCB2)
            && LerpDlopen::resolveSym(handle, "ippNewRequest", a.ippNewRequest)
            && LerpDlopen::resolveSym(handle, "ippDelete", a.ippDelete)
            && LerpDlopen::resolveSym(handle, "ippAddString", a.ippAddString)
            && LerpDlopen::resolveSym(handle, "ippAddStrings", a.ippAddStrings)
            && LerpDlopen::resolveSym(handle, "ippAddBoolean", a.ippAddBoolean)
            && LerpDlopen::resolveSym(handle, "ippGetStatusCode", a.ippGetStatusCode)
            && LerpDlopen::resolveSym(handle, "ippErrorString", a.ippErrorString)
            && LerpDlopen::resolveSym(handle, "ippFindAttribute", a.ippFindAttribute)
            && LerpDlopen::resolveSym(handle, "ippFirstAttribute", a.ippFirstAttribute)
            && LerpDlopen::resolveSym(handle, "ippNextAttribute", a.ippNextAttribute)
            && LerpDlopen::resolveSym(handle, "ippGetGroupTag", a.ippGetGroupTag)
            && LerpDlopen::resolveSym(handle, "ippGetName", a.ippGetName)
            && LerpDlopen::resolveSym(handle, "ippGetString", a.ippGetString)
            && LerpDlopen::resolveSym(handle, "ippGetInteger", a.ippGetInteger);

        if (!ok) {
            qCWarning(lcPrintersBridge) << "libcups missing required symbols; disabling CUPS support";
            return CupsApi{};
        }

        a.loaded = true;
        return a;
    }();
    return api;
}

struct HttpHandle
{
    http_t *ptr = nullptr;
    explicit HttpHandle(http_t *p = nullptr) : ptr(p) {}
    ~HttpHandle()
    {
        if (ptr) {
            const CupsApi &cups = cupsApi();
            if (cups.loaded)
                cups.httpClose(ptr);
        }
    }
    HttpHandle(const HttpHandle &) = delete;
    HttpHandle &operator=(const HttpHandle &) = delete;
    explicit operator bool() const { return ptr != nullptr; }
};

struct IppHandle
{
    ipp_t *ptr = nullptr;
    explicit IppHandle(ipp_t *p = nullptr) : ptr(p) {}
    ~IppHandle()
    {
        if (ptr) {
            const CupsApi &cups = cupsApi();
            if (cups.loaded)
                cups.ippDelete(ptr);
        }
    }
    IppHandle(const IppHandle &) = delete;
    IppHandle &operator=(const IppHandle &) = delete;
    explicit operator bool() const { return ptr != nullptr; }
};

void disableCupsPasswordPrompt(const CupsApi &cups)
{
    // Ensure a 401 response never blocks a worker thread trying to open /dev/tty.
    cups.cupsSetPasswordCB2(
        [](const char *, http_t *, const char *, const char *, void *) -> const char * {
            return nullptr;
        },
        nullptr);
}

http_t *connectLocalCups()
{
    const CupsApi &cups = cupsApi();
    if (!cups.loaded)
        return nullptr;

    disableCupsPasswordPrompt(cups);

    http_t *http = cups.httpConnect2(
        cups.cupsServer(),
        cups.ippPort(),
        nullptr,
        AF_UNSPEC,
        cups.cupsEncryption(),
        0,
        kCupsConnectTimeoutMs,
        nullptr);
    if (http)
        cups.httpSetTimeout(http, kCupsHttpTimeoutSec, nullptr, nullptr);
    return http;
}

QByteArray buildPrinterUri(const QString &queueName)
{
    return QByteArrayLiteral("ipp://localhost/printers/")
        + QUrl::toPercentEncoding(queueName);
}

QString extractQueueNameFromPrinterUri(const QString &uri)
{
    if (uri.isEmpty())
        return {};
    QString clean = uri;
    const qsizetype qIdx = clean.indexOf(QLatin1Char('?'));
    if (qIdx >= 0)
        clean = clean.left(qIdx);
    const qsizetype fIdx = clean.indexOf(QLatin1Char('#'));
    if (fIdx >= 0)
        clean = clean.left(fIdx);
    while (clean.endsWith(QLatin1Char('/')))
        clean.chop(1);
    const qsizetype slash = clean.lastIndexOf(QLatin1Char('/'));
    if (slash < 0 || slash + 1 >= clean.size())
        return {};
    return QUrl::fromPercentEncoding(clean.mid(slash + 1).toUtf8());
}

QString queryCupsDefaultMedia(http_t *http, QString *defaultPrinterOut = nullptr)
{
    const CupsApi &cups = cupsApi();
    if (!cups.loaded || !http)
        return {};

    ipp_t *req = cups.ippNewRequest(IPP_OP_CUPS_GET_DEFAULT);
    if (!req)
        return {};

    static const char *const kAttrs[] = {
        "printer-name",
        "media-default",
    };
    cups.ippAddStrings(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                       "requested-attributes", 2, nullptr, kAttrs);

    IppHandle resp(cups.cupsDoRequest(http, req, "/"));
    if (!resp || cups.ippGetStatusCode(resp.ptr) >= IPP_STATUS_ERROR_BAD_REQUEST)
        return {};

    if (defaultPrinterOut) {
        if (ipp_attribute_t *nameAttr = cups.ippFindAttribute(resp.ptr, "printer-name", IPP_TAG_ZERO)) {
            if (const char *s = cups.ippGetString(nameAttr, 0, nullptr))
                *defaultPrinterOut = QString::fromUtf8(s);
        }
    }

    if (ipp_attribute_t *mediaAttr = cups.ippFindAttribute(resp.ptr, "media-default", IPP_TAG_ZERO)) {
        if (const char *s = cups.ippGetString(mediaAttr, 0, nullptr))
            return QString::fromUtf8(s);
    }
    return {};
}

QString formatCupsError(ipp_t *resp, const QString &fallback)
{
    const CupsApi &cups = cupsApi();
    if (!cups.loaded)
        return fallback;

    if (const char *last = cups.cupsLastErrorString()) {
        const QString s = QString::fromUtf8(last).trimmed();
        if (!s.isEmpty())
            return s;
    }
    if (resp) {
        if (const char *ippErr = cups.ippErrorString(cups.ippGetStatusCode(resp))) {
            const QString s = QString::fromUtf8(ippErr).trimmed();
            if (!s.isEmpty())
                return s;
        }
    }
    return fallback;
}

bool executeCupsAdminOp(ipp_op_t ippOp, const QString &queueName,
                        bool setPurgeFalse, QString *errorOut)
{
    const CupsApi &cups = cupsApi();
    if (!cups.loaded) {
        if (errorOut)
            *errorOut = QStringLiteral("CUPS support is not available on this system.");
        return false;
    }

    HttpHandle http(connectLocalCups());
    if (!http) {
        if (errorOut)
            *errorOut = QStringLiteral("Could not query CUPS. Is the printing service running?");
        return false;
    }

    ipp_t *req = cups.ippNewRequest(ippOp);
    if (!req) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to construct CUPS request.");
        return false;
    }

    const QByteArray uri = buildPrinterUri(queueName);
    cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", nullptr, uri.constData());

    if (const char *user = cups.cupsUser(); user && user[0] != '\0') {
        cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_NAME,
                          "requesting-user-name", nullptr, user);
    }
    if (setPurgeFalse)
        cups.ippAddBoolean(req, IPP_TAG_OPERATION, "purge-jobs", 0);

    disableCupsPasswordPrompt(cups);

    IppHandle resp(cups.cupsDoRequest(http.ptr, req, "/admin/"));
    if (!resp) {
        if (errorOut) {
            *errorOut = formatCupsError(
                nullptr, QStringLiteral("The printer operation failed. CUPS may need authorisation."));
        }
        return false;
    }

    const ipp_status_t status = cups.ippGetStatusCode(resp.ptr);
    if (status >= IPP_STATUS_ERROR_BAD_REQUEST) {
        if (errorOut) {
            *errorOut = formatCupsError(
                resp.ptr, QStringLiteral("The printer operation failed. CUPS may need authorisation."));
        }
        return false;
    }

    return true;
}

#endif // LERP_HAVE_CUPS

#ifdef LERP_HAVE_SANE

struct SaneApi
{
    bool loaded = false;

    decltype(&::sane_init) sane_init = nullptr;
    decltype(&::sane_get_devices) sane_get_devices = nullptr;
    decltype(&::sane_exit) sane_exit = nullptr;
};

static const SaneApi &saneApi()
{
    static const SaneApi api = []() {
        SaneApi a;
        // Process-lifetime lazy dlopen handle: never dlclose() so worker threads
        // cannot race with library teardown.
        void *handle = LerpDlopen::openFirst({"libsane.so.1", "libsane.so"});
        if (!handle) {
            const char *err = ::dlerror();
            qCInfo(lcPrintersBridge) << "libsane not available:" << (err ? err : "unknown error");
            return a;
        }

        const bool ok = LerpDlopen::resolveSym(handle, "sane_init", a.sane_init)
            && LerpDlopen::resolveSym(handle, "sane_get_devices", a.sane_get_devices)
            && LerpDlopen::resolveSym(handle, "sane_exit", a.sane_exit);

        if (!ok) {
            qCWarning(lcPrintersBridge) << "libsane missing required symbols; disabling SANE support";
            return SaneApi{};
        }

        a.loaded = true;
        return a;
    }();
    return api;
}

#endif // LERP_HAVE_SANE

QString detectPaperSizeWithCupsMedia(const QString &cupsMediaDefault, bool queryCupsIfMissing,
                                     const QString &lpoptionsPath, const QString &paperSizePath)
{
    const QString userSize = readUserPaperSizeFile(paperSizePath);
    if (!userSize.isEmpty())
        return userSize;

    const UserLpoptions lpopt = readUserLpoptions(lpoptionsPath);
    if (!lpopt.defaultMedia.isEmpty()) {
        const QString lpoptSize = PrintersBridge::normalizePaperSize(lpopt.defaultMedia);
        if (!lpoptSize.isEmpty())
            return lpoptSize;
    }

    QString media = cupsMediaDefault;
#ifdef LERP_HAVE_CUPS
    if (media.isEmpty() && queryCupsIfMissing) {
        HttpHandle http(connectLocalCups());
        if (http) {
            QString cupsDefaultPrinter;
            media = queryCupsDefaultMedia(http.ptr, &cupsDefaultPrinter);
            if (!cupsDefaultPrinter.isEmpty()) {
                const QString perQueueMedia = lpopt.mediaByQueue.value(cupsDefaultPrinter);
                if (!perQueueMedia.isEmpty()) {
                    const QString lpoptQueueSize = PrintersBridge::normalizePaperSize(perQueueMedia);
                    if (!lpoptQueueSize.isEmpty())
                        return lpoptQueueSize;
                }
            }
        }
    }
#else
    Q_UNUSED(queryCupsIfMissing);
#endif
    if (!media.isEmpty()) {
        const QString cupsSize = PrintersBridge::normalizePaperSize(media);
        if (!cupsSize.isEmpty())
            return cupsSize;
    }

    const QString etcSize = readEtcPaperSizeFile();
    if (!etcSize.isEmpty())
        return etcSize;

    const QString localeSize = readLocalePaperSize();
    if (!localeSize.isEmpty())
        return localeSize;

    return QStringLiteral("A4");
}

QVariantMap cupsUnavailableStatus(const QString &error,
                                  const QString &lpoptionsPath,
                                  const QString &paperSizePath)
{
    return QVariantMap{
        {QStringLiteral("cupsAvailable"), false},
        {QStringLiteral("cupsError"), error},
        {QStringLiteral("defaultPrinter"), QString()},
        {QStringLiteral("paperSize"),
         detectPaperSizeWithCupsMedia(QString(), false, lpoptionsPath, paperSizePath)},
        {QStringLiteral("totalJobs"), 0},
        {QStringLiteral("queues"), QVariantList{}},
    };
}

QVariantMap queryCupsStatus(const QString &lpoptionsPath, const QString &paperSizePath)
{
#ifndef LERP_HAVE_CUPS
    return cupsUnavailableStatus(QStringLiteral("CUPS support was not compiled in."),
                                 lpoptionsPath, paperSizePath);
#else
    const CupsApi &cups = cupsApi();
    if (!cups.loaded) {
        return cupsUnavailableStatus(
            QStringLiteral("CUPS support is not available on this system."),
            lpoptionsPath, paperSizePath);
    }

    disableCupsPasswordPrompt(cups);

    HttpHandle http(connectLocalCups());
    if (!http) {
        return cupsUnavailableStatus(
            QStringLiteral("Could not query CUPS. Is the printing service running?"),
            lpoptionsPath, paperSizePath);
    }

    struct QueueEntry
    {
        QString name;
        bool paused = false;
        QString status = QStringLiteral("Idle");
        QString mediaDefault;
    };
    QList<QueueEntry> parsedQueues;
    QSet<QString> seenQueueNames;

    {
        ipp_t *req = cups.ippNewRequest(IPP_OP_CUPS_GET_PRINTERS);
        if (!req) {
            return cupsUnavailableStatus(
                QStringLiteral("Failed to construct CUPS request."),
                lpoptionsPath, paperSizePath);
        }
        static const char *const kPrinterAttrs[] = {
            "printer-name",
            "printer-state",
            "printer-state-reasons",
            "media-default",
        };
        cups.ippAddStrings(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                           "requested-attributes", 4, nullptr, kPrinterAttrs);

        IppHandle resp(cups.cupsDoRequest(http.ptr, req, "/"));
        const ipp_status_t st = resp ? cups.ippGetStatusCode(resp.ptr) : cups.cupsLastError();
        if (resp && st < IPP_STATUS_ERROR_BAD_REQUEST) {
            for (ipp_attribute_t *attr = cups.ippFirstAttribute(resp.ptr);
                 attr != nullptr;
                 attr = cups.ippNextAttribute(resp.ptr)) {
                while (attr && cups.ippGetGroupTag(attr) != IPP_TAG_PRINTER)
                    attr = cups.ippNextAttribute(resp.ptr);
                if (!attr)
                    break;

                QueueEntry entry;
                int state = IPP_PSTATE_IDLE;
                while (attr && cups.ippGetGroupTag(attr) == IPP_TAG_PRINTER) {
                    const char *attrName = cups.ippGetName(attr);
                    if (attrName) {
                        if (std::strcmp(attrName, "printer-name") == 0) {
                            if (const char *s = cups.ippGetString(attr, 0, nullptr))
                                entry.name = QString::fromUtf8(s);
                        } else if (std::strcmp(attrName, "printer-state") == 0) {
                            state = cups.ippGetInteger(attr, 0);
                        } else if (std::strcmp(attrName, "media-default") == 0) {
                            if (const char *s = cups.ippGetString(attr, 0, nullptr))
                                entry.mediaDefault = QString::fromUtf8(s);
                        }
                    }
                    attr = cups.ippNextAttribute(resp.ptr);
                }

                if (!entry.name.isEmpty() && !seenQueueNames.contains(entry.name)) {
                    seenQueueNames.insert(entry.name);
                    if (state == IPP_PSTATE_PROCESSING) {
                        entry.paused = false;
                        entry.status = QStringLiteral("Printing");
                    } else if (state == IPP_PSTATE_STOPPED) {
                        entry.paused = true;
                        entry.status = QStringLiteral("Paused");
                    } else {
                        entry.paused = false;
                        entry.status = QStringLiteral("Idle");
                    }
                    parsedQueues.append(std::move(entry));
                }

                if (!attr)
                    break;
            }
        } else if (st != IPP_STATUS_ERROR_NOT_FOUND) {
            // CUPS returns IPP_STATUS_ERROR_NOT_FOUND when no queues exist, which is valid.
            return cupsUnavailableStatus(
                QStringLiteral("Could not query CUPS. Is the printing service running?"),
                lpoptionsPath, paperSizePath);
        }
    }

    const UserLpoptions lpopt = readUserLpoptions(lpoptionsPath);
    QString cupsDefaultPrinter;
    QString cupsDefaultMedia = queryCupsDefaultMedia(http.ptr, &cupsDefaultPrinter);
    const QString defaultPrinter = !lpopt.defaultPrinter.isEmpty()
        ? lpopt.defaultPrinter
        : cupsDefaultPrinter;

    QString effectiveMedia;
    if (!lpopt.defaultPrinter.isEmpty() && !lpopt.defaultMedia.isEmpty()) {
        effectiveMedia = lpopt.defaultMedia;
    } else if (!defaultPrinter.isEmpty() && !lpopt.mediaByQueue.value(defaultPrinter).isEmpty()) {
        effectiveMedia = lpopt.mediaByQueue.value(defaultPrinter);
    } else {
        if (!defaultPrinter.isEmpty()) {
            for (const QueueEntry &q : std::as_const(parsedQueues)) {
                if (q.name == defaultPrinter && !q.mediaDefault.isEmpty()) {
                    effectiveMedia = q.mediaDefault;
                    break;
                }
            }
        }
        if (effectiveMedia.isEmpty())
            effectiveMedia = cupsDefaultMedia;
    }

    int totalJobs = 0;
    QHash<QString, int> jobsByQueue;
    if (!parsedQueues.isEmpty()) {
        if (ipp_t *req = cups.ippNewRequest(IPP_OP_GET_JOBS)) {
            cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI,
                              "printer-uri", nullptr, "ipp://localhost/");
            cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                              "which-jobs", nullptr, "not-completed");
            static const char *const kJobAttrs[] = {
                "job-id",
                "job-printer-uri",
                "job-originating-user-name",
                "job-k-octets",
            };
            cups.ippAddStrings(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                               "requested-attributes", 4, nullptr, kJobAttrs);

            IppHandle resp(cups.cupsDoRequest(http.ptr, req, "/"));
            if (resp && cups.ippGetStatusCode(resp.ptr) < IPP_STATUS_ERROR_BAD_REQUEST) {
                for (ipp_attribute_t *attr = cups.ippFirstAttribute(resp.ptr);
                     attr != nullptr;
                     attr = cups.ippNextAttribute(resp.ptr)) {
                    while (attr && cups.ippGetGroupTag(attr) != IPP_TAG_JOB)
                        attr = cups.ippNextAttribute(resp.ptr);
                    if (!attr)
                        break;

                    int jobId = 0;
                    QString printerUri;
                    while (attr && cups.ippGetGroupTag(attr) == IPP_TAG_JOB) {
                        const char *attrName = cups.ippGetName(attr);
                        if (attrName) {
                            if (std::strcmp(attrName, "job-id") == 0) {
                                jobId = cups.ippGetInteger(attr, 0);
                            } else if (std::strcmp(attrName, "job-printer-uri") == 0) {
                                if (const char *s = cups.ippGetString(attr, 0, nullptr))
                                    printerUri = QString::fromUtf8(s);
                            }
                        }
                        attr = cups.ippNextAttribute(resp.ptr);
                    }

                    if (jobId > 0) {
                        ++totalJobs;
                        const QString qName = extractQueueNameFromPrinterUri(printerUri);
                        if (!qName.isEmpty())
                            jobsByQueue[qName] += 1;
                    }

                    if (!attr)
                        break;
                }
            }
        }
    }

    QVariantList queues;
    queues.reserve(parsedQueues.size());
    for (const QueueEntry &q : std::as_const(parsedQueues)) {
        queues.append(QVariantMap{
            {QStringLiteral("name"), q.name},
            {QStringLiteral("paused"), q.paused},
            {QStringLiteral("status"), q.status},
            {QStringLiteral("jobs"), jobsByQueue.value(q.name, 0)},
        });
    }

    return QVariantMap{
        {QStringLiteral("cupsAvailable"), true},
        {QStringLiteral("cupsError"), QString()},
        {QStringLiteral("defaultPrinter"), defaultPrinter},
        {QStringLiteral("paperSize"),
         detectPaperSizeWithCupsMedia(effectiveMedia, false, lpoptionsPath, paperSizePath)},
        {QStringLiteral("totalJobs"), totalJobs},
        {QStringLiteral("queues"), queues},
    };
#endif
}

QVariantList queryCupsJobs(const QString &queueName)
{
    if (!PrintersBridge::isValidQueueName(queueName))
        return {};

#ifndef LERP_HAVE_CUPS
    return {};
#else
    const CupsApi &cups = cupsApi();
    if (!cups.loaded)
        return {};

    disableCupsPasswordPrompt(cups);

    HttpHandle http(connectLocalCups());
    if (!http)
        return {};

    ipp_t *req = cups.ippNewRequest(IPP_OP_GET_JOBS);
    if (!req)
        return {};
    const QByteArray uri = buildPrinterUri(queueName);
    cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", nullptr, uri.constData());
    cups.ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                      "which-jobs", nullptr, "not-completed");
    static const char *const kJobAttrs[] = {
        "job-id",
        "job-originating-user-name",
        "job-k-octets",
    };
    cups.ippAddStrings(req, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                       "requested-attributes", 3, nullptr, kJobAttrs);

    IppHandle resp(cups.cupsDoRequest(http.ptr, req, "/"));
    if (!resp || cups.ippGetStatusCode(resp.ptr) >= IPP_STATUS_ERROR_BAD_REQUEST)
        return {};

    QVariantList out;
    for (ipp_attribute_t *attr = cups.ippFirstAttribute(resp.ptr);
         attr != nullptr;
         attr = cups.ippNextAttribute(resp.ptr)) {
        while (attr && cups.ippGetGroupTag(attr) != IPP_TAG_JOB)
            attr = cups.ippNextAttribute(resp.ptr);
        if (!attr)
            break;

        int jobId = 0;
        QString owner;
        int kOctets = 0;
        while (attr && cups.ippGetGroupTag(attr) == IPP_TAG_JOB) {
            const char *attrName = cups.ippGetName(attr);
            if (attrName) {
                if (std::strcmp(attrName, "job-id") == 0) {
                    jobId = cups.ippGetInteger(attr, 0);
                } else if (std::strcmp(attrName, "job-originating-user-name") == 0) {
                    if (const char *s = cups.ippGetString(attr, 0, nullptr))
                        owner = QString::fromUtf8(s);
                } else if (std::strcmp(attrName, "job-k-octets") == 0) {
                    kOctets = cups.ippGetInteger(attr, 0);
                }
            }
            attr = cups.ippNextAttribute(resp.ptr);
        }

        if (jobId > 0) {
            out.append(QVariantMap{
                {QStringLiteral("id"), queueName + QLatin1Char('-') + QString::number(jobId)},
                {QStringLiteral("owner"), owner},
                {QStringLiteral("size"), QString::number(std::max(0, kOctets)) + QLatin1Char('k')},
            });
        }

        if (!attr)
            break;
    }

    return out;
#endif
}

} // namespace

struct PrintersBridge::ShutdownGuard
{
    std::mutex mutex;
    bool alive = true;
};

PrintersBridge::PrintersBridge(QObject *parent)
    : QObject(parent)
    , m_shutdown(std::make_shared<ShutdownGuard>())
{
}

PrintersBridge::~PrintersBridge()
{
    m_async.cancelAll();
    {
        std::lock_guard<std::mutex> lock(m_shutdown->mutex);
        m_shutdown->alive = false;
    }
    const auto workers = m_workers;
    m_workers.clear();
    for (const QPointer<QThread> &worker : workers) {
        if (!worker)
            continue;
        QObject::disconnect(worker, nullptr, this, nullptr);
        if (worker->isRunning() && !worker->wait(kWorkerShutdownWaitMs)) {
            qCWarning(lcPrintersBridge)
                << "Worker thread did not finish within" << kWorkerShutdownWaitMs
                << "ms during shutdown; detaching.";
        }
    }
}

QVariantList PrintersBridge::scanners() const
{
    return m_scanners;
}

bool PrintersBridge::scanning() const
{
    return m_scanning;
}

QString PrintersBridge::formatScannerName(const QString &vendor,
                                          const QString &model,
                                          const QString &type,
                                          const QString &device)
{
    const QString v = vendor.simplified();
    const QString m = model.simplified();
    const QString t = type.simplified();
    const QString d = device.simplified();

    const bool hasVendor = !v.isEmpty()
        && v.compare(QLatin1String("Noname"), Qt::CaseInsensitive) != 0;
    const bool hasModel = !m.isEmpty();

    QString label;
    if (hasVendor && hasModel) {
        if (m.startsWith(v, Qt::CaseInsensitive))
            label = m;
        else
            label = v + QLatin1Char(' ') + m;
    } else if (hasModel) {
        label = m;
    } else if (hasVendor) {
        label = v;
    }

    if (!t.isEmpty()) {
        if (label.isEmpty())
            label = t;
        else if (!label.contains(t, Qt::CaseInsensitive))
            label += QStringLiteral(" (") + t + QLatin1Char(')');
    }

    return label.isEmpty() ? d : label;
}

void PrintersBridge::refreshScanners()
{
    if (m_scanning)
        return;

#ifndef LERP_HAVE_SANE
    return;
#else
    m_scanning = true;
    emit scanningChanged();

    QPointer<PrintersBridge> self(this);
    const std::shared_ptr<ShutdownGuard> guard = m_shutdown;
    QThread *thread = QThread::create([self, guard]() {
        QVariantList found;
        const SaneApi &sane = saneApi();
        if (sane.loaded) {
            static std::mutex saneMutex;
            std::lock_guard<std::mutex> lock(saneMutex);

            const SANE_Status initSt = sane.sane_init(nullptr, nullptr);
            if (initSt == SANE_STATUS_GOOD) {
                const SANE_Device **devList = nullptr;
                if (sane.sane_get_devices(&devList, SANE_FALSE) == SANE_STATUS_GOOD && devList) {
                    for (int i = 0; devList[i] != nullptr; ++i) {
                        const SANE_Device *dev = devList[i];
                        const QString device = dev->name
                            ? QString::fromUtf8(dev->name)
                            : QString();
                        if (device.isEmpty())
                            continue;
                        const QString vendor = dev->vendor
                            ? QString::fromUtf8(dev->vendor)
                            : QString();
                        const QString model = dev->model
                            ? QString::fromUtf8(dev->model)
                            : QString();
                        const QString type = dev->type
                            ? QString::fromUtf8(dev->type)
                            : QString();
                        found.append(QVariantMap{
                            {QStringLiteral("device"), device},
                            {QStringLiteral("name"),
                             PrintersBridge::formatScannerName(vendor, model, type, device)},
                        });
                    }
                }
                sane.sane_exit();
            } else {
                qCInfo(lcPrintersBridge) << "sane_init failed:" << static_cast<int>(initSt);
            }
        }

        std::lock_guard<std::mutex> shutdownLock(guard->mutex);
        if (!guard->alive)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, found = std::move(found)]() {
                if (!self)
                    return;
                self->m_scanners = found;
                self->m_scanning = false;
                emit self->scannersChanged();
                emit self->scanningChanged();
            },
            Qt::QueuedConnection);
    });

    m_workers.append(thread);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread]() {
        m_workers.removeAll(thread);
    });
    thread->start();
#endif
}

QString PrintersBridge::normalizePaperSize(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty() || LerpDBus::hasControlChars(trimmed))
        return {};

    const QString lower = trimmed.toLower();
    if (lower == QLatin1String("a4"))
        return QStringLiteral("A4");
    if (lower == QLatin1String("letter"))
        return QStringLiteral("Letter");
    if (lower == QLatin1String("legal"))
        return QStringLiteral("Legal");

    static const QRegularExpression reA4(QStringLiteral("(^|[^a-z0-9])a4([^a-z0-9]|$)"));
    static const QRegularExpression reLegal(QStringLiteral("(^|[^a-z0-9])legal([^a-z0-9]|$)"));
    static const QRegularExpression reLetter(QStringLiteral("(^|[^a-z0-9])letter([^a-z0-9]|$)"));

    if (reA4.match(lower).hasMatch())
        return QStringLiteral("A4");
    if (reLegal.match(lower).hasMatch())
        return QStringLiteral("Legal");
    if (reLetter.match(lower).hasMatch())
        return QStringLiteral("Letter");

    return {};
}

bool PrintersBridge::isValidQueueName(const QString &queueName)
{
    if (queueName.isEmpty() || queueName.size() > 127)
        return false;
    if (queueName == QLatin1String(".") || queueName == QLatin1String(".."))
        return false;
    for (const QChar ch : queueName) {
        const char16_t u = ch.unicode();
        if (u < 0x20 || u == 0x7f || ch.isSpace() || ch == QLatin1Char('/') || ch == QLatin1Char('#'))
            return false;
    }
    return true;
}

bool PrintersBridge::updateUserLpoptions(const QString &defaultQueue,
                                         const QString &mediaValue,
                                         QString *errorOut)
{
    if (defaultQueue.isEmpty() && mediaValue.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("No printer option specified.");
        return false;
    }
    if (!defaultQueue.isEmpty() && !isValidQueueName(defaultQueue)) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid printer queue name.");
        return false;
    }
    if (!mediaValue.isEmpty() && !isValidMediaOptionValue(mediaValue)) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid media option value.");
        return false;
    }

    const QString lpoptionsPath = userLpoptionsPath();
    if (lpoptionsPath.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("Could not determine home directory.");
        return false;
    }

    const QByteArray nativePath = QFile::encodeName(lpoptionsPath);
    struct stat st{};
    bool existed = false;
    if (::lstat(nativePath.constData(), &st) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
            if (errorOut)
                *errorOut = QStringLiteral("Refusing to modify an unsafe lpoptions file.");
            return false;
        }
        existed = true;
    } else if (errno != ENOENT) {
        if (errorOut)
            *errorOut = QStringLiteral("Could not inspect lpoptions file.");
        return false;
    }

    // When only updating media= without an explicit queue, require an existing Default line
    // before creating ~/.cups so we never write a destinationless entry.
    if (defaultQueue.isEmpty() && !existed) {
        if (errorOut)
            *errorOut = QStringLiteral("No default printer configured in lpoptions.");
        return false;
    }

    QByteArray existingRaw;
    if (existed) {
        const auto data = LerpPosix::readFileBoundedNoFollow(lpoptionsPath, kMaxLpoptionsBytes, true);
        if (!data) {
            if (errorOut)
                *errorOut = QStringLiteral("Could not read existing lpoptions file.");
            return false;
        }
        existingRaw = *data;
    }

    QStringList lines = splitExistingLines(existingRaw);

    if (!defaultQueue.isEmpty()) {
        bool matchedTarget = false;
        for (qsizetype i = 0; i < lines.size(); ++i) {
            QString kw;
            QString dest;
            QStringList opts;
            if (!parseLpoptionsLine(lines.at(i), &kw, &dest, &opts))
                continue;

            const bool isDefault = kw.compare(QLatin1String("Default"), Qt::CaseInsensitive) == 0;
            if (dest == defaultQueue && !matchedTarget) {
                if (!mediaValue.isEmpty())
                    opts = upsertMediaOption(opts, mediaValue);
                lines[i] = formatLpoptionsLine(QStringLiteral("Default"), dest, opts);
                matchedTarget = true;
            } else if (isDefault) {
                lines[i] = formatLpoptionsLine(QStringLiteral("Dest"), dest, opts);
            }
        }
        if (!matchedTarget) {
            QStringList opts;
            if (!mediaValue.isEmpty())
                opts.append(QStringLiteral("media=") + mediaValue);
            lines.append(formatLpoptionsLine(QStringLiteral("Default"), defaultQueue, opts));
        }
    } else {
        qsizetype lastDefaultIdx = -1;
        QString lastDest;
        QStringList lastOpts;
        for (qsizetype i = 0; i < lines.size(); ++i) {
            QString kw;
            QString dest;
            QStringList opts;
            if (!parseLpoptionsLine(lines.at(i), &kw, &dest, &opts))
                continue;
            if (kw.compare(QLatin1String("Default"), Qt::CaseInsensitive) == 0) {
                lastDefaultIdx = i;
                lastDest = dest;
                lastOpts = opts;
            }
        }
        if (lastDefaultIdx < 0) {
            if (errorOut)
                *errorOut = QStringLiteral("No default printer configured in lpoptions.");
            return false;
        }
        lastOpts = upsertMediaOption(lastOpts, mediaValue);
        lines[lastDefaultIdx] = formatLpoptionsLine(QStringLiteral("Default"), lastDest, lastOpts);
    }

    const QByteArray payload = (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    if (!LerpPosix::writeAtomicFile(
            lpoptionsPath, payload, 0700,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        if (errorOut)
            *errorOut = QStringLiteral("Could not save CUPS printer options.");
        return false;
    }

    return true;
}

QString PrintersBridge::detectPaperSize()
{
    return detectPaperSizeWithCupsMedia(QString(), true, userLpoptionsPath(), paperSizeConfigPath());
}

QVariantMap PrintersBridge::status()
{
    const QVariantMap result = queryCupsStatus(userLpoptionsPath(), paperSizeConfigPath());
    m_queuesModel->update(result.value(QStringLiteral("queues")).toList());
    return result;
}

void PrintersBridge::refreshStatus()
{
    const QString lpoptionsPath = userLpoptionsPath();
    const QString paperSizePath = paperSizeConfigPath();
    m_async.run(
        QStringLiteral("status"),
        [lpoptionsPath, paperSizePath]() {
            return queryCupsStatus(lpoptionsPath, paperSizePath);
        },
        [this](QVariantMap info) {
            m_queuesModel->update(info.value(QStringLiteral("queues")).toList());
            emit statusReady(info);
        });
}

QVariantList PrintersBridge::jobs(const QString &queueName)
{
    return queryCupsJobs(queueName);
}

void PrintersBridge::refreshJobs(const QString &queueName)
{
    m_async.run(
        QStringLiteral("jobs:") + queueName,
        [queueName]() { return queryCupsJobs(queueName); },
        [this, queueName](QVariantList jobList) { emit jobsReady(queueName, jobList); });
}

void PrintersBridge::cancelPending()
{
    m_async.cancelAll();
}

void PrintersBridge::setPaperSize(const QString &size)
{
    if (!isCanonicalPaperSize(size)) {
        emit operationFinished(QStringLiteral("setPaperSize"), false,
                               QStringLiteral("Invalid paper size."));
        return;
    }

    const QByteArray payload = (size + QLatin1Char('\n')).toUtf8();
    if (!LerpPosix::writeAtomicFile(
            paperSizeConfigPath(), payload, 0700,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        emit operationFinished(QStringLiteral("setPaperSize"), false,
                               QStringLiteral("Could not save paper size preference."));
        return;
    }

    // Best-effort sync to ~/.cups/lpoptions so CUPS apps pick up the paper size change.
    const QString lpoptionsPath = userLpoptionsPath();
    if (!lpoptionsPath.isEmpty()) {
        const UserLpoptions lpopt = readUserLpoptions(lpoptionsPath);
        QString targetQueue;
        if (lpopt.defaultPrinter.isEmpty()) {
#ifdef LERP_HAVE_CUPS
            HttpHandle http(connectLocalCups());
            if (http)
                queryCupsDefaultMedia(http.ptr, &targetQueue);
#endif
            if (!isValidQueueName(targetQueue))
                targetQueue.clear();
        }
        if (!lpopt.defaultPrinter.isEmpty() || !targetQueue.isEmpty()) {
            QString lpErr;
            if (!updateUserLpoptions(targetQueue, size, &lpErr))
                qCInfo(lcPrintersBridge) << "setPaperSize lpoptions update failed:" << lpErr;
        }
    }

    emit printersChanged();
    emit operationFinished(QStringLiteral("setPaperSize"), true, QString());
}

void PrintersBridge::setDefaultPrinter(const QString &queueName)
{
    const QString op = QStringLiteral("setDefaultPrinter");
    if (!isValidQueueName(queueName)) {
        emit operationFinished(op, false, QStringLiteral("Invalid printer queue name."));
        return;
    }

    QString error;
    const bool ok = updateUserLpoptions(queueName, QString(), &error);
    if (ok) {
        emit printersChanged();
        emit operationFinished(op, true, QString());
        return;
    }

    qCInfo(lcPrintersBridge) << op << "failed:" << error;
    emit operationFinished(op, false, error);
}

void PrintersBridge::setPrinterPaused(const QString &queueName, bool paused)
{
    const QString op = QStringLiteral("setPrinterPaused");
    if (!isValidQueueName(queueName)) {
        emit operationFinished(op, false, QStringLiteral("Invalid printer queue name."));
        return;
    }
#ifndef LERP_HAVE_CUPS
    Q_UNUSED(paused);
    emit operationFinished(op, false, QStringLiteral("CUPS support was not compiled in."));
#else
    const ipp_op_t ippOp = paused ? IPP_OP_PAUSE_PRINTER : IPP_OP_RESUME_PRINTER;
    runAsyncOperation(op, [ippOp, queueName](QString *errorOut) {
        return executeCupsAdminOp(ippOp, queueName, false, errorOut);
    });
#endif
}

void PrintersBridge::cancelAllJobs(const QString &queueName)
{
    const QString op = QStringLiteral("cancelAllJobs");
    if (!isValidQueueName(queueName)) {
        emit operationFinished(op, false, QStringLiteral("Invalid printer queue name."));
        return;
    }
#ifndef LERP_HAVE_CUPS
    emit operationFinished(op, false, QStringLiteral("CUPS support was not compiled in."));
#else
    runAsyncOperation(op, [queueName](QString *errorOut) {
        return executeCupsAdminOp(IPP_OP_PURGE_JOBS, queueName, true, errorOut);
    });
#endif
}

void PrintersBridge::runAsyncOperation(const QString &op,
                                       std::function<bool(QString *errorOut)> work)
{
    QPointer<PrintersBridge> self(this);
    const std::shared_ptr<ShutdownGuard> guard = m_shutdown;
    QThread *thread = QThread::create([self, guard, op, work = std::move(work)]() {
        QString error;
        const bool ok = work(&error);
        std::lock_guard<std::mutex> shutdownLock(guard->mutex);
        if (!guard->alive)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, op, ok, error]() {
                if (!self)
                    return;
                if (ok)
                    emit self->printersChanged();
                else if (!error.isEmpty())
                    qCInfo(lcPrintersBridge) << op << "failed:" << error;
                emit self->operationFinished(op, ok, error);
            },
            Qt::QueuedConnection);
    });

    m_workers.append(thread);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread]() {
        m_workers.removeAll(thread);
    });
    thread->start();
}
