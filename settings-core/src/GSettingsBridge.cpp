#include "GSettingsBridge.h"
#include "PosixHelpers.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMetaObject>
#include <QMetaType>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>

#include <cmath>
#include <csignal>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

#ifdef LERP_HAVE_GIO
#undef signals
#undef slots
#include <gio/gio.h>
#endif

namespace {

constexpr const char *kOskCandidates[] = {
    "wvkbd-mobintl",
    "wvkbd",
    "squeekboard",
    "onboard",
};

struct OskBinary
{
    QString name;
    QString executablePath;
};

OskBinary findOskBinary()
{
    for (const char *candidate : kOskCandidates) {
        const QString name = QString::fromLatin1(candidate);
        const QString path = QStandardPaths::findExecutable(name);
        if (!path.isEmpty())
            return {name, path};
    }
    return {};
}

QString readTrimmedSmallFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(256)).trimmed();
}

bool processMatchesName(const QString &pidDir, const QString &name)
{
    const QString comm = readTrimmedSmallFile(pidDir + QStringLiteral("/comm"));
    if (comm == name)
        return true;

    // Linux truncates /proc/<pid>/comm to 15 bytes (TASK_COMM_LEN - 1).
    if (name.size() > 15 && comm == name.left(15)) {
        QFile cmdline(pidDir + QStringLiteral("/cmdline"));
        if (cmdline.open(QIODevice::ReadOnly)) {
            const QByteArray raw = cmdline.read(4096);
            const qsizetype nul = raw.indexOf('\0');
            const QByteArray argv0 = nul >= 0 ? raw.left(nul) : raw;
            if (!argv0.isEmpty()) {
                const QString base = QFileInfo(QString::fromUtf8(argv0)).fileName();
                if (base == name)
                    return true;
            }
        }
    }
    return false;
}

QString readProcExe(const QString &pidDir)
{
    const QByteArray exePath = QFile::encodeName(pidDir + QStringLiteral("/exe"));
    QByteArray buf(4096, '\0');
    const ssize_t len = ::readlink(exePath.constData(), buf.data(),
                                   static_cast<size_t>(buf.size() - 1));
    if (len <= 0)
        return {};
    buf.resize(static_cast<qsizetype>(len));
    return QFile::decodeName(buf);
}

bool isShebangScript(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    return f.read(2) == QByteArrayLiteral("#!");
}

bool verifyOskProcess(const QString &pidDir, const OskBinary &osk)
{
    const QString canonicalOsk = QFileInfo(osk.executablePath).canonicalFilePath();
    if (canonicalOsk.isEmpty())
        return false;

    const QString procExe = readProcExe(pidDir);
    if (!procExe.isEmpty()) {
        if (procExe == canonicalOsk
            || procExe == canonicalOsk + QStringLiteral(" (deleted)")) {
            return true;
        }
        const QString canonicalProcExe = QFileInfo(procExe).canonicalFilePath();
        if (!canonicalProcExe.isEmpty() && canonicalProcExe == canonicalOsk)
            return true;
    }

    if (isShebangScript(osk.executablePath)) {
        QFile cmdline(pidDir + QStringLiteral("/cmdline"));
        if (cmdline.open(QIODevice::ReadOnly)) {
            const QByteArray raw = cmdline.read(4096);
            const QList<QByteArray> args = raw.split('\0');
            for (qsizetype i = 0; i < args.size(); ++i) {
                const QByteArray &arg = args.at(i);
                if (arg.isEmpty())
                    continue;
                if (i > 0 && arg.startsWith('-'))
                    continue;
                const QString argStr = QFile::decodeName(arg);
                if (argStr == osk.executablePath || argStr == canonicalOsk)
                    return true;
                const QString canonicalArg = QFileInfo(argStr).canonicalFilePath();
                if (!canonicalArg.isEmpty() && canonicalArg == canonicalOsk)
                    return true;
            }
        }
    }

    return false;
}

#ifdef LERP_HAVE_GIO

