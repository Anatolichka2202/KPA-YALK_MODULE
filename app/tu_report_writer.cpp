#include "tu_report_writer.h"
#include "brp_build_revision.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

namespace {

QString text(const std::string& value)
{
    return QString::fromUtf8(value.c_str());
}

std::map<std::string, std::string> provenance(const tu::ScenarioRunResult& result)
{
    // Хешируется файл запущенного приложения один раз за процесс, вне захвата отсчётов.
    static const auto executableDigest = []() -> std::string {
        QFile executable(QCoreApplication::applicationFilePath());
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!executable.open(QIODevice::ReadOnly) || !hash.addData(&executable)) return "unknown";
        return hash.result().toHex().toStdString();
    }();
    auto fields = result.configuration;
    fields.emplace("build_revision", BRP_BUILD_REVISION);
    fields.emplace("build_worktree", BRP_BUILD_WORKTREE);
    fields.emplace("executable_sha256", executableDigest);
    return fields;
}

QString protocolVerdict(tu::RunVerdict value)
{
    switch (value) {
    case tu::RunVerdict::Ok: return QStringLiteral("НОРМА");
    case tu::RunVerdict::Fail: return QStringLiteral("НЕ НОРМА");
    case tu::RunVerdict::Error: return QStringLiteral("ОШИБКА СТЕНДА");
    case tu::RunVerdict::Incomplete: return QStringLiteral("НЕ ЗАВЕРШЕНО");
    case tu::RunVerdict::Aborted: return QStringLiteral("ОСТАНОВЛЕНО");
    case tu::RunVerdict::NotRun: return QStringLiteral("НЕ ВЫПОЛНЕНО");
    }
    return QStringLiteral("НЕ ВЫПОЛНЕНО");
}

QString safeFilePart(QString value)
{
    if (value.isEmpty()) value = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    value.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("_"));
    return value;
}

QString reportDirectory()
{
    const QString explicitPath = qEnvironmentVariable("TU_REPORT_DIR");
    if (!explicitPath.isEmpty()) {
        if (!QDir().mkpath(explicitPath))
            throw std::runtime_error(QStringLiteral("Не удалось создать каталог отчётов: %1")
                .arg(explicitPath).toUtf8().toStdString());
        return explicitPath;
    }
    const QString standRoot = QStringLiteral("C:/Orbita");
    const QString root = QFileInfo::exists(standRoot)
        ? standRoot
        : QCoreApplication::applicationDirPath();
    const QString path = QDir(root).filePath(QStringLiteral("reports"));
    if (!QDir().mkpath(path))
        throw std::runtime_error(QStringLiteral("Не удалось создать каталог отчётов: %1")
            .arg(path).toUtf8().toStdString());
    return path;
}

QString pendingPowerOffPath()
{
    return QDir(reportDirectory()).filePath(QStringLiteral("brp-pending-power-off.json"));
}


QString number(double value, int precision = 3)
{
    if (!std::isfinite(value)) return QStringLiteral("—");
    return QLocale::c().toString(value, 'f', precision);
}

void divider(QString& output)
{
    output += QStringLiteral("\n================================================================================================\n\n");
}

void section(QString& output, const QString& title, const QString& tu)
{
    divider(output);
    output += title + QLatin1Char('\n');
    if (!tu.isEmpty()) output += QStringLiteral("(пункт%1 %2 ТУ)\n\n")
        .arg(tu.contains(QLatin1Char(',')) ? QStringLiteral("ы") : QString{}, tu);
}

QString stepVerdict(const tu::StepRunResult& step)
{
    if (step.forcedOk) return QStringLiteral("НОРМА · ПРИНУДИТЕЛЬНЫЙ ОК");
    return step.operatorSkipped ? QStringLiteral("ПРОПУЩЕНО") : protocolVerdict(step.verdict);
}

QString reportNumber(double value, int precision = 3)
{
    auto formatted = number(value, precision);
    return formatted.replace(QLatin1Char('.'), QLatin1Char(','));
}

QString reportAttribute(const tu::MeasurementResult& value, const char* key)
{
    const auto found = value.attributes.find(key);
    return found == value.attributes.end() ? QString{} : text(found->second);
}

