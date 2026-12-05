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
#include <QStringConverter>
#include <QStringList>
#include <QTextStream>

#include <algorithm>
#include <cmath>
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

QString csvCell(QString value)
{
    value.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QStringLiteral("\"") + value + QStringLiteral("\"");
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

void sectionResult(QString& output, const QString& title, tu::RunVerdict verdict)
{
    output += QStringLiteral("\n%1    %2\n").arg(title, protocolVerdict(verdict));
}


QString stepVerdict(const tu::StepRunResult& step)
{
    if (step.forcedOk) return QStringLiteral("НОРМА · ПРИНУДИТЕЛЬНЫЙ ОК");
    if (step.verdict == tu::RunVerdict::Ok && tu::usedWorkingTolerance(step))
        return QStringLiteral("ПРОЙДЕНО · 1,5 %");
    return step.operatorSkipped ? QStringLiteral("ПРОПУЩЕНО") : protocolVerdict(step.verdict);
}

void writeProtocolSteps(QString& output, const std::vector<tu::StepRunResult>& steps)
{
    for (const auto& step : steps) {
        if (step.nodeId == "isd_off") continue;
        const QString title = text(step.title).toUpper();
        section(output, title, text(step.tuRequirement));
        if (!step.message.empty()) output += text(step.message) + QLatin1Char('\n');
        if (step.children.empty()) {
            for (const auto& measurement : step.measurements)
                output += QStringLiteral("  %1 · %2 · %3 %4 · %5\n")
                    .arg(text(measurement.parameterKey), text(measurement.title), number(measurement.measured),
                         text(measurement.unit), protocolVerdict(measurement.verdict));
        } else {
            writeProtocolSteps(output, step.children);
        }
        output += QStringLiteral("\n%1    %2\n").arg(title, stepVerdict(step));
    }
}

QString makeProtocolText(const tu::ScenarioRunResult& result, const QString& operatorName)
{
    const QString title = QStringLiteral("РЕЗУЛЬТАТЫ КАДРОВЫХ ПРОВЕРОК БРП №%1")
        .arg(text(result.objectSerial));
    const auto date = result.finishedAt == std::chrono::system_clock::time_point{}
        ? result.startedAt : result.finishedAt;
    const auto dateMs = std::chrono::duration_cast<std::chrono::milliseconds>(date.time_since_epoch()).count();
    QString output = title + QStringLiteral("\n\nДата: %1\nОператор: %2\n%3\n")
        .arg(QDateTime::fromMSecsSinceEpoch(dateMs).toString(QStringLiteral("dd.MM.yyyy")),
            operatorName.trimmed().isEmpty() ? QStringLiteral("не указан") : operatorName.trimmed(),
            text(result.scenarioTitle));

    output += QStringLiteral("\nСБОРКА И КОНФИГУРАЦИЯ\n");
    for (const auto& [key, value] : provenance(result))
        output += QStringLiteral("%1 = %2\n").arg(text(key), text(value));

    writeProtocolSteps(output, result.steps);
    if (!result.events.empty()) {
        divider(output);
        output += QStringLiteral("ЖУРНАЛ ПРОГОНА\n");
        for (const auto& event : result.events) {
            const auto at = std::chrono::duration_cast<std::chrono::milliseconds>(event.timestamp.time_since_epoch());
            output += QStringLiteral("%1 [%2] %3\n")
                .arg(QDateTime::fromMSecsSinceEpoch(at.count()).toString(QStringLiteral("HH:mm:ss.zzz")),
                    text(event.stage), text(event.message));
        }
    }
    divider(output);
    if (result.verdict == tu::RunVerdict::Ok && tu::usedWorkingTolerance(result))
        output += QStringLiteral("\nИТОГ    ПРОЙДЕНО · 1,5 %\n");
    else
        sectionResult(output, QStringLiteral("РЕЗУЛЬТАТЫ ВЫПОЛНЕННЫХ КАДРОВЫХ ПРОВЕРОК БРП"), result.verdict);
    return output;
}

QString attributes(const tu::MeasurementResult& measurement)
{
    QStringList parts;
    for (const auto& [key, value] : measurement.attributes)
        parts << QStringLiteral("%1=%2").arg(text(key), text(value));
    return parts.join(QStringLiteral("; "));
}

void writeCsvSteps(QTextStream& csv, const std::vector<tu::StepRunResult>& steps)
{
    for (const auto& step : steps) {
        if (step.nodeId == "isd_off") continue;
        // Пустой параметр обозначает итог пункта или попытки. Это сохраняет
        // отказ без измерения и принудительный итог рядом с исходными данными.
        csv << csvCell(text(step.nodeId)) << QStringLiteral(";;") << csvCell(text(step.title))
            << QStringLiteral(";;;;;") << csvCell(stepVerdict(step)) << QLatin1Char(';')
            << csvCell(text(step.message)) << QLatin1Char('\n');
        if (!step.children.empty()) {
            writeCsvSteps(csv, step.children);
            continue;
        }
        for (const auto& measurement : step.measurements) {
            csv << csvCell(text(step.nodeId)) << QLatin1Char(';')
                << csvCell(text(measurement.parameterKey)) << QLatin1Char(';')
                << csvCell(text(measurement.title)) << QLatin1Char(';')
                << number(measurement.measured) << QLatin1Char(';')
                << csvCell(text(measurement.unit)) << QLatin1Char(';')
                << number(measurement.lowerLimit) << QLatin1Char(';') << number(measurement.upperLimit) << QLatin1Char(';')
                << csvCell(protocolVerdict(measurement.verdict)) << QLatin1Char(';')
                << csvCell(attributes(measurement)) << QLatin1Char('\n');
        }
    }
}

} // namespace