QVariant gvariantToQVariant(GVariant *variant, const QVariant &fallback)
{
    if (!variant)
        return fallback;

    const GVariantType *type = g_variant_get_type(variant);
    if (g_variant_type_equal(type, G_VARIANT_TYPE_BOOLEAN))
        return QVariant(g_variant_get_boolean(variant) != FALSE);
    if (g_variant_type_equal(type, G_VARIANT_TYPE_INT32))
        return QVariant(static_cast<int>(g_variant_get_int32(variant)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT32))
        return QVariant(static_cast<uint>(g_variant_get_uint32(variant)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_INT64))
        return QVariant(static_cast<qint64>(g_variant_get_int64(variant)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT64))
        return QVariant(static_cast<quint64>(g_variant_get_uint64(variant)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_DOUBLE))
        return QVariant(static_cast<double>(g_variant_get_double(variant)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_STRING))
        return QVariant(QString::fromUtf8(g_variant_get_string(variant, nullptr)));
    if (g_variant_type_equal(type, G_VARIANT_TYPE_STRING_ARRAY)) {
        gsize len = 0;
        const gchar **items = g_variant_get_strv(variant, &len);
        QStringList out;
        out.reserve(static_cast<qsizetype>(len));
        for (gsize i = 0; i < len; ++i)
            out.append(QString::fromUtf8(items[i]));
        g_free(items);
        return QVariant(out);
    }

    return fallback;
}

bool parseBoolVariant(const QVariant &value, bool *out)
{
    if (value.typeId() == QMetaType::Bool) {
        *out = value.toBool();
        return true;
    }
    if (value.typeId() == QMetaType::QString) {
        const QString s = value.toString().trimmed().toLower();
        if (s == QLatin1String("true") || s == QLatin1String("1") || s == QLatin1String("yes")) {
            *out = true;
            return true;
        }
        if (s == QLatin1String("false") || s == QLatin1String("0") || s == QLatin1String("no")) {
            *out = false;
            return true;
        }
        return false;
    }
    bool ok = false;
    const double n = value.toDouble(&ok);
    if (ok && std::isfinite(n)) {
        *out = (n != 0.0);
        return true;
    }
    return false;
}

bool parseSignedIntVariant(const QVariant &value, qint64 *out)
{
    constexpr double kMinSigned = -9223372036854775808.0; // -2^63 exact
    constexpr double kMaxSignedExcl = 9223372036854775808.0; // +2^63 exact
    if (value.typeId() == QMetaType::Double || value.typeId() == QMetaType::Float) {
        const double d = std::round(value.toDouble());
        if (!std::isfinite(d) || d < kMinSigned || d >= kMaxSignedExcl)
            return false;
        *out = static_cast<qint64>(d);
        return true;
    }
    bool ok = false;
    const qint64 v = value.toLongLong(&ok);
    if (ok) {
        *out = v;
        return true;
    }
    const double d = std::round(value.toDouble(&ok));
    if (ok && std::isfinite(d) && d >= kMinSigned && d < kMaxSignedExcl) {
        *out = static_cast<qint64>(d);
        return true;
    }
    return false;
}

bool parseUnsignedIntVariant(const QVariant &value, quint64 *out)
{
    constexpr double kMaxUnsignedExcl = 18446744073709551616.0; // 2^64 exact
    if (value.typeId() == QMetaType::Double || value.typeId() == QMetaType::Float) {
        const double d = std::round(value.toDouble());
        if (!std::isfinite(d) || d < 0.0 || d >= kMaxUnsignedExcl)
            return false;
        *out = static_cast<quint64>(d);
        return true;
    }
    bool ok = false;
    const quint64 v = value.toULongLong(&ok);
    if (ok) {
        *out = v;
        return true;
    }
    const double d = std::round(value.toDouble(&ok));
    if (ok && std::isfinite(d) && d >= 0.0 && d < kMaxUnsignedExcl) {
        *out = static_cast<quint64>(d);
        return true;
    }
    return false;
}