QString displayedAttribute(const tu::MeasurementResult& value, const char* key)
{
    auto result = reportAttribute(value, key);
    return result.isEmpty() ? QStringLiteral("—")
        : result.replace(QLatin1Char('.'), QLatin1Char(','));
}

QString cleanReportMessage(const std::string& message)
{
    auto result = text(message).trimmed();
    // Путь к диагностической выборке остаётся в JSON, а не в печатном протоколе.
    result.remove(QRegularExpression(QStringLiteral(" Выборка: .*?\\.csv\\.")));
    return result;
}

bool recorded(const tu::StepRunResult& step)
{
    return step.verdict != tu::RunVerdict::NotRun || !step.measurements.empty()
        || !step.children.empty() || step.operatorSkipped || step.forcedOk;
}

QString channelTitle(const tu::StepRunResult& step)
{
    return text(step.title).section(QStringLiteral(" · "), 0, 0).trimmed();
}

bool voltageMeasurement(const tu::MeasurementResult& value)
{
    return !reportAttribute(value, "yagr_min_v").isEmpty();
}

void writeMeasurement(QString& output, const tu::MeasurementResult& value, const tu::StepRunResult& step)
{
    const bool evaluated = value.verdict == tu::RunVerdict::Ok || value.verdict == tu::RunVerdict::Fail;
    const auto status = step.forcedOk || step.operatorSkipped ? stepVerdict(step) : protocolVerdict(value.verdict);

    if (voltageMeasurement(value)) {
        auto span = reportAttribute(value, "scale_span_v").toDouble();
        // Старые протоколы сохраняли предел рабочего допуска, из которого восстанавливается шкала.
        if (span <= 0) span = reportAttribute(value, "working_limit_v").toDouble() / 0.015;
        const auto error = evaluated && span > 0 ? reportNumber(100 * value.measured / span, 6)
                                                : QStringLiteral("—");
        auto reference = displayedAttribute(value, "v7_reference_v");
        const auto before = reportAttribute(value, "v7_before_v");
        if (reference == QStringLiteral("—") && !before.isEmpty() && before == reportAttribute(value, "v7_after_v"))
            reference = displayedAttribute(value, "v7_before_v");
        output += QStringLiteral("УСТАНОВКА ГЕНЕРАТОРА: %1 В    ВОЛЬТМЕТР: %2 В    БРП: %3–%4 В    Расхождение: %5 %    %6")
            .arg(displayedAttribute(value, "nominal_target_v"),
                 reference,
                 displayedAttribute(value, "yagr_min_v"), displayedAttribute(value, "yagr_max_v"),
                 error, status);
        if (evaluated && value.upperLimit > 0) {
            output += QStringLiteral("\n    Фактическая погрешность %1 В    Допустимая погрешность %2 В")
                .arg(reportNumber(value.measured, 4), reportNumber(value.upperLimit, 4));
            if (value.verdict == tu::RunVerdict::Fail && value.measured > value.upperLimit)
                output += QStringLiteral("    Погрешность выше допуска");
        }
        if (reportAttribute(value, "tolerance_band") == QStringLiteral("working_only"))
            output += QStringLiteral("    Предел ТУ 1 % превышен");
        output += QLatin1Char('\n');
    } else if (!reportAttribute(value, "min").isEmpty()
               && !reportAttribute(value, "max").isEmpty() && value.unit == "бит") {
        const auto minimum = displayedAttribute(value, "min");
        const auto maximum = displayedAttribute(value, "max");
        output += QStringLiteral("%1    Ожидание: %2    Получено: %3    %4\n")
            .arg(channelTitle(step), reportNumber(value.reference, 0),
                 minimum == maximum ? minimum : minimum + QStringLiteral("–") + maximum, status);
    } else {
        output += QStringLiteral("%1: %2 %3    %4\n")
            .arg(text(value.title), evaluated ? reportNumber(value.measured, value.unit == "отсч." ? 0 : 3) : QStringLiteral("—"),
                 text(value.unit), status);
    }
    if (!evaluated && !value.message.empty())
        output += QStringLiteral("    %1\n").arg(cleanReportMessage(value.message));
}

