#pragma once

#include "KeyedListModel.h"

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <memory>

// LerpSystem.ClipboardBridge: native Wayland data-control clipboard history,
// selection server, and local emoji/font helpers.
class ClipboardBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(bool available READ available NOTIFY availableChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(int count READ count NOTIFY entriesChanged)
    Q_PROPERTY(QAbstractListModel *entriesModel READ entriesModel CONSTANT)

public:
    explicit ClipboardBridge(QObject *parent = nullptr);
    ~ClipboardBridge() override;

    bool available() const { return m_available; }
    bool active() const { return m_active; }
    int count() const;
    QAbstractListModel *entriesModel() const { return m_entriesModel; }

    Q_INVOKABLE void start(const QString &cacheDir = QString());
    Q_INVOKABLE void stop();
    Q_INVOKABLE void setMaxEntries(int limit);
    Q_INVOKABLE QVariantList entries() const;
    Q_INVOKABLE bool copyText(const QString &text);
    Q_INVOKABLE bool copyEntry(qint64 id);
    Q_INVOKABLE QString materializeText(qint64 id) const;
    Q_INVOKABLE bool removeEntry(qint64 id);
    Q_INVOKABLE void wipe();
    Q_INVOKABLE QVariantMap emojiFontInfo() const;
    Q_INVOKABLE QVariantList loadEmojiData(const QString &path = QString()) const;

    static bool shouldIgnoreMimeTypes(const QStringList &mimeTypes);
    static QString makeTextPreview(const QString &text);
    static QVariantList parseEmojiFile(const QString &content);

Q_SIGNALS:
    void availableChanged();
    void activeChanged();
    void entriesChanged();
    void entryAdded(qint64 id);

private:
    struct Entry;
    struct Impl;

    void setAvailable(bool value);
    void setActive(bool value);
    void notifyEntriesChanged();
    void loadHistory();
    bool saveHistory() const;
    void pruneEntriesLocked(bool *changed);
    void recordCapturedPayload(const QString &kind, const QString &mime, const QString &ext,
                               const QByteArray &data, bool initialSelection);

    std::unique_ptr<Impl> d;
    KeyedListModel *m_entriesModel = new KeyedListModel(QStringLiteral("id"), this);
    QString m_cacheDir;
    int m_maxEntries = 50;
    qint64 m_nextId = 0;
    quint64 m_generation = 0;
    bool m_available = false;
    bool m_active = false;
};