GVariant *qvariantToGVariant(const QVariant &value, const GVariantType *type,
                             GSettingsSchemaKey *schemaKey)
{
    if (!type || !value.isValid())
        return nullptr;

    if (g_variant_type_equal(type, G_VARIANT_TYPE_BOOLEAN)) {
        bool b = false;
        if (!parseBoolVariant(value, &b))
            return nullptr;
        return g_variant_ref_sink(g_variant_new_boolean(b ? TRUE : FALSE));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_INT32)) {
        qint64 v = 0;
        if (!parseSignedIntVariant(value, &v)
            || v < std::numeric_limits<gint32>::min()
            || v > std::numeric_limits<gint32>::max()) {
            return nullptr;
        }
        return g_variant_ref_sink(g_variant_new_int32(static_cast<gint32>(v)));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT32)) {
        quint64 v = 0;
        if (!parseUnsignedIntVariant(value, &v)
            || v > std::numeric_limits<guint32>::max()) {
            return nullptr;
        }
        return g_variant_ref_sink(g_variant_new_uint32(static_cast<guint32>(v)));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_INT64)) {
        qint64 v = 0;
        if (!parseSignedIntVariant(value, &v))
            return nullptr;
        return g_variant_ref_sink(g_variant_new_int64(static_cast<gint64>(v)));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT64)) {
        quint64 v = 0;
        if (!parseUnsignedIntVariant(value, &v))
            return nullptr;
        return g_variant_ref_sink(g_variant_new_uint64(static_cast<guint64>(v)));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_DOUBLE)) {
        bool ok = false;
        const double d = value.toDouble(&ok);
        if (!ok || !std::isfinite(d))
            return nullptr;
        return g_variant_ref_sink(g_variant_new_double(d));
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_STRING)) {
        const QString str = value.toString();
        const QByteArray utf8 = str.toUtf8();
        GVariant *candidate = g_variant_ref_sink(g_variant_new_string(utf8.constData()));
        if (schemaKey && !g_settings_schema_key_range_check(schemaKey, candidate)
            && str.size() >= 2 && str.startsWith(QLatin1Char('\''))
            && str.endsWith(QLatin1Char('\''))) {
            const QByteArray unquoted = str.mid(1, str.size() - 2).toUtf8();
            GVariant *alt = g_variant_ref_sink(g_variant_new_string(unquoted.constData()));
            if (g_settings_schema_key_range_check(schemaKey, alt)) {
                g_variant_unref(candidate);
                return alt;
            }
            g_variant_unref(alt);
        }
        return candidate;
    }

    if (g_variant_type_equal(type, G_VARIANT_TYPE_STRING_ARRAY)) {
        QStringList items;
        if (value.typeId() == QMetaType::QStringList) {
            items = value.toStringList();
        } else if (value.canConvert<QVariantList>()) {
            const QVariantList list = value.toList();
            items.reserve(list.size());
            for (const QVariant &item : list)
                items.append(item.toString());
        } else {
            return nullptr;
        }

        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE_STRING_ARRAY);
        for (const QString &item : items) {
            const QByteArray utf8 = item.toUtf8();
            g_variant_builder_add(&builder, "s", utf8.constData());
        }
        return g_variant_ref_sink(g_variant_builder_end(&builder));
    }

    return nullptr;
}

GSettingsSchema *lookupFixedSchema(const QString &schemaId)
{
    if (schemaId.isEmpty())
        return nullptr;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    if (!source)
        return nullptr;
    const QByteArray utf8 = schemaId.toUtf8();
    GSettingsSchema *schemaObj =
        g_settings_schema_source_lookup(source, utf8.constData(), TRUE);
    if (!schemaObj)
        return nullptr;
    if (!g_settings_schema_get_path(schemaObj)) {
        g_settings_schema_unref(schemaObj);
        return nullptr;
    }
    return schemaObj;
}

struct ScopedGSettings
{
    GSettingsSchema *schema = nullptr;
    GSettings *settings = nullptr;

    ~ScopedGSettings()
    {
        if (settings)
            g_object_unref(settings);
        if (schema)
            g_settings_schema_unref(schema);
    }

    bool open(const QString &schemaId)
    {
        schema = lookupFixedSchema(schemaId);
        if (!schema)
            return false;
        settings = g_settings_new_full(schema, nullptr, nullptr);
        return settings != nullptr;
    }
};

QVariant readFromSettings(GSettings *settings, GSettingsSchema *schemaObj,
                          const QString &key, const QVariant &fallback)
{
    if (!settings || !schemaObj || key.isEmpty())
        return fallback;
    const QByteArray keyUtf8 = key.toUtf8();
    if (!g_settings_schema_has_key(schemaObj, keyUtf8.constData()))
        return fallback;

    GVariant *gv = g_settings_get_value(settings, keyUtf8.constData());
    const QVariant result = gvariantToQVariant(gv, fallback);
    if (gv)
        g_variant_unref(gv);
    return result;
}

