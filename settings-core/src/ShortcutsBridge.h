#pragma once

#include "AsyncTask.h"

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

// LerpSystem.ShortcutsBridge: native keyboard shortcut manager backed by
// $XDG_CONFIG_HOME/lerp/shortcuts.json, generated shortcuts.lua, and direct
// Hyprland IPC (.socket.sock).
class ShortcutsBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit ShortcutsBridge(QObject *parent = nullptr);
    ~ShortcutsBridge() override = default;

    Q_INVOKABLE QVariantList list() const;
    Q_INVOKABLE void refreshList();
    Q_INVOKABLE QVariantList setShortcut(const QString &id, const QString &chord, bool enabled);
    Q_INVOKABLE QVariantList addCustom(const QString &title, const QString &chord,
                                       const QString &command);
    Q_INVOKABLE QVariantList removeCustom(const QString &id);
    Q_INVOKABLE QVariantList restoreDefaults();
    Q_INVOKABLE void cancelPending();

signals:
    void listReady(const QVariantList &shortcuts);
    void shortcutsChanged();
    void errorOccurred(const QString &message);

private:
    LerpAsync::Runner m_async{this};
};