QString summaryVerdict(tu::RunVerdict verdict, bool workingOnly, bool forced)
{
    QString label = protocolVerdict(verdict);
    if (verdict == tu::RunVerdict::Ok && workingOnly) label += QStringLiteral(" · Есть точки вне предела ТУ 1 %");
    if (forced) label += QStringLiteral(" · ПРИНУДИТЕЛЬНЫЙ ОК");
    return label;
}

void writeProtocolSteps(QString& output, const tu::ScenarioRunResult& run)
{
    struct Group {
        QString requirement;
        QStringList channels;
        std::vector<const tu::StepRunResult*> steps;
    };
    std::vector<Group> groups;
    for (const auto& step : run.steps) {
        // Успешная служебная подготовка не является разделом ТУ.
        if (step.nodeId == "isd_off" && (!recorded(step) || step.verdict == tu::RunVerdict::Ok))
            continue;
        const auto requirement = text(step.tuRequirement);
        auto group = std::find_if(groups.begin(), groups.end(), [&](const Group& g) {
            return !requirement.isEmpty() && g.requirement == requirement;
        });
        if (group == groups.end()) {
            groups.push_back({requirement, {}, {}});
            group = std::prev(groups.end());
        }
        const auto channel = channelTitle(step);
        if (!group->channels.contains(channel)) group->channels.append(channel);
        group->steps.push_back(&step);
    }

    const bool finished = run.finishedAt != std::chrono::system_clock::time_point{};
    for (const auto& group : groups) {
        if (std::none_of(group.steps.begin(), group.steps.end(),
                        [](const auto* step) { return recorded(*step); })) continue;

        // Заголовок содержит только каналы с фактически записанными результатами.
        // Полный перечень остаётся в группе для честной оценки незавершённого прогона.
        QStringList recordedChannels;
        for (const auto* step : group.steps) {
            if (!recorded(*step)) continue;
            const auto channel = channelTitle(*step);
            if (!recordedChannels.contains(channel)) recordedChannels.append(channel);
        }
        const bool coverage = std::any_of(group.steps.begin(), group.steps.end(),
            [](const auto* step) { return step->nodeId == "m16_coverage"; });
        const auto title = coverage ? QStringLiteral("ПРОВЕРКА НАЛИЧИЯ АДРЕСОВ M16") : QStringLiteral("ПРОВЕРКА %1")
            .arg(recordedChannels.join(QStringLiteral(", ")).toUpper());
        section(output, title, group.requirement);
        auto groupVerdict = tu::RunVerdict::NotRun;
        bool groupWorking = false, groupForced = false, waiting = false;

        for (const auto& channel : group.channels) {
            auto channelVerdict = tu::RunVerdict::NotRun;
            bool channelWorking = false, channelForced = false, channelWaiting = false, any = false, analog = false;
            for (const auto* step : group.steps) {
                if (channelTitle(*step) != channel) continue;
                if (!recorded(*step)) {
                    channelWaiting = waiting = true;
                    continue;
                }
                if (!analog && std::any_of(step->measurements.begin(), step->measurements.end(), voltageMeasurement)) {
                    output += QStringLiteral("\nПроверка %1\n").arg(channel);
                    analog = true;
                }
                any = true;
                if (step->measurements.empty())
                    output += QStringLiteral("%1    %2\n").arg(text(step->title), stepVerdict(*step));
                // Родитель содержит последний фактический результат. Все попытки
                // остаются в JSON; не повторяем их дерево в операторском TXT.
                for (const auto& measurement : step->measurements)
                    writeMeasurement(output, measurement, *step);
                if (!step->message.empty() && (step->measurements.empty()
                    || step->verdict == tu::RunVerdict::Error || step->verdict == tu::RunVerdict::Incomplete))
                    output += QStringLiteral("    %1\n").arg(cleanReportMessage(step->message));
                channelVerdict = tu::combineVerdicts(channelVerdict, step->verdict);
                channelWorking |= tu::usedWorkingTolerance(*step);
                channelForced |= step->forcedOk;
            }
            if (!any) continue;
            const bool channelPendingOnly = channelWaiting && channelVerdict == tu::RunVerdict::Ok;
            const auto displayVerdict = channelPendingOnly ? tu::RunVerdict::Incomplete : channelVerdict;
            const auto label = channelPendingOnly && !finished
                ? QStringLiteral("ВЫПОЛНЯЕТСЯ") : summaryVerdict(displayVerdict, channelWorking, channelForced);
            if (analog) output += QStringLiteral("Проверка %1    %2\n").arg(channel, label);
            groupVerdict = tu::combineVerdicts(groupVerdict, channelVerdict);
            groupWorking |= channelWorking;
            groupForced |= channelForced;
        }

        const bool groupPendingOnly = waiting && groupVerdict == tu::RunVerdict::Ok;
        const auto displayVerdict = groupPendingOnly ? tu::RunVerdict::Incomplete : groupVerdict;
        const auto label = groupPendingOnly && !finished
            ? QStringLiteral("ВЫПОЛНЯЕТСЯ") : summaryVerdict(displayVerdict, groupWorking, groupForced);
        output += QStringLiteral("\nРЕЗУЛЬТАТ ПРОВЕРКИ    %1\n").arg(label);
    }
}

