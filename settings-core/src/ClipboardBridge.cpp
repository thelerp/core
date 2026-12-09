#include "ClipboardBridge.h"
#include "PosixHelpers.h"

#include <QBuffer>
#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QRandomGenerator>
#include <QRawFont>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef LERP_HAVE_DATA_CONTROL
#include <wayland-client.h>
#include "ext-data-control-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
#endif

namespace {

constexpr qsizetype kMaxTextBytes = 1024 * 1024;
constexpr qsizetype kMaxImageBytes = 16 * 1024 * 1024;
constexpr int kMaxImageDim = 16384;
constexpr qint64 kMaxImagePixels = 64000000;
constexpr qsizetype kMaxHistoryJsonBytes = 64 * 1024 * 1024;
constexpr qsizetype kMaxEmojiFileBytes = 16 * 1024 * 1024;
constexpr int kMinEntriesLimit = 1;
constexpr int kMaxEntriesLimit = 1000;
constexpr int kPreviewMaxChars = 200;

#ifdef LERP_HAVE_DATA_CONTROL
constexpr qint64 kReceiveTimeoutMs = 500;
constexpr qint64 kSendTimeoutMs = 2000;
constexpr size_t kMaxOfferMimeTypes = 256;
constexpr size_t kMaxConcurrentIncoming = 4;
constexpr size_t kMaxConcurrentOutgoing = 16;
#endif

QString defaultCacheDir()
{
    return LerpPosix::xdgDir("XDG_CACHE_HOME", QStringLiteral(".cache"))
        + QStringLiteral("/lerp/bar");
}

bool isValidCacheDirPath(const QString &path)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return false;
    if (!QDir::isAbsolutePath(path) || LerpPosix::hasParentTraversalSegment(path))
        return false;
    const QString clean = QDir::cleanPath(path);
    return !clean.isEmpty() && clean != QLatin1String("/");
}

int openClipDirNoFollow(const QString &cacheDir)
{
    const int cacheFd = LerpPosix::openDirNoFollow(cacheDir);
    if (cacheFd < 0)
        return -1;
    const int clipFd = LerpPosix::openDirNoFollow(cacheFd, "clip");
    ::close(cacheFd);
    return clipFd;
}

bool writeAllFd(int fd, const char *data, size_t size)
{
    size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        written += static_cast<size_t>(n);
    }
    return true;
}

bool writePrivateFileAtomic(const QString &path, const QByteArray &data)
{
    if (path.isEmpty() || path.contains(QChar::Null) || LerpPosix::hasParentTraversalSegment(path))
        return false;

    const QString clean = QDir::cleanPath(path);
    if (!QDir::isAbsolutePath(clean))
        return false;

    const QFileInfo info(clean);
    const QString dir = info.path();
    const QString name = info.fileName();
    if (dir.isEmpty() || name.isEmpty()
        || name.contains(QLatin1Char('/'))
        || name == QLatin1String(".")
        || name == QLatin1String("..")) {
        return false;
    }

    const int dirFd = LerpPosix::openDirNoFollow(dir);
    if (dirFd < 0)
        return false;

    struct stat dirSt{};
    if (::fstat(dirFd, &dirSt) != 0 || !S_ISDIR(dirSt.st_mode) || dirSt.st_uid != ::geteuid()) {
        ::close(dirFd);
        return false;
    }

    int fd = -1;
    QByteArray tmpName;
    for (int attempt = 0; attempt < 16; ++attempt) {
        tmpName = QFile::encodeName(
            QStringLiteral(".%1.tmp.%2.%3")
                .arg(name)
                .arg(static_cast<qulonglong>(::getpid()))
                .arg(QRandomGenerator::global()->generate64(), 0, 16));
        do {
            fd = ::openat(dirFd, tmpName.constData(),
                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                          0600);
        } while (fd < 0 && errno == EINTR);
        if (fd >= 0)
            break;
        if (errno != EEXIST) {
            ::close(dirFd);
            return false;
        }
    }
    if (fd < 0) {
        ::close(dirFd);
        return false;
    }

    bool ok = (::fchmod(fd, 0600) == 0)
        && writeAllFd(fd, data.constData(), static_cast<size_t>(data.size()));

    if (::close(fd) != 0)
        ok = false;

    if (!ok) {
        ::unlinkat(dirFd, tmpName.constData(), 0);
        ::close(dirFd);
        return false;
    }

    const QByteArray targetName = QFile::encodeName(name);
    if (::renameat(dirFd, tmpName.constData(), dirFd, targetName.constData()) != 0) {
        ::unlinkat(dirFd, tmpName.constData(), 0);
        ::close(dirFd);
        return false;
    }

    ::close(dirFd);
    return true;
}

bool readBoundedRegularFd(int fd, qsizetype maxBytes, QByteArray *out)
{
    if (out)
        out->clear();
    if (fd < 0 || maxBytes < 0)
        return false;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        return false;

    if (st.st_size < 0 || st.st_size > maxBytes)
        return false;

    QByteArray buffer;
    if (st.st_size > 0)
        buffer.reserve(static_cast<qsizetype>(st.st_size));

    char chunk[16384];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            break;
        if (buffer.size() + static_cast<qsizetype>(n) > maxBytes)
            return false;
        buffer.append(chunk, static_cast<qsizetype>(n));
    }

    if (out)
        *out = std::move(buffer);
    return true;
}

bool readBoundedRegularFileAt(int dirFd, const char *fileName, qsizetype maxBytes, QByteArray *out)
{
    if (out)
        out->clear();
    if (dirFd < 0 || !fileName || fileName[0] == '\0' || maxBytes < 0)
        return false;

    int fd = -1;
    do {
        fd = ::openat(dirFd, fileName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return false;

    const bool ok = readBoundedRegularFd(fd, maxBytes, out);
    ::close(fd);
    return ok;
}

bool readBoundedRegularFile(const QString &path, qsizetype maxBytes, bool noFollow, QByteArray *out)
{
    if (out)
        out->clear();
    if (path.isEmpty() || maxBytes < 0)
        return false;

    const QByteArray encoded = QFile::encodeName(path);
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
    if (noFollow)
        flags |= O_NOFOLLOW;

    int fd = -1;
    do {
        fd = ::open(encoded.constData(), flags);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return false;

    const bool ok = readBoundedRegularFd(fd, maxBytes, out);
    ::close(fd);
    return ok;
}

bool isSafeImageExt(const QString &ext)
{
    return ext == QLatin1String("png")
        || ext == QLatin1String("jpeg")
        || ext == QLatin1String("webp")
        || ext == QLatin1String("bmp")
        || ext == QLatin1String("gif");
}

QString extForImageMime(const QString &mime)
{
    const QString lower = mime.trimmed().section(QLatin1Char(';'), 0, 0).trimmed().toLower();
    if (lower == QLatin1String("image/png"))
        return QStringLiteral("png");
    if (lower == QLatin1String("image/jpeg") || lower == QLatin1String("image/jpg"))
        return QStringLiteral("jpeg");
    if (lower == QLatin1String("image/webp"))
        return QStringLiteral("webp");
    if (lower == QLatin1String("image/bmp") || lower == QLatin1String("image/x-bmp"))
        return QStringLiteral("bmp");
    if (lower == QLatin1String("image/gif"))
        return QStringLiteral("gif");
    return {};
}

QString mimeForSafeImageExt(const QString &ext)
{
    if (ext == QLatin1String("png"))
        return QStringLiteral("image/png");
    if (ext == QLatin1String("jpeg"))
        return QStringLiteral("image/jpeg");
    if (ext == QLatin1String("webp"))
        return QStringLiteral("image/webp");
    if (ext == QLatin1String("bmp"))
        return QStringLiteral("image/bmp");
    if (ext == QLatin1String("gif"))
        return QStringLiteral("image/gif");
    return {};
}

QString computeSha256Hex(const QByteArray &data)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

bool isAcceptableImageSize(const QSize &sz)
{
    return sz.isValid()
        && sz.width() > 0 && sz.height() > 0
        && sz.width() <= kMaxImageDim && sz.height() <= kMaxImageDim
        && static_cast<qint64>(sz.width()) * sz.height() <= kMaxImagePixels;
}

QSize inspectImageDimensions(const QByteArray &data)
{
    QByteArray copy = data;
    QBuffer buffer(&copy);
    if (buffer.open(QIODevice::ReadOnly)) {
        QImageReader reader(&buffer);
        const QSize sz = reader.size();
        if (sz.isValid())
            return isAcceptableImageSize(sz) ? sz : QSize();
    }

    const QImage image = QImage::fromData(data);
    if (!image.isNull() && isAcceptableImageSize(image.size()))
        return image.size();
    return {};
}

bool fontHasColorTable(const QFont &font)
{
    const QRawFont raw = QRawFont::fromFont(font);
    if (!raw.isValid())
        return false;
    return !raw.fontTable("CBDT").isEmpty()
        || !raw.fontTable("COLR").isEmpty()
        || !raw.fontTable("sbix").isEmpty()
        || !raw.fontTable("SVG ").isEmpty();
}

QString decodeXmlEntities(QString value)
{
    value.replace(QStringLiteral("&quot;"), QStringLiteral("\""));
    value.replace(QStringLiteral("&apos;"), QStringLiteral("'"));
    value.replace(QStringLiteral("&lt;"), QStringLiteral("<"));
    value.replace(QStringLiteral("&gt;"), QStringLiteral(">"));
    value.replace(QStringLiteral("&amp;"), QStringLiteral("&"));
    return value;
}

QHash<QString, QString> parseCldrAnnotations(const QString &cldrText)
{
    QHash<QString, QString> annotations;
    if (cldrText.isEmpty())
        return annotations;

    static const QRegularExpression tagRe(
        QStringLiteral("<annotation\\b([^>]*)>([^<]*)</annotation>"));
    static const QRegularExpression ttsRe(
        QStringLiteral("\\btype\\s*=\\s*[\"']tts[\"']"));
    static const QRegularExpression cpRe(
        QStringLiteral("\\bcp\\s*=\\s*[\"']([^\"']*)[\"']"));

    auto it = tagRe.globalMatch(cldrText);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString attrs = m.captured(1);
        if (ttsRe.match(attrs).hasMatch())
            continue;
        const QRegularExpressionMatch cp = cpRe.match(attrs);
        if (!cp.hasMatch())
            continue;

        QString key = decodeXmlEntities(cp.captured(1));
        key.remove(QChar(0xFE0F));
        const QString val = decodeXmlEntities(m.captured(2));
        auto existing = annotations.find(key);
        if (existing == annotations.end())
            annotations.insert(key, val);
        else
            existing.value() += QStringLiteral(" | ") + val;
    }

    return annotations;
}

QVariantList parseEmojiRows(const QString &testPart, const QHash<QString, QString> &annotations)
{
    static const QStringList kGroups = {
        QStringLiteral("Smileys & Emotion"),
        QStringLiteral("People & Body"),
        QStringLiteral("Animals & Nature"),
        QStringLiteral("Food & Drink"),
        QStringLiteral("Travel & Places"),
        QStringLiteral("Activities"),
        QStringLiteral("Objects"),
        QStringLiteral("Symbols"),
        QStringLiteral("Flags"),
    };
    static const QRegularExpression groupRe(QStringLiteral("^#\\s*group:\\s*(.*)$"));
    static const QRegularExpression subgroupRe(QStringLiteral("^#\\s*subgroup:"));
    static const QRegularExpression emojiRe(
        QStringLiteral("^([0-9A-Fa-f]+(?:\\s+[0-9A-Fa-f]+)*)\\s*;\\s*fully-qualified\\s*#\\s*(\\S+)\\s+E[0-9.]+\\s+(.+)$"));

    int category = -1;
    QVariantList parsed;
    const QStringList lines = testPart.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith(QLatin1Char('#'))) {
            const QRegularExpressionMatch gm = groupRe.match(line);
            if (gm.hasMatch()) {
                category = kGroups.indexOf(gm.captured(1).trimmed());
                continue;
            }
            if (subgroupRe.match(line).hasMatch())
                continue;
            continue;
        }
        if (category < 0)
            continue;

        const QRegularExpressionMatch em = emojiRe.match(line);
        if (!em.hasMatch())
            continue;

        const QString title = em.captured(3).trimmed();
        if (title.contains(QStringLiteral("skin tone"), Qt::CaseInsensitive))
            continue;

        const QString glyph = em.captured(2);
        QString glyphKey = glyph;
        glyphKey.remove(QChar(0xFE0F));

        QString extra = annotations.value(glyphKey);
        extra.remove(QChar(0xFE0F));
        extra.replace(QStringLiteral(" | "), QStringLiteral(" "));
        extra = extra.trimmed();

        const QString search = extra.isEmpty()
            ? title.toLower()
            : (title + QLatin1Char(' ') + extra).toLower();

        parsed.append(QVariant(QVariantList{glyph, title, extra, category, search}));
    }

    return parsed;
}

