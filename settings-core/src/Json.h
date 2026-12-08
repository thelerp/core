#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace SettingsCore {

constexpr qint64 kMaxConfigFileBytes = 2 * 1024 * 1024;

bool readBoundedRegularFile(const QString &path, qint64 maxBytes, bool noFollow,
                            QByteArray *out, QString *error,
                            bool *existsOut = nullptr);

// Deterministic two-space indented JSON (sorted QJsonObject keys).
QString toJson(const QJsonObject &object, int indent = 2);

bool readJsonObject(const QString &filePath, QJsonObject *object, QString *error);
bool writeJsonObject(const QString &filePath, const QJsonObject &object,
                     QString *error, QByteArray *writtenBytes = nullptr);
QString nearestExistingDir(const QString &filePath);

} // namespace SettingsCore