QString makeProtocolText(const tu::ScenarioRunResult& result, const QString& operatorName)
{
    const QString title = QStringLiteral("РЕЗУЛЬТАТЫ ПРОВЕРКИ БРП №%1")
        .arg(text(result.objectSerial));
    const auto date = result.finishedAt == std::chrono::system_clock::time_point{}
        ? result.startedAt : result.finishedAt;
    const auto dateMs = std::chrono::duration_cast<std::chrono::milliseconds>(date.time_since_epoch()).count();
    QString output = title + QStringLiteral("\n\nДата: %1\nОператор: %2\n")
        .arg(QDateTime::fromMSecsSinceEpoch(dateMs).toString(QStringLiteral("dd.MM.yyyy")),
            operatorName.trimmed().isEmpty() ? QStringLiteral("не указан") : operatorName.trimmed());
    if (!result.testConditions.empty())
        output += QStringLiteral("Условия испытаний: %1\n").arg(text(result.testConditions));
    if (result.scenarioId.rfind("brp.m16.sim", 0) == 0)
        output += QStringLiteral("Имитация\n");

    writeProtocolSteps(output, result);
    // Не теряем причину реального отказа стенда, но не печатаем полный журнал.
    for (const auto& event : result.events) {
        if (event.verdict == tu::RunVerdict::Error
            && (event.stage == "POWER_ON" || event.stage == "POWER_OFF"))
            output += QStringLiteral("\nОшибка стенда: %1\n").arg(cleanReportMessage(event.message));
    }
    divider(output);
    const bool forced = std::any_of(result.steps.begin(), result.steps.end(),
        [](const auto& step) { return step.forcedOk; });
    const auto label = result.verdict == tu::RunVerdict::NotRun
            && result.finishedAt == std::chrono::system_clock::time_point{}
        ? QStringLiteral("ВЫПОЛНЯЕТСЯ")
        : summaryVerdict(result.verdict, tu::usedWorkingTolerance(result), forced);
    output += QStringLiteral("РЕЗУЛЬТАТЫ ВЫПОЛНЕННЫХ ПРОВЕРОК БРП    %1\n").arg(label);
    divider(output);
    return output;
}

} // namespace

namespace {
QJsonObject measurementJson(const tu::MeasurementResult& m)
{
    QJsonObject attrs;
    for (const auto& [key, value] : m.attributes)
        attrs.insert(text(key), text(value));
    return {{QStringLiteral("key"), text(m.parameterKey)},
            {QStringLiteral("title"), text(m.title)},
            {QStringLiteral("reference"), m.reference},
            {QStringLiteral("measured"), m.measured},
            {QStringLiteral("lower"), m.lowerLimit},
            {QStringLiteral("upper"), m.upperLimit},
            {QStringLiteral("unit"), text(m.unit)},
            {QStringLiteral("verdict"), QString::fromLatin1(tu::toString(m.verdict))},
            {QStringLiteral("message"), text(m.message)},
            {QStringLiteral("attributes"), attrs}};
}

QJsonObject stepJson(const tu::StepRunResult& step)
{
    QJsonArray measurements;
    for (const auto& m : step.measurements) measurements.append(measurementJson(m));
    QJsonArray children;
    for (const auto& child : step.children) children.append(stepJson(child));
    return {{QStringLiteral("id"), text(step.nodeId)},
            {QStringLiteral("title"), text(step.title)},
            {QStringLiteral("requirement"), text(step.tuRequirement)},
            {QStringLiteral("verdict"), QString::fromLatin1(tu::toString(step.verdict))},
            {QStringLiteral("message"), text(step.message)},
            {QStringLiteral("operatorSkipped"), step.operatorSkipped},
            {QStringLiteral("forcedOk"), step.forcedOk},
            {QStringLiteral("measurements"), measurements},
            {QStringLiteral("attempts"), children}};
}

qint64 timeMs(std::chrono::system_clock::time_point at)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
}

