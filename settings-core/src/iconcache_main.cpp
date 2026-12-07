// Out-of-process themed-icon PNG renderer and Clear theme builder invoked by LerpFiles.IconCache.

#include "ClearIconBuilder.h"
#include "ThemeIconCache.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QIcon>
#include <QList>
#include <QStringList>

#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {

void quietQtMessageHandler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    if (type == QtFatalMsg) {
        std::fprintf(stderr, "lerp-icon-cache: fatal: %s\n", qPrintable(msg));
        std::abort();
    }
    // Drop noisy painter/font warnings from malformed icon SVGs.
    if (type == QtWarningMsg
        && (msg.startsWith(QLatin1String("QFont::setPixelSize:"))
            || msg.startsWith(QLatin1String("QPainter::")))) {
        return;
    }
    if (type == QtCriticalMsg) {
        std::fprintf(stderr, "lerp-icon-cache: %s\n", qPrintable(msg));
    }
}

struct Job
{
    QString name;
    int px = 0;
};

int usage()
{
    std::fprintf(stderr,
                 "usage:\n"
                 "  lerp-icon-cache --theme NAME --icon NAME --px N [--icon NAME --px N ...]\n"
                 "  lerp-icon-cache --build-clear|--sync-clear|--ensure-clear [--source DIR] [--dest DIR] [--base-name NAME] [--no-apps] [--jobs N]\n");
    return 2;
}

} // namespace

int main(int argc, char **argv)
{
    // Render through Qt's offscreen plugin so no display connection is needed.
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QT_LOGGING_RULES", "qt.qpa.*=false;qt.svg*=false");
    qInstallMessageHandler(quietQtMessageHandler);

    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("lerp-icon-cache"));

    QString theme;
    QList<Job> jobs;
    QString pendingIcon;
    int pendingPx = 0;

    enum class ClearMode { None, Build, Sync, Ensure };
    ClearMode clearMode = ClearMode::None;
    ClearIconBuilder::Options clearOpts;

    const QStringList args = QCoreApplication::arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString &arg = args.at(i);
        if (arg == QLatin1String("--theme") && i + 1 < args.size()) {
            theme = args.at(++i);
        } else if (arg == QLatin1String("--icon") && i + 1 < args.size()) {
            if (!pendingIcon.isEmpty())
                jobs << Job{pendingIcon, pendingPx};
            pendingIcon = args.at(++i);
            pendingPx = 0;
        } else if (arg == QLatin1String("--px") && i + 1 < args.size()) {
            bool ok = false;
            pendingPx = args.at(++i).toInt(&ok);
            if (!ok || pendingPx <= 0)
                return usage();
        } else if (arg == QLatin1String("--build-clear")) {
            clearMode = ClearMode::Build;
        } else if (arg == QLatin1String("--sync-clear")) {
            clearMode = ClearMode::Sync;
        } else if (arg == QLatin1String("--ensure-clear")) {
            clearMode = ClearMode::Ensure;
        } else if (arg == QLatin1String("--source") && i + 1 < args.size()) {
            clearOpts.sourceDir = args.at(++i);
        } else if (arg == QLatin1String("--dest") && i + 1 < args.size()) {
            clearOpts.destDir = args.at(++i);
        } else if (arg == QLatin1String("--base-name") && i + 1 < args.size()) {
            clearOpts.baseName = args.at(++i);
        } else if (arg == QLatin1String("--no-apps")) {
            clearOpts.includeApps = false;
        } else if (arg == QLatin1String("--jobs") && i + 1 < args.size()) {
            bool ok = false;
            clearOpts.jobs = args.at(++i).toInt(&ok);
            if (!ok || clearOpts.jobs < 0)
                return usage();
        } else if (arg == QLatin1String("-h") || arg == QLatin1String("--help")) {
            usage();
            return 0;
        } else {
            return usage();
        }
    }

    if (clearMode != ClearMode::None) {
        QElapsedTimer timer;
        timer.start();
        const bool quiet = (clearMode != ClearMode::Build);
        ClearIconBuilder::Result r;
        if (clearMode == ClearMode::Build)
            r = ClearIconBuilder::buildAll(clearOpts);
        else if (clearMode == ClearMode::Sync)
            r = ClearIconBuilder::syncInstalledApps(clearOpts);
        else
            r = ClearIconBuilder::ensureThemes(clearOpts);

        if (!r.ok) {
            if (!quiet)
                std::fprintf(stderr, "lerp-icon-cache: %s\n", qPrintable(r.error));
            return clearMode == ClearMode::Build ? 1 : 0;
        }
        if (clearMode == ClearMode::Build) {
            std::printf("built %d clear icons (%d failed, %d symlinks) in %.2fs\n",
                        r.rendered, r.failed, r.symlinks, timer.elapsed() / 1000.0);
        } else if (r.rendered > 0) {
            std::printf("synced %d icons\n", r.rendered);
        }
        std::fflush(stdout);
        return 0;
    }

    if (!pendingIcon.isEmpty())
        jobs << Job{pendingIcon, pendingPx};
    if (theme.isEmpty() || jobs.isEmpty())
        return usage();

    QIcon::setThemeName(theme);
    QIcon::setFallbackThemeName(QStringLiteral("hicolor"));

    const ThemeIconCache::ThemeIndex index(theme);
    int rendered = 0;
    int failed = 0;
    for (const Job &job : std::as_const(jobs)) {
        if (job.name.isEmpty() || job.px <= 0) {
            ++failed;
            continue;
        }
        const QString png = ThemeIconCache::pngPath(theme, job.px, job.name);
        const QString meta = ThemeIconCache::metaPath(theme, job.px, job.name);
        QString error;
        if (ThemeIconCache::render(theme, job.name, job.px, png, meta, &error, &index)) {
            ++rendered;
            std::printf("icon %s %d %s\n", qPrintable(job.name), job.px, qPrintable(png));
        } else {
            ++failed;
            std::fprintf(stderr, "lerp-icon-cache: %s (%d px): %s\n", qPrintable(job.name), job.px, qPrintable(error));
        }
    }

    std::fflush(stdout);
    // Missing icons fall back to image://icon; only fail if nothing rendered.
    return rendered == 0 && failed > 0 ? 1 : 0;
}