#ifdef LERP_HAVE_DATA_CONTROL

struct MimeChoice {
    QString offeredMime;
    QString normalizedMime;
    QString kind;
    QString ext;
    qsizetype maxBytes = 0;

    bool valid() const { return !offeredMime.isEmpty(); }
};

MimeChoice pickPreferredMime(const QStringList &mimeTypes)
{
    auto findMatch = [&](const QString &target) -> QString {
        for (const QString &m : mimeTypes) {
            if (m.compare(target, Qt::CaseInsensitive) == 0)
                return m;
        }
        return {};
    };

    static const std::pair<const char *, const char *> kImagePrefs[] = {
        {"image/png", "png"},
        {"image/jpeg", "jpeg"},
        {"image/webp", "webp"},
        {"image/bmp", "bmp"},
        {"image/gif", "gif"},
    };
    for (const auto &pref : kImagePrefs) {
        const QString target = QLatin1String(pref.first);
        const QString hit = findMatch(target);
        if (!hit.isEmpty()) {
            return {hit, target, QStringLiteral("image"), QLatin1String(pref.second), kMaxImageBytes};
        }
    }

    for (const QString &m : mimeTypes) {
        const QString compact = m.trimmed().toLower().remove(QLatin1Char(' '));
        if (compact == QLatin1String("text/plain;charset=utf-8")) {
            return {m, QStringLiteral("text/plain;charset=utf-8"), QStringLiteral("text"), QString(), kMaxTextBytes};
        }
    }
    if (const QString hit = findMatch(QStringLiteral("text/plain")); !hit.isEmpty())
        return {hit, QStringLiteral("text/plain"), QStringLiteral("text"), QString(), kMaxTextBytes};
    if (const QString hit = findMatch(QStringLiteral("UTF8_STRING")); !hit.isEmpty())
        return {hit, QStringLiteral("text/plain;charset=utf-8"), QStringLiteral("text"), QString(), kMaxTextBytes};

    return {};
}

void blockAndDrainSigpipe()
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    ::pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

void drainPendingSigpipe()
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    timespec ts{0, 0};
    while (::sigtimedwait(&set, nullptr, &ts) == SIGPIPE) {
    }
}

void writeWakeByte(int fd)
{
    if (fd < 0)
        return;
    const char b = 1;
    ssize_t r;
    do {
        r = ::write(fd, &b, 1);
    } while (r < 0 && errno == EINTR);
}

void drainWakePipe(int fd)
{
    if (fd < 0)
        return;
    char buf[64];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
    }
}

#endif

} // namespace

struct ClipboardBridge::Entry {
    qint64 id = 0;
    qint64 ts = 0;
    QString kind;
    QString text;
    QString preview;
    QString mime;
    qint64 bytes = 0;
    QString path;
    QString ext;
    QString dims;
    QString hash;
};

struct ClipboardBridge::Impl {
    std::vector<Entry> entries;

#ifdef LERP_HAVE_DATA_CONTROL
    struct SetSelectionCmd {
        QStringList mimeTypes;
        QString primaryMime;
        std::shared_ptr<const QByteArray> payload;
        std::shared_ptr<const QByteArray> pngFallback;
        QString hash;
    };

    struct OfferState {
        void *proxy = nullptr;
        bool isExt = false;
        QStringList mimeTypes;
    };

    struct SourceState {
        Impl *impl = nullptr;
        void *proxy = nullptr;
        bool isExt = false;
        QString primaryMime;
        std::shared_ptr<const QByteArray> payload;
        std::shared_ptr<const QByteArray> pngFallback;
        QString hash;
    };

    struct IncomingTransfer {
        int fd = -1;
        QString kind;
        QString mime;
        QString ext;
        qsizetype maxBytes = 0;
        bool initialSelection = false;
        QByteArray data;
        std::chrono::steady_clock::time_point deadline;
    };

    struct OutgoingTransfer {
        int fd = -1;
        std::shared_ptr<const QByteArray> payload;
        qsizetype offset = 0;
        std::chrono::steady_clock::time_point deadline;
    };

    QString selfSentinelMime;
    std::thread workerThread;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> workerRunning{false};
    int wakeupPipe[2] = {-1, -1};

    std::mutex cmdMutex;
    std::deque<SetSelectionCmd> pendingCommands;

    ClipboardBridge *owner = nullptr;
    quint64 generation = 0;

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_seat *seat = nullptr;
    ext_data_control_manager_v1 *extManager = nullptr;
    ext_data_control_device_v1 *extDevice = nullptr;
    zwlr_data_control_manager_v1 *wlrManager = nullptr;
    zwlr_data_control_device_v1 *wlrDevice = nullptr;

    uint32_t seatName = 0;
    uint32_t seatVersion = 0;
    bool hasSeat = false;

    uint32_t extMgrName = 0;
    uint32_t extMgrVersion = 0;
    bool hasExtMgr = false;

    uint32_t wlrMgrName = 0;
    uint32_t wlrMgrVersion = 0;
    bool hasWlrMgr = false;

    bool useExt = false;
    bool deviceFinished = false;
    bool seenFirstSelection = false;

    std::unordered_map<void *, std::unique_ptr<OfferState>> pendingOffers;
    std::deque<void *> pendingOfferOrder;
    std::unique_ptr<OfferState> currentSelectionOffer;

    std::unordered_map<void *, std::unique_ptr<SourceState>> activeSources;
    void *activeSourceProxy = nullptr;
    QString activeSourceHash;