QString protocolPath(const tu::ScenarioRunResult& result, const QString& extension)
{
    return QDir(reportDirectory()).filePath(QStringLiteral("TU_%1.%2")
        .arg(safeFilePart(text(result.runId)), extension));
}

void saveProtocolText(const QString& path, const QString& protocol)
{
    QSaveFile file(path);
    const auto bytes = protocol.toUtf8();
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text) || file.write(bytes) != bytes.size() || !file.commit())
        throw std::runtime_error(QStringLiteral("Не удалось сохранить текстовый отчёт: %1")
            .arg(path).toUtf8().toStdString());
}
} // namespace

namespace {
#if BRP_ENABLE_MANUAL_TESTS
struct RunDiagnostics {
    QString archive;
    QJsonObject entries;
    QFileInfoList pending;
};

RunDiagnostics saveRunDiagnostics(const QString& runId)
{
    const QDir folder(QDir(reportDirectory()).filePath(QStringLiteral("diagnostics")));
    RunDiagnostics result;
    if (!folder.exists()) return result;
    const auto name = runId + QStringLiteral(".diagnostics.json");
    const auto archive = folder.filePath(name);
    if (QFile input(archive); input.exists()) {
        if (!input.open(QIODevice::ReadOnly)) throw std::runtime_error("Не удалось открыть диагностику прогона.");
        const auto data = QJsonDocument::fromJson(input.readAll()).object();
        if (data.value(QStringLiteral("schema")).toInt() != 1
            || data.value(QStringLiteral("run_id")).toString() != runId
            || !data.value(QStringLiteral("csv")).isObject())
            throw std::runtime_error("Повреждён файл диагностики прогона.");
        result.entries = data.value(QStringLiteral("csv")).toObject();
        result.archive = QStringLiteral("diagnostics/") + name;
    }
    const auto prefix = runId + QLatin1Char('_');
    for (const auto& item : folder.entryInfoList({QStringLiteral("*.csv")}, QDir::Files)) {
        if (!item.fileName().startsWith(prefix)) continue;
        QFile input(item.filePath());
        if (!input.open(QIODevice::ReadOnly)) throw std::runtime_error("Не удалось прочитать выборку прогона.");
        const auto data = input.readAll();
        if (input.error() != QFile::NoError) throw std::runtime_error("Не удалось прочитать выборку целиком.");
        result.entries[item.fileName()] = QString::fromUtf8(data);
        result.pending.append(item);
    }
    if (result.pending.isEmpty()) return result;
    const auto bytes = QJsonDocument(QJsonObject{{QStringLiteral("schema"), 1},
        {QStringLiteral("run_id"), runId}, {QStringLiteral("csv"), result.entries}}).toJson(QJsonDocument::Compact);
    QSaveFile output(archive);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
        throw std::runtime_error("Не удалось сохранить диагностику прогона.");
    result.archive = QStringLiteral("diagnostics/") + name;
    return result;
}

QJsonValue diagnosticLinks(QJsonValue value, const RunDiagnostics& diagnostics, const QRegularExpression& link)
{
    if (value.isObject()) {
        auto object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it)
            it.value() = diagnosticLinks(it.value(), diagnostics, link);
        return object;
    }
    if (value.isArray()) {
        auto array = value.toArray();
        for (qsizetype i = 0; i < array.size(); ++i)
            array[i] = diagnosticLinks(array[i], diagnostics, link);
        return array;
    }
    if (!value.isString()) return value;
    auto string = value.toString();
    const auto snapshot = string;
    auto matches = link.globalMatch(snapshot);
    qsizetype offset = 0;
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto entry = match.captured(1);
        if (!diagnostics.entries.contains(entry)) continue;
        const auto locator = diagnostics.archive + QLatin1Char('#') + entry;
        string.replace(match.capturedStart() + offset, match.capturedLength(), locator);
        offset += locator.size() - match.capturedLength();
    }
    return string;
}
#endif

