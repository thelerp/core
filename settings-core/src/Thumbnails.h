#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

#include <QtQml/qqmlregistration.h>

#include <memory>

// LerpFiles.Thumbnails: cached 768 px previews for the photo grid and the
// desktop icons.
//
//   request(paths) -> id     classify, answer the leading cached run at once,
//                            stream the rest in request order
//   cancel(id)               drop the rest of one request, keep its cache files
//   thumbnailReady(src, thumb)
//
// Pictures are decoded and written by a private worker pool; the object itself
// only touches request bookkeeping on the thread that created it. Files that
// are not pictures go through PathInfo's freedesktop preview cache and
// thumbnailers, with a bounded wait so their position cannot stall the stream.
class Thumbnails : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit Thumbnails(QObject *parent = nullptr);
    ~Thumbnails() override;

    Q_INVOKABLE int request(const QStringList &paths);
    Q_INVOKABLE void cancel(int id);

    static QString cacheDir();
    static QString cacheKey(const QString &path);
    static QString cacheFile(const QString &path);
    static bool fresh(const QString &src, const QString &dst);
    static bool supported(const QString &path);
    static bool writeThumbnail(const QString &src, const QString &dst);

signals:
    void thumbnailReady(const QString &src, const QString &thumb);

private:
    void deliver(int id, int pos, const QString &thumb);
    void drain(int id);
    void routedThumbnail(const QString &path, const QString &thumb);
    void routedThumbnailFailed(const QString &path);

    struct Private;
    std::unique_ptr<Private> d;
};