bool writeToSettings(GSettings *settings, GSettingsSchema *schemaObj,
                     const QString &schema, const QString &key, const QVariant &value)
{
    if (!settings || !schemaObj || key.isEmpty())
        return false;

    const QByteArray keyUtf8 = key.toUtf8();
    if (!g_settings_schema_has_key(schemaObj, keyUtf8.constData()))
        return false;

    GSettingsSchemaKey *schemaKey =
        g_settings_schema_get_key(schemaObj, keyUtf8.constData());
    if (!schemaKey)
        return false;

    const GVariantType *type = g_settings_schema_key_get_value_type(schemaKey);
    QVariant effectiveValue = value;
    if (schema == QLatin1String("org.gnome.desktop.a11y.interface")
        && key == QLatin1String("reduced-motion")
        && g_variant_type_equal(type, G_VARIANT_TYPE_STRING)) {
        if (value.typeId() == QMetaType::Bool) {
            effectiveValue = value.toBool()
                ? QStringLiteral("reduce")
                : QStringLiteral("no-preference");
        } else if (value.typeId() == QMetaType::QString) {
            const QString s = value.toString().trimmed().toLower();
            if (s == QLatin1String("true") || s == QLatin1String("1"))
                effectiveValue = QStringLiteral("reduce");
            else if (s == QLatin1String("false") || s == QLatin1String("0"))
                effectiveValue = QStringLiteral("no-preference");
        }
    }

    GVariant *gv = qvariantToGVariant(effectiveValue, type, schemaKey);
    if (!gv) {
        g_settings_schema_key_unref(schemaKey);
        return false;
    }

    if (!g_settings_schema_key_range_check(schemaKey, gv)) {
        g_variant_unref(gv);
        g_settings_schema_key_unref(schemaKey);
        return false;
    }

    const gboolean ok = g_settings_set_value(settings, keyUtf8.constData(), gv);
    g_variant_unref(gv);
    g_settings_schema_key_unref(schemaKey);

    if (ok != FALSE) {
        g_settings_sync();
        return true;
    }
    return false;
}

#endif // LERP_HAVE_GIO

} // namespace

struct GSettingsBridge::Impl
{
#ifdef LERP_HAVE_GIO
    struct WatchContext
    {
        GSettingsBridge *bridge = nullptr;
        QString schema;
    };

    struct SchemaEntry
    {
        GSettings *settings = nullptr;
        GSettingsSchema *schema = nullptr;
        gulong handlerId = 0;
        WatchContext *watchCtx = nullptr;
    };

    QHash<QString, SchemaEntry> cache;

    ~Impl()
    {
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            SchemaEntry &entry = it.value();
            if (entry.settings && entry.handlerId != 0)
                g_signal_handler_disconnect(entry.settings, entry.handlerId);
            delete entry.watchCtx;
            entry.watchCtx = nullptr;
            if (entry.settings)
                g_object_unref(entry.settings);
            if (entry.schema)
                g_settings_schema_unref(entry.schema);
        }
        cache.clear();
    }

    SchemaEntry *ensureSchema(const QString &schemaId)
    {
        if (schemaId.isEmpty())
            return nullptr;

        auto it = cache.find(schemaId);
        if (it != cache.end())
            return &it.value();

        GSettingsSchema *schemaObj = lookupFixedSchema(schemaId);
        if (!schemaObj)
            return nullptr;

        GSettings *settings = g_settings_new_full(schemaObj, nullptr, nullptr);
        if (!settings) {
            g_settings_schema_unref(schemaObj);
            return nullptr;
        }

        SchemaEntry entry;
        entry.settings = settings;
        entry.schema = schemaObj;
        auto inserted = cache.insert(schemaId, entry);
        return &inserted.value();
    }

    static void onChanged(GSettings *settings, const gchar *key, gpointer userData)
    {
        if (!settings || !key || !userData)
            return;

        auto *ctx = static_cast<WatchContext *>(userData);
        if (!ctx->bridge)
            return;

        GVariant *gv = g_settings_get_value(settings, key);
        const QVariant val = gvariantToQVariant(gv, QVariant());
        if (gv)
            g_variant_unref(gv);

        const QString schemaStr = ctx->schema;
        const QString keyStr = QString::fromUtf8(key);
        GSettingsBridge *bridge = ctx->bridge;

        QMetaObject::invokeMethod(
            bridge,
            [bridge, schemaStr, keyStr, val]() {
                Q_EMIT bridge->keyChanged(schemaStr, keyStr, val);
            },
            Qt::QueuedConnection);
    }