void saveRunJson(const tu::ScenarioRunResult& result, const QString& operatorName)
{
    const QString path = protocolPath(result, QStringLiteral("json"));
    QJsonArray steps;
    for (const auto& step : result.steps) steps.append(stepJson(step));
    QJsonArray events;
    for (const auto& e : result.events) {
        QJsonObject data;
        for (const auto& [key, value] : e.data) data.insert(text(key), text(value));
        events.append(QJsonObject{{QStringLiteral("at_ms"), timeMs(e.timestamp)},
                                  {QStringLiteral("step"), text(e.nodeId)},
                                  {QStringLiteral("stage"), text(e.stage)},
                                  {QStringLiteral("message"), text(e.message)},
                                  {QStringLiteral("verdict"), QString::fromLatin1(tu::toString(e.verdict))},
                                  {QStringLiteral("data"), data}});
    }
    QJsonObject buildAndConfiguration;
    for (const auto& [key, value] : provenance(result)) buildAndConfiguration.insert(text(key), text(value));
    QJsonObject value{{QStringLiteral("schema"), 1},
                            {QStringLiteral("run_id"), text(result.runId)},
                            {QStringLiteral("scenario"), text(result.scenarioId)},
                            {QStringLiteral("scenario_title"), text(result.scenarioTitle)},
                            {QStringLiteral("serial"), text(result.objectSerial)},
                            {QStringLiteral("operator"), operatorName.trimmed()},
                            {QStringLiteral("simulation"), result.scenarioId.rfind("brp.m16.sim", 0) == 0},
                            {QStringLiteral("started_ms"), timeMs(result.startedAt)},
                            {QStringLiteral("finished_ms"), result.finishedAt == std::chrono::system_clock::time_point{}
                                ? QJsonValue(QJsonValue::Null) : QJsonValue(timeMs(result.finishedAt))},
                            {QStringLiteral("verdict"), QString::fromLatin1(tu::toString(result.verdict))},
                            {QStringLiteral("provenance"), buildAndConfiguration},
                            {QStringLiteral("steps"), steps},
                            {QStringLiteral("events"), events}};
    if (!result.testConditions.empty())
        value.insert(QStringLiteral("test_conditions"), text(result.testConditions));
#if BRP_ENABLE_MANUAL_TESTS
    const auto runId = text(result.runId);
    const auto diagnostics = saveRunDiagnostics(runId);
    if (!diagnostics.archive.isEmpty()) {
        const auto folder = QDir(reportDirectory()).filePath(QStringLiteral("diagnostics/"));
        const QRegularExpression link(QRegularExpression::escape(folder) + QLatin1Char('(')
            + QRegularExpression::escape(runId) + QStringLiteral("_[^\\s/]+?\\.csv)"));
        value = diagnosticLinks(value, diagnostics, link).toObject();
        value.insert(QStringLiteral("diagnostics"), diagnostics.archive);
    }
#endif
    const QByteArray bytes = QJsonDocument(value).toJson(QJsonDocument::Indented);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        throw std::runtime_error(QStringLiteral("Не удалось сохранить прогон: %1").arg(path).toUtf8().toStdString());
#if BRP_ENABLE_MANUAL_TESTS
    // Исходный CSV остаётся на диске, пока не сохранены и архив, и ссылки в протоколе.
    for (const auto& item : diagnostics.pending) QFile::remove(item.filePath());
#endif
}
} // namespace

QString tuReportPath(const tu::ScenarioRunResult& result)
{
    if (result.runId.empty()) return {};
    return protocolPath(result, QStringLiteral("txt"));
}

void writeTuProgress(const tu::ScenarioRunResult& result)
{
    if (result.runId.empty()) throw std::invalid_argument("Пустой идентификатор прогона БРП");
    saveProtocolText(tuReportPath(result), makeProtocolText(result, {}));
    saveRunJson(result, {});
}

