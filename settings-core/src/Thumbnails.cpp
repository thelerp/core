#include "Thumbnails.h"

#include "FileUtils.h"
#include "PathInfo.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QPair>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <memory>
#include <utility>

namespace {

constexpr int kBox = 768;
constexpr int kQuality = 88;
constexpr int kDefaultRouteTimeoutMs = 30000;

QSize fittedSize(const QSize &size)
{
    if (!size.isValid() || size.isEmpty())
        return QSize();
    if (size.width() <= kBox && size.height() <= kBox)
        return size;
    const double factor = qMin(double(kBox) / size.width(), double(kBox) / size.height());
    return QSize(qMax(1, qRound(size.width() * factor)),
                 qMax(1, qRound(size.height() * factor)));
}

int routeTimeoutMs()
{
    bool ok = false;
    const int value = qEnvironmentVariableIntValue("LERP_THUMB_ROUTE_TIMEOUT_MS", &ok);
    return (ok && value >= 0) ? value : kDefaultRouteTimeoutMs;
}

} // namespace

struct Thumbnails::Private
{
    struct Core {
        QMutex mutex;
        bool alive = true;
    };

    struct Request {
        QStringList sources;
        QStringList results;
        int cursor = 0;
    };

    struct Waiter {
        int id = 0;
        int pos = 0;
        QString src;
    };

    struct Route {
        QList<Waiter> waiters;
        QTimer *timer = nullptr;
    };

    Thumbnails *q = nullptr;
    std::shared_ptr<Core> core = std::make_shared<Core>();
    std::unique_ptr<QThreadPool> pool;
    PathInfo *pathInfo = nullptr;
    QHash<int, Request> requests;
    QHash<QString, Route> routes;
    int nextId = 1;

    PathInfo *info()
    {
        if (!pathInfo) {
            pathInfo = new PathInfo(q);
            QObject::connect(pathInfo, &PathInfo::thumbnailReady, q, &Thumbnails::routedThumbnail,
                             Qt::QueuedConnection);
            QObject::connect(pathInfo, &PathInfo::thumbnailFailed, q, &Thumbnails::routedThumbnailFailed,
                             Qt::QueuedConnection);
        }
        return pathInfo;
    }

    void addRoute(int id, int pos, const QString &src)
    {
        const QString key = QFileInfo(src).absoluteFilePath();
        auto &route = routes[key];
        route.waiters.append({id, pos, src});
        if (route.timer)
            return;

        route.timer = new QTimer(q);
        route.timer->setSingleShot(true);
        QObject::connect(route.timer, &QTimer::timeout, q,
                         [this, key]() { resolveRoute(key, QString()); });
        route.timer->start(routeTimeoutMs());
        info()->requestThumbnail(key);
    }

    void resolveRoute(const QString &key, const QString &thumb)
    {
        auto it = routes.find(key);
        if (it == routes.end())
            return;
        const Route route = std::move(*it);
        routes.erase(it);
        if (route.timer) {
            route.timer->stop();
            route.timer->deleteLater();
        }
        for (const Waiter &w : route.waiters)
            q->deliver(w.id, w.pos, thumb.isEmpty() ? w.src : thumb);
    }
};

Thumbnails::Thumbnails(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    d->pool = std::make_unique<QThreadPool>();
    d->pool->setMaxThreadCount(qMax(6, QThread::idealThreadCount()));
}

Thumbnails::~Thumbnails()
{
    {
        QMutexLocker lock(&d->core->mutex);
        d->core->alive = false;
    }
    d->pool->clear();
    d->pool->waitForDone();
}

QString Thumbnails::cacheDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
           + QStringLiteral("/lerp/thumbs");
}

QString Thumbnails::cacheKey(const QString &path)
{
    const QByteArray bytes = QFile::encodeName(QFileInfo(path).canonicalFilePath());
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex().left(20));
}

QString Thumbnails::cacheFile(const QString &path)
{
    return cacheDir() + QLatin1Char('/') + cacheKey(path) + QStringLiteral("-768-q88.jpg");
}

bool Thumbnails::fresh(const QString &src, const QString &dst)
{
    const QFileInfo target(dst);
    return target.isFile() && target.size() > 0
           && target.lastModified() >= QFileInfo(src).lastModified();
}

bool Thumbnails::supported(const QString &path)
{
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    const QString name = path.mid(slash + 1);
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot <= 0 || dot + 1 >= name.size())
        return false;

    return FileUtils::isImageSuffix(name.mid(dot + 1));
}