#endif
};

GSettingsBridge::GSettingsBridge(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Impl>())
{
    m_available = hasSchema(QStringLiteral("org.gnome.desktop.interface"));
}

GSettingsBridge::~GSettingsBridge() = default;

bool GSettingsBridge::isGioAvailable()
{
#ifdef LERP_HAVE_GIO
    return g_settings_schema_source_get_default() != nullptr;
#else
    return false;
#endif
}

QVariant GSettingsBridge::readKey(const QString &schema, const QString &key,
                                  const QVariant &fallback)
{
#ifdef LERP_HAVE_GIO
    if (key.isEmpty())
        return fallback;
    ScopedGSettings h;
    if (!h.open(schema))
        return fallback;
    return readFromSettings(h.settings, h.schema, key, fallback);
#else
    Q_UNUSED(schema);
    Q_UNUSED(key);
    return fallback;
#endif
}

bool GSettingsBridge::writeKey(const QString &schema, const QString &key, const QVariant &value)
{
    if (!isAllowedWriteKey(schema, key))
        return false;
#ifdef LERP_HAVE_GIO
    ScopedGSettings h;
    if (!h.open(schema))
        return false;
    return writeToSettings(h.settings, h.schema, schema, key, value);
#else
    Q_UNUSED(value);
    return false;
#endif
}

bool GSettingsBridge::hasSchema(const QString &schema) const
{
#ifdef LERP_HAVE_GIO
    GSettingsSchema *schemaObj = lookupFixedSchema(schema);
    if (!schemaObj)
        return false;
    g_settings_schema_unref(schemaObj);
    return true;
#else
    Q_UNUSED(schema);
    return false;
#endif
}

bool GSettingsBridge::hasKey(const QString &schema, const QString &key) const
{
#ifdef LERP_HAVE_GIO
    if (key.isEmpty())
        return false;
    GSettingsSchema *schemaObj = lookupFixedSchema(schema);
    if (!schemaObj)
        return false;
    const QByteArray keyUtf8 = key.toUtf8();
    const bool exists = g_settings_schema_has_key(schemaObj, keyUtf8.constData()) != FALSE;
    g_settings_schema_unref(schemaObj);
    return exists;
#else
    Q_UNUSED(schema);
    Q_UNUSED(key);
    return false;
#endif
}

QVariant GSettingsBridge::get(const QString &schema, const QString &key,
                              const QVariant &fallback)
{
#ifdef LERP_HAVE_GIO
    if (key.isEmpty())
        return fallback;
    Impl::SchemaEntry *entry = d->ensureSchema(schema);
    if (!entry)
        return fallback;
    return readFromSettings(entry->settings, entry->schema, key, fallback);
#else
    Q_UNUSED(schema);
    Q_UNUSED(key);
    return fallback;
#endif
}

