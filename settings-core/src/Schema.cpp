#include "Schema.h"

#include "Defaults.h"
#include "EmbeddedData.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLoggingCategory>
#include <QVariantList>
#include <QVariantMap>

#include <cmath>

Q_LOGGING_CATEGORY(lcSchema, "settingscore.schema")

namespace SettingsCore {
namespace {

struct TypeNameEntry {
    ValueType type;
    QLatin1String name;
};

constexpr TypeNameEntry kTypeNames[] = {
    {ValueType::Bool, QLatin1String("bool")},
    {ValueType::Number, QLatin1String("number")},
    {ValueType::String, QLatin1String("string")},
    {ValueType::Array, QLatin1String("array")},
    {ValueType::Object, QLatin1String("object")},
};

bool isNumber(const QVariant &value)
{
    switch (value.typeId()) {
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::Long:
    case QMetaType::ULong:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
    case QMetaType::Double:
    case QMetaType::Float:
        return true;
    default:
        return false;
    }
}

ValueType typeOfValue(const QVariant &value)
{
    switch (value.typeId()) {
    case QMetaType::Bool:
        return ValueType::Bool;
    case QMetaType::QString:
        return ValueType::String;
    case QMetaType::QVariantList:
        return ValueType::Array;
    case QMetaType::QVariantMap:
        return ValueType::Object;
    default:
        return isNumber(value) ? ValueType::Number : ValueType::Any;
    }
}

ValueType parseType(const QString &name)
{
    for (const auto &entry : kTypeNames) {
        if (name == entry.name)
            return entry.type;
    }
    return ValueType::Any;
}

void registerNestedFields(SectionRule &rule, const QString &prefix, const QVariantMap &values)
{
    for (auto it = values.begin(); it != values.end(); ++it) {
        const QString path = prefix.isEmpty() ? it.key() : prefix + QLatin1Char('.') + it.key();
        FieldRule field;
        field.type = typeOfValue(it.value());
        rule.fields.insert(path, field);
        if (it.value().typeId() == QMetaType::QVariantMap)
            registerNestedFields(rule, path, it.value().toMap());
    }
}

bool glassBool(const QString &key, const QVariant &value, bool *wasBool)
{
    const bool valueIsBool = value.typeId() == QMetaType::Bool;
    if (wasBool)
        *wasBool = valueIsBool;

    const bool optOut = key == QLatin1String("enabled")
                        || key == QLatin1String("blurEnabled")
                        || key == QLatin1String("liveWindows");
    if (optOut)
        return !valueIsBool || value.toBool();
    return valueIsBool && value.toBool();
}

} // namespace

const Schema &Schema::instance()
{
    static const Schema schema;
    return schema;
}

Schema::Schema()
{
    const Defaults &defaults = Defaults::instance();
    for (const QString &section : defaults.sections()) {
        SectionRule rule;
        registerNestedFields(rule, QString(), defaults.section(section));
        m_sections.insert(section, rule);
    }

    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(QByteArray(Embedded::SchemaJson), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        qCWarning(lcSchema) << "cannot parse embedded schema.json:" << error.errorString();
        return;
    }

    const QJsonObject sections =
        document.object().value(QStringLiteral("sections")).toObject();
    for (auto sectionIt = sections.begin(); sectionIt != sections.end(); ++sectionIt) {
        if (!m_sections.contains(sectionIt.key()))
            continue; // schema for a section that has no defaults is ignored
        SectionRule &rule = m_sections[sectionIt.key()];
        const QJsonObject spec = sectionIt.value().toObject();

        if (spec.contains(QStringLiteral("globalOnly")))
            rule.globalOnly = spec.value(QStringLiteral("globalOnly")).toBool();

        const QJsonArray globalKeys =
            spec.value(QStringLiteral("globalOnlyKeys")).toArray();
        for (const QJsonValue &key : globalKeys) {
            if (key.isString())
                rule.globalOnlyKeys.insert(key.toString());
        }

        const QJsonObject fields = spec.value(QStringLiteral("fields")).toObject();
        for (auto fieldIt = fields.begin(); fieldIt != fields.end(); ++fieldIt) {
            FieldRule &field = rule.fields[fieldIt.key()];
            const QJsonObject fieldSpec = fieldIt.value().toObject();

            if (fieldSpec.contains(QStringLiteral("type")))
                field.type = parseType(fieldSpec.value(QStringLiteral("type")).toString());

            if (fieldSpec.contains(QStringLiteral("min"))) {
                field.hasMin = true;
                field.min = fieldSpec.value(QStringLiteral("min")).toDouble();
            }
            if (fieldSpec.contains(QStringLiteral("max"))) {
                field.hasMax = true;
                field.max = fieldSpec.value(QStringLiteral("max")).toDouble();
            }

            const QJsonArray values = fieldSpec.value(QStringLiteral("enum")).toArray();
            for (const QJsonValue &value : values) {
                if (value.isString())
                    field.enumValues.append(value.toString());
            }
        }
    }
}

const SectionRule *Schema::sectionRule(const QString &section) const
{
    const auto it = m_sections.constFind(section);
    return it == m_sections.constEnd() ? nullptr : &it.value();
}

bool Schema::knows(const QString &section, const QString &path) const
{
    const SectionRule *rule = sectionRule(section);
    return rule && rule->fields.contains(path);
}

bool Schema::isGlobalOnly(const QString &section, const QString &key) const
{
    const SectionRule *rule = sectionRule(section);
    return !rule || rule->globalOnly || rule->globalOnlyKeys.contains(key);
}

QStringList Schema::globalOnlyKeys(const QString &section) const
{
    const SectionRule *rule = sectionRule(section);
    if (!rule)
        return {};
    if (rule->globalOnly)
        return Defaults::instance().section(section).keys();
    QStringList keys = rule->globalOnlyKeys.values();
    keys.sort();
    return keys;
}

ValueType Schema::typeOf(const QString &section, const QString &path,
                         const QVariant &fallback) const
{
    if (const SectionRule *rule = sectionRule(section)) {
        if (const auto it = rule->fields.constFind(path); it != rule->fields.constEnd())
            return it->type;
    }
    return typeOfValue(fallback);
}

QString Schema::typeName(ValueType type)
{
    for (const auto &entry : kTypeNames) {
        if (entry.type == type)
            return QString(entry.name);
    }
    return QStringLiteral("any");
}

Schema::Result Schema::coerce(const QString &section, const QString &path,
                              const QVariant &value, const QVariant &fallback) const
{
    Result result;
    result.value = fallback;

    FieldRule rule;
    if (const SectionRule *sectionSpec = sectionRule(section)) {
        if (const auto it = sectionSpec->fields.constFind(path);
            it != sectionSpec->fields.constEnd())
            rule = it.value();
    }
    if (rule.type == ValueType::Any)
        rule.type = typeOfValue(fallback);

    auto fail = [&](const char *code, const QString &message) {
        result.ok = false;
        result.code = QString::fromLatin1(code);
        result.message = message;
        return result;
    };
    auto wrongType = [&]() {
        return fail("config.type", QStringLiteral("expected %1, got %2")
                                       .arg(typeName(rule.type),
                                            typeName(typeOfValue(value))));
    };

    switch (rule.type) {
    case ValueType::Any:
        result.value = value;
        return result;

    case ValueType::Bool: {
        if (section == QLatin1String("glass")) {
            bool rawIsBool = false;
            result.value = glassBool(path, value, &rawIsBool);
            result.normalized = !rawIsBool;
            return result;
        }
        if (value.typeId() == QMetaType::Bool) {
            result.value = value;
            return result;
        }
        if (isNumber(value)) {
            result.value = value.toDouble() != 0.0;
            result.normalized = true;
            return result;
        }
        if (value.typeId() != QMetaType::QString)
            return wrongType();
        const QString text = value.toString().trimmed().toLower();
        static const QStringList truthy{QStringLiteral("true"), QStringLiteral("1"),
                                        QStringLiteral("yes"), QStringLiteral("on")};
        static const QStringList falsy{QStringLiteral("false"), QStringLiteral("0"),
                                       QStringLiteral("no"), QStringLiteral("off")};
        if (truthy.contains(text))
            result.value = true;
        else if (falsy.contains(text))
            result.value = false;
        else
            return wrongType();
        result.normalized = true;
        return result;
    }

    case ValueType::Number: {
        double number = 0.0;
        bool ok = false;
        if (isNumber(value)) {
            number = value.toDouble();
            ok = true;
        } else if (value.typeId() == QMetaType::QString) {
            number = value.toString().toDouble(&ok);
            result.normalized = ok;
        } else {
            return wrongType();
        }

        if (!ok || !std::isfinite(number))
            return fail("config.type", QStringLiteral("expected a finite number"));

        double clamped = number;
        if (rule.hasMin && number < rule.min)
            clamped = rule.min;
        else if (rule.hasMax && number > rule.max)
            clamped = rule.max;
        if (clamped != number) {
            number = clamped;
            result.normalized = true;
            result.code = QStringLiteral("config.range");
            result.message = QStringLiteral("clamped to %1").arg(number);
        }

        result.value = (isNumber(fallback) && fallback.toDouble() == number)
            ? fallback
            : QVariant(number);
        return result;
    }

    case ValueType::String: {
        if (value.typeId() != QMetaType::QString)
            return wrongType();
        const QString text = value.toString();
        if (!rule.enumValues.isEmpty() && !rule.enumValues.contains(text)) {
            return fail("config.enum", QStringLiteral("expected one of %1, got \"%2\"")
                                           .arg(rule.enumValues.join(QStringLiteral(", ")),
                                                text));
        }
        result.value = text;
        return result;
    }

    case ValueType::Array:
    case ValueType::Object: {
        const int expected = rule.type == ValueType::Array
            ? QMetaType::QVariantList
            : QMetaType::QVariantMap;
        if (value.typeId() != expected)
            return wrongType();
        result.value = value;
        return result;
    }
    }

    return result;
}

} // namespace SettingsCore