namespace {

bool sameSupply(const tu::hardware::AkipConfig& a, const tu::hardware::AkipConfig& b)
{
    if (!a.expectedSerial.empty() && !b.expectedSerial.empty())
        return a.expectedSerial == b.expectedSerial && a.expectedIdentity == b.expectedIdentity;
    return a.portName == b.portName && a.expectedIdentity == b.expectedIdentity;
}

QJsonObject encodePending(const tu::hardware::AkipConfig& supply, const std::optional<PendingIsdRoute>& route)
{
    QJsonObject data{
        {QStringLiteral("schema"), route ? 2 : 1},
        {QStringLiteral("port"), text(supply.portName)},
        {QStringLiteral("model"), text(supply.expectedIdentity)},
        {QStringLiteral("serial"), text(supply.expectedSerial)}
    };
    if (route) {
        data.insert(QStringLiteral("isd_host"), route->host);
        data.insert(QStringLiteral("isd_signal"), static_cast<int>(route->signalRelay));
        data.insert(QStringLiteral("isd_return"), static_cast<int>(route->returnRelay));
        if (route->sourceBusRelay) {
            data.insert(QStringLiteral("isd_source_bus"), static_cast<int>(route->sourceBusRelay));
            data.insert(QStringLiteral("isd_target_bus"), static_cast<int>(route->targetBusRelay));
        }
    }
    return data;
}

PendingPowerOff decodePending(const QJsonObject& data)
{
    PendingPowerOff pending;
    auto& supply = pending.supply;
    supply.portName = data.value(QStringLiteral("port")).toString().toStdString();
    supply.expectedIdentity = data.value(QStringLiteral("model")).toString().toStdString();
    supply.expectedSerial = data.value(QStringLiteral("serial")).toString().toStdString();
    const auto schema = data.value(QStringLiteral("schema")).toInt();
    if ((schema != 1 && schema != 2) || supply.portName.empty()
        || supply.expectedIdentity.empty())
        throw std::runtime_error("Повреждено сохранённое состояние питания предыдущего прогона.");
    if (schema == 2) {
        const auto signal = data.value(QStringLiteral("isd_signal")).toInt();
        const auto returnRelay = data.value(QStringLiteral("isd_return")).toInt();
        const auto host = data.value(QStringLiteral("isd_host")).toString();
        const auto sourceBusRelay = data.value(QStringLiteral("isd_source_bus")).toInt();
        const auto targetBusRelay = data.value(QStringLiteral("isd_target_bus")).toInt();
        if (host.isEmpty() || signal < 1 || signal > 48 || returnRelay < 1 || returnRelay > 48
            || signal == returnRelay || sourceBusRelay < 0 || sourceBusRelay > 96
            || targetBusRelay < 0 || targetBusRelay > 96
            || (bool(sourceBusRelay) != bool(targetBusRelay))
            || (sourceBusRelay && sourceBusRelay == targetBusRelay))
            throw std::runtime_error("Повреждена сохранённая коммутация ИСД предыдущего прогона.");
        pending.route = PendingIsdRoute{host, static_cast<unsigned>(signal), static_cast<unsigned>(returnRelay),
            static_cast<unsigned>(sourceBusRelay), static_cast<unsigned>(targetBusRelay)};
    }
    return pending;
}

void savePending(const std::vector<PendingPowerOff>& entries)
{
    if (entries.empty()) {
        QFile file(pendingPowerOffPath());
        if (file.exists() && !file.remove())
            throw std::runtime_error("Не удалось снять отметку о неподтверждённом OFF АКИП.");
        return;
    }
    QJsonArray array;
    for (const auto& entry : entries) array.append(encodePending(entry.supply, entry.route));
    const QJsonObject data{{QStringLiteral("schema"), 3}, {QStringLiteral("supplies"), array}};
    const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    QSaveFile file(pendingPowerOffPath());
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        throw std::runtime_error("Не удалось сохранить обязательства отключить АКИП.");
}

} // namespace