bool GSettingsBridge::isAllowedWriteKey(const QString &schema, const QString &key)
{
    if (schema.isEmpty() || key.isEmpty())
        return false;

    static const QHash<QString, QSet<QString>> kAllowedKeys = {
        {QStringLiteral("org.gnome.desktop.interface"),
         {
             QStringLiteral("color-scheme"),
             QStringLiteral("gtk-theme"),
             QStringLiteral("icon-theme"),
             QStringLiteral("font-name"),
             QStringLiteral("text-scaling-factor"),
             QStringLiteral("cursor-size"),
             QStringLiteral("cursor-blink"),
             QStringLiteral("enable-animations"),
             QStringLiteral("toolkit-accessibility"),
             QStringLiteral("overlay-scrolling"),
         }},
        {QStringLiteral("org.gnome.desktop.a11y.interface"),
         {
             QStringLiteral("show-status-shapes"),
             QStringLiteral("reduced-motion"),
             QStringLiteral("high-contrast"),
         }},
        {QStringLiteral("org.gnome.desktop.a11y.applications"),
         {
             QStringLiteral("screen-reader-enabled"),
             QStringLiteral("screen-keyboard-enabled"),
         }},
        {QStringLiteral("org.gnome.desktop.a11y.keyboard"),
         {
             QStringLiteral("enable"),
             QStringLiteral("stickykeys-enable"),
             QStringLiteral("stickykeys-two-key-off"),
             QStringLiteral("stickykeys-modifier-beep"),
             QStringLiteral("slowkeys-enable"),
             QStringLiteral("slowkeys-delay"),
             QStringLiteral("mousekeys-enable"),
             QStringLiteral("mousekeys-init-delay"),
             QStringLiteral("mousekeys-max-speed"),
         }},
        {QStringLiteral("org.gnome.desktop.peripherals.mouse"),
         {
             QStringLiteral("double-click"),
         }},
        {QStringLiteral("org.gnome.desktop.peripherals.touchpad"),
         {
             QStringLiteral("send-events"),
         }},
        {QStringLiteral("org.gnome.desktop.wm.preferences"),
         {
             QStringLiteral("visual-bell"),
             QStringLiteral("visual-bell-type"),
         }},
        {QStringLiteral("org.gnome.system.proxy"),
         {
             QStringLiteral("mode"),
             QStringLiteral("autoconfig-url"),
             QStringLiteral("ignore-hosts"),
         }},
        {QStringLiteral("org.gnome.system.proxy.http"),
         {
             QStringLiteral("host"),
             QStringLiteral("port"),
         }},
        {QStringLiteral("org.gnome.system.proxy.https"),
         {
             QStringLiteral("host"),
             QStringLiteral("port"),
         }},
        {QStringLiteral("org.gnome.system.proxy.socks"),
         {
             QStringLiteral("host"),
             QStringLiteral("port"),
         }},
    };

    const auto it = kAllowedKeys.constFind(schema);
    return it != kAllowedKeys.constEnd() && it.value().contains(key);
}

bool GSettingsBridge::set(const QString &schema, const QString &key, const QVariant &value)
{
    if (!isAllowedWriteKey(schema, key))
        return false;
#ifdef LERP_HAVE_GIO
    Impl::SchemaEntry *entry = d->ensureSchema(schema);
    if (!entry)
        return false;
    return writeToSettings(entry->settings, entry->schema, schema, key, value);
#else
    Q_UNUSED(value);
    return false;
#endif
}

QList<qint64> GSettingsBridge::findPidsByName(const QString &name, const QString &procRoot,
                                              bool currentUserOnly)
{
    QList<qint64> pids;
    if (name.isEmpty() || procRoot.isEmpty())
        return pids;

    const uid_t myUid = ::geteuid();
    QDir root(procRoot);
    const QStringList entries =
        root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);

    for (const QString &entry : entries) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok || pid <= 0)
            continue;

        const QString pidDir = procRoot + QLatin1Char('/') + entry;
        if (currentUserOnly) {
            struct stat st = {};
            const QByteArray native = QFile::encodeName(pidDir);
            if (::stat(native.constData(), &st) != 0 || st.st_uid != myUid)
                continue;
        }

        if (processMatchesName(pidDir, name))
            pids.append(pid);
    }
    return pids;
}

