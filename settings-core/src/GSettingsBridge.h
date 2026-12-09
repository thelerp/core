#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <memory>

// LerpSystem.GSettingsBridge: native GLib/GIO GSettings reader, writer, and change watcher.
class GSettingsBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(bool available READ available CONSTANT)

public:
    explicit GSettingsBridge(QObject *parent = nullptr);
    ~GSettingsBridge() override;

    bool available() const { return m_available; }

    Q_INVOKABLE bool hasSchema(const QString &schema) const;
    Q_INVOKABLE bool hasKey(const QString &schema, const QString &key) const;
    Q_INVOKABLE QVariant get(const QString &schema, const QString &key,
                             const QVariant &fallback = QVariant());
    Q_INVOKABLE bool set(const QString &schema, const QString &key, const QVariant &value);
    Q_INVOKABLE QVariantMap a11yStatus();
    Q_INVOKABLE bool setOskEnabled(bool on);
    Q_INVOKABLE void watchSchema(const QString &schema);

    static bool isGioAvailable();
    static QVariant readKey(const QString &schema, const QString &key,
                            const QVariant &fallback = QVariant());
    static bool writeKey(const QString &schema, const QString &key, const QVariant &value);
    static bool isAllowedWriteKey(const QString &schema, const QString &key);
    static QList<qint64> findPidsByName(const QString &name,
                                        const QString &procRoot = QStringLiteral("/proc"),
                                        bool currentUserOnly = false);

Q_SIGNALS:
    void keyChanged(const QString &schema, const QString &key, const QVariant &value);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
    bool m_available = false;
};