bool Thumbnails::writeThumbnail(const QString &src, const QString &dst)
{
    if (!supported(src))
        return false;

    QImageReader reader(src);
    reader.setAutoTransform(true);
    const QSize stored = reader.size();
    const QSize scaled = fittedSize(stored);
    if (scaled.isValid() && scaled != stored)
        reader.setScaledSize(scaled);

    QImage image = reader.read();
    if (image.isNull())
        return false;
    // Some decoders ignore setScaledSize or omit pre-decode size.
    if (image.width() > kBox || image.height() > kBox)
        image = image.scaled(fittedSize(image.size()), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    if (image.isNull() || image.size().isEmpty())
        return false;

    const QString dir = QFileInfo(dst).absolutePath();
    if (dir.isEmpty() || !QDir().mkpath(dir))
        return false;

    // Stage via QSaveFile so readers never observe a partial JPEG.
    QSaveFile out(dst);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    QImageWriter writer(&out, QByteArrayLiteral("jpeg"));
    writer.setQuality(kQuality);
    if (!writer.write(image)) {
        out.cancelWriting();
        return false;
    }
    return out.commit();
}

int Thumbnails::request(const QStringList &paths)
{
    const int id = d->nextId++;

    Private::Request req;
    QList<int> decodePositions;
    QList<int> routePositions;

    for (const QString &path : paths) {
        if (path.isEmpty() || !QFileInfo(path).isFile())
            continue;
        const int pos = req.sources.size();
        req.sources.append(path);
        req.results.append(QString());

        if (supported(path)) {
            const QString dst = cacheFile(path);
            if (fresh(path, dst))
                req.results[pos] = dst;
            else
                decodePositions.append(pos);
        } else {
            const QString preview = PathInfo::sharedThumbnail(path);
            if (!preview.isEmpty())
                req.results[pos] = preview;
            else
                routePositions.append(pos);
        }
    }

    if (req.sources.isEmpty())
        return id;

    const QStringList sources = req.sources;
    d->requests.insert(id, std::move(req));

    for (int pos : decodePositions) {
        const QString src = sources.at(pos);
        const QString dst = cacheFile(src);
        const auto core = d->core;
        d->pool->start([core, self = this, id, pos, src, dst]() {
            // Re-check fresh() after failure in case a concurrent worker finished the same file.
            const QString thumb =
                (fresh(src, dst) || writeThumbnail(src, dst) || fresh(src, dst)) ? dst : src;
            QMutexLocker lock(&core->mutex);
            if (!core->alive)
                return;
            QMetaObject::invokeMethod(self, [self, id, pos, thumb]() {
                self->deliver(id, pos, thumb);
            }, Qt::QueuedConnection);
        });
    }

    for (int pos : routePositions)
        d->addRoute(id, pos, sources.at(pos));

    drain(id);
    return id;
}

void Thumbnails::cancel(int id)
{
    if (id <= 0 || d->requests.remove(id) == 0)
        return;
    for (auto &route : d->routes)
        route.waiters.removeIf([id](const auto &w) { return w.id == id; });
}

void Thumbnails::deliver(int id, int pos, const QString &thumb)
{
    auto it = d->requests.find(id);
    if (it == d->requests.end())
        return;
    if (pos < it->cursor || pos >= it->results.size() || !it->results.at(pos).isEmpty())
        return;
    it->results[pos] = thumb;
    drain(id);
}

void Thumbnails::drain(int id)
{
    for (;;) {
        auto it = d->requests.find(id);
        if (it == d->requests.end())
            return;
        const int pos = it->cursor;
        if (pos >= it->results.size() || it->results.at(pos).isEmpty())
            return;

        const QString src = it->sources.at(pos);
        const QString thumb = it->results.at(pos);
        it->results[pos].clear();
        it->cursor = pos + 1;
        const bool finished = it->cursor >= it->sources.size();

        emit thumbnailReady(src, thumb);

        if (finished) {
            d->requests.remove(id);
            return;
        }
    }
}

void Thumbnails::routedThumbnail(const QString &path, const QString &thumb)
{
    if (!thumb.isEmpty())
        d->resolveRoute(QFileInfo(path).absoluteFilePath(), thumb);
}

void Thumbnails::routedThumbnailFailed(const QString &path)
{
    d->resolveRoute(QFileInfo(path).absoluteFilePath(), QString());
}