QVariantMap GSettingsBridge::a11yStatus()
{
    QVariantMap out;

    const OskBinary osk = findOskBinary();
    const bool oskRunning = !osk.name.isEmpty()
        && !findPidsByName(osk.name, QStringLiteral("/proc"), true).isEmpty();

    auto boolFlag = [this](const QString &schema, const QString &key, bool fallback) -> QString {
        const QVariant v = get(schema, key, fallback);
        return v.toBool() ? QStringLiteral("1") : QStringLiteral("0");
    };

    auto intString = [this](const QString &schema, const QString &key, int fallback) -> QString {
        const QVariant v = get(schema, key, fallback);
        bool ok = false;
        const int n = v.toInt(&ok);
        return QString::number(ok ? n : fallback);
    };

    auto doubleString = [this](const QString &schema, const QString &key,
                               double fallback) -> QString {
        const QVariant v = get(schema, key, fallback);
        bool ok = false;
        const double dVal = v.toDouble(&ok);
        return QString::number((ok && std::isfinite(dVal)) ? dVal : fallback, 'g', 6);
    };

    auto strValue = [this](const QString &schema, const QString &key,
                           const QString &fallback) -> QString {
        const QVariant v = get(schema, key, fallback);
        const QString s = v.toString();
        return s.isEmpty() ? fallback : s;
    };

    if (m_available) {
        const QString kInterface = QStringLiteral("org.gnome.desktop.interface");
        const QString kA11yInterface = QStringLiteral("org.gnome.desktop.a11y.interface");
        const QString kA11yApps = QStringLiteral("org.gnome.desktop.a11y.applications");
        const QString kA11yKeyboard = QStringLiteral("org.gnome.desktop.a11y.keyboard");
        const QString kMouse = QStringLiteral("org.gnome.desktop.peripherals.mouse");
        const QString kTouchpad = QStringLiteral("org.gnome.desktop.peripherals.touchpad");
        const QString kWm = QStringLiteral("org.gnome.desktop.wm.preferences");

        out.insert(QStringLiteral("gsettings"), QStringLiteral("1"));
        out.insert(QStringLiteral("text_scale"),
                   doubleString(kInterface, QStringLiteral("text-scaling-factor"), 1.0));
        out.insert(QStringLiteral("cursor_size"),
                   intString(kInterface, QStringLiteral("cursor-size"), 24));
        out.insert(QStringLiteral("cursor_blink"),
                   boolFlag(kInterface, QStringLiteral("cursor-blink"), true));
        out.insert(QStringLiteral("toolkit_a11y"),
                   boolFlag(kInterface, QStringLiteral("toolkit-accessibility"), false));
        out.insert(QStringLiteral("show_status_shapes"),
                   boolFlag(kA11yInterface, QStringLiteral("show-status-shapes"), false));
        const QVariant reducedMotionVal =
            get(kA11yInterface, QStringLiteral("reduced-motion"), QStringLiteral("no-preference"));
        const bool reducedMotionOn = reducedMotionVal.typeId() == QMetaType::Bool
            ? reducedMotionVal.toBool()
            : (reducedMotionVal.toString() == QLatin1String("reduce"));
        out.insert(QStringLiteral("reduced_motion"),
                   reducedMotionOn ? QStringLiteral("1") : QStringLiteral("0"));
        out.insert(QStringLiteral("high_contrast"),
                   boolFlag(kA11yInterface, QStringLiteral("high-contrast"), false));
        out.insert(QStringLiteral("screen_reader"),
                   boolFlag(kA11yApps, QStringLiteral("screen-reader-enabled"), false));
        out.insert(QStringLiteral("screen_keyboard"),
                   boolFlag(kA11yApps, QStringLiteral("screen-keyboard-enabled"), false));
        out.insert(QStringLiteral("sticky_keys"),
                   boolFlag(kA11yKeyboard, QStringLiteral("stickykeys-enable"), false));
        out.insert(QStringLiteral("sticky_two_key_off"),
                   boolFlag(kA11yKeyboard, QStringLiteral("stickykeys-two-key-off"), false));
        out.insert(QStringLiteral("sticky_beep"),
                   boolFlag(kA11yKeyboard, QStringLiteral("stickykeys-modifier-beep"), false));
        out.insert(QStringLiteral("slow_keys"),
                   boolFlag(kA11yKeyboard, QStringLiteral("slowkeys-enable"), false));
        out.insert(QStringLiteral("slow_delay"),
                   intString(kA11yKeyboard, QStringLiteral("slowkeys-delay"), 300));
        out.insert(QStringLiteral("mouse_keys"),
                   boolFlag(kA11yKeyboard, QStringLiteral("mousekeys-enable"), false));
        out.insert(QStringLiteral("mouse_init_delay"),
                   intString(kA11yKeyboard, QStringLiteral("mousekeys-init-delay"), 300));
        out.insert(QStringLiteral("mouse_max_speed"),
                   intString(kA11yKeyboard, QStringLiteral("mousekeys-max-speed"), 10));
        out.insert(QStringLiteral("double_click"),
                   intString(kMouse, QStringLiteral("double-click"), 400));
        out.insert(QStringLiteral("tp_send_events"),
                   strValue(kTouchpad, QStringLiteral("send-events"), QStringLiteral("enabled")));
        out.insert(QStringLiteral("visual_bell"),
                   boolFlag(kWm, QStringLiteral("visual-bell"), false));
    } else {
        out.insert(QStringLiteral("gsettings"), QStringLiteral("0"));
        out.insert(QStringLiteral("text_scale"), QStringLiteral("1.0"));
        out.insert(QStringLiteral("cursor_size"), QStringLiteral("24"));
        out.insert(QStringLiteral("cursor_blink"), QStringLiteral("1"));
        out.insert(QStringLiteral("toolkit_a11y"), QStringLiteral("0"));
        out.insert(QStringLiteral("show_status_shapes"), QStringLiteral("0"));
        out.insert(QStringLiteral("reduced_motion"), QStringLiteral("0"));
        out.insert(QStringLiteral("high_contrast"), QStringLiteral("0"));
        out.insert(QStringLiteral("screen_reader"), QStringLiteral("0"));
        out.insert(QStringLiteral("screen_keyboard"), QStringLiteral("0"));
        out.insert(QStringLiteral("sticky_keys"), QStringLiteral("0"));
        out.insert(QStringLiteral("sticky_two_key_off"), QStringLiteral("0"));
        out.insert(QStringLiteral("sticky_beep"), QStringLiteral("0"));
        out.insert(QStringLiteral("slow_keys"), QStringLiteral("0"));
        out.insert(QStringLiteral("slow_delay"), QStringLiteral("300"));
        out.insert(QStringLiteral("mouse_keys"), QStringLiteral("0"));
        out.insert(QStringLiteral("mouse_init_delay"), QStringLiteral("300"));
        out.insert(QStringLiteral("mouse_max_speed"), QStringLiteral("10"));
        out.insert(QStringLiteral("double_click"), QStringLiteral("400"));
        out.insert(QStringLiteral("tp_send_events"), QStringLiteral("enabled"));
        out.insert(QStringLiteral("visual_bell"), QStringLiteral("0"));
    }

    out.insert(QStringLiteral("osk_bin"), osk.name);
    out.insert(QStringLiteral("osk_running"),
               oskRunning ? QStringLiteral("1") : QStringLiteral("0"));
    return out;
}

