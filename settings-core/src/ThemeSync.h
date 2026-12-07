#pragma once

#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <QtQml/qqmlregistration.h>

// LerpSystem.ThemeSync: atomic GTK3/4 and Qt5ct/Qt6ct INI sync plus async gsettings updates.
class ThemeSync : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit ThemeSync(QObject *parent = nullptr);

    Q_INVOKABLE bool syncDesktopTheme(bool dark,
                                      const QString &gtkTheme = QString(),
                                      const QString &iconTheme = QString(),
                                      const QString &fontName = QString());

    static QString resolveGtkTheme(bool dark, const QString &explicitTheme = QString());
    static bool updateIniFile(const QString &filePath, const QString &section,
                              const QList<QPair<QString, QString>> &entries);
};
