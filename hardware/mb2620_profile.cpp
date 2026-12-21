#include "tu/hardware/mb2620_profile.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QRegularExpression>
#include <QSet>

#include <cmath>
#include <limits>
#include <utility>

namespace tu::hardware {
namespace {

bool readInteger(const QJsonObject& object, const QString& key, int* value)
{
    const auto item = object.value(key);
    if (!item.isDouble()) return false;
    const double number = item.toDouble();
    if (!std::isfinite(number) || std::floor(number) != number
        || number < static_cast<double>(std::numeric_limits<int>::min())
        || number > static_cast<double>(std::numeric_limits<int>::max()))
        return false;
    *value = static_cast<int>(number);
    return true;
}

bool fail(QString* error, const QString& message)
{
    if (error) *error = message;
    return false;
}

} // namespace

std::vector<uint16_t> Mb2620CounterProfile::words() const
{
    std::vector<uint16_t> result;
    for (const auto& message : messages)
        result.insert(result.end(), message.request.dataWords.begin(), message.request.dataWords.end());
    return result;
}

bool Mb2620MessageProfile::isValid(QString* reason) const
{
    if (name.trimmed().isEmpty())
        return fail(reason, QStringLiteral("У профиля должно быть непустое имя."));
    if (name.trimmed().size() > 80)
        return fail(reason, QStringLiteral("Имя профиля не должно превышать 80 символов."));
    return Mb2620Controller::isValidRequest(request, reason);
}

bool Mb2620MessageProfile::toJson(QByteArray* json, QString* error) const
{
    if (!json)
        return fail(error, QStringLiteral("Не задан буфер JSON профиля."));
    if (!isValid(error))
        return false;

    QJsonArray words;
    for (const auto word : request.dataWords)
        words.append(QStringLiteral("%1").arg(word, 4, 16, QLatin1Char('0')).toUpper());

    QJsonObject object;
    object.insert(QStringLiteral("schemaVersion"), 1);
    object.insert(QStringLiteral("name"), name.trimmed());
    object.insert(QStringLiteral("transport"), QStringLiteral("MIL-STD-1553B"));
    object.insert(QStringLiteral("direction"), QStringLiteral("BC_TO_RT"));
    object.insert(QStringLiteral("mode"), QStringLiteral("one_shot"));
    object.insert(QStringLiteral("rtAddress"), request.remoteTerminal);
    object.insert(QStringLiteral("subaddress"), request.subaddress);
    object.insert(QStringLiteral("channel"), request.channelA
        ? QStringLiteral("A") : QStringLiteral("B"));
    object.insert(QStringLiteral("dataWords"), words);

    *json = QJsonDocument(object).toJson(QJsonDocument::Indented);
    if (error) error->clear();
    return true;
}

bool Mb2620MessageProfile::fromJson(const QByteArray& json,
                                    Mb2620MessageProfile* profile,
                                    QString* error)
{
    if (!profile)
        return fail(error, QStringLiteral("Не задан объект профиля MB26.20."));

    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return fail(error, QStringLiteral("Некорректный JSON профиля: %1.")
                              .arg(parseError.errorString()));

    const auto object = document.object();
    const QSet<QString> allowedKeys{
        QStringLiteral("schemaVersion"), QStringLiteral("name"),
        QStringLiteral("transport"), QStringLiteral("direction"),
        QStringLiteral("mode"), QStringLiteral("rtAddress"),
        QStringLiteral("subaddress"), QStringLiteral("channel"),
        QStringLiteral("dataWords")
    };
    for (const auto& key : object.keys()) {
        if (!allowedKeys.contains(key))
            return fail(error, QStringLiteral("Неизвестное поле профиля: %1.").arg(key));
    }

    int schemaVersion = 0;
    if (!readInteger(object, QStringLiteral("schemaVersion"), &schemaVersion)
        || schemaVersion != 1)
        return fail(error, QStringLiteral("Неподдерживаемая версия схемы профиля MB26.20."));

    if (object.value(QStringLiteral("transport")).toString()
            != QStringLiteral("MIL-STD-1553B")
        || object.value(QStringLiteral("direction")).toString()
            != QStringLiteral("BC_TO_RT")
        || object.value(QStringLiteral("mode")).toString()
            != QStringLiteral("one_shot"))
        return fail(error, QStringLiteral("Профиль должен описывать однократную передачу BC_TO_RT по MIL-STD-1553B."));

    Mb2620MessageProfile parsed;
    if (!object.value(QStringLiteral("name")).isString())
        return fail(error, QStringLiteral("В профиле отсутствует строковое поле name."));
    parsed.name = object.value(QStringLiteral("name")).toString();

    if (!readInteger(object, QStringLiteral("rtAddress"), &parsed.request.remoteTerminal))
        return fail(error, QStringLiteral("Поле rtAddress должно быть целым числом."));
    if (!readInteger(object, QStringLiteral("subaddress"), &parsed.request.subaddress))
        return fail(error, QStringLiteral("Поле subaddress должно быть целым числом."));

    const auto channel = object.value(QStringLiteral("channel"));
    if (!channel.isString()
        || (channel.toString() != QStringLiteral("A")
            && channel.toString() != QStringLiteral("B")))
        return fail(error, QStringLiteral("Поле channel должно иметь значение A или B."));
    parsed.request.channelA = channel.toString() == QStringLiteral("A");

    const auto words = object.value(QStringLiteral("dataWords"));
    if (!words.isArray())
        return fail(error, QStringLiteral("Поле dataWords должно быть массивом HEX-слов."));
    const auto array = words.toArray();
    if (array.isEmpty() || array.size() > 32)
        return fail(error, QStringLiteral("В dataWords должно быть от 1 до 32 слов."));

    static const QRegularExpression hexWord(QStringLiteral("^[0-9A-Fa-f]{1,4}$"));
    for (const auto& item : array) {
        if (!item.isString())
            return fail(error, QStringLiteral("Каждое слово dataWords должно быть HEX-строкой."));
        const auto token = item.toString();
        if (!hexWord.match(token).hasMatch())
            return fail(error, QStringLiteral("Некорректное HEX-слово в dataWords: %1.").arg(token));
        bool ok = false;
        const auto value = token.toUInt(&ok, 16);
        if (!ok || value > 0xFFFFu)
            return fail(error, QStringLiteral("HEX-слово вне диапазона 0000–FFFF."));
        parsed.request.dataWords.push_back(static_cast<quint16>(value));
    }

    if (!parsed.isValid(error))
        return false;
    *profile = std::move(parsed);
    if (error) error->clear();
    return true;
}

} // namespace tu::hardware