bool GSettingsBridge::setOskEnabled(bool on)
{
    bool gsOk = false;
    if (m_available) {
        gsOk = set(QStringLiteral("org.gnome.desktop.a11y.applications"),
                   QStringLiteral("screen-keyboard-enabled"), on);
    }

    const OskBinary osk = findOskBinary();
    if (osk.name.isEmpty())
        return gsOk;

    if (on) {
        if (!findPidsByName(osk.name, QStringLiteral("/proc"), true).isEmpty())
            return true;
        return QProcess::startDetached(osk.executablePath, {});
    }

    const pid_t selfPid = ::getpid();
    const QList<qint64> pids = findPidsByName(osk.name, QStringLiteral("/proc"), true);
    for (qint64 pid : pids) {
        if (pid <= 1 || pid == static_cast<qint64>(selfPid)
            || pid > static_cast<qint64>(std::numeric_limits<pid_t>::max())) {
            continue;
        }
        const QString pidDir = QStringLiteral("/proc/") + QString::number(pid);
        LerpPosix::sendSignalViaPidfd(static_cast<pid_t>(pid), SIGTERM, [&]() {
            return verifyOskProcess(pidDir, osk);
        });
    }
    return true;
}

void GSettingsBridge::watchSchema(const QString &schema)
{
#ifdef LERP_HAVE_GIO
    Impl::SchemaEntry *entry = d->ensureSchema(schema);
    if (!entry || entry->handlerId != 0)
        return;

    auto *ctx = new Impl::WatchContext{this, schema};
    entry->watchCtx = ctx;
    entry->handlerId = g_signal_connect(
        entry->settings,
        "changed",
        G_CALLBACK(&Impl::onChanged),
        ctx);

    // Trigger at least one key read after connecting so dconf subscribes to notifications.
    gchar **keys = g_settings_schema_list_keys(entry->schema);
    if (keys) {
        if (keys[0]) {
            GVariant *initial = g_settings_get_value(entry->settings, keys[0]);
            if (initial)
                g_variant_unref(initial);
        }
        g_strfreev(keys);
    }
#else
    Q_UNUSED(schema);
#endif
}
