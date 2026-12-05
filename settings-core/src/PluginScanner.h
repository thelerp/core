#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

#include <memory>

class QFileSystemWatcher;
class QTimer;

// LerpPlugins.PluginScanner: native plugin discovery for the shell.
//
// One level below each root, every non-hidden folder that is not `node_modules`
// or `builtin` and that contains `manifest.json` produces one row. Rows are
// either the parsed manifest or a read/parse error. The scanner does not
// validate, deduplicate or enable anything; that is the plugin host's job.
class PluginScanner : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit PluginScanner(QObject *parent = nullptr);
    ~PluginScanner() override;

    // Starts an asynchronous scan. The walk and file reads run on a worker;
    // rows are delivered through `entry` on this object's thread, followed by
    // one `finished`. A newer call supersedes an older one.
    Q_INVOKABLE void scan(const QString &userRoot, const QString &builtinRoot);

    // Watches both roots (or their nearest existing ancestor) and emits `changed()`
    // on plugin edits, ignoring config.json and hidden/VCS paths.
    Q_INVOKABLE void watch(const QString &userRoot, const QString &builtinRoot);
    Q_INVOKABLE void unwatch();

    // Synchronous helpers. They are pure, thread-safe and emit nothing.
    static QVariantList scanRoots(const QString &userRoot, const QString &builtinRoot);
    static QVariantList scanRoot(const QString &root, bool builtin);

signals:
    void entry(const QString &json);
    void finished();
    void changed();

private:
    struct SharedState;

    QByteArray syncWatchers();
    void onWatchTick();

    std::shared_ptr<SharedState> m_state;
    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_watchDebounce = nullptr;
    QString m_watchUserRoot;
    QString m_watchBuiltinRoot;
    QByteArray m_watchSnapshot;
};