namespace {
#if BRP_ENABLE_MANUAL_TESTS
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
#endif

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

void writeTuProgress(const tu::ScenarioRunResult& result)
{
    if (result.runId.empty()) throw std::invalid_argument("Пустой идентификатор прогона БРП");
    saveProtocolText(protocolPath(result, QStringLiteral("txt")), makeProtocolText(result, {}));
#if BRP_ENABLE_MANUAL_TESTS
    const QString folder = QDir(reportDirectory()).filePath(QStringLiteral("runs"));
    if (!QDir().mkpath(folder))
        throw std::runtime_error("Не удалось создать каталог истории прогонов БРП");
    const QString path = QDir(folder).filePath(safeFilePart(text(result.runId)) + QStringLiteral(".json"));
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
    const QJsonObject value{{QStringLiteral("schema"), 1},
                            {QStringLiteral("run_id"), text(result.runId)},
                            {QStringLiteral("scenario"), text(result.scenarioId)},
                            {QStringLiteral("scenario_title"), text(result.scenarioTitle)},
                            {QStringLiteral("serial"), text(result.objectSerial)},
                            {QStringLiteral("simulation"), result.scenarioId.rfind("brp.m16.sim", 0) == 0},
                            {QStringLiteral("started_ms"), timeMs(result.startedAt)},
                            {QStringLiteral("finished_ms"), result.finishedAt == std::chrono::system_clock::time_point{}
                                ? QJsonValue(QJsonValue::Null) : QJsonValue(timeMs(result.finishedAt))},
                            {QStringLiteral("verdict"), QString::fromLatin1(tu::toString(result.verdict))},
                            {QStringLiteral("provenance"), buildAndConfiguration},
                            {QStringLiteral("steps"), steps},
                            {QStringLiteral("events"), events}};
    const QByteArray bytes = QJsonDocument(value).toJson(QJsonDocument::Indented);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        throw std::runtime_error(QStringLiteral("Не удалось сохранить прогон: %1").arg(path).toUtf8().toStdString());
#endif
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
    const QDir directory(QDir(reportDirectory()).filePath(QStringLiteral("runs")));
    return directory.entryInfoList({QStringLiteral("BRP_*.json")},
        QDir::Files | QDir::Readable | QDir::NoSymLinks, QDir::Time);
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
    const QString htmlPath = protocolPath(result, QStringLiteral("html"));
    const QString csvPath = protocolPath(result, QStringLiteral("csv"));

    const QString protocol = makeProtocolText(result, operatorName);

    saveProtocolText(protocolPath(result, QStringLiteral("txt")), protocol);

    QSaveFile htmlFile(htmlPath);
    if (!htmlFile.open(QIODevice::WriteOnly | QIODevice::Text))
        throw std::runtime_error(QStringLiteral("Не удалось открыть отчёт: %1").arg(htmlPath).toUtf8().toStdString());
    QTextStream out(&htmlFile);
    out.setEncoding(QStringConverter::Utf8);
    out << QStringLiteral("<!doctype html><html lang=\"ru\"><head><meta charset=\"utf-8\"><title>")
        << QStringLiteral("Результаты кадровых проверок БРП").toHtmlEscaped()
        << QStringLiteral("</title><style>@page{size:A4;margin:16mm}body{margin:0;color:#111;font-family:'Courier New',monospace;font-size:10pt;line-height:1.35}pre{margin:0;white-space:pre-wrap;word-break:normal}@media print{body{font-size:9pt}}</style></head><body><pre>")
        << QString(protocol.toHtmlEscaped()).replace(QStringLiteral("ПРОЙДЕНО · 1,5 %"),
            QStringLiteral("<strong style='color:#a84d00'>ПРОЙДЕНО · 1,5 %</strong>"))
        << QStringLiteral("</pre></body></html>");
    out.flush();
    if (out.status() != QTextStream::Ok || !htmlFile.commit())
        throw std::runtime_error(QStringLiteral("Не удалось сохранить отчёт: %1").arg(htmlPath).toUtf8().toStdString());

    QSaveFile csvFile(csvPath);
    if (!csvFile.open(QIODevice::WriteOnly | QIODevice::Text))
        throw std::runtime_error(QStringLiteral("Не удалось открыть CSV: %1").arg(csvPath).toUtf8().toStdString());
    QTextStream csv(&csvFile);
    csv.setEncoding(QStringConverter::Utf8);
    csv << QStringLiteral("Этап;Параметр;Наименование;Измерено;Единица;Нижняя граница;Верхняя граница;Результат;Атрибуты\n");
    writeCsvSteps(csv, result.steps);
    csv << csvCell(text(result.runId)) << QStringLiteral(";;") << csvCell(QStringLiteral("Итог прогона"))
        << QStringLiteral(";;;;;") << csvCell(result.verdict == tu::RunVerdict::Ok && tu::usedWorkingTolerance(result)
            ? QStringLiteral("ПРОЙДЕНО · 1,5 %") : protocolVerdict(result.verdict)) << QStringLiteral(";\n");
    csv.flush();
    if (csv.status() != QTextStream::Ok || !csvFile.commit())
        throw std::runtime_error(QStringLiteral("Не удалось сохранить CSV: %1").arg(csvPath).toUtf8().toStdString());

    return htmlPath;
}