    std::vector<IncomingTransfer> incomingTransfers;
    std::vector<OutgoingTransfer> outgoingTransfers;

    void destroyOfferProxy(void *proxy, bool isExt)
    {
        if (!proxy)
            return;
        if (isExt)
            ext_data_control_offer_v1_destroy(static_cast<ext_data_control_offer_v1 *>(proxy));
        else
            zwlr_data_control_offer_v1_destroy(static_cast<zwlr_data_control_offer_v1 *>(proxy));
    }

    void destroySourceProxy(void *proxy, bool isExt)
    {
        if (!proxy)
            return;
        if (isExt)
            ext_data_control_source_v1_destroy(static_cast<ext_data_control_source_v1 *>(proxy));
        else
            zwlr_data_control_source_v1_destroy(static_cast<zwlr_data_control_source_v1 *>(proxy));
    }

    void erasePendingOffer(void *proxy)
    {
        pendingOffers.erase(proxy);
        pendingOfferOrder.erase(
            std::remove(pendingOfferOrder.begin(), pendingOfferOrder.end(), proxy),
            pendingOfferOrder.end());
    }

    void evictOldestPendingOffer()
    {
        while (pendingOffers.size() >= 64) {
            void *victim = nullptr;
            while (!pendingOfferOrder.empty()) {
                void *cand = pendingOfferOrder.front();
                pendingOfferOrder.pop_front();
                if (pendingOffers.find(cand) != pendingOffers.end()) {
                    victim = cand;
                    break;
                }
            }
            if (!victim) {
                if (pendingOffers.empty())
                    break;
                victim = pendingOffers.begin()->first;
            }
            auto it = pendingOffers.find(victim);
            if (it != pendingOffers.end()) {
                destroyOfferProxy(it->first, it->second->isExt);
                pendingOffers.erase(it);
            }
        }
    }

    void handlePrimarySelection(void *offerProxy, bool isExt)
    {
        if (!offerProxy)
            return;
        if (currentSelectionOffer && currentSelectionOffer->proxy == offerProxy)
            return;
        destroyOfferProxy(offerProxy, isExt);
        erasePendingOffer(offerProxy);
    }

    void handleSelection(void *offerProxy, bool isExt)
    {
        const bool isInitial = !seenFirstSelection;
        seenFirstSelection = true;

        if (!currentSelectionOffer || currentSelectionOffer->proxy != offerProxy) {
            if (currentSelectionOffer) {
                destroyOfferProxy(currentSelectionOffer->proxy, currentSelectionOffer->isExt);
                currentSelectionOffer.reset();
            }

            if (!offerProxy)
                return;

            auto it = pendingOffers.find(offerProxy);
            if (it != pendingOffers.end()) {
                currentSelectionOffer = std::move(it->second);
                erasePendingOffer(offerProxy);
            } else {
                auto offer = std::make_unique<OfferState>();
                offer->proxy = offerProxy;
                offer->isExt = isExt;
                currentSelectionOffer = std::move(offer);
                return;
            }
        }

        OfferState *offer = currentSelectionOffer.get();
        if (!offer)
            return;

        if (offer->mimeTypes.contains(selfSentinelMime))
            return;

        if (ClipboardBridge::shouldIgnoreMimeTypes(offer->mimeTypes))
            return;

        const MimeChoice choice = pickPreferredMime(offer->mimeTypes);
        if (!choice.valid())
            return;

        if (incomingTransfers.size() >= kMaxConcurrentIncoming) {
            ::close(incomingTransfers.front().fd);
            incomingTransfers.erase(incomingTransfers.begin());
        }

        int fds[2] = {-1, -1};
        if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0)
            return;

        const QByteArray mimeUtf8 = choice.offeredMime.toUtf8();
        if (isExt) {
            ext_data_control_offer_v1_receive(
                static_cast<ext_data_control_offer_v1 *>(offerProxy),
                mimeUtf8.constData(),
                fds[1]);
        } else {
            zwlr_data_control_offer_v1_receive(
                static_cast<zwlr_data_control_offer_v1 *>(offerProxy),
                mimeUtf8.constData(),
                fds[1]);
        }
        ::close(fds[1]);
        wl_display_flush(display);