std::vector<PendingPowerOff> readPendingPowerOffs()
{
    QFile file(pendingPowerOffPath());
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Не удалось прочитать состояние питания предыдущего прогона.");
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        throw std::runtime_error("Повреждён журнал OFF АКИП.");
    const auto data = document.object();
    std::vector<PendingPowerOff> entries;
    if (data.value(QStringLiteral("schema")).toInt() == 3) {
        const auto array = data.value(QStringLiteral("supplies"));
        if (!array.isArray() || array.toArray().isEmpty() || array.toArray().size() > 2)
            throw std::runtime_error("Повреждён список обязательств OFF АКИП.");
        for (const auto& entry : array.toArray()) {
            if (!entry.isObject()) throw std::runtime_error("Повреждена запись OFF АКИП.");
            auto parsed = decodePending(entry.toObject());
            if (std::any_of(entries.begin(), entries.end(), [&](const auto& existing) {
                    return sameSupply(existing.supply, parsed.supply);
                })) throw std::runtime_error("Дублирующее обязательство OFF АКИП.");
            entries.push_back(std::move(parsed));
        }
    } else {
        // Миграция схем 1/2 предыдущих версий без потери обязательства OFF.
        entries.push_back(decodePending(data));
    }
    // Сначала активный источник и его реле, затем основное питание.
    std::stable_sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.route.has_value() && !b.route.has_value();
    });
    return entries;
}

std::optional<PendingPowerOff> readPendingPowerOff()
{
    auto entries = readPendingPowerOffs();
    if (entries.empty()) return std::nullopt;
    return entries.front();
}

void rememberPendingPowerOff(const tu::hardware::AkipConfig& supply, std::optional<PendingIsdRoute> route)
{
    auto entries = readPendingPowerOffs();
    if (entries.size() >= 2 || std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return sameSupply(entry.supply, supply);
        })) throw std::runtime_error("Предыдущий OFF АКИП не подтверждён; новое воздействие запрещено.");
    entries.push_back({supply, std::move(route)});
    savePending(entries);
}

void clearPendingPowerOff(const tu::hardware::AkipConfig& supply)
{
    auto entries = readPendingPowerOffs();
    const auto end = std::remove_if(entries.begin(), entries.end(), [&](const auto& entry) {
        return sameSupply(entry.supply, supply);
    });
    if (end == entries.end()) return;
    entries.erase(end, entries.end());
    savePending(entries);
}

QString brpPowerLockPath()
{
    return QDir(reportDirectory()).filePath(QStringLiteral("brp-power.lock"));
}

#if BRP_ENABLE_MANUAL_TESTS
QFileInfoList listTuCheckpoints()
{
    const QDir directory(reportDirectory());
    const auto flags = QDir::Files | QDir::Readable | QDir::NoSymLinks;
    auto files = directory.entryInfoList({QStringLiteral("TU_*.json")}, flags, QDir::NoSort);
    QSet<QString> canonicalRuns;
    for (const auto& file : files)
        canonicalRuns.insert(file.completeBaseName().mid(3));

    // Старые файлы остаются доступными для чтения без переноса и удаления.
    const QDir legacy(directory.filePath(QStringLiteral("runs")));
    for (const auto& file : legacy.entryInfoList({QStringLiteral("BRP_*.json")}, flags, QDir::NoSort)) {
        if (!canonicalRuns.contains(file.completeBaseName())) files.append(file);
    }
    std::sort(files.begin(), files.end(), [](const QFileInfo& a, const QFileInfo& b) {
        if (a.lastModified() != b.lastModified()) return a.lastModified() > b.lastModified();
        return a.absoluteFilePath() < b.absoluteFilePath();
    });
    return files;
}

QJsonObject readTuCheckpoint(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Не удалось открыть сохранённый прогон.");
    const auto checkpoint = QJsonDocument::fromJson(file.readAll()).object();
    if (checkpoint.value(QStringLiteral("schema")).toInt() != 1
        || checkpoint.value(QStringLiteral("run_id")).toString().isEmpty()
        || !checkpoint.value(QStringLiteral("steps")).isArray())
        throw std::runtime_error("Повреждённый или неподдерживаемый файл прогона.");
    return checkpoint;
}
#endif

QString writeTuReport(const tu::ScenarioRunResult& result, const QString& operatorName)
{
    if (result.runId.empty()) throw std::invalid_argument("Пустой идентификатор прогона БРП");
    const auto path = tuReportPath(result);
    saveProtocolText(path, makeProtocolText(result, operatorName));
    saveRunJson(result, operatorName);
    return path;
}