        IncomingTransfer xfer;
        xfer.fd = fds[0];
        xfer.kind = choice.kind;
        xfer.mime = choice.normalizedMime;
        xfer.ext = choice.ext;
        xfer.maxBytes = choice.maxBytes;
        xfer.initialSelection = isInitial;
        xfer.deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(kReceiveTimeoutMs);
        incomingTransfers.push_back(std::move(xfer));
    }

    void handleSourceSend(SourceState *src, const char *mimeType, int32_t fd)
    {
        if (fd < 0)
            return;
        if (!src || !mimeType) {
            ::close(fd);
            return;
        }

        const QString requested = QString::fromUtf8(mimeType);
        if (requested == selfSentinelMime) {
            ::close(fd);
            return;
        }

        std::shared_ptr<const QByteArray> bytes = src->payload;
        if (requested.compare(QStringLiteral("image/png"), Qt::CaseInsensitive) == 0
            && src->primaryMime.compare(QStringLiteral("image/png"), Qt::CaseInsensitive) != 0
            && src->pngFallback && !src->pngFallback->isEmpty()) {
            bytes = src->pngFallback;
        }

        if (!bytes || bytes->isEmpty()) {
            ::close(fd);
            return;
        }

        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            ::close(fd);
            return;
        }

        qsizetype offset = 0;
        while (offset < bytes->size()) {
            const ssize_t n = ::write(fd, bytes->constData() + offset,
                                      static_cast<size_t>(bytes->size() - offset));
            if (n > 0) {
                offset += static_cast<qsizetype>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (outgoingTransfers.size() < kMaxConcurrentOutgoing) {
                    OutgoingTransfer out;
                    out.fd = fd;
                    out.payload = std::move(bytes);
                    out.offset = offset;
                    out.deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(kSendTimeoutMs);
                    outgoingTransfers.push_back(std::move(out));
                    return;
                }
                break;
            }
            if (n < 0 && errno == EPIPE)
                drainPendingSigpipe();
            break;
        }

        ::close(fd);
    }

    void handleSourceCancelled(void *sourceProxy, bool isExt)
    {
        auto it = activeSources.find(sourceProxy);
        if (it != activeSources.end()) {
            if (activeSourceProxy == sourceProxy) {
                activeSourceProxy = nullptr;
                activeSourceHash.clear();
            }
            activeSources.erase(it);
        }
        destroySourceProxy(sourceProxy, isExt);
    }

    void applySetSelection(SetSelectionCmd cmd)
    {
        if (deviceFinished)
            return;

        if (useExt) {
            if (!extManager || !extDevice)
                return;
            ext_data_control_source_v1 *src = ext_data_control_manager_v1_create_data_source(extManager);
            if (!src)
                return;

            auto state = std::make_unique<SourceState>();
            state->impl = this;
            state->proxy = src;
            state->isExt = true;
            state->primaryMime = cmd.primaryMime;
            state->payload = std::move(cmd.payload);
            state->pngFallback = std::move(cmd.pngFallback);
            state->hash = cmd.hash;

            static const ext_data_control_source_v1_listener kExtSourceListener = {
                [](void *data, ext_data_control_source_v1 *, const char *mime, int32_t fd) {
                    auto *s = static_cast<SourceState *>(data);
                    s->impl->handleSourceSend(s, mime, fd);
                },
                [](void *data, ext_data_control_source_v1 *proxy) {
                    auto *s = static_cast<SourceState *>(data);
                    s->impl->handleSourceCancelled(proxy, true);
                },
            };

            ext_data_control_source_v1_add_listener(src, &kExtSourceListener, state.get());
            for (const QString &mime : cmd.mimeTypes) {
                const QByteArray utf8 = mime.toUtf8();
                ext_data_control_source_v1_offer(src, utf8.constData());
            }
            const QByteArray sentinel = selfSentinelMime.toUtf8();
            ext_data_control_source_v1_offer(src, sentinel.constData());

            activeSourceProxy = src;
            activeSourceHash = state->hash;
            activeSources.emplace(src, std::move(state));
            ext_data_control_device_v1_set_selection(extDevice, src);
            wl_display_flush(display);
        } else {
            if (!wlrManager || !wlrDevice)
                return;
            zwlr_data_control_source_v1 *src = zwlr_data_control_manager_v1_create_data_source(wlrManager);
            if (!src)
                return;

            auto state = std::make_unique<SourceState>();
            state->impl = this;
            state->proxy = src;
            state->isExt = false;
            state->primaryMime = cmd.primaryMime;
            state->payload = std::move(cmd.payload);
            state->pngFallback = std::move(cmd.pngFallback);
            state->hash = cmd.hash;

            static const zwlr_data_control_source_v1_listener kWlrSourceListener = {
                [](void *data, zwlr_data_control_source_v1 *, const char *mime, int32_t fd) {
                    auto *s = static_cast<SourceState *>(data);
                    s->impl->handleSourceSend(s, mime, fd);
                },
                [](void *data, zwlr_data_control_source_v1 *proxy) {
                    auto *s = static_cast<SourceState *>(data);
                    s->impl->handleSourceCancelled(proxy, false);
                },
            };

            zwlr_data_control_source_v1_add_listener(src, &kWlrSourceListener, state.get());
            for (const QString &mime : cmd.mimeTypes) {
                const QByteArray utf8 = mime.toUtf8();
                zwlr_data_control_source_v1_offer(src, utf8.constData());
            }
            const QByteArray sentinel = selfSentinelMime.toUtf8();
            zwlr_data_control_source_v1_offer(src, sentinel.constData());

            activeSourceProxy = src;
            activeSourceHash = state->hash;
            activeSources.emplace(src, std::move(state));
            zwlr_data_control_device_v1_set_selection(wlrDevice, src);
            wl_display_flush(display);
        }
    }

    void processPendingCommands()
    {
        std::deque<SetSelectionCmd> batch;
        {
            std::lock_guard<std::mutex> lock(cmdMutex);
            batch.swap(pendingCommands);
        }
        while (!batch.empty()) {
            applySetSelection(std::move(batch.front()));
            batch.pop_front();
        }
    }

    void postStateUpdate(bool hasAvailable, bool availableVal, bool activeVal)
    {
        ClipboardBridge *target = owner;
        const quint64 gen = generation;
        if (!target)
            return;
        QMetaObject::invokeMethod(
            target,
            [target, gen, hasAvailable, availableVal, activeVal]() {
                if (target->m_generation != gen)
                    return;
                if (hasAvailable)
                    target->setAvailable(availableVal);
                target->setActive(activeVal);
            },
            Qt::QueuedConnection);
    }

    void postCaptured(const QString &kind, const QString &mime, const QString &ext,
                      QByteArray data, bool initialSelection)
    {
        if (data.isEmpty())
            return;
        if (!activeSourceHash.isEmpty() && computeSha256Hex(data) == activeSourceHash)
            return;

        ClipboardBridge *target = owner;
        const quint64 gen = generation;
        if (!target)
            return;
        QMetaObject::invokeMethod(
            target,
            [target, gen, kind, mime, ext, payload = std::move(data), initialSelection]() {
                if (target->m_generation != gen)
                    return;
                target->recordCapturedPayload(kind, mime, ext, payload, initialSelection);
            },
            Qt::QueuedConnection);
    }

    void cleanupWayland()
    {
        for (auto &in : incomingTransfers) {
            if (in.fd >= 0)
                ::close(in.fd);
        }
        incomingTransfers.clear();

        for (auto &out : outgoingTransfers) {
            if (out.fd >= 0)
                ::close(out.fd);
        }
        outgoingTransfers.clear();

        for (auto &kv : pendingOffers)
            destroyOfferProxy(kv.first, kv.second->isExt);
        pendingOffers.clear();
        pendingOfferOrder.clear();

        if (currentSelectionOffer) {
            destroyOfferProxy(currentSelectionOffer->proxy, currentSelectionOffer->isExt);
            currentSelectionOffer.reset();
        }

        for (auto &kv : activeSources)
            destroySourceProxy(kv.first, kv.second->isExt);
        activeSources.clear();
        activeSourceProxy = nullptr;
        activeSourceHash.clear();

        if (extDevice) {
            ext_data_control_device_v1_destroy(extDevice);
            extDevice = nullptr;
        }
        if (extManager) {
            ext_data_control_manager_v1_destroy(extManager);
            extManager = nullptr;
        }
        if (wlrDevice) {
            zwlr_data_control_device_v1_destroy(wlrDevice);
            wlrDevice = nullptr;
        }
        if (wlrManager) {
            zwlr_data_control_manager_v1_destroy(wlrManager);
            wlrManager = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
        }
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (display) {
            wl_display_disconnect(display);
            display = nullptr;
        }

        hasSeat = false;
        hasExtMgr = false;
        hasWlrMgr = false;
        useExt = false;
        deviceFinished = false;
        seenFirstSelection = false;
    }

    void runWorker()
    {
        blockAndDrainSigpipe();

        display = wl_display_connect(nullptr);
        if (!display) {
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        registry = wl_display_get_registry(display);
        if (!registry) {
            cleanupWayland();
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        static const wl_registry_listener kRegistryListener = {
            [](void *data, wl_registry *, uint32_t name, const char *iface, uint32_t version) {
                auto *self = static_cast<Impl *>(data);
                if (!self->hasSeat && std::strcmp(iface, wl_seat_interface.name) == 0) {
                    self->seatName = name;
                    self->seatVersion = version;
                    self->hasSeat = true;
                } else if (!self->hasExtMgr
                           && std::strcmp(iface, ext_data_control_manager_v1_interface.name) == 0) {
                    self->extMgrName = name;
                    self->extMgrVersion = version;
                    self->hasExtMgr = true;
                } else if (!self->hasWlrMgr
                           && std::strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0) {
                    self->wlrMgrName = name;
                    self->wlrMgrVersion = version;
                    self->hasWlrMgr = true;
                }
            },
            [](void *data, wl_registry *, uint32_t name) {
                auto *self = static_cast<Impl *>(data);
                if (self->hasSeat && self->seatName == name)
                    self->hasSeat = false;
                if (self->hasExtMgr && self->extMgrName == name)
                    self->hasExtMgr = false;
                if (self->hasWlrMgr && self->wlrMgrName == name)
                    self->hasWlrMgr = false;
            },
        };

        wl_registry_add_listener(registry, &kRegistryListener, this);
        if (wl_display_roundtrip(display) < 0) {
            cleanupWayland();
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        if (!hasSeat || (!hasExtMgr && !hasWlrMgr)) {
            cleanupWayland();
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        seat = static_cast<wl_seat *>(
            wl_registry_bind(registry, seatName, &wl_seat_interface, std::min<uint32_t>(seatVersion, 1u)));

        if (hasExtMgr) {
            useExt = true;
            extManager = static_cast<ext_data_control_manager_v1 *>(
                wl_registry_bind(registry, extMgrName, &ext_data_control_manager_v1_interface,
                                 std::min<uint32_t>(extMgrVersion, 1u)));
            if (seat && extManager)
                extDevice = ext_data_control_manager_v1_get_data_device(extManager, seat);
        } else {
            useExt = false;
            wlrManager = static_cast<zwlr_data_control_manager_v1 *>(
                wl_registry_bind(registry, wlrMgrName, &zwlr_data_control_manager_v1_interface,
                                 std::min<uint32_t>(wlrMgrVersion, 2u)));
            if (seat && wlrManager)
                wlrDevice = zwlr_data_control_manager_v1_get_data_device(wlrManager, seat);
        }

        if (!seat || (useExt ? !extDevice : !wlrDevice)) {
            cleanupWayland();
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        if (useExt) {
            static const ext_data_control_offer_v1_listener kExtOfferListener = {
                [](void *data, ext_data_control_offer_v1 *, const char *mime) {
                    auto *offer = static_cast<OfferState *>(data);
                    if (offer->mimeTypes.size() < static_cast<qsizetype>(kMaxOfferMimeTypes) && mime)
                        offer->mimeTypes.append(QString::fromUtf8(mime));
                },
            };
            static const ext_data_control_device_v1_listener kExtDeviceListener = {
                [](void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *id) {
                    auto *self = static_cast<Impl *>(data);
                    if (!id)
                        return;
                    if (self->pendingOffers.size() >= 64)
                        self->evictOldestPendingOffer();
                    auto offer = std::make_unique<OfferState>();
                    offer->proxy = id;
                    offer->isExt = true;
                    ext_data_control_offer_v1_add_listener(id, &kExtOfferListener, offer.get());
                    self->pendingOffers.emplace(id, std::move(offer));
                    self->pendingOfferOrder.push_back(id);
                },
                [](void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *id) {
                    static_cast<Impl *>(data)->handleSelection(id, true);
                },
                [](void *data, ext_data_control_device_v1 *) {
                    static_cast<Impl *>(data)->deviceFinished = true;
                },
                [](void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *id) {
                    static_cast<Impl *>(data)->handlePrimarySelection(id, true);
                },
            };
            ext_data_control_device_v1_add_listener(extDevice, &kExtDeviceListener, this);
        } else {
            static const zwlr_data_control_offer_v1_listener kWlrOfferListener = {
                [](void *data, zwlr_data_control_offer_v1 *, const char *mime) {
                    auto *offer = static_cast<OfferState *>(data);
                    if (offer->mimeTypes.size() < static_cast<qsizetype>(kMaxOfferMimeTypes) && mime)
                        offer->mimeTypes.append(QString::fromUtf8(mime));
                },
            };
            static const zwlr_data_control_device_v1_listener kWlrDeviceListener = {
                [](void *data, zwlr_data_control_device_v1 *, zwlr_data_control_offer_v1 *id) {
                    auto *self = static_cast<Impl *>(data);
                    if (!id)
                        return;
                    if (self->pendingOffers.size() >= 64)
                        self->evictOldestPendingOffer();
                    auto offer = std::make_unique<OfferState>();
                    offer->proxy = id;
                    offer->isExt = false;
                    zwlr_data_control_offer_v1_add_listener(id, &kWlrOfferListener, offer.get());
                    self->pendingOffers.emplace(id, std::move(offer));
                    self->pendingOfferOrder.push_back(id);
                },
                [](void *data, zwlr_data_control_device_v1 *, zwlr_data_control_offer_v1 *id) {
                    static_cast<Impl *>(data)->handleSelection(id, false);
                },
                [](void *data, zwlr_data_control_device_v1 *) {
                    static_cast<Impl *>(data)->deviceFinished = true;
                },
                [](void *data, zwlr_data_control_device_v1 *, zwlr_data_control_offer_v1 *id) {
                    static_cast<Impl *>(data)->handlePrimarySelection(id, false);
                },
            };
            zwlr_data_control_device_v1_add_listener(wlrDevice, &kWlrDeviceListener, this);
        }

        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            cleanupWayland();
            workerRunning.store(false);
            postStateUpdate(true, false, false);
            return;
        }

        postStateUpdate(true, true, true);

        const int displayFd = wl_display_get_fd(display);
        bool disconnected = false;

        while (!stopRequested.load() && !deviceFinished && !disconnected) {
            processPendingCommands();
            if (stopRequested.load() || deviceFinished)
                break;

            while (wl_display_prepare_read(display) != 0) {
                if (wl_display_dispatch_pending(display) < 0) {
                    disconnected = true;
                    break;
                }
            }
            if (disconnected)
                break;
            if (stopRequested.load() || deviceFinished) {
                wl_display_cancel_read(display);
                break;
            }

            bool needFlush = false;
            if (wl_display_flush(display) < 0) {
                if (errno == EAGAIN) {
                    needFlush = true;
                } else if (errno != EPIPE) {
                    wl_display_cancel_read(display);
                    disconnected = true;
                    break;
                }
            }

            std::vector<pollfd> pfds;
            pfds.reserve(2 + incomingTransfers.size() + outgoingTransfers.size());
            pfds.push_back({displayFd, static_cast<short>(POLLIN | (needFlush ? POLLOUT : 0)), 0});
            pfds.push_back({wakeupPipe[0], POLLIN, 0});

            const size_t inBase = pfds.size();
            for (const auto &in : incomingTransfers)
                pfds.push_back({in.fd, POLLIN, 0});

            const size_t outBase = pfds.size();
            for (const auto &out : outgoingTransfers)
                pfds.push_back({out.fd, POLLOUT, 0});

            int timeoutMs = -1;
            if (!incomingTransfers.empty() || !outgoingTransfers.empty()) {
                const auto now = std::chrono::steady_clock::now();
                auto earliest = now + std::chrono::hours(1);
                for (const auto &in : incomingTransfers)
                    earliest = std::min(earliest, in.deadline);
                for (const auto &out : outgoingTransfers)
                    earliest = std::min(earliest, out.deadline);
                const auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - now).count();
                timeoutMs = static_cast<int>(std::clamp<qint64>(diff, 0, 10000));
            }

            const int ret = ::poll(pfds.data(), pfds.size(), timeoutMs);
            if (ret < 0) {
                wl_display_cancel_read(display);
                if (errno == EINTR)
                    continue;
                disconnected = true;
                break;
            }

            bool shouldDispatch = false;
            if (pfds[0].revents & POLLNVAL) {
                wl_display_cancel_read(display);
                disconnected = true;
                break;
            } else if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
                if (wl_display_read_events(display) < 0) {
                    disconnected = true;
                    break;
                }
                shouldDispatch = true;
            } else {
                wl_display_cancel_read(display);
            }

            if (needFlush && (pfds[0].revents & POLLOUT)) {
                if (wl_display_flush(display) < 0 && errno != EAGAIN && errno != EPIPE) {
                    disconnected = true;
                    break;
                }
            }

            if (pfds[1].revents & POLLIN)
                drainWakePipe(wakeupPipe[0]);

            const auto now = std::chrono::steady_clock::now();

            for (size_t i = incomingTransfers.size(); i > 0; --i) {
                const size_t idx = i - 1;
                auto &xfer = incomingTransfers[idx];
                const short revents = pfds[inBase + idx].revents;
                bool done = false;
                bool failed = false;

                if (revents & POLLNVAL) {
                    failed = true;
                    done = true;
                } else if (revents & (POLLIN | POLLHUP | POLLERR)) {
                    char chunk[16384];
                    for (;;) {
                        const ssize_t n = ::read(xfer.fd, chunk, sizeof(chunk));
                        if (n > 0) {
                            if (xfer.data.size() + static_cast<qsizetype>(n) > xfer.maxBytes) {
                                failed = true;
                                done = true;
                                break;
                            }
                            xfer.data.append(chunk, static_cast<qsizetype>(n));
                            continue;
                        }
                        if (n == 0) {
                            done = true;
                            break;
                        }
                        if (errno == EINTR)
                            continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                            break;
                        failed = true;
                        done = true;
                        break;
                    }
                }

                if (!done && now >= xfer.deadline) {
                    failed = true;
                    done = true;
                }

                if (done) {
                    if (!(revents & POLLNVAL) && xfer.fd >= 0)
                        ::close(xfer.fd);
                    if (!failed && !xfer.data.isEmpty()) {
                        postCaptured(xfer.kind, xfer.mime, xfer.ext,
                                     std::move(xfer.data), xfer.initialSelection);
                    }
                    incomingTransfers.erase(incomingTransfers.begin() + static_cast<ptrdiff_t>(idx));
                }
            }

            for (size_t i = outgoingTransfers.size(); i > 0; --i) {
                const size_t idx = i - 1;
                auto &xfer = outgoingTransfers[idx];
                const short revents = pfds[outBase + idx].revents;
                bool done = false;

                if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    done = true;
                } else if (revents & POLLOUT) {
                    while (xfer.offset < xfer.payload->size()) {
                        const ssize_t n = ::write(
                            xfer.fd,
                            xfer.payload->constData() + xfer.offset,
                            static_cast<size_t>(xfer.payload->size() - xfer.offset));
                        if (n > 0) {
                            xfer.offset += static_cast<qsizetype>(n);
                            continue;
                        }
                        if (n < 0 && errno == EINTR)
                            continue;
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                            break;
                        if (n < 0 && errno == EPIPE)
                            drainPendingSigpipe();
                        done = true;
                        break;
                    }
                    if (xfer.offset >= xfer.payload->size())
                        done = true;
                }

                if (!done && now >= xfer.deadline)
                    done = true;

                if (done) {
                    ::close(xfer.fd);
                    outgoingTransfers.erase(outgoingTransfers.begin() + static_cast<ptrdiff_t>(idx));
                }
            }

            if (shouldDispatch) {
                if (wl_display_dispatch_pending(display) < 0) {
                    disconnected = true;
                    break;
                }
            }
        }

        cleanupWayland();
        workerRunning.store(false);
        if (!stopRequested.load())
            postStateUpdate(true, false, false);
    }
#endif
};

ClipboardBridge::ClipboardBridge(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Impl>())
{
#ifdef LERP_HAVE_DATA_CONTROL
    d->owner = this;
    d->selfSentinelMime = QStringLiteral("application/x-lerp-clipboard-self-%1-%2")
        .arg(static_cast<qulonglong>(::getpid()))
        .arg(reinterpret_cast<quintptr>(this), 0, 16);
    m_available = !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")
        || !qEnvironmentVariableIsEmpty("WAYLAND_SOCKET");
#else
    m_available = false;
#endif
}

ClipboardBridge::~ClipboardBridge()
{
    stop();
}

int ClipboardBridge::count() const
{
    return static_cast<int>(d->entries.size());
}

void ClipboardBridge::setAvailable(bool value)
{
    if (m_available == value)
        return;
    m_available = value;
    Q_EMIT availableChanged();
}

void ClipboardBridge::setActive(bool value)
{
    if (m_active == value)
        return;
    m_active = value;
    Q_EMIT activeChanged();
}

void ClipboardBridge::notifyEntriesChanged()
{
    m_entriesModel->update(entries());
    Q_EMIT entriesChanged();
}

void ClipboardBridge::start(const QString &cacheDir)
{
    if (!cacheDir.isEmpty() && !isValidCacheDirPath(cacheDir))
        return;

#ifndef LERP_HAVE_DATA_CONTROL
    if (cacheDir.isEmpty())
        return;
    const QString resolved = QDir::cleanPath(cacheDir);
    if (m_cacheDir != resolved) {
        m_cacheDir = resolved;
        loadHistory();
    }
    return;
#else
    const QString resolved = cacheDir.isEmpty() ? defaultCacheDir() : QDir::cleanPath(cacheDir);
    if (!isValidCacheDirPath(resolved))
        return;
    if (d->workerRunning.load() && m_cacheDir == resolved)
        return;

    stop();

    m_cacheDir = resolved;
    loadHistory();

    if (::pipe2(d->wakeupPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        setAvailable(false);
        setActive(false);
        return;
    }

    ++m_generation;
    d->generation = m_generation;
    d->stopRequested.store(false);
    d->workerRunning.store(true);
    {
        std::lock_guard<std::mutex> lock(d->cmdMutex);
        d->pendingCommands.clear();
    }

    d->workerThread = std::thread([impl = d.get()]() {
        impl->runWorker();
    });
#endif
}

void ClipboardBridge::stop()
{
#ifdef LERP_HAVE_DATA_CONTROL
    ++m_generation;
    d->stopRequested.store(true);
    if (d->wakeupPipe[1] >= 0)
        writeWakeByte(d->wakeupPipe[1]);
    if (d->workerThread.joinable())
        d->workerThread.join();
    d->workerRunning.store(false);
    if (d->wakeupPipe[0] >= 0) {
        ::close(d->wakeupPipe[0]);
        d->wakeupPipe[0] = -1;
    }
    if (d->wakeupPipe[1] >= 0) {
        ::close(d->wakeupPipe[1]);
        d->wakeupPipe[1] = -1;
    }
    {
        std::lock_guard<std::mutex> lock(d->cmdMutex);
        d->pendingCommands.clear();
    }
    setActive(false);
#endif
}

void ClipboardBridge::setMaxEntries(int limit)
{
    const int clamped = std::clamp(limit, kMinEntriesLimit, kMaxEntriesLimit);
    if (m_maxEntries == clamped)
        return;
    m_maxEntries = clamped;

    bool changed = false;
    pruneEntriesLocked(&changed);
    if (changed) {
        saveHistory();
        notifyEntriesChanged();
    }
}

QVariantList ClipboardBridge::entries() const
{
    QVariantList out;
    out.reserve(static_cast<qsizetype>(d->entries.size()));
    for (const Entry &entry : d->entries) {
        QVariantMap map;
        map.insert(QStringLiteral("id"), entry.id);
        map.insert(QStringLiteral("ts"), entry.ts);
        map.insert(QStringLiteral("kind"), entry.kind);
        map.insert(QStringLiteral("text"), entry.text);
        map.insert(QStringLiteral("preview"), entry.preview);
        map.insert(QStringLiteral("mime"), entry.mime);
        map.insert(QStringLiteral("bytes"), entry.bytes);
        map.insert(QStringLiteral("path"), entry.path);
        map.insert(QStringLiteral("ext"), entry.ext);
        map.insert(QStringLiteral("dims"), entry.dims);
        out.append(map);
    }
    return out;
}

bool ClipboardBridge::copyText(const QString &text)
{
#ifndef LERP_HAVE_DATA_CONTROL
    Q_UNUSED(text);
    return false;
#else
    if (!m_active || !d->workerRunning.load())
        return false;

    auto payload = std::make_shared<const QByteArray>(text.toUtf8());
    Impl::SetSelectionCmd cmd;
    cmd.mimeTypes = {
        QStringLiteral("text/plain;charset=utf-8"),
        QStringLiteral("text/plain"),
        QStringLiteral("UTF8_STRING"),
    };
    cmd.primaryMime = QStringLiteral("text/plain;charset=utf-8");
    cmd.hash = computeSha256Hex(*payload);
    cmd.payload = std::move(payload);

    {
        std::lock_guard<std::mutex> lock(d->cmdMutex);
        d->pendingCommands.clear();
        d->pendingCommands.push_back(std::move(cmd));
    }
    writeWakeByte(d->wakeupPipe[1]);
    return true;
#endif
}

bool ClipboardBridge::copyEntry(qint64 id)
{
#ifndef LERP_HAVE_DATA_CONTROL
    Q_UNUSED(id);
    return false;
#else
    if (!m_active || !d->workerRunning.load())
        return false;

    const auto it = std::find_if(d->entries.begin(), d->entries.end(),
                                 [id](const Entry &e) { return e.id == id; });
    if (it == d->entries.end())
        return false;

    if (it->kind == QLatin1String("text"))
        return copyText(it->text);

    if (it->kind != QLatin1String("image") || it->path.isEmpty() || m_cacheDir.isEmpty())
        return false;

    const QString clipPrefix = QDir::cleanPath(m_cacheDir + QStringLiteral("/clip")) + QLatin1Char('/');
    const QString cleanPath = QDir::cleanPath(it->path);
    if (!cleanPath.startsWith(clipPrefix))
        return false;
    const QString fileName = cleanPath.mid(clipPrefix.size());
    if (fileName.isEmpty()
        || fileName.contains(QLatin1Char('/'))
        || fileName == QLatin1String(".")
        || fileName == QLatin1String("..")) {
        return false;
    }

    const int clipDirFd = openClipDirNoFollow(m_cacheDir);
    if (clipDirFd < 0)
        return false;
    QByteArray imageBytes;
    const QByteArray fileNameUtf8 = QFile::encodeName(fileName);
    const bool readOk = readBoundedRegularFileAt(clipDirFd, fileNameUtf8.constData(), kMaxImageBytes, &imageBytes);
    ::close(clipDirFd);
    if (!readOk || imageBytes.isEmpty())
        return false;

    const QString primaryMime = it->mime.isEmpty() ? QStringLiteral("image/png") : it->mime;
    QStringList mimeTypes{primaryMime};
    std::shared_ptr<const QByteArray> pngFallback;

    if (primaryMime.compare(QStringLiteral("image/png"), Qt::CaseInsensitive) != 0) {
        QByteArray copy = imageBytes;
        QBuffer headerBuf(&copy);
        QSize headerSize;
        if (headerBuf.open(QIODevice::ReadOnly)) {
            QImageReader reader(&headerBuf);
            headerSize = reader.size();
        }
        if (isAcceptableImageSize(headerSize)) {
            const QImage img = QImage::fromData(imageBytes);
            if (!img.isNull() && isAcceptableImageSize(img.size())) {
                QByteArray pngData;
                QBuffer buf(&pngData);
                if (buf.open(QIODevice::WriteOnly) && img.save(&buf, "PNG") && !pngData.isEmpty()) {
                    pngFallback = std::make_shared<const QByteArray>(std::move(pngData));
                    mimeTypes.append(QStringLiteral("image/png"));
                }
            }
        }
    }

    auto payload = std::make_shared<const QByteArray>(std::move(imageBytes));
    Impl::SetSelectionCmd cmd;
    cmd.mimeTypes = std::move(mimeTypes);
    cmd.primaryMime = primaryMime;
    cmd.hash = computeSha256Hex(*payload);
    cmd.payload = std::move(payload);
    cmd.pngFallback = std::move(pngFallback);

    {
        std::lock_guard<std::mutex> lock(d->cmdMutex);
        d->pendingCommands.clear();
        d->pendingCommands.push_back(std::move(cmd));
    }
    writeWakeByte(d->wakeupPipe[1]);
    return true;
#endif
}

QString ClipboardBridge::materializeText(qint64 id) const
{
    if (id <= 0)
        return {};

    const auto it = std::find_if(d->entries.begin(), d->entries.end(),
                                 [id](const Entry &e) { return e.id == id; });
    if (it == d->entries.end() || it->kind != QLatin1String("text") || it->text.isEmpty())
        return {};

    const QString baseDir = m_cacheDir.isEmpty() ? defaultCacheDir() : m_cacheDir;
    if (!LerpPosix::ensureOwnedDir(baseDir, 0700))
        return {};

    const QString targetPath = QDir::cleanPath(baseDir)
        + QStringLiteral("/open-%1.txt").arg(id);
    if (!writePrivateFileAtomic(targetPath, it->text.toUtf8()))
        return {};
    return targetPath;
}

bool ClipboardBridge::removeEntry(qint64 id)
{
    const auto it = std::find_if(d->entries.begin(), d->entries.end(),
                                 [id](const Entry &e) { return e.id == id; });
    if (it == d->entries.end())
        return false;

    const QString imagePath = it->path;
    d->entries.erase(it);

    if (!imagePath.isEmpty() && !m_cacheDir.isEmpty()) {
        const QString clipPrefix = QDir::cleanPath(m_cacheDir + QStringLiteral("/clip")) + QLatin1Char('/');
        const QString cleanPath = QDir::cleanPath(imagePath);
        if (cleanPath.startsWith(clipPrefix)) {
            const QString fileName = cleanPath.mid(clipPrefix.size());
            if (!fileName.isEmpty()
                && !fileName.contains(QLatin1Char('/'))
                && fileName != QLatin1String(".")
                && fileName != QLatin1String("..")) {
                const int dirFd = openClipDirNoFollow(m_cacheDir);
                if (dirFd >= 0) {
                    const QByteArray fileNameUtf8 = QFile::encodeName(fileName);
                    ::unlinkat(dirFd, fileNameUtf8.constData(), 0);
                    ::close(dirFd);
                }
            }
        }
    }

    saveHistory();
    notifyEntriesChanged();
    return true;
}

void ClipboardBridge::wipe()
{
    const bool hadEntries = !d->entries.empty();
    d->entries.clear();

    if (!m_cacheDir.isEmpty()) {
        const int dirFd = openClipDirNoFollow(m_cacheDir);
        if (dirFd >= 0) {
            DIR *dir = ::fdopendir(dirFd);
            if (!dir) {
                ::close(dirFd);
            } else {
                const int fd = ::dirfd(dir);
                while (struct dirent *ent = ::readdir(dir)) {
                    const char *name = ent->d_name;
                    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                        continue;
                    struct stat st{};
                    if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
                        ::unlinkat(fd, name, 0);
                }
                ::closedir(dir);
            }
        }

        const int cacheFd = LerpPosix::openDirNoFollow(m_cacheDir);
        if (cacheFd >= 0) {
            ::unlinkat(cacheFd, "clip-history.json", 0);
            DIR *cacheDir = ::fdopendir(cacheFd);
            if (!cacheDir) {
                ::close(cacheFd);
            } else {
                const int fd = ::dirfd(cacheDir);
                while (struct dirent *ent = ::readdir(cacheDir)) {
                    const QByteArrayView nameView(ent->d_name);
                    if (!nameView.startsWith("open-") || !nameView.endsWith(".txt"))
                        continue;
                    struct stat st{};
                    if (::fstatat(fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
                        ::unlinkat(fd, ent->d_name, 0);
                }
                ::closedir(cacheDir);
            }
        }
    }

    if (hadEntries)
        notifyEntriesChanged();
}

QVariantMap ClipboardBridge::emojiFontInfo() const
{
    QVariantMap result;
    result.insert(QStringLiteral("family"), QString());
    result.insert(QStringLiteral("color"), false);

    if (!qGuiApp)
        return result;

    const QFont query(QStringLiteral("emoji"));
    const QFontInfo info(query);
    const QString resolved = info.family();
    if (!resolved.isEmpty() && fontHasColorTable(QFont(resolved))) {
        result.insert(QStringLiteral("family"), resolved);
        result.insert(QStringLiteral("color"), true);
        return result;
    }

    static const QStringList kPreferredEmojiFonts = {
        QStringLiteral("Noto Color Emoji"),
        QStringLiteral("Apple Color Emoji"),
        QStringLiteral("Twemoji"),
        QStringLiteral("Twitter Color Emoji"),
        QStringLiteral("JoyPixels"),
        QStringLiteral("EmojiOne Color"),
        QStringLiteral("OpenMoji"),
        QStringLiteral("Segoe UI Emoji"),
        QStringLiteral("Blobmoji"),
        QStringLiteral("Fluent Emoji Color"),
    };

    const QStringList allFamilies = QFontDatabase::families();
    for (const QString &candidate : kPreferredEmojiFonts) {
        if (allFamilies.contains(candidate, Qt::CaseInsensitive)
            && fontHasColorTable(QFont(candidate))) {
            result.insert(QStringLiteral("family"), candidate);
            result.insert(QStringLiteral("color"), true);
            return result;
        }
    }

    for (const QString &family : allFamilies) {
        if (family.contains(QStringLiteral("emoji"), Qt::CaseInsensitive)
            && fontHasColorTable(QFont(family))) {
            result.insert(QStringLiteral("family"), family);
            result.insert(QStringLiteral("color"), true);
            return result;
        }
    }

    if (!resolved.isEmpty())
        result.insert(QStringLiteral("family"), resolved);
    return result;
}

QVariantList ClipboardBridge::loadEmojiData(const QString &path) const
{
    if (!path.isEmpty()) {
        QByteArray raw;
        if (!readBoundedRegularFile(path, kMaxEmojiFileBytes, false, &raw))
            return {};
        return parseEmojiFile(QString::fromUtf8(raw));
    }

    const QString dataHome = LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share"));
    const QStringList testCandidates = {
        QStringLiteral("/usr/share/unicode/emoji/emoji-test.txt"),
        QStringLiteral("/usr/share/unicode/ucd/emoji/emoji-test.txt"),
        QStringLiteral("/usr/share/unicode-emoji/emoji-test.txt"),
        QStringLiteral("/usr/local/share/unicode/emoji/emoji-test.txt"),
        dataHome + QStringLiteral("/unicode/emoji-test.txt"),
    };

    QByteArray testRaw;
    for (const QString &candidate : testCandidates) {
        if (readBoundedRegularFile(candidate, kMaxEmojiFileBytes, false, &testRaw))
            break;
    }
    if (testRaw.isEmpty())
        return {};

    const QStringList cldrCandidates = {
        QStringLiteral("/usr/share/unicode/cldr/common/annotations/en.xml"),
        QStringLiteral("/usr/share/unicode/cldr/common/annotationsDerived/en.xml"),
        QStringLiteral("/usr/share/cldr/common/annotations/en.xml"),
        QStringLiteral("/usr/share/cldr/common/annotationsDerived/en.xml"),
        QStringLiteral("/usr/share/unicode/annotations/en.xml"),
        QStringLiteral("/usr/share/unicode/annotationsDerived/en.xml"),
        dataHome + QStringLiteral("/unicode/cldr/common/annotations/en.xml"),
        dataHome + QStringLiteral("/unicode/cldr/common/annotationsDerived/en.xml"),
    };

    QString cldrCombined;
    for (const QString &candidate : cldrCandidates) {
        QByteArray chunk;
        if (readBoundedRegularFile(candidate, kMaxEmojiFileBytes, false, &chunk)) {
            cldrCombined += QString::fromUtf8(chunk);
            cldrCombined += QLatin1Char('\n');
        }
    }

    return parseEmojiRows(QString::fromUtf8(testRaw), parseCldrAnnotations(cldrCombined));
}

bool ClipboardBridge::shouldIgnoreMimeTypes(const QStringList &mimeTypes)
{
    for (const QString &raw : mimeTypes) {
        const QString base = raw.trimmed().section(QLatin1Char(';'), 0, 0).trimmed().toLower();
        if (base == QLatin1String("x-kde-passwordmanagerhint")
            || base == QLatin1String("application/x-password-manager")
            || base == QLatin1String("x-special/gnome-copied-password")
            || base == QLatin1String("sensitive/plain")
            || base == QLatin1String("x-kde-clipboard-ignored")
            || base == QLatin1String("application/x-copyq-hidden")
            || base == QLatin1String("x-copyq-hidden")
            || base == QLatin1String("application/x-nspasteboard-concealed-type")) {
            return true;
        }
    }
    return false;
}

QString ClipboardBridge::makeTextPreview(const QString &text)
{
    QString out;
    out.reserve(std::min<qsizetype>(text.size(), kPreviewMaxChars + 8));

    bool lastWasSpace = true;
    for (const QChar ch : text) {
        if (ch.isSpace()) {
            if (!lastWasSpace) {
                out.append(QLatin1Char(' '));
                lastWasSpace = true;
            }
            continue;
        }
        if (ch.category() == QChar::Other_Control)
            continue;
        out.append(ch);
        lastWasSpace = false;
        if (out.size() > kPreviewMaxChars)
            break;
    }

    if (out.endsWith(QLatin1Char(' ')))
        out.chop(1);

    if (out.size() > kPreviewMaxChars) {
        qsizetype cut = kPreviewMaxChars - 1;
        if (cut > 0 && out.at(cut - 1).isHighSurrogate())
            --cut;
        out.truncate(cut);
        out.append(QChar(0x2026));
    }
    return out;
}

QVariantList ClipboardBridge::parseEmojiFile(const QString &content)
{
    if (content.isEmpty())
        return {};

    const qsizetype testAt = content.indexOf(QStringLiteral("@@TEST@@"));
    const qsizetype cldrAt = content.indexOf(QStringLiteral("@@CLDR@@"));
    if (testAt >= 0 && cldrAt >= 0) {
        if (cldrAt < testAt)
            return {};
        const QString testPart = content.mid(testAt + 8, cldrAt - (testAt + 8));
        const QString cldrPart = content.mid(cldrAt + 8);
        return parseEmojiRows(testPart, parseCldrAnnotations(cldrPart));
    }

    return parseEmojiRows(content, {});
}

void ClipboardBridge::loadHistory()
{
    const bool hadEntries = !d->entries.empty();
    d->entries.clear();

    if (m_cacheDir.isEmpty()) {
        if (hadEntries)
            notifyEntriesChanged();
        else
            m_entriesModel->update(entries());
        return;
    }

    const int cacheDirFd = LerpPosix::openDirNoFollow(m_cacheDir);
    if (cacheDirFd < 0) {
        if (hadEntries)
            notifyEntriesChanged();
        else
            m_entriesModel->update(entries());
        return;
    }

    QByteArray raw;
    const bool readOk = readBoundedRegularFileAt(cacheDirFd, "clip-history.json", kMaxHistoryJsonBytes, &raw);
    if (!readOk || raw.isEmpty()) {
        ::close(cacheDirFd);
        if (hadEntries)
            notifyEntriesChanged();
        else
            m_entriesModel->update(entries());
        return;
    }

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        ::close(cacheDirFd);
        if (hadEntries)
            notifyEntriesChanged();
        else
            m_entriesModel->update(entries());
        return;
    }

    const int clipDirFd = LerpPosix::openDirNoFollow(cacheDirFd, "clip");
    ::close(cacheDirFd);

    const QJsonObject root = doc.object();
    const qint64 savedNextId = root.value(QStringLiteral("nextId")).toInteger(0);
    const QJsonArray arr = root.value(QStringLiteral("entries")).toArray();

    qint64 maxId = savedNextId;
    const QString clipSubdir = QDir::cleanPath(m_cacheDir + QStringLiteral("/clip"));
    QSet<qint64> seenIds;

    for (const QJsonValue &val : arr) {
        if (!val.isObject())
            continue;
        if (static_cast<int>(d->entries.size()) >= m_maxEntries)
            break;

        const QJsonObject obj = val.toObject();
        const qint64 id = obj.value(QStringLiteral("id")).toInteger(0);
        const QString kind = obj.value(QStringLiteral("kind")).toString();
        if (id <= 0 || seenIds.contains(id)
            || (kind != QLatin1String("text") && kind != QLatin1String("image"))) {
            continue;
        }

        Entry entry;
        entry.id = id;
        entry.ts = obj.value(QStringLiteral("ts")).toInteger(0);
        entry.kind = kind;
        entry.mime = obj.value(QStringLiteral("mime")).toString();
        entry.bytes = obj.value(QStringLiteral("bytes")).toInteger(0);
        entry.hash = obj.value(QStringLiteral("hash")).toString();

        if (kind == QLatin1String("text")) {
            entry.text = obj.value(QStringLiteral("text")).toString();
            if (entry.text.contains(QChar::Null))
                continue;
            const QByteArray utf8 = entry.text.toUtf8();
            if (utf8.isEmpty() || utf8.size() > kMaxTextBytes || utf8.contains('\0'))
                continue;
            entry.preview = makeTextPreview(entry.text);
            if (entry.preview.isEmpty())
                continue;
            entry.bytes = utf8.size();
            if (entry.mime.isEmpty())
                entry.mime = QStringLiteral("text/plain;charset=utf-8");
            if (entry.hash.isEmpty())
                entry.hash = computeSha256Hex(utf8);
        } else {
            if (clipDirFd < 0)
                continue;
            QString ext = obj.value(QStringLiteral("ext")).toString().toLower();
            if (!isSafeImageExt(ext))
                ext = extForImageMime(entry.mime);
            if (!isSafeImageExt(ext))
                continue;

            const QString derivedMime = mimeForSafeImageExt(ext);
            if (derivedMime.isEmpty())
                continue;

            const QString fileName = QString::number(id) + QLatin1Char('.') + ext;
            const QByteArray fileNameUtf8 = QFile::encodeName(fileName);
            struct stat st{};
            if (::fstatat(clipDirFd, fileNameUtf8.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0
                || !S_ISREG(st.st_mode)
                || st.st_size <= 0
                || st.st_size > kMaxImageBytes) {
                continue;
            }

            entry.ext = ext;
            entry.mime = derivedMime;
            entry.path = clipSubdir + QLatin1Char('/') + fileName;
            entry.bytes = static_cast<qint64>(st.st_size);
            entry.dims = obj.value(QStringLiteral("dims")).toString();
        }

        seenIds.insert(id);
        maxId = std::max(maxId, id);
        d->entries.push_back(std::move(entry));
    }

    if (clipDirFd >= 0)
        ::close(clipDirFd);

    m_nextId = std::max(m_nextId, maxId);
    if (hadEntries || !d->entries.empty())
        notifyEntriesChanged();
    else
        m_entriesModel->update(entries());
}

bool ClipboardBridge::saveHistory() const
{
    if (m_cacheDir.isEmpty())
        return false;
    if (!LerpPosix::ensureOwnedDir(m_cacheDir, 0700))
        return false;

    QJsonArray arr;
    for (const Entry &entry : d->entries) {
        QJsonObject obj;
        obj.insert(QStringLiteral("id"), entry.id);
        obj.insert(QStringLiteral("ts"), entry.ts);
        obj.insert(QStringLiteral("kind"), entry.kind);
        obj.insert(QStringLiteral("text"), entry.text);
        obj.insert(QStringLiteral("preview"), entry.preview);
        obj.insert(QStringLiteral("mime"), entry.mime);
        obj.insert(QStringLiteral("bytes"), entry.bytes);
        obj.insert(QStringLiteral("path"), entry.path);
        obj.insert(QStringLiteral("ext"), entry.ext);
        obj.insert(QStringLiteral("dims"), entry.dims);
        obj.insert(QStringLiteral("hash"), entry.hash);
        arr.append(obj);
    }

    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("nextId"), m_nextId);
    root.insert(QStringLiteral("entries"), arr);

    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
    return writePrivateFileAtomic(m_cacheDir + QStringLiteral("/clip-history.json"), json);
}

void ClipboardBridge::pruneEntriesLocked(bool *changed)
{
    if (changed)
        *changed = false;
    if (static_cast<int>(d->entries.size()) <= m_maxEntries)
        return;

    const QString clipPrefix = m_cacheDir.isEmpty()
        ? QString()
        : QDir::cleanPath(m_cacheDir + QStringLiteral("/clip")) + QLatin1Char('/');
    int clipDirFd = -1;
    bool clipDirAttempted = false;

    while (static_cast<int>(d->entries.size()) > m_maxEntries) {
        const Entry &victim = d->entries.back();
        if (!victim.path.isEmpty() && !clipPrefix.isEmpty()) {
            const QString cleanPath = QDir::cleanPath(victim.path);
            if (cleanPath.startsWith(clipPrefix)) {
                const QString fileName = cleanPath.mid(clipPrefix.size());
                if (!fileName.isEmpty()
                    && !fileName.contains(QLatin1Char('/'))
                    && fileName != QLatin1String(".")
                    && fileName != QLatin1String("..")) {
                    if (!clipDirAttempted) {
                        clipDirAttempted = true;
                        clipDirFd = openClipDirNoFollow(m_cacheDir);
                    }
                    if (clipDirFd >= 0) {
                        const QByteArray fileNameUtf8 = QFile::encodeName(fileName);
                        ::unlinkat(clipDirFd, fileNameUtf8.constData(), 0);
                    }
                }
            }
        }
        d->entries.pop_back();
        if (changed)
            *changed = true;
    }

    if (clipDirFd >= 0)
        ::close(clipDirFd);
}

void ClipboardBridge::recordCapturedPayload(const QString &kind, const QString &mime,
                                            const QString &ext, const QByteArray &data,
                                            bool initialSelection)
{
    if (data.isEmpty())
        return;

    QString textValue;
    QString textPreview;
    if (kind == QLatin1String("text")) {
        if (data.size() > kMaxTextBytes || data.contains('\0'))
            return;
        textValue = QString::fromUtf8(data);
        if (textValue.contains(QChar::Null))
            return;
        textPreview = makeTextPreview(textValue);
        if (textPreview.isEmpty())
            return;
    }

    const QString hash = computeSha256Hex(data);
    const qint64 nowTs = QDateTime::currentSecsSinceEpoch();

    auto existing = std::find_if(d->entries.begin(), d->entries.end(),
                                 [&](const Entry &e) {
                                     return e.kind == kind && e.hash == hash;
                                 });
    if (existing != d->entries.end()) {
        if (initialSelection)
            return;

        Entry updated = std::move(*existing);
        d->entries.erase(existing);
        updated.ts = nowTs;

        if (updated.kind == QLatin1String("image") && !updated.path.isEmpty()) {
            const int clipDirFd = openClipDirNoFollow(m_cacheDir);
            bool existsReg = false;
            if (clipDirFd >= 0) {
                const QString fileName = QFileInfo(updated.path).fileName();
                const QByteArray fileNameUtf8 = QFile::encodeName(fileName);
                struct stat st{};
                existsReg = (::fstatat(clipDirFd, fileNameUtf8.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0)
                    && S_ISREG(st.st_mode)
                    && st.st_size > 0
                    && st.st_size <= kMaxImageBytes;
                ::close(clipDirFd);
            }
            if (!existsReg) {
                if (LerpPosix::ensureOwnedDir(m_cacheDir, 0700)
                    && LerpPosix::ensureOwnedDir(m_cacheDir + QStringLiteral("/clip"), 0700)) {
                    writePrivateFileAtomic(updated.path, data);
                }
            }
        }

        const qint64 id = updated.id;
        d->entries.insert(d->entries.begin(), std::move(updated));
        saveHistory();
        notifyEntriesChanged();
        Q_EMIT entryAdded(id);
        return;
    }

    Entry entry;
    entry.ts = nowTs;
    entry.kind = kind;
    entry.mime = mime;
    entry.bytes = data.size();
    entry.hash = hash;

    if (kind == QLatin1String("text")) {
        entry.id = ++m_nextId;
        entry.text = std::move(textValue);
        entry.preview = std::move(textPreview);
    } else if (kind == QLatin1String("image")) {
        if (data.size() > kMaxImageBytes || !isSafeImageExt(ext))
            return;
        const QSize dims = inspectImageDimensions(data);
        if (!dims.isValid())
            return;

        if (m_cacheDir.isEmpty())
            m_cacheDir = defaultCacheDir();
        const QString clipSubdir = m_cacheDir + QStringLiteral("/clip");
        if (!LerpPosix::ensureOwnedDir(m_cacheDir, 0700)
            || !LerpPosix::ensureOwnedDir(clipSubdir, 0700)) {
            return;
        }

        const qint64 nextId = m_nextId + 1;
        const QString imgPath = clipSubdir + QLatin1Char('/') + QString::number(nextId) + QLatin1Char('.') + ext;
        if (!writePrivateFileAtomic(imgPath, data))
            return;

        m_nextId = nextId;
        entry.id = nextId;
        entry.ext = ext;
        entry.path = imgPath;
        entry.dims = QStringLiteral("%1x%2").arg(dims.width()).arg(dims.height());
    } else {
        return;
    }

    const qint64 id = entry.id;
    d->entries.insert(d->entries.begin(), std::move(entry));
    pruneEntriesLocked(nullptr);
    saveHistory();
    notifyEntriesChanged();
    Q_EMIT entryAdded(id);
}
