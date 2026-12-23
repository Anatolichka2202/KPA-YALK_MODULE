#include "brp_tu_window.h"
#include "app/tu_report_writer.h"

#include "history_plot.h"
#include "coverage_presentation.h"
#include "profile_storage.h"
#include "address_set_model.h"
#include "test_page.h"
#include "tu_flow_widget.h"
#include "frame_checks.h"
#include "encoding_utils.h"
#include "hardware/akip1160.h"
#include "hardware/capture_freshness.h"
#include "hardware/isd_router.h"
#include "hardware/v7_meter.h"
#include "hardware/v7_exchange.h"
#include "hardware/serial_tx_worker.h"
#include "mb2620_panel.h"
#include "tu/hardware/mb2620_profile.h"
#include "miltech/yafk/data_processor.h"
#if BRP_ENABLE_MANUAL_TESTS
#include "metadata_service.h"
#endif
#include "miltech/orbita_sample_bridge.h"
#include "miltech/orbita_sample_simulator.h"
#include "orbita_stand/sample_source.h"

#include <QComboBox>
#include <QCheckBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QTextStream>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QHeaderView>
#include <QHash>
#if BRP_ENABLE_MANUAL_TESTS
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#endif
#include <QTableWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QPlainTextEdit>
#include <QPromise>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSerialPortInfo>
#include <QTimer>
#include <QUuid>
#include <QtConcurrentRun>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <cmath>
#include <functional>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace {
using namespace miltech::brp;
using namespace orbita::stand;
using tu::RunVerdict;
using tu::hardware::Mb2620CounterProfile;

constexpr int groupsPerSecond = 128;
const auto rs485Address = QStringLiteral("M16P2");
constexpr int counterTimeoutMs = 5000;
const auto mb2620Equipment = QStringLiteral("М2620");
constexpr double powerLimitLowV = 24.0;
constexpr double powerLimitHighV = 35.0;
constexpr double powerLimitNominalV = 27.0;
constexpr qint64 powerLimitHoldMs = 30000;
constexpr qint64 powerLimitIntermissionMs = 10000;
constexpr qint64 powerLimitRecoveryTimeoutMs = 20000;

struct CaptureStopResult {
    QString powerError;
    QString adcError;
    std::optional<SampleSourceDiagnostics> adcDiagnostics;
    std::optional<orbita::CaptureDiagnostics> decoderDiagnostics;
    QString timingTracePath;
    QString timingTraceError;
    QString yasmTxError;
};
constexpr int captureTimeoutMs = 3000;

QString saveBatchTiming(const orbita::stand::SampleSourceTimingTrace& trace, const QString& name)
{
    const auto folder = QFileInfo(brpPowerLockPath()).dir().filePath(QStringLiteral("diagnostics"));
    if (!QDir().mkpath(folder)) throw std::runtime_error("Не удалось создать каталог трассировки Е20-10.");
    const auto path = QDir(folder).filePath(name + QStringLiteral("-e2010-batches.csv"));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) throw std::runtime_error(file.errorString().toStdString());
    QTextStream output(&file);
    output << "# start_unix_us=" << trace.startUnixUs << '\n'
           << "# discarded_batches=" << trace.discardedBatches << '\n'
           << "completed_us,request,completed_words,wait_us,copy_us,submit_us,read_gap_us,callback_us,"
              "fifo_polled,fifo_poll_us,fifo_bytes,fifo_max_bytes,fifo_capacity_bytes,fifo_overrun\n";
    for (const auto& batch : trace.batches) {
        output << batch.completedUs << ',' << batch.request << ',' << batch.completedWords << ','
               << batch.waitUs << ',' << batch.copyUs << ',' << batch.submitUs << ',' << batch.readGapUs << ','
               << batch.callbackUs << ',' << int(batch.fifoPolled) << ',';
        if (batch.fifoPolled) {
            output << batch.pollUs << ',' << batch.fifoBytes << ',' << batch.fifoMaxBytes << ','
                   << batch.fifoCapacityBytes << ',' << int(batch.fifoOverrun);
        } else output << ",,,,";
        output << '\n';
    }
    output.flush();
    if (output.status() != QTextStream::Ok || !file.commit())
        throw std::runtime_error(file.errorString().toStdString());
    return path;
}

std::string sha256(const QByteArray& contents)
{
    return QCryptographicHash::hash(contents, QCryptographicHash::Sha256).toHex().toStdString();
}

YAML::Node loadStand(const QDir& root, std::string* digest = nullptr)
{
    QFile file(root.filePath(QStringLiteral("data/stand_brp.yaml")));
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Профиль стенда БРП не открыт");
    const auto contents = file.readAll();
    const auto profile = YAML::Load(contents.toStdString());
    if (profile["schema"].as<int>() != 1) throw std::runtime_error("Неверная схема профиля стенда БРП");
    if (digest) *digest = sha256(contents);
    return profile;
}

// Only persist the connection of a previously identified device. Device role
// assignment and replacement are separate from file persistence.
std::string persistConfirmedConnections(const QDir& root, const YAML::Node& resolved,
                                        const std::string& digest,
                                        const std::array<bool, 2>& replacementConfirmed)
{
    QLockFile lock(brpPowerLockPath());
    lock.setStaleLockTime(0);
    if (!lock.tryLock())
        throw std::runtime_error("Конфигурация стенда занята другим экземпляром.");
    const auto path = root.filePath(QStringLiteral("data/stand_brp.yaml"));
    auto bytes = brp::ui::readProfileRevision(path, QByteArray::fromStdString(digest));
    const auto original = YAML::Load(bytes.toStdString());
    auto expected = YAML::Clone(original);
    std::size_t roleIndex = 0;
    for (const char* key : {"akip", "stimulus_akip"}) {
        const bool confirmedReplacement = replacementConfirmed[roleIndex++];
        const auto old = original[key];
        const auto now = resolved[key];
        if (!old.IsMap() || !now.IsMap()) continue;
        if (old["enabled"] && !old["enabled"].as<bool>()) continue;
        const auto before = old["port"].as<std::string>("");
        const auto after = now["port"].as<std::string>("");
        const auto previousSerial = old["serial"].as<std::string>("");
        const auto currentSerial = now["serial"].as<std::string>("");
        if (before == after && previousSerial == currentSerial) continue;
        if (after.empty() || currentSerial.empty()
            || old["expected_idn"].as<std::string>("") != now["expected_idn"].as<std::string>("")
            || (previousSerial != currentSerial && !confirmedReplacement))
            throw std::runtime_error("Замена прибора не подтверждена функциональной проверкой.");
        if (before != after) {
            const auto mark = old["port"].Mark();
            if (!brp::ui::replaceProfileScalar(bytes, mark.line, mark.column,
                    QString::fromStdString(before), QString::fromStdString(after)))
                throw std::runtime_error("Не удалось безопасно обновить подключение в профиле.");
            expected[key]["port"] = after;
        }
        if (previousSerial != currentSerial) {
            const auto mark = old["serial"].Mark();
            if (!brp::ui::replaceProfileScalar(bytes, mark.line, mark.column,
                    QString::fromStdString(previousSerial), QString::fromStdString(currentSerial)))
                throw std::runtime_error("Не удалось безопасно обновить серийный номер в профиле.");
            expected[key]["serial"] = currentSerial;
        }
    }
    // Ensure the textual patch did not modify any other YAML setting.
    if (YAML::Dump(YAML::Load(bytes.toStdString())) != YAML::Dump(expected))
        throw std::runtime_error("Проверка обновленного профиля не пройдена.");
    return brp::ui::saveProfileRevision(path, QByteArray::fromStdString(digest), bytes).toStdString();
}

struct MeterReading {
    double volts = 0;
    QString error;
};

tu::hardware::V7Config loadV7(const QDir& root)
{
    const auto v7 = loadStand(root)["v7"];
    const tu::hardware::V7Config config{
        {v7["resources"].as<std::vector<std::string>>(), v7["timeout_ms"].as<unsigned>()},
        v7["voltage_command"].as<std::string>()};
    if (config.visa.resources.empty() || !config.visa.timeoutMilliseconds || config.dcVoltageCommand.empty())
        throw std::runtime_error("Не настроены адрес и команда В7");
    return config;
}

MeterReading readMeter(const QDir& root)
{
    try {
        auto config = loadV7(root);
        // Такой же предел ожидания I/O, как при автоматической точке.
        config.visa.timeoutMilliseconds = std::min(config.visa.timeoutMilliseconds, 3000u);
        return {tu::hardware::readV7Voltage(config), {}};
    } catch (const std::exception& error) {
        return {0, QString::fromUtf8(error.what())};
    }
}

struct IsdPreparation {
    tu::hardware::IsdPreparationProgress progress;
    QString error;
    std::optional<tu::hardware::IsdPreparedState::Baseline> baseline;
    brp::ui::PreparationPhase phase = brp::ui::PreparationPhase::Configuration;
};

tu::hardware::IsdPreparedState::Baseline isdBaseline(const YAML::Node& profile)
{
    const auto node = profile["isd_baseline"];
    return {node["type2_last"].as<unsigned>(), node["type3_last"].as<unsigned>(),
            node["dac_last"].as<unsigned>(), node["command_gap_ms"].as<unsigned>()};
}

struct AnalogPointEvent {
    qint64 elapsedMicroseconds;
    const char* phase;
    std::optional<double> volts;
};

struct DrivenAnalogResult {
    CodeRange codes;
    std::optional<double> before;
    std::optional<double> after;
    std::optional<double> liveV7;
    std::optional<double> settledV7;
    std::optional<V7Reference> captureReference;
    QString error;
    bool cleanupPending = false;
    bool cleanupConfirmed = false;
    bool v7Failed = false;
    std::string v7Resource;
    QString v7VoltageCommand;
    QString v7ProfileLocation;
    std::optional<qint64> settleMilliseconds;
    QDateTime timelineStartUtc;
    std::chrono::steady_clock::time_point timelineStart;
    std::vector<AnalogPointEvent> timeline;
    bool captureRequested = false;
    std::optional<tu::hardware::PowerState> stimulus;
};

QString analogTimeline(const DrivenAnalogResult& result)
{
    QStringList events;
    for (const auto& event : result.timeline) {
        QString entry = QStringLiteral("%1:%2").arg(event.elapsedMicroseconds).arg(QLatin1String(event.phase));
        if (event.volts) entry += QLatin1Char(':') + QString::number(*event.volts, 'g', 12);
        events.append(entry);
    }
    return events.join(QLatin1Char(','));
}

std::map<std::string, std::string> analogTimelineAttributes(const DrivenAnalogResult& result)
{
    std::map<std::string, std::string> attributes{
        {"analog_timeline_start_utc", result.timelineStartUtc.toString(Qt::ISODateWithMs).toStdString()},
        {"analog_timeline_us", analogTimeline(result).toStdString()},
        {"v7_location_profile", result.v7ProfileLocation.toStdString()},
        {"v7_voltage_command", result.v7VoltageCommand.toStdString()},
        {"v7_visa_resource", result.v7Resource}
    };
    if (result.settleMilliseconds)
        attributes["v7_settling_elapsed_ms"] = std::to_string(*result.settleMilliseconds);
    if (result.captureReference) {
        const auto& reference = *result.captureReference;
        attributes["v7_reference_source"] = reference.readings ? "capture_mean" : "settled_before";
        attributes["v7_capture_readings_used"] = std::to_string(reference.readings);
        attributes["v7_reference_v"] = QString::number(reference.volts, 'g', 12).toStdString();
        attributes["v7_capture_min_v"] = QString::number(reference.minimum, 'g', 12).toStdString();
        attributes["v7_capture_max_v"] = QString::number(reference.maximum, 'g', 12).toStdString();
    }
    if (result.settledV7)
        attributes["v7_settled_v"] = QString::number(*result.settledV7, 'g', 12).toStdString();
    const auto elapsedUs = [&](auto time) {
        return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(time - result.timelineStart).count());
    };
    if (result.codes.firstGroupAt && result.codes.lastGroupAt) {
        attributes["m16_first_group_received_us"] = elapsedUs(*result.codes.firstGroupAt);
        attributes["m16_last_group_received_us"] = elapsedUs(*result.codes.lastGroupAt);
    }
    return attributes;
}

struct DrivenDryResult {
    CodeRange codes;
    QString error;
    bool cleanupPending = false;
    bool cleanupConfirmed = false;
#if BRP_ENABLE_MANUAL_TESTS
    QString dryDiagnosticPath;
    QString dryDiagnosticError;
#endif
};

#if BRP_ENABLE_MANUAL_TESTS
struct ServiceContactTrace {
    struct RelayExchange {
        bool on;
        QDateTime requestUtc;
        QDateTime ackUtc;
    };
    std::array<RelayExchange, 2> exchanges{};
    std::size_t exchangeCount = 0;
    QDateTime captureStartedUtc;
    std::optional<uint64_t> fence;
    std::optional<uint64_t> firstGroupOrigin;
    std::optional<uint32_t> boardSeconds;
    int capturedGroups = 0;
    unsigned rejectedGroups = 0;
    QString captureError;
    std::vector<RawAnalogSample> partialRaw;
};

void switchDryRelay(tu::hardware::IsdRouter& router, unsigned relay, bool on, ServiceContactTrace* trace)
{
    ServiceContactTrace::RelayExchange* exchange = nullptr;
    if (trace && trace->exchangeCount < trace->exchanges.size()) {
        exchange = &trace->exchanges[trace->exchangeCount++];
        exchange->on = on;
        exchange->requestUtc = QDateTime::currentDateTimeUtc();
    }
    router.setSwitch(2, relay, on);
    if (exchange) exchange->ackUtc = QDateTime::currentDateTimeUtc();
}

// Diagnostic adapter only; no effect on measurements or verdicts.
miltech::yafk::Profile diagnosticYafkProfile(const YAML::Node& stand) noexcept
{
    try {
        const auto node = stand["yafk"];
        if (node && node.IsMap())
            return miltech::yafk::parseProfile(node["interpretation_profile"].as<std::string>("unverified"))
                .value_or(miltech::yafk::Profile::Unverified);
    } catch (...) {
        // Unknown or unreadable profile: never assume firmware semantics.
    }
    return miltech::yafk::Profile::Unverified;
}

void writeYafkDiagnosticMetadata(QTextStream& out, const std::vector<RawAnalogSample>& samples,
                                 miltech::yafk::Profile profile, const AcquisitionEvidence* evidence = nullptr)
{
    const miltech::yafk::DataProcessor processor(profile);
    miltech::yafk::DiagnosticComparison comparison;
    if (evidence) {
        for (const auto& record : evidence->observations)
            comparison.add(processor.observe(record.rawWord), record.sample.code);
    } else {
        for (const auto& sample : samples)
            comparison.add(processor.observe(sample.payload), sample.code);
    }
    out << "# yafk_profile=" << QString::fromLatin1(miltech::yafk::profileId(profile))
        << "\n# yafk_observation_schema=" << miltech::yafk::observationSchemaVersion
        << "\n# yafk_payload_0x2aa_matches=" << static_cast<qulonglong>(comparison.matches)
        << "\n# yafk_ambiguous_samples=" << static_cast<qulonglong>(comparison.ambiguous)
        << "\n# yafk_evaluation_policy=" << (evidence ? "experimental_adaptive_dev" : "observation_only") << '\n'
        << "# yafk_comparison_scope=numeric_subset_not_validity_or_verdict\n"
        << "# yafk_comparison_total=" << static_cast<qulonglong>(comparison.all.count)
        << "\n# yafk_comparison_outside_pattern=" << static_cast<qulonglong>(comparison.outsidePattern.count) << '\n';
    if (comparison.outsidePattern.count)
        out << "# yafk_outside_pattern_min_code=" << comparison.outsidePattern.minimum
            << "\n# yafk_outside_pattern_max_code=" << comparison.outsidePattern.maximum
            << "\n# yafk_outside_pattern_mean_code="
            << QString::number(static_cast<double>(comparison.outsidePattern.sum) / comparison.outsidePattern.count, 'g', 12) << '\n';
}

QString acquisitionDetail(const CodeRange& codes)
{
    if (!codes.acquisition) return {};
    const auto& e = *codes.acquisition;
    return QStringLiteral(" DEV ЯФК: накоплено %1/%2; пропусков данных %3, максимальная серия %4, восстановлений %5, отсчётов в неполных окнах %6. %7")
        .arg(static_cast<qulonglong>(e.accepted)).arg(static_cast<qulonglong>(e.required))
        .arg(static_cast<qulonglong>(e.missing)).arg(static_cast<qulonglong>(e.longestMissingRun))
        .arg(static_cast<qulonglong>(e.recoveredRuns)).arg(static_cast<qulonglong>(e.incompleteWindowSamples))
        .arg(QString::fromStdString(e.reason));
}

void addAcquisitionAttributes(std::map<std::string, std::string>& attributes, const CodeRange& codes)
{
    if (!codes.acquisition) return;
    const auto& e = *codes.acquisition;
    attributes["acquisition_policy"] = "experimental_adaptive_dev";
    attributes["acquisition_profile"] = e.profile;
    attributes["acquisition_required"] = std::to_string(e.required);
    attributes["acquisition_accepted"] = std::to_string(e.accepted);
    attributes["acquisition_received"] = std::to_string(e.observations.size());
    attributes["acquisition_missing"] = std::to_string(e.missing);
    attributes["acquisition_longest_missing_run"] = std::to_string(e.longestMissingRun);
    attributes["acquisition_current_missing_run"] = std::to_string(e.currentMissingRun);
    attributes["acquisition_recovered_runs"] = std::to_string(e.recoveredRuns);
    attributes["acquisition_incomplete_window_samples"] = std::to_string(e.incompleteWindowSamples);
    attributes["acquisition_window_size"] = std::to_string(e.windowSize);
    attributes["acquisition_complete"] = e.complete ? "yes" : "no";
    attributes["acquisition_reason"] = e.reason;
}

void writeAcquisitionEvidence(QTextStream& out, const QString& primaryPath, const CodeRange& codes)
{
    if (!codes.acquisition) return;
    const auto& e = *codes.acquisition;
    const auto path = primaryPath.chopped(4) + QStringLiteral("_acquisition.csv");
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        throw std::runtime_error("Не удалось открыть исходную выборку захвата.");
    QTextStream raw(&file);
    std::map<std::string, std::string> attrs;
    addAcquisitionAttributes(attrs, codes);
    for (const auto& [key, value] : attrs) {
        const auto line = QString::fromStdString(value).replace('\r', ' ').replace('\n', ' ');
        raw << "# " << QString::fromStdString(key) << '=' << line << '\n';
        out << "# " << QString::fromStdString(key) << '=' << line << '\n';
    }
    raw << "index,group,cycle,word_index,group_elapsed_ns,raw_word,payload,code,disposition\n";
    std::size_t index = 0;
    for (const auto& record : e.observations) {
        const char* use = "pending";
        switch (record.use) {
        case AcquisitionEvidence::Use::Accepted: use = "accepted"; break;
        case AcquisitionEvidence::Use::Missing: use = "missing"; break;
        case AcquisitionEvidence::Use::IncompleteWindow: use = "incomplete_window"; break;
        case AcquisitionEvidence::Use::Pending: break;
        }
        const auto& s = record.sample;
        raw << static_cast<qulonglong>(index++) << ',' << s.group << ',' << s.cycle
            << ',' << s.wordIndex << ',' << static_cast<qlonglong>(s.elapsedNanoseconds)
            << ',' << record.rawWord << ',' << s.payload << ',' << s.code << ',' << use << '\n';
    }
    raw.flush();
    if (raw.status() != QTextStream::Ok || !file.commit())
        throw std::runtime_error("Не удалось сохранить исходную выборку захвата.");
    out << "# acquisition_csv=" << path << '\n';
}

QString saveServiceContactDiagnostic(const ServiceContactTrace& trace, const CodeRange& codes,
    bool cleanupConfirmed, const QString& error, const QString& runId, const QString& stepId,
    const QString& address, unsigned relay, unsigned expected, miltech::yafk::Profile yafkProfile)
{
    const auto folder = QFileInfo(brpPowerLockPath()).dir().filePath(QStringLiteral("diagnostics"));
    if (!QDir().mkpath(folder)) throw std::runtime_error("Не удалось создать каталог диагностики.");
    const auto path = QDir(folder).filePath(QStringLiteral("%1_%2_%3.csv").arg(runId, stepId,
        QUuid::createUuid().toString(QUuid::Id128)));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        throw std::runtime_error("Не удалось открыть файл диагностики сухого контакта.");

    QTextStream out(&file);
    const auto decimal = [](const auto& value) {
        return value ? QString::number(static_cast<qulonglong>(*value)) : QString{};
    };
    const auto singleLine = [](QString value) { return value.replace('\r', ' ').replace('\n', ' '); };
    out << "# mode=service_contact\n# run=" << runId << "\n# point=" << stepId << "\n# address=" << address
        << "\n# isd_type=2\n# isd_relay=" << relay << "\n# expected_m16=" << expected
        << "\n# contact_model=closed_0_open_1\n# physical_contact_feedback=not_recorded"
        << "\n# capture_start_utc=" << trace.captureStartedUtc.toString(Qt::ISODateWithMs)
        << "\n# freshness_fence_sample=" << decimal(trace.fence)
        << "\n# first_group_lower_sample=" << decimal(trace.firstGroupOrigin)
        << "\n# last_fresh_board_seconds_at_capture_end=" << decimal(trace.boardSeconds)
        << "\n# captured_groups=" << trace.capturedGroups << "\n# freshness_rejected_groups=" << trace.rejectedGroups
        << "\n# route_off_confirmed=" << (cleanupConfirmed ? "yes" : "not_recorded")
        << "\n# capture_error=" << singleLine(trace.captureError)
        << "\n# point_error=" << singleLine(error) << '\n';
    for (std::size_t i = 0; i < trace.exchangeCount; ++i) {
        const auto command = i + 1;
        const auto& exchange = trace.exchanges[i];
        out << "# isd_command_" << command << "_val=" << (exchange.on ? 1 : 0)
            << "\n# isd_command_" << command << "_request_utc=" << exchange.requestUtc.toString(Qt::ISODateWithMs)
            << "\n# isd_command_" << command << "_ack_utc=" << exchange.ackUtc.toString(Qt::ISODateWithMs) << '\n';
    }

    // ЯФК сдвигает байт сигналов на три разряда. P07 и P08 принадлежат одному слову M16.
    const auto& samples = codes.raw.empty() ? trace.partialRaw : codes.raw;
    writeYafkDiagnosticMetadata(out, samples, yafkProfile, codes.acquisition.get());
    writeAcquisitionEvidence(out, path, codes);
    out << "index,group,cycle,word_index,group_elapsed_ns,payload,p07,p08\n";
    std::size_t index = 0;
    for (const auto& raw : samples) {
        out << index++ << ',' << raw.group << ',' << raw.cycle << ',' << raw.wordIndex << ','
            << static_cast<qlonglong>(raw.elapsedNanoseconds) << ',' << raw.payload << ',';
        out << ((raw.payload >> 4) & 1u) << ',' << ((raw.payload >> 3) & 1u) << '\n';
    }
    out.flush();
    if (out.status() != QTextStream::Ok || !file.commit())
        throw std::runtime_error("Не удалось сохранить диагностическую выборку сухого контакта.");
    return path;
}
#endif

// Separate durable obligation for a dry contact; no power-supply identity
// or meter is involved in the ISD exchange.
QString pendingDryOffPath() { return brpPowerLockPath() + QStringLiteral(".isd-dry-off"); }

// These are the confirmed dry-contact routes on X6, not the full type-2 range.
bool supportedDryRelay(unsigned relay) { return relay >= 25 && relay <= 30; }

void rememberDryOff(const QString& host, unsigned relay)
{
    if (host.isEmpty() || !supportedDryRelay(relay) || host.contains('\n') || host.contains('\r'))
        throw std::runtime_error("Некорректный маршрут сухого контакта.");
    QSaveFile file(pendingDryOffPath());
    const auto bytes = (host + QStringLiteral("\n") + QString::number(relay)).toUtf8();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        throw std::runtime_error("Не удалось сохранить обязательство OFF ИСД.");
}

void clearDryOff()
{
    QFile file(pendingDryOffPath());
    if (file.exists() && !file.remove())
        throw std::runtime_error("Не удалось удалить обязательство OFF ИСД.");
}

void recoverDryOff(const QString& configuredHost)
{
    QFile file(pendingDryOffPath());
    if (!file.exists()) return;
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Не удалось прочитать обязательство OFF ИСД.");
    const auto fields = QString::fromUtf8(file.readAll()).split('\n');
    file.close();
    bool valid = false;
    const auto relay = fields.size() == 2 ? fields[1].toUInt(&valid) : 0u;
    if (!valid || !supportedDryRelay(relay) || fields[0] != configuredHost)
        throw std::runtime_error("Неизвестный маршрут сохранённого OFF ИСД.");
    tu::hardware::IsdRouter router({configuredHost.toStdString()});
    router.setSwitch(2, relay, false);
    clearDryOff();
}

QString canonicalComPort(QString port)
{
    port = port.trimmed();
    if (port.startsWith(QStringLiteral(R"(\\.\)"))) port.remove(0, 4);
    return port;
}

QString counterPortError(const QString& port)
{
    if (port.isEmpty()) return QStringLiteral("Выберите COM-порт RS-485.");
    static const QRegularExpression syntax(QStringLiteral("^COM[1-9][0-9]*$"), QRegularExpression::CaseInsensitiveOption);
    if (!syntax.match(port).hasMatch()) return QStringLiteral("Некорректный COM-порт RS-485: %1.").arg(port);
    const auto available = QSerialPortInfo::availablePorts();
    if (std::none_of(available.begin(), available.end(), [&port](const auto& entry) {
            return canonicalComPort(entry.portName()).compare(port, Qt::CaseInsensitive) == 0;
        }))
        return QStringLiteral("COM-порт RS-485 %1 не обнаружен.").arg(port);
    return {};
}

tu::hardware::AkipConfig akipDevice(const YAML::Node& node)
{
    tu::hardware::AkipConfig config;
    config.portName = canonicalComPort(QString::fromStdString(node["port"].as<std::string>(""))).toStdString();
    config.expectedIdentity = node["expected_idn"].as<std::string>();
    config.expectedSerial = node["serial"].as<std::string>("");
    return config;
}

YAML::Node discoverPowerPorts(const YAML::Node& profile, const QString& rs485, QString* diagnostic = nullptr,
                              QHash<QString, QString>* observed = nullptr)
{
    auto resolved = YAML::Clone(profile);
    const auto excluded = canonicalComPort(rs485);
    QStringList preferred;
    std::vector<const char*> unresolved;
    for (const char* key : {"akip", "stimulus_akip"}) {
        auto device = resolved[key];
        if (!device.IsMap()) continue;
        if (device["enabled"] && !device["enabled"].as<bool>()) continue;
        const auto config = akipDevice(device);
        if (config.expectedSerial.empty()) continue;
        preferred << QString::fromStdString(config.portName);
        device["port"] = ""; // COM-подсказка не подтверждает, что на порту нужный прибор.
        unresolved.push_back(key);
    }
    QHash<QString, QString> probeResults;
    QHash<QString, QString> observedIdentities;
    for (int attempt = 0; attempt < 2 && !unresolved.empty(); ++attempt) {
        QStringList knownPorts, otherPorts;
        for (const auto& port : QSerialPortInfo::availablePorts()) {
            const auto name = canonicalComPort(port.portName());
            if (name.isEmpty() || name.compare(excluded, Qt::CaseInsensitive) == 0) continue;
            if (preferred.contains(name, Qt::CaseInsensitive)) knownPorts.append(name);
            else otherPorts.append(name);
        }
        // A replacement can appear under any enumerated serial port, not only
        // a USB port reporting VID/PID. Probe expected ports first.
        otherPorts.sort(Qt::CaseInsensitive);
        const auto candidates = knownPorts + otherPorts;
        for (const auto& port : candidates) {
            if (unresolved.empty()) break;
            if (probeResults.contains(port) && probeResults.value(port).isEmpty()) continue;
            tu::hardware::AkipConfig config;
            config.portName = port.toStdString();
            config.timeoutMilliseconds = attempt == 0 ? 350 : 900;
            try {
                const auto identity = tu::hardware::Akip1160(config).probe();
                observedIdentities.insert(port, QString::fromStdString(identity));
                const auto matched = std::find_if(unresolved.begin(), unresolved.end(), [&](const char* key) {
                    return tu::hardware::matchesAkipIdentity(identity, akipDevice(resolved[key]));
                });
                if (matched != unresolved.end()) {
                    resolved[*matched]["port"] = port.toStdString();
                    unresolved.erase(matched);
                    probeResults.insert(port, {});
                } else {
                    probeResults.insert(port, QStringLiteral("Идентификатор не совпал с профилем"));
                }
            } catch (const std::exception& error) {
                probeResults.insert(port, QString::fromUtf8(error.what()));
            }
        }
    }
    if (observed) *observed = observedIdentities;
    if (diagnostic && !unresolved.empty()) {
        QStringList details;
        for (const auto key : unresolved) {
            const auto expected = akipDevice(profile[key]);
            const auto port = QString::fromStdString(expected.portName);
            const auto model = QString::fromStdString(expected.expectedIdentity);
            const auto serial = QString::fromStdString(expected.expectedSerial);
            details << QStringLiteral("Ожидается: %1 · SN %2 · %3").arg(model, serial, port);
            QStringList candidates;
            for (auto it = observedIdentities.cbegin(); it != observedIdentities.cend(); ++it) {
                // A successfully matched device belongs to another configured role.
                if (probeResults.value(it.key()).isEmpty()) continue;
                candidates.append(QStringLiteral("%1: %2").arg(it.key(),
                    brp::ui::identityMismatchMessage(it.value(), model, serial)));
            }
            candidates.sort(Qt::CaseInsensitive);
            if (!candidates.isEmpty()) details.append(candidates);
            else details << QStringLiteral("%1: %2").arg(port,
                probeResults.value(port, QStringLiteral("порт не обнаружен или зарезервирован для RS-485")));
        }
        *diagnostic = details.join(QStringLiteral("\n"));
    }
    return resolved;
}

void verifyStimulusSupplyOff(const YAML::Node& profile, const QString& rs485, bool configureProtection = true)
{
    const auto stimulus = profile["stimulus_akip"];
    if (!stimulus || !stimulus["enabled"].as<bool>(true)) return;
    const auto portFor = [](const YAML::Node& device) {
        return canonicalComPort(QString::fromStdString(device["port"].as<std::string>("")));
    };
    const auto port = portFor(stimulus);
    const auto mainPort = portFor(profile["akip"]);
    const auto identity = stimulus["expected_idn"].as<std::string>();
    if (port.isEmpty() && !stimulus["serial"].as<std::string>("").empty())
        throw std::runtime_error("Генератор тестового напряжения не найден по модели и серийному номеру.");
    if (port.isEmpty() || identity.empty() || port.compare(mainPort, Qt::CaseInsensitive) == 0
        || port.compare(canonicalComPort(rs485), Qt::CaseInsensitive) == 0)
        throw std::runtime_error("Для генератора тестового напряжения требуется отдельный COM-порт и модель прибора.");

    tu::hardware::Akip1160 supply(akipDevice(stimulus), true);
    if (!configureProtection) {
        supply.probe();
        if (supply.outputEnabled())
            throw std::runtime_error("Перед коммутацией выключите выход генератора тестового напряжения.");
        return;
    }
    // При выключенном выходе автоматически применяем уже утверждённые
    // значения защиты. Отказ записи/чтения блокирует готовность.
    supply.configureProtectionOff(stimulus["ovp_v"].as<double>(), stimulus["ocp_a"].as<double>());
}

void switchYagrSignal(tu::hardware::IsdRouter& isd, unsigned signal, unsigned sourceBus,
                      unsigned targetBus, bool enabled)
{
    if (enabled) {
        isd.setSwitch(2, signal, true);
        if (sourceBus) {
            isd.setSwitch(3, sourceBus, true);
            isd.setSwitch(3, targetBus, true);
        }
        return;
    }
    // Потеря одного ACK не должна отменять OFF остальных реле маршрута.
    std::exception_ptr failure;
    const std::array switches{std::pair{3u, targetBus}, std::pair{3u, sourceBus}, std::pair{2u, signal}};
    for (const auto& [type, relay] : switches) {
        if (!relay) continue;
        try {
            isd.setSwitch(type, relay, false);
        } catch (...) {
            if (!failure) failure = std::current_exception();
        }
    }
    if (failure) std::rethrow_exception(failure);
}

DrivenAnalogResult driveAnalogPoint(const QDir& root, const YAML::Node& profile,
                                   const QString& host, const QString& rs485,
                                   YagrRelayRoute route, double target, double targetWindow,
                                   const std::atomic_bool& cancelled,
                                   const std::function<CodeRange(const std::function<void()>&)>& capture,
                                   const std::function<void(const DrivenAnalogResult&, const QString&)>& publish,
                                   unsigned holdMilliseconds = 0, bool singleDiagnostic = false,
                                   const std::string& v7Resource = {}, bool verifyV7BeforeRetry = false,
                                   const std::function<void(double)>& observedV7 = {})
{
    DrivenAnalogResult result;
    result.timelineStartUtc = QDateTime::currentDateTimeUtc();
    result.timelineStart = std::chrono::steady_clock::now();
    // Хронология нужна в отчёте точки. Не копируем её в очередные обновления GUI.
    std::vector<AnalogPointEvent> timeline;
    const auto mark = [&](const char* phase, std::optional<double> volts = std::nullopt) noexcept {
        try {
            const auto elapsed = std::chrono::steady_clock::now() - result.timelineStart;
            timeline.push_back({std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count(), phase, volts});
        } catch (const std::bad_alloc&) {
            // Ошибка записи хронологии не должна прерывать отключение выхода.
        }
    };
    try {
        timeline.reserve(40);
        mark("point_started");
        result.v7ProfileLocation = QString::fromStdString(profile["v7"]["measurement_location"]
            .as<std::string>("not_recorded")).simplified();
        if (result.v7ProfileLocation.isEmpty()) result.v7ProfileLocation = QStringLiteral("not_recorded");
        if (route.connector == 5 && !profile["isd"]["x5_cable_verified"].as<bool>(false))
            throw std::runtime_error("X5: редакция физического кабеля не подтверждена в профиле стенда. Воздействие заблокировано.");
        mark("akip_check_off_started");
        verifyStimulusSupplyOff(profile, rs485);
        mark("akip_check_off_confirmed");
        const auto stimulus = profile["stimulus_akip"];
        auto config = akipDevice(stimulus);
        config.overvoltageLimitV = stimulus["ovp_v"].as<double>();
        if (!std::isfinite(target) || target < 0 || target > 40)
            throw std::runtime_error("Уставка выходит за границы автоматической проверки 0–40 В.");
        const auto timeoutMs = stimulus["settle_timeout_ms"].as<unsigned>(18000);
        const auto pollMs = stimulus["settle_poll_ms"].as<unsigned>(150);
        const auto stableSamples = stimulus["settle_samples"].as<unsigned>(2);
        if (!std::isfinite(targetWindow) || targetWindow <= 0
            || timeoutMs < 500 || timeoutMs > 30000 || pollMs < 20 || pollMs > 1000
            || stableSamples < 1 || stableSamples > 10
            || static_cast<std::uint64_t>(pollMs) * (stableSamples - 1) >= timeoutMs)
            throw std::runtime_error("Некорректные параметры ожидания напряжения по В7.");
        // Резервируем два события на опрос и запас на коммутацию до подачи напряжения.
        timeline.reserve(2 * (timeoutMs / pollMs + 1) + 40);
        // Только локальная сессия worker аналоговой точки, не общий порт GUI.
        tu::hardware::Akip1160 supply(config, true);
        tu::hardware::IsdRouter isd({host.toStdString()});
        auto meter = loadV7(root);
        result.v7VoltageCommand = QString::fromStdString(meter.dcVoltageCommand).simplified();
        meter.visa.exactResource = v7Resource;
        // Ограничиваем ожидание ответа В7 при включённом воздействии.
        meter.visa.timeoutMilliseconds = std::min(meter.visa.timeoutMilliseconds, 3000u);
        if (cancelled.load()) {
            mark("point_cancelled");
            result.timeline = std::move(timeline);
            return result;
        }
        // Поиск ресурса и открытие VISA выполняем при подтверждённом OFF,
        // а не между включением воздействия и снятием результата.
        publish(result, QStringLiteral("Подключение В7 (VISA) до включения воздействия."));
        std::unique_ptr<tu::hardware::V7Session> meterSession;
        try {
            mark("v7_session_open_started");
            meterSession = std::make_unique<tu::hardware::V7Session>(meter);
            result.v7Resource = meterSession->resourceName();
            if (cancelled.load()) {
                mark("point_cancelled");
                result.timeline = std::move(timeline);
                return result;
            }
            // При подтверждённом OFF очистить незавершённый обмен до любых
            // воздействий; при повторе дополнительно получить новый ответ В7.
            meterSession->prepare();
            mark("v7_session_ready");
            if (verifyV7BeforeRetry && !cancelled.load()) {
                publish(result, QStringLiteral("В7: проверка связи при выключенном воздействии."));
                mark("v7_retry_read_started");
                mark("v7_retry_read", meterSession->readVoltage());
            }
        } catch (const std::exception& error) {
            result.v7Failed = true;
            throw std::runtime_error(std::string("В7: открытие VISA: ") + error.what());
        }
        const auto measureV7 = [&](const char* phase) {
            try {
                const auto value = meterSession->readVoltage();
                if (observedV7) observedV7(value);
                return value;
            } catch (const std::exception& error) {
                result.v7Failed = true;
                throw std::runtime_error(std::string("В7: ") + phase + ": " + error.what());
            }
        };
        std::vector<V7Reading> captureVoltages;
        const auto captureM16 = [&](bool pollMeter) {
            std::exception_ptr meterFailure;
            result.captureRequested = true;
            mark("m16_capture_requested");
            result.codes = capture([&] {
                if (!pollMeter || meterFailure) return;
                try {
                    const auto started = std::chrono::steady_clock::now();
                    mark("v7_capture_read_started");
                    const auto voltage = measureV7("во время захвата M16");
                    if (!std::isfinite(voltage)) {
                        result.v7Failed = true;
                        throw std::runtime_error("В7 вернул некорректное показание во время захвата M16.");
                    }
                    captureVoltages.push_back({started, std::chrono::steady_clock::now(), voltage});
                    mark("v7_capture_read", voltage);
                    result.liveV7 = voltage;
                    publish(result, QStringLiteral("Захват M16 · В7 %1 В.").arg(voltage, 0, 'f', 3));
                } catch (...) {
                    meterFailure = std::current_exception();
                }
            });
            mark("m16_capture_returned");
            if (meterFailure && !cancelled.load()) std::rethrow_exception(meterFailure);
        };
        const auto measureAfterCapture = [&](const char* phase) {
            mark("v7_after_read_started");
            result.after = measureV7(phase);
            mark("v7_after_read", result.after);
        };
        const AnalogPointIo io{
            [&] {
                rememberPendingPowerOff(config, PendingIsdRoute{host, route.signalRelay, route.returnRelay,
                    route.sourceBusRelay, route.targetBusRelay});
                result.cleanupPending = true;
            },
            [&] {
                publish(result, QStringLiteral("Задаётся напряжение АКИП; OVP/OCP проверяются перед включением."));
                mark("akip_setpoint_started", target);
                supply.configureProtectionOff(stimulus["ovp_v"].as<double>(), stimulus["ocp_a"].as<double>());
                supply.setVoltage(target);
                mark("akip_setpoint_sent", target);
            },
            [&](bool on) {
                if (on) publish(result, QStringLiteral("ИСД замыкает реле точки."));
                mark(on ? "isd_return_on_requested" : "isd_return_off_requested");
                isd.setSwitch(2, route.returnRelay, on);
                mark(on ? "isd_return_on_ack" : "isd_return_off_ack");
            },
            [&](bool on) {
                mark(on ? "isd_signal_path_on_requested" : "isd_signal_path_off_requested");
                switchYagrSignal(isd, route.signalRelay, route.sourceBusRelay, route.targetBusRelay, on);
                mark(on ? "isd_signal_path_on_ack" : "isd_signal_path_off_ack");
            },
            [&](bool on) {
                publish(result, on ? QStringLiteral("Включение выхода АКИП.")
                                   : QStringLiteral("Выключение АКИП, затем размыкание реле ИСД."));
                mark(on ? "akip_on_requested" : "akip_off_requested");
                supply.setOutput(on);
                mark(on ? "akip_on_confirmed" : "akip_off_confirmed");
                if (!on) publish(result, QStringLiteral("АКИП OFF подтверждён. ИСД размыкает реле."));
            },
            [&] {
                QElapsedTimer settling;
                settling.start();
                const auto inWindow = [&](double reading) {
                    return std::isfinite(reading) && std::abs(reading - target) <= targetWindow;
                };
                const auto updateSupplyTelemetry = [&] {
                    try {
                        result.stimulus = supply.readOutput();
                    } catch (const std::exception&) {
                        // Измерение АКИП предназначено для графика. Выход включён
                        // с подтверждением, а перед размыканием реле проверяется OFF.
                        result.stimulus.reset();
                    }
                    if (result.stimulus && !result.stimulus->outputEnabled)
                        throw std::runtime_error("Генератор тестового напряжения потерял состояние ON.");
                };
                QString meterError;
                bool v7AtTarget = false;
                try {
                    // На переходе с 40 или 3,3 В на 0 В напряжение у В7 ещё
                    // снижается, хотя собственный измеритель АКИП уже показывает ноль.
                    // Допускаем захват только после устойчивых отсчётов В7 в окне точки.
                    const double settlingBand = std::min(0.05, targetWindow);
                    mark("v7_settling_started");
                    v7AtTarget = waitForStableVoltage([&] {
                        const auto previous = result.before;
                        mark("v7_settling_read_started");
                        result.before = measureV7("ожидание уровня перед M16");
                        const bool stable = inWindow(*result.before) && (!previous
                            || (inWindow(*previous) && std::abs(*previous - *result.before) <= settlingBand));
                        mark(stable ? "v7_settling_read_accepted" : "v7_settling_read_rejected", result.before);
                        publish(result, QStringLiteral("Установка уровня по В7: %1 В · точка %2 В · %3 мс.")
                            .arg(*result.before, 0, 'f', 3).arg(target, 0, 'f', 3).arg(settling.elapsed()));
                        return stable;
                    }, cancelled, timeoutMs, pollMs, stableSamples);
                    if (v7AtTarget) mark("v7_settling_confirmed", result.before);
                } catch (const std::exception& error) {
                    mark("v7_settling_failed");
                    if (!holdMilliseconds) throw;
                    meterError = QString::fromUtf8(error.what());
                }
                if (cancelled.load()) return;
                result.settleMilliseconds = settling.elapsed();
                updateSupplyTelemetry();
                if (cancelled.load()) return;
                if (holdMilliseconds) {
                    // Для диагностики отсутствие напряжения на входе — результат.
                    // Забираем одну выборку, затем снимаем воздействие без длительного удержания.
                    publish(result, v7AtTarget
                        ? QStringLiteral("Захват M16 для диагностики.")
                        : QStringLiteral("В7 вне окна уставки. Записывается одна выборка M16, затем OFF."));
                    captureM16(meterError.isEmpty());
                    if (cancelled.load()) return;
                    // После отказа В7 следующий запрос требует очистки обмена.
                    // Сохраняем выборку M16 и снимаем воздействие до нового опроса.
                    if (!meterError.isEmpty())
                        throw std::runtime_error(QStringLiteral("В7 не ответил: %1").arg(meterError).toStdString());
                    if (result.before) measureAfterCapture("после диагностического захвата M16");
                    if (!result.codes.count)
                        throw std::runtime_error("Нет целостной выборки M16 при удержании.");
                    if (!v7AtTarget)
                        throw std::runtime_error("В7 вне окна уставки. Длительное удержание отменено.");
                    if (!std::isfinite(*result.after) || std::abs(*result.after - target) > targetWindow)
                        throw std::runtime_error("В7 вышел из окна после захвата M16.");
                    if (singleDiagnostic) return;
                    QElapsedTimer hold;
                    hold.start();
                    while (!cancelled.load() && hold.elapsed() < holdMilliseconds) {
                        updateSupplyTelemetry();
                        const auto liveVoltage = measureV7("во время удержания");
                        if (!std::isfinite(liveVoltage) || std::abs(liveVoltage - target) > targetWindow)
                            throw std::runtime_error("В7 вышел из окна удержания.");
                        if (result.stimulus) publish(result, QStringLiteral("Удержание: АКИП %1 В · %2 А; В7 %3 В · %4 с.")
                            .arg(result.stimulus->measuredVoltageV, 0, 'f', 3)
                            .arg(result.stimulus->measuredCurrentA, 0, 'f', 3)
                            .arg(liveVoltage, 0, 'f', 3).arg(hold.elapsed() / 1000));
                        for (unsigned n = 0; n < 10 && !cancelled.load(); ++n)
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    return; // executeAnalogPoint отключит источник, затем разомкнёт реле.
                }
                publish(result, QStringLiteral("Захват M16."));
                result.settledV7 = result.before;
                captureM16(true);
                if (!cancelled.load() && result.codes.count) {
                    result.captureReference = referenceDuringCapture(result.codes, captureVoltages, result.settledV7);
                    if (result.captureReference) result.before = result.captureReference->volts;
                    result.after = result.before;
                    mark(result.captureReference && result.captureReference->readings
                         ? "v7_capture_mean" : "v7_settled_reference", result.before);
                    if (cancelled.load()) return;
                    // Окно воздействия и погрешность проверяются по В7.
                    // Снятие напряжения подтверждается отдельно командой OFF.
                    publish(result, QStringLiteral("Данные получены. Снимается воздействие."));
                }
            },
            [&] {
                clearPendingPowerOff(config);
                result.cleanupPending = false;
                result.cleanupConfirmed = true;
                mark("cleanup_confirmed");
            }
        };
        executeAnalogPoint(io, cancelled);
    } catch (const std::exception& error) {
        result.error = QString::fromUtf8(error.what());
    }
    if (!result.error.isEmpty()) mark("point_failed");
    else mark(cancelled.load() ? "point_cancelled" : "point_finished");
    result.timeline = std::move(timeline);
    return result;
}

DrivenAnalogResult driveDiscreteVoltagePoint(const QDir& root, const YAML::Node& profile,
                                const QString& host, const QString& rs485,
                                YagrRelayRoute route, PnaStimulus spec, unsigned expected, const QString& signalName,
                                const std::atomic_bool& cancelled,
                                const std::function<CodeRange()>& capture,
                                const std::function<void(const QString&)>& publish,
                                const std::function<void(double)>& observedV7)
{
    DrivenAnalogResult result;
    try {
        if (cancelled.load()) return result;
        const auto stimulus = profile["stimulus_akip"];
        if (!stimulus || !stimulus["enabled"].as<bool>(true))
            throw std::runtime_error((signalName + QStringLiteral(": генератор тестового напряжения недоступен.")).toStdString());
        verifyStimulusSupplyOff(profile, rs485);
        auto config = akipDevice(stimulus);
        config.overvoltageLimitV = stimulus["ovp_v"].as<double>();
        tu::hardware::Akip1160 supply(config, true);
        tu::hardware::IsdRouter isd({host.toStdString()});
        auto meter = loadV7(root);
        meter.visa.timeoutMilliseconds = std::min(meter.visa.timeoutMilliseconds, 3000u);
        tu::hardware::V7Session meterSession(meter);
        if (cancelled.load()) return result;
        meterSession.prepare();
        const auto target = spec.target(expected);
        const auto readVoltage = [&] {
            const auto value = meterSession.readVoltage();
            observedV7(value);
            return value;
        };
        const auto requireOutputOn = [&] {
            // Для подтверждения воздействия достаточно статуса выхода и показаний В7.
            // Диагностические запросы напряжения и тока АКИП выполняет фоновый опрос.
            if (!supply.outputEnabled())
                throw std::runtime_error((signalName + QStringLiteral(": генератор тестового напряжения потерял ON.")).toStdString());
        };
        const auto timeout = stimulus["settle_timeout_ms"].as<unsigned>(18000);
        const auto poll = stimulus["settle_poll_ms"].as<unsigned>(150);
        const auto stable = stimulus["settle_samples"].as<unsigned>(2);
        if (timeout < 500 || timeout > 30000 || poll < 20 || poll > 1000
            || stable < 2 || stable > 10
            || static_cast<std::uint64_t>(poll) * (stable - 1) >= timeout)
            throw std::runtime_error((signalName + QStringLiteral(": неверные параметры стабилизации.")).toStdString());
        const AnalogPointIo io{
            [&] {
                rememberPendingPowerOff(config, PendingIsdRoute{host, route.signalRelay, route.returnRelay,
                    route.sourceBusRelay, route.targetBusRelay});
                result.cleanupPending = true;
            },
            [&] {
                supply.configureProtectionOff(stimulus["ovp_v"].as<double>(), stimulus["ocp_a"].as<double>());
                supply.setVoltage(target);
            },
            [&](bool on) { isd.setSwitch(2, route.returnRelay, on); },
            [&](bool on) { switchYagrSignal(isd, route.signalRelay, route.sourceBusRelay, route.targetBusRelay, on); },
            [&](bool on) { supply.setOutput(on); },
            [&] {
                publish(signalName + QStringLiteral(": ожидание устойчивого напряжения В7."));
                if (!waitForStableVoltage([&] {
                    const auto previous = result.before;
                    result.before = readVoltage();
                    return spec.voltageMatches(expected, *result.before)
                        && (!previous || (spec.voltageMatches(expected, *previous)
                            && std::abs(*previous - *result.before) <= 0.05));
                }, cancelled, timeout, poll, stable)) return;
                if (cancelled.load()) return;
                requireOutputOn();
                publish(signalName + QStringLiteral(": захват свежего дискретного сигнала M16."));
                result.codes = capture();
                if (cancelled.load()) return;
                result.after = readVoltage();
                requireOutputOn();
                publish(signalName + QStringLiteral(": снятие воздействия."));
            },
            [&] {
                clearPendingPowerOff(config);
                result.cleanupPending = false;
                result.cleanupConfirmed = true;
            }
        };
        executeAnalogPoint(io, cancelled);
    } catch (const std::exception& error) {
        result.error = QString::fromUtf8(error.what());
    }
    return result;
}

IsdPreparation prepareIsd(const QDir& root, const QString& host, const QString& rs485,
                          const YAML::Node& discovered,
                          tu::hardware::IsdPreparationProgress progress, bool resume)
{
    progress.retryable = false;
    auto phase = brp::ui::PreparationPhase::Configuration;
    try {
        const auto source = discovered.IsMap() ? discovered : loadStand(root);
        phase = brp::ui::PreparationPhase::Prerequisite;
        const auto profile = discovered.IsMap() ? source : discoverPowerPorts(source, rs485);
        // Keep the existing interlock; only distinguish the diagnostic phase.
        if (!resume) verifyStimulusSupplyOff(profile, rs485);
        phase = brp::ui::PreparationPhase::Configuration;
        const auto baseline = isdBaseline(profile);
        phase = brp::ui::PreparationPhase::Execution;
        tu::hardware::IsdRouter isd({host.toStdString()});
        isd.prepareYagr(baseline[0], baseline[1], baseline[2], baseline[3], &progress);
        return {progress, {}, baseline, phase};
    } catch (const std::exception& error) {
        return {progress, QString::fromUtf8(error.what()), std::nullopt, phase};
    }
}

struct BbPrCommandResult {
    bool acknowledged = false;
    QString message;
};

BbPrCommandResult issueBbPrPulse(const QDir& root, const QString& host, const QString& rs485,
                                 bool scenarioOwnsStand, const std::atomic_bool& cancelled)
{
    std::unique_ptr<QLockFile> localLock;
    std::unique_ptr<tu::hardware::IsdRouter> router;
    try {
        const auto profile = loadStand(root);
        const auto route = profile["bb_pr_signal"];
        if (!route || !route.IsMap())
            return {false, QStringLiteral("ББ ПР: маршрут выдачи не задан в stand_brp.yaml; команда не отправлена.")};
        const unsigned type = route["type"].as<unsigned>();
        const unsigned channel = route["channel"].as<unsigned>();
        const unsigned milliseconds = route["pulse_ms"].as<unsigned>();
        if ((type != 2 && type != 3) || channel == 0
            || channel > (type == 2 ? 64u : 96u)
            || milliseconds < 20 || milliseconds > 5000)
            throw std::invalid_argument("Неверные параметры выхода ББ ПР в профиле стенда");
        if (!scenarioOwnsStand) {
            localLock = std::make_unique<QLockFile>(brpPowerLockPath());
            localLock->setStaleLockTime(0);
            if (!localLock->tryLock() || readPendingPowerOff())
                throw std::runtime_error("Стенд занят или требуется восстановление OFF");
        }
        // Реле импульса можно переключать только с подтверждённым OFF генератора тестового напряжения.
        verifyStimulusSupplyOff(discoverPowerPorts(profile, rs485), rs485);
        router = std::make_unique<tu::hardware::IsdRouter>(tu::hardware::IsdConfig{host.toStdString()});
        if (!router->pulseSwitch(type, channel, milliseconds, cancelled))
            return {true, QStringLiteral("ББ ПР: импульс отменён до включения.")};
        if (cancelled.load())
            return {true, QStringLiteral("ББ ПР: импульс отменён, ИСД подтвердил OFF контакта %1/%2.")
                .arg(type).arg(channel)};
        return {true, QStringLiteral("ББ ПР: ИСД подтвердил ON и OFF контакта %1/%2; физическую реакцию сверяйте по M16.")
            .arg(type).arg(channel)};
    } catch (const std::exception& error) {
        if (router) router->safeStop();
        return {false, QStringLiteral("ББ ПР: отказ выдачи или снятия воздействия: %1. Проверьте безопасное состояние стенда.")
            .arg(QString::fromUtf8(error.what()))};
    }
}

// Ручная проверка коммутации использует маршруты из frame_checks.yaml.
// Импульс замыкает контактную пару без подачи напряжения.
// Подтверждение ИСД относится к исполнению команды.
struct ManualIsdResult {
    bool confirmed = false;
    QString message;
};

ManualIsdResult manualIsdProbe(QString host)
{
    try {
        tu::hardware::IsdRouter isd({host.toStdString()});
        const auto response = QString::fromStdString(isd.probe());
        return {true, QStringLiteral("ИСД %1: %2")
            .arg(host, response)};
    } catch (const std::exception& error) {
        return {false, QStringLiteral("ИСД %1: ошибка соединения: %2")
            .arg(host, QString::fromUtf8(error.what()))};
    }
}

ManualIsdResult executeManualIsdRoute(QString host, YagrRelayRoute route, bool pulse)
{
    std::unique_ptr<tu::hardware::IsdRouter> isd;
    try {
        if ((route.connector != 5 && route.connector != 6)
            || !route.signalRelay || !route.returnRelay
            || route.signalRelay == route.returnRelay)
            throw std::invalid_argument("Отсутствует подтверждённая пара контактных реле");
        isd = std::make_unique<tu::hardware::IsdRouter>(
            tu::hardware::IsdConfig{host.toStdString()});
        if (pulse) {
            // Сначала замыкаем возврат, затем сигнал. Команды ЦАП и АКИП здесь не используются.
            isd->setSwitch(2, route.returnRelay, true);
            isd->setSwitch(2, route.signalRelay, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        isd->setSwitch(2, route.signalRelay, false);
        isd->setSwitch(2, route.returnRelay, false);
        return {true, QStringLiteral("ИСД X%1: type=2 реле %2/%3, %4; обе команды OFF подтверждены. "
             "Физический отклик отдельно сверяйте по M16.")
            .arg(route.connector).arg(route.signalRelay).arg(route.returnRelay)
            .arg(pulse ? QStringLiteral("импульс 200 мс") : QStringLiteral("адресный OFF"))};
    } catch (const std::exception& error) {
        if (isd) isd->safeStop();
        return {false, QStringLiteral("ИСД X%1: ошибка коммутации %2/%3: %4. "
            "При потере ACK физическое состояние НЕ подтверждено; проверьте стенд.")
            .arg(route.connector).arg(route.signalRelay).arg(route.returnRelay)
            .arg(QString::fromUtf8(error.what()))};
    }
}

struct Readiness {
    std::array<QString, 5> errors;
    YAML::Node profile;
    QString supplyDetail;
    QString stimulusDetail;
    QString mb2620Error;
    QString mb2620Detail;
    bool stimulusChecked = false;
    bool mainChecked = false;
    std::array<bool, 2> replacementConfirmed{false, false};
    bool powerIdentitiesResolved = false;
    std::optional<tu::hardware::IsdPreparedState::Baseline> confirmedIsdBaseline;
};

Mb2620CounterProfile loadManchesterProfile(const YAML::Node& stand)
{
    const auto node = stand["mb2620"];
    Mb2620CounterProfile profile;
    profile.serial = QString::fromStdString(node ? node["serial"].as<std::string>("784") : "784").trimmed();
    if (profile.serial.isEmpty()) throw std::runtime_error("Укажите серийный номер М2620.");
    const auto configured = node ? node["messages"] : YAML::Node{};
    if (!configured || configured.IsNull()) {
        // Проверенный стендовый шаблон из 128 слов. Повтор 005C входит в эталон.
        constexpr std::array<quint16, 4> intervals{4700, 18800, 4000, 4500};
        for (int i = 0; i < 4; ++i) {
            tu::hardware::Mb2620MessageRequest request{1, 1, {}, true};
            for (int j = 0; j < 32; ++j) {
                const auto word = i * 32 + j;
                request.dataWords.append(word == 0x5E ? 0x5C : word);
            }
            profile.messages.append({std::move(request), intervals[i]});
        }
        return profile;
    }
    const auto channel = node["channel"].as<std::string>();
    if (!configured.IsSequence() || configured.size() != 4 || (channel != "A" && channel != "B"))
        throw std::runtime_error("Для счётчика М2620 нужны канал A/B и четыре сообщения.");
    for (const auto& message : configured) {
        tu::hardware::Mb2620MessageRequest request{
            node["rt_address"].as<int>(), node["subaddress"].as<int>(), {}, channel == "A"};
        const auto payload = QString::fromStdString(message["words"].as<std::string>());
        for (const auto& item : payload.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts)) {
            bool ok = false;
            const auto value = item.toUInt(&ok, 16);
            if (!ok || value > 0xFFFF) throw std::runtime_error("Слова М2620 задаются в HEX, до FFFF.");
            request.dataWords.append(static_cast<quint16>(value));
        }
        QString error;
        if (!tu::hardware::Mb2620Controller::isValidRequest(request, &error))
            throw std::runtime_error(error.toStdString());
        const auto gap = message["interval_us"].as<int>();
        const int minimum = std::max(200, 20 * (static_cast<int>(request.dataWords.size()) + 2) + 24);
        if (gap < minimum || gap > 65535) throw std::runtime_error("Интервал сообщения М2620 вне допустимого диапазона.");
        profile.messages.append({std::move(request), static_cast<quint16>(gap)});
    }
    YasmCheck::fromBusWords(profile.words());
    return profile;
}

YAML::Node manchesterSettings(const Mb2620CounterProfile& profile)
{
    YAML::Node node;
    node["serial"] = profile.serial.toStdString();
    const auto& request = profile.messages.front().request;
    node["rt_address"] = request.remoteTerminal;
    node["subaddress"] = request.subaddress;
    node["channel"] = request.channelA ? "A" : "B";
    for (const auto& message : profile.messages) {
        YAML::Node item;
        item["interval_us"] = message.intervalUs;
        QStringList words;
        for (const auto word : message.request.dataWords)
            words.append(QStringLiteral("%1").arg(word, 4, 16, QLatin1Char('0')).toUpper());
        item["words"] = words.join(QLatin1Char(' ')).toStdString();
        node["messages"].push_back(item);
    }
    return node;
}

struct BrpPowerProfile {
    tu::hardware::AkipConfig device;
    double voltage;
    double overcurrentProtection;
    double nominalWindow;
    unsigned settleMs;
    bool external;
};

BrpPowerProfile loadPowerProfile(const YAML::Node& stand, const QString& rs485)
{
    const auto power = stand["akip"];
    BrpPowerProfile profile{};
    const auto port = canonicalComPort(QString::fromStdString(power["port"].as<std::string>("")));
    if (port.isEmpty() && !power["serial"].as<std::string>("").empty())
        throw std::runtime_error("Генератор питания не найден по модели и серийному номеру.");
    if (port.isEmpty()) throw std::runtime_error("Укажите COM-порт АКИП в профиле БРП.");
    if (canonicalComPort(rs485).compare(port, Qt::CaseInsensitive) == 0)
        throw std::runtime_error("АКИП и RS-485 требуют разных COM-портов.");
    profile.device = akipDevice(power);
    if (profile.device.expectedIdentity.empty()) throw std::runtime_error("В профиле АКИП отсутствует модель прибора.");
    profile.external = power["external"].as<bool>(false);
    // Внешнее питание проверяем по фактическому выходу. Программа не владеет
    // этим выходом и не должна менять его уставки либо отключать при остановке.
    if (profile.external) return profile;
    profile.voltage = power["voltage_v"].as<double>(0.0);
    profile.device.overvoltageLimitV = power["ovp_v"].as<double>(0.0);
    profile.overcurrentProtection = power["ocp_a"].as<double>(0.0);
    profile.nominalWindow = power["nominal_window_v"].as<double>(0.4);
    profile.settleMs = power["settle_ms"].as<unsigned>(300);
    // Рабочие границы из существующего ТУ отдельно от аппаратной защиты.
    // 40 В и 2 А — пределы защиты, а не разрешённая рабочая уставка.
    profile.device.maximumVoltageV = 40.0;
    profile.device.maximumCurrentA = 2.0;
    if (!(profile.voltage >= 24 && profile.voltage <= 35
          && profile.device.overvoltageLimitV >= profile.voltage
          && profile.device.overvoltageLimitV <= 40
          && profile.overcurrentProtection >= 0.5
          && profile.overcurrentProtection <= 2
          && profile.nominalWindow > 0 && profile.nominalWindow <= 1
          && profile.settleMs <= 5000))
        throw std::runtime_error("Некорректные рабочие уставки или защитные пределы генератора питания.");
    return profile;
}

struct PowerStartResult {
    bool needsOff = false;
    tu::hardware::PowerState state;
    QString error;
};

void requireExternalPower(const tu::hardware::AkipConfig& device, const tu::hardware::PowerState& state)
{
    if (state.outputEnabled && state.measuredVoltageV >= 24 && state.measuredVoltageV <= 35)
        return;
    const auto reason = QStringLiteral("Генератор питания %1: выход %2, %3 В, фактический ток %4 А. Нужен включённый выход и 24–35 В.")
        .arg(QString::fromStdString(device.portName), state.outputEnabled ? QStringLiteral("ON") : QStringLiteral("OFF"))
        .arg(state.measuredVoltageV, 0, 'f', 3).arg(state.measuredCurrentA, 0, 'f', 3);
    throw std::runtime_error(reason.toUtf8().toStdString());
}

bool meetsManagedPower(const BrpPowerProfile& profile, const tu::hardware::PowerState& state)
{
    return state.outputEnabled && std::isfinite(state.measuredVoltageV)
        && state.measuredVoltageV >= powerLimitLowV && state.measuredVoltageV <= powerLimitHighV
        && std::abs(state.measuredVoltageV - profile.voltage) <= profile.nominalWindow;
}

void requireManagedPower(const BrpPowerProfile& profile, const tu::hardware::PowerState& state)
{
    if (meetsManagedPower(profile, state)) return;
    throw std::runtime_error(QStringLiteral("Генератор питания: выход %1, %2 В, фактический ток %3 А; ожидается %4 ± %5 В.")
        .arg(state.outputEnabled ? QStringLiteral("ON") : QStringLiteral("OFF"))
        .arg(state.measuredVoltageV, 0, 'f', 3).arg(state.measuredCurrentA, 0, 'f', 3)
        .arg(profile.voltage, 0, 'f', 3).arg(profile.nominalWindow, 0, 'f', 3).toUtf8().toStdString());
}

PowerStartResult startBrpPower(const BrpPowerProfile& profile, const std::atomic_bool& cancelled)
{
    PowerStartResult result;
    try {
        tu::hardware::Akip1160 supply(profile.device, true);
        supply.probe();
        if (cancelled.load()) return result;
        if (profile.external) {
            result.state = supply.readState();
            requireExternalPower(profile.device, result.state);
            return result;
        }
        // Сначала выключаем и подтверждаем выход. Затем подтверждаем OVP/OCP,
        // задаём только напряжение и включаем источник.
        result.needsOff = true;
        supply.setOutput(false);
        if (cancelled.load()) return result;
        supply.configureProtectionOff(profile.device.overvoltageLimitV, profile.overcurrentProtection);
        supply.setVoltage(profile.voltage);
        if (cancelled.load()) return result;
        supply.setOutput(true);
        for (unsigned waited = 0; waited < profile.settleMs && !cancelled.load();) {
            const auto slice = std::min(50u, profile.settleMs - waited);
            std::this_thread::sleep_for(std::chrono::milliseconds(slice));
            waited += slice;
        }
        if (cancelled.load()) return result;
        result.state = supply.readOutput();
        requireManagedPower(profile, result.state);
    } catch (const std::exception& error) {
        result.error = QString::fromUtf8(error.what());
    }
    return result;
}

PowerStartResult adjustBrpPower(BrpPowerProfile profile, double volts, const std::atomic_bool& cancelled)
{
    PowerStartResult result;
    try {
        tu::hardware::Akip1160 supply(profile.device, true);
        supply.probe();
        if (cancelled.load()) return result;
        if (!supply.outputEnabled())
            throw std::runtime_error("Выход питания выключен; изменение уставки прервано.");
        // Питание уже принадлежит прогону, а обязательство OFF было записано
        // до включения. Меняем только уставку, не переключая выход.
        supply.setVoltage(volts);
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + std::chrono::milliseconds(profile.settleMs) + std::chrono::seconds(5);
        profile.voltage = volts;
        do {
            if (cancelled.load()) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (cancelled.load()) return result;
            result.state = supply.readOutput();
            if (!result.state.outputEnabled)
                throw std::runtime_error("Выход АКИП выключился при изменении уставки.");
            if (std::chrono::steady_clock::now() >= started + std::chrono::milliseconds(profile.settleMs)
                && meetsManagedPower(profile, result.state)) return result;
        } while (std::chrono::steady_clock::now() < deadline);
        requireManagedPower(profile, result.state);
    } catch (const std::exception& error) {
        result.error = QString::fromUtf8(error.what());
    }
    return result;
}

QString stopBrpPower(const tu::hardware::AkipConfig& config)
{
    try {
        tu::hardware::Akip1160 supply(config);
        supply.probe();
        supply.setOutput(false);
        return {};
    } catch (const std::exception& error) {
        return QString::fromUtf8(error.what());
    }
}

// Physically establish the roles of newly observed supplies before updating
// their serials in the existing stand profile. Never infer wiring from COM order.
YAML::Node identifyReplacementPower(const QDir& root, const YAML::Node& discovered,
                                    const QString& rs485,
                                    const QHash<QString, QString>& observed,
                                    std::array<bool, 2>* replacementConfirmed,
                                    bool* identifyingActive,
                                    const std::function<void(const QString&)>& reportOperation,
                                    const std::function<void()>& ensureIsdReset)
{
    auto resolved = YAML::Clone(discovered);
    const bool mainKnown = !canonicalComPort(QString::fromStdString(
        resolved["akip"]["port"].as<std::string>(""))).isEmpty();
    const auto activeNode = resolved["stimulus_akip"];
    const bool activeRequired = activeNode && activeNode["enabled"].as<bool>(true);
    const bool activeKnown = !activeRequired || !canonicalComPort(QString::fromStdString(
        activeNode["port"].as<std::string>(""))).isEmpty();
    *identifyingActive = !activeKnown;
    if (mainKnown && activeKnown) return resolved;
    // A previous unconfirmed OFF must be resolved before any new role trial.
    if (!readPendingPowerOffs().empty() || readPendingPowerOff()
        || QFile::exists(pendingDryOffPath()))
        throw std::runtime_error("Сначала завершите восстановление OFF после предыдущего воздействия.");
    if (!activeRequired) throw std::runtime_error("Нельзя определить роль генератора питания без активного источника.");

    struct Candidate { QString port; QString serial; };
    std::vector<Candidate> candidates;
    QSet<QString> seenSerials;
    const auto model = QString::fromStdString(resolved["akip"]["expected_idn"].as<std::string>(""));
    const auto activeModel = QString::fromStdString(activeNode["expected_idn"].as<std::string>(""));
    if (model.isEmpty() || model.compare(activeModel, Qt::CaseInsensitive) != 0)
        throw std::runtime_error("Модели АКИП для функционального определения ролей не совпадают.");
    const auto mainPort = canonicalComPort(QString::fromStdString(resolved["akip"]["port"].as<std::string>("")));
    const auto activePort = canonicalComPort(QString::fromStdString(activeNode["port"].as<std::string>("")));
    for (auto it = observed.cbegin(); it != observed.cend(); ++it) {
        const auto fields = it.value().split(QLatin1Char(','));
        if (fields.size() < 3 || fields[1].trimmed().compare(model, Qt::CaseInsensitive) != 0) continue;
        const auto port = canonicalComPort(it.key());
        const auto serial = fields[2].trimmed();
        if (port.isEmpty() || serial.isEmpty()) continue;
        if (seenSerials.contains(serial))
            throw std::runtime_error("Дублирован серийный номер обнаруженного АКИП.");
        seenSerials.insert(serial);
        if (port.compare(mainPort, Qt::CaseInsensitive) == 0
            || port.compare(activePort, Qt::CaseInsensitive) == 0) continue;
        candidates.push_back({port, serial});
    }
    if (candidates.empty()) throw std::runtime_error("Не обнаружен новый АКИП для определения роли.");

    const auto checkedOff = [](tu::hardware::Akip1160& supply,
                               const tu::hardware::AkipConfig& config) {
        supply.setOutput(false);
        if (supply.outputEnabled())
            throw std::runtime_error("Не подтверждено отключение выхода АКИП.");
        clearPendingPowerOff(config);
    };
    const auto checkActive = [&](const Candidate& candidate) {
        // The common ISD baseline was acknowledged once for this discovery cycle.
        auto config = akipDevice(activeNode);
        config.portName = candidate.port.toStdString();
        config.expectedSerial = candidate.serial.toStdString();
        config.overvoltageLimitV = activeNode["ovp_v"].as<double>();
        tu::hardware::Akip1160 supply(config, true);
        supply.probe();
        if (supply.outputEnabled())
            throw std::runtime_error("При идентификации генератора тестового напряжения выход должен быть OFF.");
        supply.configureProtectionOff(activeNode["ovp_v"].as<double>(),
                                      activeNode["ocp_a"].as<double>());
        // Prepare a single clean VISA session while the stimulus is OFF.
        auto meter = loadV7(root);
        meter.visa.timeoutMilliseconds = std::min(meter.visa.timeoutMilliseconds, 3000u);
        tu::hardware::V7Session meterSession(meter);
        meterSession.prepare();
        rememberPendingPowerOff(config);
        try {
            supply.setVoltage(1.0);
            supply.setOutput(true);
            const auto timeout = activeNode["settle_timeout_ms"].as<unsigned>(18000);
            const auto poll = activeNode["settle_poll_ms"].as<unsigned>(150);
            const auto stable = activeNode["settle_samples"].as<unsigned>(2);
            if (timeout < 500 || timeout > 30000 || poll < 20 || poll > 1000
                || stable < 2 || stable > 10)
                throw std::runtime_error("Недопустимые параметры стабилизации В7.");
            std::atomic_bool cancelled{false};
            const bool matched = waitForStableVoltage([&] {
                const double volts = meterSession.readVoltage();
                return std::isfinite(volts) && std::abs(volts - 1.0) <= 0.1;
            }, cancelled, timeout, poll, stable);
            checkedOff(supply, config);
            return matched;
        } catch (...) {
            const auto cause = std::current_exception();
            try { checkedOff(supply, config); }
            catch (...) { throw std::runtime_error("АКИП: аварийный OFF не подтверждён, сохранена запись восстановления."); }
            std::rethrow_exception(cause);
        }
    };
    const auto checkMain = [&](const Candidate& candidate) {
        auto candidateProfile = YAML::Clone(resolved);
        candidateProfile["akip"]["port"] = candidate.port.toStdString();
        candidateProfile["akip"]["serial"] = candidate.serial.toStdString();
        const auto power = loadPowerProfile(candidateProfile, rs485);
        if (power.external)
            throw std::runtime_error("Внешний источник нельзя идентифицировать включением выхода.");
        rememberPendingPowerOff(power.device);
        std::atomic_bool cancelled{false};
        const auto started = startBrpPower(power, cancelled);
        const auto offError = stopBrpPower(power.device);
        if (!offError.isEmpty())
            throw std::runtime_error(QStringLiteral("АКИП: OFF не подтверждён: %1").arg(offError).toStdString());
        clearPendingPowerOff(power.device);
        if (!started.error.isEmpty()) throw std::runtime_error(started.error.toStdString());
        // The agreed functional discriminator is a load current above 300 mA.
        return started.state.outputEnabled && std::isfinite(started.state.measuredCurrentA)
            && started.state.measuredCurrentA > 0.300;
    };
    const auto assignRole = [&](const char* key, const Candidate& candidate, std::size_t index) {
        resolved[key]["port"] = candidate.port.toStdString();
        resolved[key]["serial"] = candidate.serial.toStdString();
        (*replacementConfirmed)[index] = true;
    };
    const auto uniquePassing = [&](const std::function<bool(const Candidate&)>& check,
                                   const QString& skipPort) -> Candidate {
        std::optional<Candidate> match;
        for (const auto& candidate : candidates) {
            if (candidate.port.compare(skipPort, Qt::CaseInsensitive) == 0) continue;
            bool passed = false;
            for (unsigned attempt = 0; attempt < 2; ++attempt) {
                try {
                    passed = check(candidate);
                    break;
                } catch (const std::exception&) {
                    // Never retry an energizing operation while OFF recovery
                    // remains unresolved after the previous attempt.
                    if (!readPendingPowerOffs().empty() || readPendingPowerOff()
                        || QFile::exists(pendingDryOffPath()) || attempt == 1) throw;
                    if (reportOperation)
                        reportOperation(QStringLiteral("Повтор проверки источника: попытка 2/2"));
                }
            }
            if (!passed) continue;
            if (match) throw std::runtime_error("Несколько источников подтвердили одну роль. Автосохранение запрещено.");
            match = candidate;
        }
        if (!match) throw std::runtime_error("Функциональная идентификация источника не подтверждена.");
        return *match;
    };

    // Known main: only test the unknown active supply. Known active:
    // test the main load response, then reset the ISD.
    // Both unknown: reset the ISD, find active by 1 V/V7, then main by load.
    QString assignedActivePort = activePort;
    if (!activeKnown) {
        ensureIsdReset();
        const auto selected = uniquePassing(checkActive, mainPort);
        assignRole("stimulus_akip", selected, 1);
        assignedActivePort = selected.port;
    }
    *identifyingActive = false;
    if (!mainKnown) {
        std::optional<Candidate> selected;
        try {
            selected = uniquePassing(checkMain, assignedActivePort);
        } catch (...) {
            // Never issue an ISD reset while a supply has an unresolved OFF.
            if (activeKnown && readPendingPowerOffs().empty() && !readPendingPowerOff()
                && !QFile::exists(pendingDryOffPath())) ensureIsdReset();
            throw;
        }
        if (activeKnown) ensureIsdReset();
        assignRole("akip", *selected, 0);
    }
    return resolved;
}

struct PowerTelemetry {
    std::array<std::optional<tu::hardware::PowerState>, 2> values;
    std::array<QString, 2> errors;
};

PowerTelemetry readPowerTelemetry(const YAML::Node& profile, const QString& rs485)
{
    PowerTelemetry sample;
    try {
        const std::array devices{profile["akip"], profile["stimulus_akip"]};
        QString mainPort;
        for (std::size_t index = 0; index < devices.size(); ++index) {
            try {
                if (!devices[index]) throw std::runtime_error("Порт не настроен");
                const auto port = canonicalComPort(
                    QString::fromStdString(devices[index]["port"].as<std::string>()));
                if (port.isEmpty() || port.compare(canonicalComPort(rs485), Qt::CaseInsensitive) == 0
                    || (index == 1 && port.compare(mainPort, Qt::CaseInsensitive) == 0))
                    throw std::runtime_error("Нужен отдельный COM-порт");
                if (index == 0) mainPort = port;
                auto config = akipDevice(devices[index]);
                config.timeoutMilliseconds = 350;
                tu::hardware::Akip1160 supply(config);
                supply.probe();
                sample.values[index] = supply.readOutput();
            } catch (const std::exception& error) {
                sample.errors[index] = QString::fromUtf8(error.what());
            }
        }
    } catch (const std::exception& error) {
        sample.errors.fill(QString::fromUtf8(error.what()));
    }
    return sample;
}

Readiness probeStand(const QDir& root, const YAML::Node& profile, const QString& host, const QString& rs485,
                     const std::optional<tu::hardware::AkipConfig>& unconfirmedDevice,
                     bool baselineAlreadyConfirmed, bool yasmOnly,
                     const std::optional<Mb2620CounterProfile>& yasmProfile,
                     const std::function<void(const QString&)>& reportOperation)
{
    Readiness result;
    const auto announce = [&reportOperation](const QString& operation) {
        if (reportOperation) reportOperation(operation);
    };
    if (yasmProfile) {
        announce(QStringLiteral("Обнаружение и проверка М2620"));
        tu::hardware::Mb2620Controller controller;
        if (!controller.openSerial(yasmProfile->serial, &result.mb2620Error)) return result;
        result.mb2620Detail = QStringLiteral("М2620 · SN %1 · прошивка %2")
            .arg(yasmProfile->serial, controller.firmwareVersion());
    }
    announce(QStringLiteral("Проверка связи с ИСД"));
    try {
        tu::hardware::IsdRouter router({host.toStdString()});
        router.probe();
    } catch (const std::exception& exception) {
        result.errors[0] = QString::fromUtf8(exception.what());
    }
    if (!yasmOnly) {
        announce(QStringLiteral("Проверка вольтметра"));
        try {
            const auto reading = readMeter(root);
            if (!reading.error.isEmpty()) result.errors[1] = reading.error;
        } catch (const std::exception& exception) {
            result.errors[1] = QString::fromUtf8(exception.what());
        }
    }
    QString powerDiscoveryDiagnostic;
    announce(QStringLiteral("Проверка источников питания и состояния восстановления"));
    try {
        QLockFile lock(brpPowerLockPath());
        lock.setStaleLockTime(0);
        if (!lock.tryLock())
            throw std::runtime_error("Управление питанием занято другим экземпляром БРП.");
        // Recover a dry contact independently of SCPI/VISA operations.
        try { recoverDryOff(host); }
        catch (const std::exception& error) { result.errors[0] = QString::fromUtf8(error.what()); }
        if (!result.errors[0].isEmpty())
            throw std::runtime_error("ИСД или восстановление OFF не подтверждены. Идентификация питания запрещена.");
        // Resolve pending OFF before functional identification can energize an
        // unknown replacement. The recovery record identifies the old device.
        // Never treat a new serial as owner of an old pending operation.
        auto obligations = readPendingPowerOffs();
        if (obligations.empty() && unconfirmedDevice)
            obligations.push_back(PendingPowerOff{*unconfirmedDevice, std::nullopt});
        for (auto& obligation : obligations) {
            const auto& previousDevice = obligation.supply;
            const auto oldMain = profile["akip"]["serial"].as<std::string>("");
            const auto oldActive = profile["stimulus_akip"]["serial"].as<std::string>("");
            const bool ownedMain = !profile["akip"]["external"].as<bool>(false)
                && !previousDevice.expectedSerial.empty() && previousDevice.expectedSerial == oldMain;
            const bool ownedActive = !previousDevice.expectedSerial.empty()
                && previousDevice.expectedSerial == oldActive;
            if (!ownedMain && !ownedActive)
                throw std::runtime_error("Невозможно подтвердить принадлежность источника из записи восстановления.");
            tu::hardware::Akip1160 previous(previousDevice, true);
            previous.probe();
            if (previous.outputEnabled()) previous.setOutput(false);
            if (obligation.route) {
                const auto& route = *obligation.route;
                tu::hardware::IsdRouter isd({route.host.toStdString()});
                std::exception_ptr signalFailure;
                try {
                    switchYagrSignal(isd, route.signalRelay, route.sourceBusRelay,
                                     route.targetBusRelay, false);
                } catch (...) {
                    signalFailure = std::current_exception();
                }
                isd.setSwitch(2, route.returnRelay, false);
                if (signalFailure) std::rethrow_exception(signalFailure);
            }
            clearPendingPowerOff(previousDevice);
        }
        // This is a process-local acknowledgement, not a persisted setting.
        // Rechecking readiness or starting another TU run must not repeat a
        // fully acknowledged OFF baseline for the same controller/profile.
        const auto baseline = isdBaseline(profile);
        bool baselineConfirmed = baselineAlreadyConfirmed;
        if (baselineConfirmed) result.confirmedIsdBaseline = baseline;
        const auto ensureIsdReset = [&] {
            if (baselineConfirmed) return;
            tu::hardware::IsdRouter isd({host.toStdString()});
            tu::hardware::IsdPreparationProgress progress;
            try {
                isd.prepareYagr(baseline[0], baseline[1], baseline[2], baseline[3], &progress,
                    [&](unsigned acknowledged, unsigned total) {
                        if (acknowledged == total || acknowledged % 4 == 0)
                            announce(QStringLiteral("Сброс ИСД: %1/%2").arg(acknowledged).arg(total));
                    });
            } catch (const std::exception& error) {
                result.errors[0] = QString::fromUtf8(error.what());
                throw;
            }
            baselineConfirmed = true;
            result.confirmedIsdBaseline = baseline;
            announce(QStringLiteral("Сброс ИСД подтверждён"));
        };
        QHash<QString, QString> observedPower;
        announce(QStringLiteral("Обнаружение источников питания"));
        result.profile = discoverPowerPorts(profile, rs485, &powerDiscoveryDiagnostic, &observedPower);
        bool identifyingActive = false;
        announce(QStringLiteral("Проверка назначения источников питания"));
        try {
            result.profile = identifyReplacementPower(root, result.profile, rs485,
                observedPower, &result.replacementConfirmed, &identifyingActive,
                reportOperation, ensureIsdReset);
            result.powerIdentitiesResolved = true;
            // If identity was already known, readiness still establishes the
            // baseline once for scenarios that use ISD outputs. A replacement
            // check establishes its own baseline before applying a stimulus.
            if (!yasmOnly) ensureIsdReset();
        } catch (const std::exception& error) {
            if (identifyingActive) {
                result.stimulusChecked = true;
                result.errors[4] = QString::fromUtf8(error.what());
            } else {
                result.errors[2] = QString::fromUtf8(error.what());
            }
            throw;
        }
        const auto power = loadPowerProfile(result.profile, rs485);
        tu::hardware::Akip1160 supply(power.device);
        supply.probe();
        // Active and main supplies have independent readiness outcomes.
        // A failed stimulus check must not be attributed to the main supply.
        result.stimulusChecked = true;
        announce(QStringLiteral("Проверка состояния активного источника"));
        try {
            verifyStimulusSupplyOff(result.profile, rs485);
        } catch (const std::exception& error) {
            result.errors[4] = QString::fromUtf8(error.what());
        }
        if (power.external) requireExternalPower(power.device, supply.readOutput());
        result.mainChecked = true;
        // Основной управляемый источник включается только после запуска прогона,
        // не при открытии экрана готовности.
        result.supplyDetail = QStringLiteral("Генератор питания найден %1").arg(QString::fromStdString(power.device.portName));
        const YAML::Node stimulus = result.profile["stimulus_akip"];
        result.stimulusDetail = stimulus && stimulus["enabled"].as<bool>(true)
            ? QStringLiteral("Генератор тестового напряжения найден %1").arg(QString::fromStdString(stimulus["port"].as<std::string>()))
            : QStringLiteral("Генератор тестового напряжения отключён в профиле");
    } catch (const std::exception& exception) {
        if (result.errors[0].isEmpty() && result.errors[2].isEmpty() && result.errors[4].isEmpty())
            result.errors[2] = QString::fromUtf8(exception.what());
        if (!powerDiscoveryDiagnostic.isEmpty()) {
            if (!result.errors[2].isEmpty()) result.errors[2] += QLatin1Char('\n') + powerDiscoveryDiagnostic;
            else result.errors[4] += QLatin1Char('\n') + powerDiscoveryDiagnostic;
        }
    }
    announce(QStringLiteral("Проверка АЦП Е20-10"));
    try {
        auto adc = createE2010SampleSource(profile["e2010"].as<std::map<std::string, std::string>>());
        if (!adc->open()) throw std::runtime_error("АЦП не открылся по профилю стенда.");
        adc->close();
    } catch (const std::exception& exception) {
        result.errors[3] = QString::fromUtf8(exception.what());
    }
    return result;
}
} // namespace

struct BrpTuWindow::Impl {
    struct OverviewGroup {
        std::vector<uint16_t> words;
        bool interrupted;
        std::chrono::steady_clock::time_point at;
    };

    Impl(BrpTuWindow& window, bool simulation, SimulatedVoltageSource voltageSource = {}, bool simulateBaremetal = false,
         SimulatedAdcOverrun adcOverrun = {})
        : window(window), simulation(simulation),
          root(qEnvironmentVariable("BRP_DATA_ROOT", QCoreApplication::applicationDirPath())),
          simulatedVoltageSource(std::move(voltageSource)), simulateBaremetal(simulateBaremetal)
    {
        simulatedAdcOverrun = std::move(adcOverrun);
        window.setWindowTitle(QStringLiteral("БРП · проверка ТУ"));
        auto* rootLayout = new QVBoxLayout(&window);
        rootLayout->setContentsMargins(0, 0, 0, 0);
        page = new TestPage(&window);
        rootLayout->addWidget(page);
        auto* flow = page->flow();
        QObject::connect(flow, &TuFlowWidget::readinessRequested, &window,
            [this](const QString& serial) { checkStand(serial); });
        QObject::connect(flow, &TuFlowWidget::startRequested, &window,
            [this](const QString& serial) { startScenario(serial); });
        QObject::connect(page, &TestPage::pointReady, &window, [this] { measureStage(); });
        QObject::connect(page, &TestPage::bbPrSignalRequested, &window,
            [this] { triggerBbPr(); });
        QObject::connect(page, &TestPage::skipCurrentStepRequested, &window, [this] {
            if (!BRP_ENABLE_MANUAL_TESTS || currentStage < 3 || pendingDecision || forcedOkActive || powerLimitsRun
                || adcRecovery != AdcRecovery::Idle || stageAwaitingFifo) return;
            forcedOkActive = true;
            const tu::RunEvent event{std::chrono::system_clock::now(),
                run.steps[currentStage].nodeId, "OPERATOR_OVERRIDE",
                "Запрошен принудительный ОК; измерение продолжается", RunVerdict::NotRun};
            run.events.push_back(event);
            page->appendRunEvent(event);
            persistRun();
            setProgress(QStringLiteral("Принудительный ОК отмечен. Измерение продолжается в штатном режиме."));
        });
        QObject::connect(page, &TestPage::retryStageRequested, &window, [this] {
            if (!pendingDecision || currentStage < 1 || checkingRecovery || preparingIsd) return;
            if (currentStage == 1) retryCurrentStage();
            else if (equipmentFaultPaused) verifyStandAndRetryPoint();
            else retryCurrentStage();
        });
        QObject::connect(page, &TestPage::continueStageRequested, &window, [this] {
            if (!pendingDecision || equipmentFaultPaused || currentStage < 2
                || !recordStageEvent("OPERATOR_CONTINUE", QStringLiteral("Оператор продолжает, отказ сохранён."))) return;
            advanceStage();
        });
        QObject::connect(page, &TestPage::stopRequested, &window, [this] {
            if (currentStage < 0) return;
            const auto message = preparingIsd
                ? QStringLiteral("Испытание остановлено. ИСД завершает начатую последовательность OFF.")
                : QStringLiteral("Испытание остановлено оператором.");
            endSession(message, tu::RunVerdict::Aborted, equipmentFaultPaused);
        });

        QString defaultPort;
        bool showCounterPort = false;
        if (!simulation) {
            try {
                const auto profile = loadStand(root);
                if (const auto rs485 = profile["rs485"])
                    defaultPort = QString::fromStdString(rs485["port"].as<std::string>(""));
            } catch (const std::exception&) {
                // Ошибка профиля отображается при обнаружении оборудования.
            }
        }
        flow->setRs485Selection(showCounterPort, defaultPort);
        if (!showCounterPort && !simulation) flow->setRs485Port(defaultPort);
#if BRP_ENABLE_MANUAL_TESTS
        auto* manual = page->manualPage();
        manual->setObjectName(QStringLiteral("brpManualPage"));
        manual->setStyleSheet(QStringLiteral(R"QSS(
#brpManualPage QGroupBox { background:#102333; border:1px solid #264257; border-radius:8px;
    margin-top:14px; padding-top:4px; font-weight:600; }
#brpManualPage QGroupBox::title { subcontrol-origin:margin; left:13px; padding:0 5px; color:#c5d8e7; }
#brpManualPage QScrollArea { border:0; background:#08131d; }
#brpManualPage QScrollBar:vertical { background:#08131d; width:10px; margin:0; }
#brpManualPage QScrollBar::handle:vertical { background:#38566d; min-height:26px; border-radius:4px; }
#brpManualPage QScrollBar::add-line:vertical, #brpManualPage QScrollBar::sub-line:vertical { height:0; }
#brpManualPage QScrollBar::add-page:vertical, #brpManualPage QScrollBar::sub-page:vertical { background:transparent; }
#brpManualBody { background:#08131d; }
#brpManualPage QComboBox QAbstractItemView { background:#102333; color:#eaf4fb;
    selection-background-color:#245379; selection-color:#fff; border:1px solid #264257;
    alternate-background-color:#0e1e2c; }
#brpManualPage QPlainTextEdit { background:#0a1722; border:1px solid #264257;
    border-radius:6px; padding:6px; font-family:Consolas; }
#brpManualPage QLineEdit:focus, #brpManualPage QComboBox:focus { border-color:#58a5ff; }
#brpManualPage QPushButton[accent="true"]:enabled { background:#1b5086; border-color:#427cb5; }
#brpManualPage QPushButton[accent="true"]:hover:enabled { background:#23619b; }
#brpManualPage QPushButton[stop="true"]:enabled { background:#3a1d24; border-color:#7e3340; }
)QSS"));
        auto* outer = new QVBoxLayout(manual);
        outer->setContentsMargins(18, 14, 18, 18);
        outer->setSpacing(10);
        auto* header = new QHBoxLayout;
        auto* back = new QPushButton(QStringLiteral("← К проверке ТУ"), manual);
        back->setObjectName(QStringLiteral("brpManualBack"));
        header->addWidget(back);
        auto* manualTitle = new QLabel(QStringLiteral("Ручное управление БРП"), manual);
        QFont manualFont = manualTitle->font();
        manualFont.setPointSize(17);
        manualFont.setBold(true);
        manualTitle->setFont(manualFont);
        header->addWidget(manualTitle);
        header->addStretch();
        auto* database = new QPushButton(QStringLiteral("Параметры Орбиты…"), manual);
        database->setObjectName(QStringLiteral("brpBrowseDb"));
        header->addWidget(database);
        QObject::connect(database, &QPushButton::clicked, &window, [this] { browseDatabase(); });
        if (simulation) {
            auto* modeLabel = new QLabel(QStringLiteral("Имитация"), manual);
            modeLabel->setProperty("muted", true);
            header->addWidget(modeLabel);
        }
        outer->addLayout(header);

        auto* scroll = new QScrollArea(manual);
        scroll->setWidgetResizable(true);
        auto* body = new QWidget(scroll);
        body->setObjectName(QStringLiteral("brpManualBody"));
        body->setAttribute(Qt::WA_StyledBackground);
        scroll->setWidget(body);
        outer->addWidget(scroll, 1);
        auto* columns = new QHBoxLayout(body);
        columns->setContentsMargins(0, 0, 0, 0);
        columns->setSpacing(14);
        auto* side = new QVBoxLayout;
        side->setSpacing(10);
        QObject::connect(back, &QPushButton::clicked, &window, [this] {
            if (manualHoldWatcher) {
                manualHoldBack = true;
                endSession(QStringLiteral("Выход из ручного режима: снятие воздействия."));
                return;
            }
            if (analogWatcher) {
                manualDryBack = true;
                endSession(QStringLiteral("Выход из ручного режима: ожидание OFF ИСД."));
                return;
            }
            if (bridge)
                endSession(QStringLiteral("Сбор остановлен при выходе из ручного режима."));
            page->showFlow();
        });

        auto* interfaceBox = new QGroupBox(QStringLiteral("Орбита · приём через Е20-10"), manual);
        auto* interfaceLayout = new QVBoxLayout(interfaceBox);
        auto* interfaceControls = new QHBoxLayout;
        interfaceMode = new QComboBox(interfaceBox);
        interfaceMode->setObjectName(QStringLiteral("brpInterfaceMode"));
        interfaceMode->addItems({BRP_COUNTER_BAREMETAL ? QStringLiteral("RS-485 · аппаратный счётчик")
                                                        : QStringLiteral("RS-485 → ячейка · счётчик"),
                                 QStringLiteral("ЯСМ · Манчестер"),
                                 QStringLiteral("Орбита M8 · приём"), QStringLiteral("Орбита M16 · приём")});
        port = new QComboBox(interfaceBox);
        port->setObjectName(QStringLiteral("brpManualRs485Port"));
        port->setEditable(true);
        port->setMinimumContentsLength(14);
        port->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        port->lineEdit()->setPlaceholderText(QStringLiteral("COM-порт RS-485"));
        for (const auto& entry : QSerialPortInfo::availablePorts()) port->addItem(entry.portName());
        port->setCurrentIndex(-1);
        if (!simulation) {
            try {
                port->setEditText(QString::fromStdString(loadStand(root)["rs485"]["port"].as<std::string>("")));
            } catch (const std::exception& error) {
                port->setToolTip(QString::fromUtf8(error.what()));
            }
        }
        QObject::connect(port, &QComboBox::currentTextChanged, &window, [this](const QString& value) {
            page->flow()->setRs485Port(value);
        });
        QObject::connect(flow, &TuFlowWidget::rs485PortChanged, &window, [this](const QString& value) {
            if (port->currentText() != value) port->setEditText(value);
        });
        port->setVisible(!simulation && !BRP_COUNTER_BAREMETAL);
        counterToCom = new QCheckBox(QStringLiteral("Счётчик RS-485 → COM"), interfaceBox);
        counterToCom->setObjectName(QStringLiteral("brpMonitorCounterToCom"));
        counterToCom->setToolTip(QStringLiteral("Отправлять тест 0–1023 на выбранный COM во время приёма M16 через Е20-10. Отдельная физическая линия RS-485 обязательна."));
        counterToCom->setChecked(false);
        counterToCom->hide();
        start = new QPushButton(QStringLiteral("Проверить интерфейс"), interfaceBox);
        start->setObjectName(QStringLiteral("brpInterfaceStart"));
        start->setProperty("accent", true);
        stop = new QPushButton(QStringLiteral("Остановить сбор"), interfaceBox);
        stop->setObjectName(QStringLiteral("brpInterfaceStop"));
        stop->setProperty("stop", true);
        stop->setEnabled(false);
        interfaceControls->addWidget(interfaceMode, 1);
        interfaceControls->addWidget(port, 1);
        adcChannel = new QComboBox(interfaceBox);
        adcChannel->setToolTip(QStringLiteral("Вход Е20-10, на который подан сигнал Орбиты"));
        for (int input = 0; input < 4; ++input)
            adcChannel->addItem(QStringLiteral("Е20-10 · вход %1").arg(input), input);
        if (!simulation) {
            try {
                const auto input = loadStand(root)["e2010"]["channel"].as<int>();
                adcChannel->setCurrentIndex(adcChannel->findData(input));
            } catch (const std::exception& error) {
                adcChannel->setToolTip(QString::fromUtf8(error.what()));
            }
        }
        adcChannel->setVisible(!simulation);
        interfaceControls->addWidget(adcChannel);
        interfaceControls->addWidget(counterToCom);
        interfaceLayout->addLayout(interfaceControls);
        QObject::connect(counterToCom, &QCheckBox::toggled, &window, [this](bool checked) {
            if (port && interfaceMode) port->setVisible(!this->simulation
                && (selectedMode() == 0 || (selectedMode() == 3 && checked)));
            updateTrendVisibility();
        });
        yasmCodes = new QLineEdit(interfaceBox);
        yasmCodes->setObjectName(QStringLiteral("brpYasmCodes"));
        yasmCodes->setPlaceholderText(QStringLiteral("Коды M16 из внешнего теста ЯСМ, HEX через пробел"));
        yasmCodes->setVisible(false);
        if (simulation) {
            QStringList example;
            for (auto code : simulatedYasmPattern) example.append(QString::number(code, 16));
            yasmCodes->setText(example.join(QLatin1Char(' ')));
        }
        interfaceLayout->addWidget(yasmCodes);
        yasmSettings = new QGroupBox(QStringLiteral("ЯСМ · настройки М2620"), interfaceBox);
        yasmSettings->hide();
        auto* yasmForm = new QFormLayout(yasmSettings);
        yasmUseController = new QCheckBox(QStringLiteral("Передавать счётчик через М2620"), yasmSettings);
        yasmForm->addRow(yasmUseController);
        auto* setupYasm = new QPushButton(QStringLiteral("Настроить счётчик М2620…"), yasmSettings);
        setupYasm->setObjectName(QStringLiteral("brpConfigureManchester"));
        yasmForm->addRow(setupYasm);
        QObject::connect(setupYasm, &QPushButton::clicked, &window, [this] { configureManchester(); });
        yasmUseController->setEnabled(!simulation);
        QObject::connect(yasmUseController, &QCheckBox::toggled, &window, [this](bool checked) {
            yasmCodes->setVisible(!checked && selectedMode() == 1);
            if (status && selectedMode() == 1)
                status->setText(checked ? QStringLiteral("М2620 передаст счётчик при запуске проверки.")
                                        : QStringLiteral("Приём M16P1A22 от внешнего источника."));
        });
        interfaceLayout->addWidget(yasmSettings);
        m8Addresses = new QLineEdit(interfaceBox);
        m8Addresses->setObjectName(QStringLiteral("brpM8Addresses"));
        m8Addresses->setPlaceholderText(QStringLiteral("Адреса M08… через пробел"));

        m8Invert = new QCheckBox(QStringLiteral("Инверсия сигнала"), interfaceBox);
        m8Addresses->hide();
        m8Invert->hide();
        auto* m8Controls = new QHBoxLayout;
        m8Controls->addWidget(m8Addresses, 1);
        m8Controls->addWidget(m8Invert);
        interfaceLayout->addLayout(m8Controls);
        profileBar = new QWidget(manual);
        auto* profileLayout = new QHBoxLayout(profileBar);
        profileLayout->setContentsMargins(0, 0, 0, 0);
        profileCombo = new QComboBox(profileBar);
        profileCombo->setObjectName(QStringLiteral("brpMonitorProfiles"));
        auto* profileLabel = new QLabel(QStringLiteral("Профиль мониторинга"), profileBar);
        profileLabel->setBuddy(profileCombo);
        profileLayout->addWidget(profileLabel);
        auto* profileActions = new QPushButton(QStringLiteral("Профили"), profileBar);
        auto* menu = new QMenu(profileActions);
        profileActions->setMenu(menu);
        auto* addProfile = menu->addAction(QStringLiteral("Создать профиль…"));
        addProfile->setObjectName(QStringLiteral("brpAddMonitorProfile"));
        auto* renameProfile = menu->addAction(QStringLiteral("Переименовать…"));
        auto* deleteProfile = menu->addAction(QStringLiteral("Удалить текущий профиль"));
        menu->addSeparator();
        auto* loadE2010 = menu->addAction(QStringLiteral("Профиль Е20-10 · 20 каналов"));
        loadE2010->setObjectName(QStringLiteral("brpE2010Profile"));
        auto* loadProfiles = menu->addAction(QStringLiteral("Загрузить наборы…"));
        auto* saveProfiles = menu->addAction(QStringLiteral("Сохранить наборы…"));
        combineProfiles = new QCheckBox(QStringLiteral("Объединить"), profileBar);
        combineProfiles->setChecked(true);
        combineProfiles->setToolTip(QStringLiteral("Показать каналы выбранной информативности из всех профилей"));
        profileLayout->addWidget(profileCombo, 1);
        profileLayout->addWidget(profileActions);
        profileLayout->addWidget(combineProfiles);
        outer->insertWidget(1, profileBar);
        profileBar->hide();
        profiles.addToActive({{"M16P1A10B60C11T01", "ББ СУ", "ЯГР1"},
                              {"M16P1A10B60C21T01", "ББ ПР", "ЯГР1"},
                              {"M16P1A10B60C31T01", "Ептм", "ЯГР2"}});
        if (simulation)
            profiles.addToActive({{"M08A10T01", {}, {}}, {"M08A20T01", {}, {}}});
        refreshProfiles();
        QObject::connect(profileCombo, &QComboBox::currentIndexChanged, &window, [this](int index) {
            if (index < 0) return;
            profiles.setActiveIndex(index);
            showProfileAddresses();
        });
        QObject::connect(m8Addresses, &QLineEdit::editingFinished, &window, [this] {
            if (selectedMode() < 2 || bridge || !m8Addresses->isModified()) return;
            try { storeProfileAddresses(); }
            catch (const std::exception& error) { status->setText(QString::fromUtf8(error.what())); }
        });
        QObject::connect(addProfile, &QAction::triggered, &window, [this] {
            const auto name = QInputDialog::getText(&this->window, QStringLiteral("Новый профиль"),
                QStringLiteral("Название"));
            if (name.trimmed().isEmpty()) return;
            profiles.addSet(name);
            refreshProfiles();
            showProfileAddresses();
        });
        QObject::connect(renameProfile, &QAction::triggered, &window, [this] {
            const auto name = QInputDialog::getText(&this->window, QStringLiteral("Имя профиля"),
                QStringLiteral("Название"), QLineEdit::Normal, profiles.at(profiles.activeIndex()).title);
            profiles.renameSet(profiles.activeIndex(), name);
            refreshProfiles();
        });
        QObject::connect(deleteProfile, &QAction::triggered, &window, [this] {
            if (profiles.removeSet(profiles.activeIndex())) {
                refreshProfiles();
                showProfileAddresses();
            }
        });
        QObject::connect(loadProfiles, &QAction::triggered, &window, [this] { profileFile(false); });
        QObject::connect(saveProfiles, &QAction::triggered, &window, [this] { profileFile(true); });
        plotEnabled = new QCheckBox(QStringLiteral("График"), interfaceBox);
        plotEnabled->setObjectName(QStringLiteral("brpMonitorGraphToggle"));
        plotEnabled->setChecked(true); // При открытии монитора видны столбцы текущих значений.
        plotEnabled->hide();
        plotView = new QComboBox(interfaceBox);
        plotView->setObjectName(QStringLiteral("brpMonitorPlotView"));
        plotView->addItems({QStringLiteral("Только столбцы"), QStringLiteral("Столбцы и тренд")});
        plotView->setToolTip(QStringLiteral("Тренд показывает сырые коды из кадров по времени, без сглаживания."));
        plotView->hide();
        trendChannel = new QComboBox(interfaceBox);
        trendChannel->setObjectName(QStringLiteral("brpMonitorTrendChannel"));
        trendChannel->setMinimumContentsLength(10);
        trendChannel->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        trendChannel->setToolTip(QStringLiteral("Канал тренда: фактические коды из liborbita, без фильтрации."));
        trendChannel->hide();
        auto* interfaceActions = new QHBoxLayout;
        auto* monitorButton = new QPushButton(QStringLiteral("Монитор Орбиты"), interfaceBox);
        QObject::connect(monitorButton, &QPushButton::clicked, interfaceMode, [this] {
            if (!bridge) interfaceMode->setCurrentIndex(3);
        });
        interfaceActions->addWidget(monitorButton);
        bbPrButton = new QPushButton(QStringLiteral("ББ ПР · выдать сигнал"), interfaceBox);
        bbPrButton->setObjectName(QStringLiteral("brpIssueBbPr"));
        bbPrButton->setToolTip(QStringLiteral("Выдача через заданный в профиле контакт ИСД; без карты контакта команда не отправляется."));
        QObject::connect(bbPrButton, &QPushButton::clicked, &window,
            [this] { triggerBbPr(); });
        interfaceActions->addWidget(bbPrButton);
        header->addWidget(start);
        header->addWidget(stop);
        interfaceActions->addWidget(plotEnabled);
        interfaceActions->addStretch();
        interfaceLayout->addLayout(interfaceActions);
        plotOptions = new QWidget(interfaceBox);
        auto* plotOptionsLayout = new QHBoxLayout(plotOptions);
        plotOptionsLayout->setContentsMargins(0, 0, 0, 0);
        plotOptionsLayout->addWidget(new QLabel(QStringLiteral("Вид графика:"), plotOptions));
        plotOptionsLayout->addWidget(plotView);
        QObject::connect(loadE2010, &QAction::triggered, &window, [this] {
            selectBuiltInProfile(QStringLiteral("data/e2010_monitor.json"));
        });
        auto* loadBrp = menu->addAction(QStringLiteral("Загрузить группу БРП · ТУ M16"));
        QObject::connect(loadBrp, &QAction::triggered, &window, [this] {
            selectBuiltInProfile(QStringLiteral("data/brp_addresses.json"));
        });
        plotOptionsLayout->addWidget(trendChannel, 1);
        trendWindow = new QComboBox(plotOptions);
        trendWindow->setObjectName(QStringLiteral("brpMonitorTrendWindow"));
        for (double seconds : {0.25, 1.0, 5.0, 15.0})
            trendWindow->addItem(QStringLiteral("%1 с").arg(seconds), seconds);
        trendWindow->setCurrentIndex(1);
        trendWindow->hide();
        plotOptionsLayout->addWidget(trendWindow);
        auto* overlayOpacity = new QSpinBox(plotOptions);
        overlayOpacity->setObjectName(QStringLiteral("brpMonitorOverlayOpacity"));
        overlayOpacity->setRange(0, 100);
        overlayOpacity->setValue(45);
        overlayOpacity->setSuffix(QStringLiteral(" %"));
        overlayOpacity->setAccessibleName(QStringLiteral("Непрозрачность статистики"));
        overlayOpacity->setToolTip(QStringLiteral("Непрозрачность наложения среднего, полуразмаха и пиков. 0 % — только текущий код."));
        plotOptionsLayout->addWidget(overlayOpacity);
        QObject::connect(overlayOpacity, &QSpinBox::valueChanged, &window, [this](int opacity) {
            monitorPlot->setOverlayOpacity(opacity / 100.0);
        });
        plotOptions->hide();
        interfaceLayout->addWidget(plotOptions);
        QObject::connect(plotView, &QComboBox::currentIndexChanged, &window,
            [this] { updateTrendVisibility(); });
        QObject::connect(trendChannel, &QComboBox::currentIndexChanged, &window,
            [this] { updateTrendVisibility(); });
        QObject::connect(plotEnabled, &QCheckBox::toggled, &window, [this](bool checked) {
            if (plotOptions) plotOptions->setVisible(selectedMode() >= 2 && checked);
            if (plotView) plotView->setVisible(selectedMode() >= 2 && checked);
            updateTrendVisibility();
        });
        status = new QLabel(simulation
            ? QStringLiteral("Синтетические кадры M16. COM-порт и стендовые приборы отключены.")
            : QStringLiteral("Подготовьте питание и подключите RS-485 и вход декодера Орбита."), interfaceBox);
        status->setWordWrap(true);
        status->setTextFormat(Qt::PlainText);
        status->setTextInteractionFlags(Qt::TextSelectableByMouse);
        status->setProperty("muted", true);
        status->setObjectName(QStringLiteral("brpInterfaceStatus"));
        manualBoardTime = new QLabel(QStringLiteral("Бортовое время · ожидание приёма"), interfaceBox);
        manualBoardTime->setObjectName(QStringLiteral("brpManualBoardTime"));
        interfaceLayout->addWidget(manualBoardTime);
        monitorCounterLabel = new QLabel(interfaceBox);
        monitorCounterLabel->setObjectName(QStringLiteral("brpMonitorCounterStatus"));
        monitorCounterLabel->setTextFormat(Qt::PlainText);
        monitorCounterLabel->setWordWrap(true);
        monitorCounterLabel->hide();
        interfaceLayout->addWidget(monitorCounterLabel);
        interfaceLayout->addWidget(status);
        experimentPanel = new QGroupBox(QStringLiteral("ЭКСПЕРИМЕНТ #97/#98 · пассивные наблюдения"), interfaceBox);
        experimentPanel->setObjectName(QStringLiteral("brpObservationExperiment"));
        auto* experimentLayout = new QFormLayout(experimentPanel);
        experimentScope = new QComboBox(experimentPanel);
        experimentScope->setObjectName(QStringLiteral("brpObservationScope"));
        experimentScope->addItem(QStringLiteral("ЯГР-3/4 + общие"), 0);
        experimentScope->addItem(QStringLiteral("ЯГР-3 + общие"), 3);
        experimentScope->addItem(QStringLiteral("ЯГР-4 + общие"), 4);
        experimentText = new QLabel(QStringLiteral("Только числовые наблюдения. Не формирует вердикты ТУ."), experimentPanel);
        experimentText->setTextFormat(Qt::PlainText);
        experimentText->setWordWrap(true);
        experimentText->setTextInteractionFlags(Qt::TextSelectableByMouse);
        experimentLayout->addRow(QStringLiteral("Группа наблюдений"), experimentScope);
        experimentLayout->addRow(experimentText);
        experimentPanel->hide();
        graph = new brp::ui::HistoryPlot(interfaceBox);
        graph->setObjectName(QStringLiteral("brpCounterPlot"));
        graph->configure(QStringLiteral("Счётчик RS-485 · принятые коды"),
                         QStringLiteral("код"), QStringLiteral("Орбита M16 · ЯФК"));
        if (!BRP_COUNTER_BAREMETAL) graph->setFixedRange(0.0, 1023.0);
        graph->setToolTip(QStringLiteral("Ctrl + колесо — масштаб по вертикали."));
        interfaceLayout->addWidget(graph, 1);
        monitorPlot = new brp::ui::HistoryPlot(interfaceBox);
        monitorPlot->setObjectName(QStringLiteral("brpMonitorPlot"));
        monitorPlot->setToolTip(QStringLiteral("Нажмите столбец, чтобы открыть тренд. Сплошной столбец — последний код, "
            "полупрозрачный — среднее, тонкая полоса — минимум и максимум, янтарная отметка — полуразмах. "
            "Ctrl + колесо — масштаб по вертикали."));
        monitorPlot->configure(QStringLiteral("Текущие коды Орбиты"), QStringLiteral("код"), {});
        monitorPlot->setMinimumHeight(240);
        monitorPlot->hide();
        interfaceLayout->addWidget(monitorPlot, 1);
        detailTrend = new brp::ui::HistoryPlot(interfaceBox);
        detailTrend->setObjectName(QStringLiteral("brpMonitorTrend"));
        detailTrend->configure(QStringLiteral("Тренд · код Орбиты"), QStringLiteral("код"), {});
        detailTrend->setMinimumHeight(220);
        detailTrend->setToolTip(QStringLiteral("Ctrl + колесо — масштаб времени."));
        detailTrend->onTimeZoom([this](int direction) {
            trendWindow->setCurrentIndex(std::clamp(trendWindow->currentIndex() + direction,
                                                     0, trendWindow->count() - 1));
        });
        detailTrend->hide();
        interfaceLayout->addWidget(detailTrend, 1);
        monitorPlot->onBarSelected([this](const QString& address) {
            const int index = trendChannel->findData(address);
            if (index < 0) return;
            trendChannel->setCurrentIndex(index);
            plotView->setCurrentIndex(1);
            updateTrendVisibility();
        });
        QObject::connect(plotEnabled, &QCheckBox::toggled, monitorPlot, &QWidget::setVisible);
        interfaceLayout->addWidget(experimentPanel);
        interfaceLayout->addStretch();
        QObject::connect(interfaceMode, &QComboBox::currentIndexChanged, &window, [this, columns, interfaceBox](int index) {
            port->setVisible(!this->simulation && !BRP_COUNTER_BAREMETAL && index == 0);
            counterToCom->setVisible(false);
            experimentPanel->setVisible(index == 3);
            experimentText->setText(QStringLiteral("Ожидание пассивного приёма. Не формирует вердикты ТУ."));
            yasmCodes->setVisible(index == 1 && !yasmUseController->isChecked());
            yasmSettings->setVisible(index == 1 && !this->simulation);
            graph->setVisible(index == 0 || index == 1);
            if (index <= 1) {
                graph->configure(index == 1 ? QStringLiteral("Манчестер · M16P1A22")
                                            : QStringLiteral("Счётчик RS-485 · принятые коды"),
                                 QStringLiteral("код"), index == 1 ? QStringLiteral("ЯСМ") : QStringLiteral("Орбита M16 · ЯФК"));
                graph->clear();
                graph->setFixedRange(0.0, index == 0 && !BRP_COUNTER_BAREMETAL ? 1023.0 : 0.0);
            }
            columns->setAlignment(interfaceBox, index == 0 ? Qt::Alignment{} : Qt::AlignTop);
            m8Addresses->setVisible(index >= 2);
            if (index >= 2) {
                m8Addresses->setPlaceholderText(index == 2 ? QStringLiteral("Адреса M08… через пробел")
                                                         : QStringLiteral("Адреса M16… через пробел"));
                showProfileAddresses();
            }
            m8Invert->setVisible(index >= 2);
            profileBar->setVisible(index >= 2);
            plotEnabled->setVisible(index >= 2);
            plotOptions->setVisible(index >= 2 && plotEnabled->isChecked());
            plotView->setVisible(index >= 2 && plotEnabled->isChecked());
            updateTrendVisibility();
            monitorPlot->setVisible(index >= 2 && plotEnabled->isChecked());
            if (index >= 2 && plotEnabled->isChecked()) columns->setAlignment(interfaceBox, Qt::Alignment{});

            checksPanel->setVisible(index != 2);
            start->setText(index >= 2 ? QStringLiteral("Начать приём Орбиты")
                                     : QStringLiteral("Проверить интерфейс"));
            if (index == 1)
                status->setText(yasmUseController->isChecked()
                    ? QStringLiteral("М2620 передаст счётчик при запуске проверки.")
                    : QStringLiteral("Приём M16P1A22 от внешнего источника."));
            else if (index >= 2 || BRP_COUNTER_BAREMETAL)
                status->setText(QStringLiteral("Пассивный приём через Е20-10. Передача с ПК отключена."));
            else
                status->setText(QStringLiteral("Приём кадра через Е20-10. Передача тестового счётчика с ПК доступна в режиме RS-485."));
            updateScenario();
        });
        columns->addWidget(interfaceBox, 5);
        columns->addLayout(side, 4);

        auto* checksBox = new QGroupBox(QStringLiteral("Измерение выбранного сигнала"), manual);
        checksPanel = checksBox;
        auto* checksLayout = new QFormLayout(checksBox);
        checksLayout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        checkList = new QComboBox(checksBox);
        checkList->setObjectName(QStringLiteral("brpCheckList"));
        channelList = new QComboBox(checksBox);
        for (auto* combo : {checkList, channelList}) {
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            combo->setMinimumContentsLength(16);
            QObject::connect(combo, &QComboBox::currentTextChanged, combo, &QWidget::setToolTip);
        }
        details = new QLabel(checksBox);
        details->setWordWrap(true);
        details->setProperty("muted", true);
        expectedState = new QComboBox(checksBox);
        expectedState->addItems({QStringLiteral("Выбрать состояние"), QStringLiteral("0"), QStringLiteral("1")});
        capture = new QPushButton(QStringLiteral("Сравнить с В7"), checksBox);
        capture->setObjectName(QStringLiteral("brpCapture"));
        capture->setProperty("accent", true);
        capture->setEnabled(false);
        checksLayout->addRow(QStringLiteral("Строка таблицы 1"), checkList);
        checksLayout->addRow(QStringLiteral("Адрес Орбита"), channelList);
        checksLayout->addRow(details);
        checksLayout->addRow(QStringLiteral("Ожидаемый бит"), expectedState);
        checksLayout->setRowVisible(expectedState, false);
        checkForm = checksLayout;
        checksLayout->addRow(capture);
        noiseButton = new QPushButton(QStringLiteral("Шум ЯГР · внешняя батарея"), checksBox);
        noiseButton->setObjectName(QStringLiteral("brpBatteryNoise"));
        noiseButton->setToolTip(QStringLiteral("Запустите монитор M16 с отключённой передачей счётчика RS-485."));
        noiseButton->setEnabled(false);
        checksLayout->addRow(noiseButton);
        manualVoltagePlot = new brp::ui::HistoryPlot(checksBox);
        manualVoltagePlot->setObjectName(QStringLiteral("brpManualVoltagePlot"));
        manualVoltagePlot->setMinimumHeight(250);
        manualVoltagePlot->hide();
        checksLayout->addRow(manualVoltagePlot);
        QObject::connect(noiseButton, &QPushButton::clicked, &window, [this] { showBatteryNoise(); });
        side->addWidget(checksBox);
        if (!simulation) {
            auto* mb2620Panel = new Mb2620Panel(manual);
            side->addWidget(mb2620Panel);
        }

        if (!simulation) {
            auto* instruments = new QGroupBox(QStringLiteral("Управление приборами · питание БРП внешнее"), manual);
            auto* instrumentsLayout = new QFormLayout(instruments);
            isdHost = new QLineEdit(instruments);
            isdHost->setObjectName(QStringLiteral("brpIsdHost"));
            isdHost->setPlaceholderText(QStringLiteral("IP адрес ИСД"));
            // Подставляем адрес ИСД из профиля стенда.
            // При смене адреса подтверждение OFF прежнего прибора теряет силу.
            try {
                const auto config = loadStand(root);
                isdHost->setText(QString::fromStdString(config["isd"]["host"].as<std::string>()));
            } catch (const std::exception&) {
                isdHost->setPlaceholderText(QStringLiteral("Ошибка профиля: укажите IP ИСД"));
            }
            auto* probe = new QPushButton(QStringLiteral("Проверить Е20-10 (без ИСД/АКИП)"), instruments);
            auto* readAkip = new QPushButton(QStringLiteral("Считать оба АКИП"), instruments);
            auto* readV7 = new QPushButton(QStringLiteral("Измерить напряжение В7"), instruments);
            prepare = new QPushButton(QStringLiteral("Подготовить ИСД · ЦАП OFF"), instruments);
            manualIsdProbeButton = new QPushButton(QStringLiteral("Связь ИСД"), instruments);
            manualIsdProbeButton->setObjectName(QStringLiteral("brpIsdProbe"));
            auto* wiring = new QPushButton(QStringLiteral("Карта коммутации ЯГР‑3/4…"), instruments);
            wiring->setObjectName(QStringLiteral("brpYagrWiring"));
            manualIsdRoute = new QComboBox(instruments);
            manualIsdRoute->setObjectName(QStringLiteral("brpIsdRoute"));
            manualIsdRoute->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            manualIsdRoute->setToolTip(QStringLiteral("Маршруты из frame_checks.yaml. Общая шина доступна только через контролируемое удержание."));
            manualIsdArm = new QCheckBox(QStringLiteral("Питание и подключение маршрута проверены оператором"), instruments);
            manualIsdArm->setObjectName(QStringLiteral("brpIsdArm"));
            manualIsdOffButton = new QPushButton(QStringLiteral("OFF пары"), instruments);
            manualIsdOffButton->setObjectName(QStringLiteral("brpIsdRouteOff"));
            manualIsdPulseButton = new QPushButton(QStringLiteral("Проверить пару · 200 мс"), instruments);
            manualIsdPulseButton->setObjectName(QStringLiteral("brpIsdRoutePulse"));
            manualIsdPulseButton->setToolTip(QStringLiteral("Замкнуть только выбранные реле на 200 мс и вернуть OFF. Без подачи напряжения. Требует подготовки ИСД и подтверждения оператора."));
            auto* routeButtons = new QWidget(instruments);
            auto* routeLayout = new QHBoxLayout(routeButtons);
            routeLayout->setContentsMargins(0, 0, 0, 0);
            routeLayout->addWidget(manualIsdOffButton);
            routeLayout->addWidget(manualIsdPulseButton, 1);
            instrumentsLayout->addRow(QStringLiteral("ИСД"), isdHost);
            instrumentsLayout->addRow(manualIsdProbeButton);
            instrumentsLayout->addRow(wiring);
            instrumentsLayout->addRow(prepare);
            instrumentsLayout->addRow(QStringLiteral("Маршрут ЯГР"), manualIsdRoute);
            instrumentsLayout->addRow(manualIsdArm);
            instrumentsLayout->addRow(routeButtons);
            manualHoldTarget = new QComboBox(instruments);
            manualHoldTarget->setObjectName(QStringLiteral("brpManualHoldTarget"));
            manualHoldMeterLocation = new QComboBox(instruments);
            manualHoldMeterLocation->setObjectName(QStringLiteral("brpManualHoldMeterLocation"));
            manualHoldMeterLocation->addItem(QStringLiteral("На выходе АКИП"), QStringLiteral("akip_output"));
            manualHoldMeterLocation->addItem(QStringLiteral("На входе ЯГР"), QStringLiteral("yagr_input"));
            manualHoldMeterLocation->setToolTip(QStringLiteral(
                "Укажите, где физически подключён В7. Для проверки коммутации измеряйте на входе ЯГР."));
            manualHoldStart = new QPushButton(QStringLiteral("Удерживать напряжение"), instruments);
            manualHoldStart->setObjectName(QStringLiteral("brpManualHoldStart"));
            manualHoldStop = new QPushButton(QStringLiteral("Снять воздействие"), instruments);
            manualHoldStop->setObjectName(QStringLiteral("brpManualHoldStop"));
            manualHoldStatus = new QLabel(QStringLiteral("Воздействие не запущено"), instruments);
            manualHoldStatus->setWordWrap(true);
            auto* holdButtons = new QHBoxLayout;
            holdButtons->addWidget(manualHoldStart);
            holdButtons->addWidget(manualHoldStop);
            instrumentsLayout->addRow(QStringLiteral("Уставка диагностики"), manualHoldTarget);
            instrumentsLayout->addRow(QStringLiteral("Где подключён В7"), manualHoldMeterLocation);
            instrumentsLayout->addRow(holdButtons);
            instrumentsLayout->addRow(manualHoldStatus);
            dryChannel = new QComboBox(instruments);
            dryChannel->setObjectName(QStringLiteral("brpDryContactChannel"));
            dryTest = new QPushButton(QStringLiteral("Проверить сухой контакт по M16"), instruments);
            dryTest->setObjectName(QStringLiteral("brpDryContactTest"));
            dryTest->setToolTip(QStringLiteral("ИСД переключает одно реле. Генератор тестового напряжения остаётся выключен. "
                "Ожидаемый переход M16: 1 → 0 → 1."));
            instrumentsLayout->addRow(QStringLiteral("ЯГР‑4 · сухой контакт"), dryChannel);
            instrumentsLayout->addRow(dryTest);
            QObject::connect(wiring, &QPushButton::clicked, &window, [this] { showYagrWiring(); });
            QObject::connect(dryTest, &QPushButton::clicked, &window, [this] { testDryContact(); });
            QObject::connect(dryChannel, &QComboBox::currentIndexChanged, &window, [this] {
                manualIsdArm->setChecked(false);
                updateCaptureControls();
            });
            QObject::connect(manualHoldStart, &QPushButton::clicked, &window, [this] { startManualHold(); });
            QObject::connect(manualHoldStop, &QPushButton::clicked, &window, [this] { cancelManualHold.store(true); });
            QObject::connect(manualHoldTarget, &QComboBox::currentIndexChanged, &window, [this] {
                if (manualIsdArm) manualIsdArm->setChecked(false);
                updateCaptureControls();
            });
            QObject::connect(manualHoldMeterLocation, &QComboBox::currentIndexChanged, &window, [this] {
                if (manualIsdArm) manualIsdArm->setChecked(false);
                updateCaptureControls();
            });
            instrumentsLayout->addRow(probe);
            auto* meters = new QHBoxLayout;
            meters->addWidget(readAkip);
            meters->addWidget(readV7);
            instrumentsLayout->addRow(meters);
            side->addWidget(instruments);
            QObject::connect(isdHost, &QLineEdit::textChanged, &window, [this] {
                invalidateIsdPreparation();
                if (manualIsdArm) manualIsdArm->setChecked(false);
                updateCaptureControls();
            });
            QObject::connect(prepare, &QPushButton::clicked, &window, [this] { startIsdPreparation(); });
            QObject::connect(probe, &QPushButton::clicked, &window, [this] { checkManualEquipment(); });
            QObject::connect(readAkip, &QPushButton::clicked, &window, [this] { readManualSupplies(); });
            QObject::connect(readV7, &QPushButton::clicked, &window, [this] { readManualMeter(); });
            QObject::connect(manualIsdProbeButton, &QPushButton::clicked, &window, [this] { startManualIsdProbe(); });
            QObject::connect(manualIsdOffButton, &QPushButton::clicked, &window, [this] { startManualIsdRoute(false); });
            QObject::connect(manualIsdPulseButton, &QPushButton::clicked, &window, [this] { startManualIsdRoute(true); });
            QObject::connect(manualIsdArm, &QCheckBox::toggled, &window, [this] { updateCaptureControls(); });
            QObject::connect(manualIsdRoute, &QComboBox::currentIndexChanged, &window,
                [this] {
                    // После смены маршрута оператор подтверждает его подключение заново.
                    if (manualIsdArm) manualIsdArm->setChecked(false);
                    updateManualHoldTargets();
                    updateCaptureControls();
                });
            QObject::connect(flow, &TuFlowWidget::manualRequested, &window, [this] {
            appendLog(QStringLiteral("Ручной режим: питание БРП внешнее. ИСД, АКИП и В7 не опрашиваются автоматически; контроль RS-485/Орбиты запускается отдельно."));
        });
        }

        log = new QPlainTextEdit(&window);
        log->setObjectName(QStringLiteral("brpLog"));
        log->setReadOnly(true);
        log->setMaximumBlockCount(300);
        log->setMinimumHeight(110);
        log->setPlaceholderText(QStringLiteral("Здесь появятся результаты ручных проверок."));
        auto* journal = new QGroupBox(QStringLiteral("Журнал стенда"), manual);
        auto* journalLayout = new QVBoxLayout(journal);
        journalLayout->addWidget(log);
        auto* saveJournal = new QPushButton(QStringLiteral("Сохранить журнал…"), journal);
        saveJournal->setObjectName(QStringLiteral("brpSaveManualLog"));
        journalLayout->addWidget(saveJournal, 0, Qt::AlignRight);
        QObject::connect(saveJournal, &QPushButton::clicked, &window, [this] {
            const auto fileName = QFileDialog::getSaveFileName(&this->window, QStringLiteral("Сохранить журнал БРП"),
                QStringLiteral("БРП-%1.txt").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))),
                QStringLiteral("Текстовый файл (*.txt)"));
            if (fileName.isEmpty()) return;
            QSaveFile file(fileName);
            const auto contents = log->toPlainText().toUtf8();
            if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size() || !file.commit())
                status->setText(QStringLiteral("Не удалось сохранить журнал: %1").arg(file.errorString()));
        });
        side->addWidget(journal, 1);

        QObject::connect(start, &QPushButton::clicked, &window, [this] { startInterface(); });
        QObject::connect(stop, &QPushButton::clicked, &window, [this] {
            endSession(QStringLiteral("Сбор остановлен оператором"));
        });
        QObject::connect(capture, &QPushButton::clicked, &window, [this] { startCapture(); });
        QObject::connect(checkList, &QComboBox::currentIndexChanged, &window,
            [this](int index) { displayCheck(index); });
        QObject::connect(expectedState, &QComboBox::currentIndexChanged, &window,
            [this] { updateCaptureControls(); });
#endif
        QObject::connect(&refresh, &QTimer::timeout, &window, [this] { update(); });
        QObject::connect(&powerMonitor, &QTimer::timeout, &window, [this] { samplePower(); });

        try {
            QFile config(root.filePath(QStringLiteral("data/frame_checks.yaml")));
            if (!config.open(QIODevice::ReadOnly)) throw std::runtime_error("Файл кадровых проверок БРП не открыт");
            const auto contents = config.readAll();
            checks = loadFrameChecks(contents.toStdString());
            frameChecksDigest = sha256(contents);
            loadTuAddressGroup();
#if BRP_ENABLE_MANUAL_TESTS
            if (dryChannel) {
                try { loadYagrWiring(); }
                catch (const std::exception& error) {
                    dryRoutes.clear();
                    dryChannel->clear();
                    wiringRows.clear();
                    appendLog(QStringLiteral("Карта ЯГР недоступна: %1").arg(QString::fromUtf8(error.what())));
                }
            }
            if (manualIsdRoute) {
                manualIsdRoutes.clear();
                manualRouteChannels.clear();
                const QSignalBlocker blocker(manualIsdRoute);
                manualIsdRoute->clear();
                for (std::size_t checkIndex = 0; checkIndex < checks.size(); ++checkIndex) {
                    const auto& check = checks[checkIndex];
                    for (std::size_t n = 0; n < check.relayRoutes.size(); ++n) {
                        const auto& route = check.relayRoutes[n];
                        const QString name = check.channelNames.empty()
                            ? QString::fromStdString(check.title)
                            : QString::fromStdString(check.channelNames.at(n));
                        manualIsdRoutes.push_back(route);
                        manualRouteChannels.emplace_back(checkIndex, n);
                        auto label = QStringLiteral("%1 · X%2 · реле %3/%4")
                            .arg(name).arg(route.connector).arg(route.signalRelay).arg(route.returnRelay);
                        if (route.sourceBusRelay)
                            label += QStringLiteral(" · общая шина %1/%2").arg(route.sourceBusRelay).arg(route.targetBusRelay);
                        manualIsdRoute->addItem(label);
                    }
                }
                updateManualHoldTargets();
                updateCaptureControls();
            }

            const auto dbPath = root.filePath(QStringLiteral("data/parameters.db"));
            if (!QFileInfo::exists(dbPath) || !metadata.open(dbPath))
                appendLog(QStringLiteral("База параметров Орбита недоступна. Показаны адреса из списка БРП."));
            for (const auto& check : checks) {
                checkList->addItem(QStringLiteral("%1. %2 · %3")
                    .arg(check.number).arg(QString::fromStdString(check.title),
                                           QString::fromStdString(check.cell)));
            }
#endif
        } catch (const std::exception& error) {
            if (start) start->setEnabled(false);
            page->flow()->setScenarioAvailable(false, QString::fromUtf8(error.what()));
            appendLog(QString::fromUtf8(error.what()));
        }
        updateScenario();
    }

    ~Impl()
    {
        // Закрытие окна обычно ждёт завершения декодера.
        // При уничтожении приложения дополнительно ждём рабочий поток,
        // чтобы его обработчики завершились до уничтожения Impl.
        refresh.stop();
        stopCounterTransmission();
        if (counterTxWorker) counterTxWorker->wait();
        yasmTxStop.store(true);
        if (yasmTx.isValid()) yasmTx.waitForFinished();
        powerMonitor.stop();
        if (manualHoldWatcher) {
            cancelManualHold.store(true);
            manualHoldWatcher->future().waitForFinished();
        }
        if (analogWatcher) {
            cancelAnalog.store(true);
            analogWatcher->waitForFinished();
        }
        if (bbPrWatcher) {
            cancelBbPr.store(true);
            bbPrWatcher->future().waitForFinished();
        }
        if (powerTelemetryWatcher) powerTelemetryWatcher->future().waitForFinished();
        if (powerWatcher) {
            cancelPower.store(true);
            powerWatcher->future().waitForFinished();
            if (powerWatcher->result().needsOff && runPowerProfile)
                stopBrpPower(runPowerProfile->device);
        }
        if (stopWatcher) stopWatcher->future().waitForFinished();
        else if (poweredDevice) stopBrpPower(*poweredDevice);
        if (bridge) bridge.reset();
        decoder.reset();
        source.reset();
    }

#if BRP_ENABLE_MANUAL_TESTS
    void refreshProfiles()
    {
        const QSignalBlocker blocker(profileCombo);
        profileCombo->clear();
        for (int i = 0; i < profiles.count(); ++i)
            profileCombo->addItem(profiles.at(i).title);
        profileCombo->setCurrentIndex(profiles.activeIndex());
    }

    QString monitorPrefix() const
    {
        return selectedMode() == 2 ? QStringLiteral("M08") : QStringLiteral("M16");
    }

    void showProfileAddresses()
    {
        const auto prefix = monitorPrefix().toStdString();
        QStringList addresses;
        for (const auto& spec : profiles.at(profiles.activeIndex()).specs)
            if (spec.address.rfind(prefix, 0) == 0) addresses.append(QString::fromStdString(spec.address));
        m8Addresses->setText(addresses.join(QLatin1Char(' ')));
    }

    void storeProfileAddresses()
    {
        const auto prefix = monitorPrefix().toStdString();
        const auto previous = profiles.at(profiles.activeIndex()).specs;
        auto channels = previous;
        channels.erase(std::remove_if(channels.begin(), channels.end(), [&prefix](const auto& spec) {
            return spec.address.rfind(prefix, 0) == 0;
        }), channels.end());
        for (const auto& token : m8Addresses->text().split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts)) {
            const auto address = encoding::normalizeAddress(token.toStdString());
            if (address.rfind(prefix, 0) != 0 || !orbita::isValidChannelAddress(address))
                throw std::invalid_argument("Некорректный адрес для формата " + prefix + ": " + address);
            if (std::any_of(channels.begin(), channels.end(), [&address](const auto& spec) {
                return spec.address == address;
            })) continue;
            const auto found = std::find_if(previous.begin(), previous.end(), [&address](const auto& spec) {
                return spec.address == address;
            });
            const auto name = monitorNames.value(QString::fromStdString(address),
                metadata.name(QString::fromStdString(address)));
            if (found == previous.end()) channels.push_back({address, name.toStdString(), {}});
            else {
                auto spec = *found;
                if (monitorNames.contains(QString::fromStdString(address))) spec.name = name.toStdString();
                channels.push_back(std::move(spec));
            }
        }
        profiles.replaceActive(channels);
    }

    void profileFile(bool save)
    {
        if (bridge) return;
        const auto pattern = QStringLiteral("Наборы параметров (*.json)");
        const auto path = save
            ? QFileDialog::getSaveFileName(&window, QStringLiteral("Сохранить профили"), {}, pattern)
            : QFileDialog::getOpenFileName(&window, QStringLiteral("Загрузить профили"), {}, pattern);
        if (path.isEmpty()) return;
        if (save) {
            QSaveFile file(path);
            const auto bytes = profiles.serialize();
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
                status->setText(file.errorString());
            else status->setText(QStringLiteral("Профили сохранены."));
            return;
        }
        QFile file(path);
        QString error;
        if (!file.open(QIODevice::ReadOnly)) error = file.errorString();
        else if (profiles.restore(file.readAll(), &error)) {
            refreshProfiles();
            showProfileAddresses();
            status->setText(QStringLiteral("Профили загружены."));
            return;
        }
        status->setText(error);
    }

#endif

    void loadTuAddressGroup()
    {
        QFile file(root.filePath(QStringLiteral("data/brp_addresses.json")));
        if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Не открыта группа адресов БРП");
        AddressSetModel group;
        QString error;
        const auto contents = file.readAll();
        if (!group.restore(contents, &error)) throw std::runtime_error(error.toStdString());
        const auto& addresses = group.at(group.activeIndex()).specs;
        if (group.count() != 1 || addresses.empty())
            throw std::runtime_error("Для ТУ нужен один непустой набор адресов БРП");
        std::vector<std::pair<std::size_t, std::size_t>> channels;
        for (const auto& spec : addresses) {
            const auto before = channels.size();
            for (std::size_t checkIndex = 0; checkIndex < checks.size(); ++checkIndex) {
                const auto& list = checks[checkIndex].addresses;
                const auto found = std::find(list.cbegin(), list.cend(), spec.address);
                if (found != list.cend())
                    channels.emplace_back(checkIndex, std::distance(list.cbegin(), found));
            }
            if (channels.size() != before + 1)
                throw std::runtime_error("Адрес группы БРП должен однозначно соответствовать карте ТУ: " + spec.address);
        }
        std::size_t expectedCount = 0;
        for (const auto& check : checks) expectedCount += check.addresses.size();
        if (channels.size() != expectedCount)
            throw std::runtime_error("Группа БРП должна содержать все адреса кадровых проверок");
        QVector<TelemetryChannelDefinition> telemetryProfile;
        telemetryProfile.reserve(static_cast<qsizetype>(channels.size()));
        for (std::size_t i = 0; i < channels.size(); ++i) {
            const auto [checkIndex, channel] = channels[i];
            const auto& spec = addresses[i];
            telemetryProfile.append({QString::fromStdString(spec.address),
                QString::fromStdString(spec.name), checks[checkIndex].bits == 1});
        }
        page->setTelemetryProfile(telemetryProfile);
#if BRP_ENABLE_MANUAL_TESTS
        QVector<EngineeringTestChoice> choices;
        for (std::size_t i = 0; i < channels.size(); ++i) {
            const auto [checkIndex, channel] = channels[i];
            const auto& check = checks[checkIndex];
            if (check.voltagePointRequirement.empty() && check.bits != 1) continue;
            const auto& spec = addresses[i];
            const int group = check.cell == "ЯГР1" ? 3 : check.cell == "ЯГР2" ? 4 : 0;
            choices.append({QString::fromStdString(spec.address), QString::fromStdString(spec.name), group});
        }
        page->flow()->setEngineeringTestChoices(choices);
#endif
        tuAddressChannels = std::move(channels);
        addressGroupDigest = sha256(contents);
    }

#if BRP_ENABLE_MANUAL_TESTS
    void selectBuiltInProfile(const QString& path)
    {
        if (bridge) return;
        QFile file(root.filePath(path));
        AddressSetModel preset;
        QString error;
        if (!file.open(QIODevice::ReadOnly)) error = file.errorString();
        else if (preset.restore(file.readAll(), &error)) {
            const auto& profile = preset.at(0);
            int index = 0;
            while (index < profiles.count() && profiles.at(index).title != profile.title) ++index;
            if (index == profiles.count()) profiles.addSet(profile.title);
            else profiles.setActiveIndex(index);
            profiles.replaceActive(profile.specs);
            combineProfiles->setChecked(false);
            interfaceMode->setCurrentIndex(3);
            refreshProfiles();
            showProfileAddresses();
            status->setText(QStringLiteral("%1 · %2 каналов").arg(profile.title).arg(profile.specs.size()));
            return;
        }
        status->setText(QStringLiteral("Ошибка загрузки профиля: %1").arg(error));
    }

    void browseDatabase(const QString& databasePath = {})
    {
        auto* dialog = new QDialog(&window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Параметры Орбиты"));
        dialog->resize(940, 540);
        auto* layout = new QVBoxLayout(dialog);
        const auto path = databasePath.isEmpty() ? root.filePath(QStringLiteral("data/parameters.db")) : databasePath;
        auto* summary = new QLabel(path, dialog);
        summary->setTextFormat(Qt::PlainText);
        summary->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(summary);
        auto* filter = new QLineEdit(dialog);
        filter->setPlaceholderText(QStringLiteral("Поиск по имени, адресу, категории или типу"));
        layout->addWidget(filter);
        auto* table = new QTableWidget(0, 6, dialog);
        table->setObjectName(QStringLiteral("brpAddressTable"));
        table->setHorizontalHeaderLabels({QStringLiteral("Параметр"), QStringLiteral("Адрес / компоненты"), QStringLiteral("Категория"),
            QStringLiteral("Тип"), QStringLiteral("Ед."), QStringLiteral("Источник")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionMode(QAbstractItemView::ExtendedSelection);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setAlternatingRowColors(true);
        table->verticalHeader()->hide();
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        layout->addWidget(table);

        const auto addRow = [table](const QStringList& fields, const QString& fullAddress) {
            const int row = table->rowCount();
            table->insertRow(row);
            for (int column = 0; column < fields.size(); ++column)
                table->setItem(row, column, new QTableWidgetItem(fields[column]));
            table->item(row, 0)->setData(Qt::UserRole, fullAddress);
        };
        for (const auto& check : checks) {
            for (std::size_t channel = 0; channel < check.addresses.size(); ++channel) {
                const auto address = QString::fromStdString(check.addresses[channel]);
                const auto name = QString::fromStdString(
                    check.channelNames.empty() ? check.title : check.channelNames[channel]);
                addRow({name, address, QString::fromStdString(check.cell),
                    check.bits == 1 ? QStringLiteral("Бит") : QStringLiteral("Код"),
                    {}, QStringLiteral("БРП · таблица 1")}, address);
            }
        }

        const auto connection = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString error;
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(path);
            db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            if (!db.open()) {
                error = db.lastError().text();
            } else {
                QSqlQuery query(db);
                if (!query.exec(QStringLiteral(
                        "SELECT a.full_address, p.name, p.signal_type, p.units, a.is_zu, "
                        "a.stream, a.a, a.b, a.c, a.d, a.e, a.x, a.t, a.p, p.category "
                        "FROM addresses a JOIN parameters p ON p.id=a.param_id "
                        "ORDER BY p.category, p.name, a.id"))) error = query.lastError().text();
                while (query.next()) {
                    auto address = query.value(0).toString();
                    if (address.isEmpty()) {
                        address = query.value(5).toString();
                        constexpr char components[] = {'A', 'B', 'C', 'D', 'E', 'X', 'T', 'P'};
                        for (int i = 0; i < 8; ++i) {
                            const auto value = query.value(i + 6).toString();
                            if (!value.isEmpty()) address += QLatin1Char(components[i]) + value.rightJustified(2, QLatin1Char('0'));
                        }
                    }
                    const bool storage = query.value(4).toBool();
                    const auto full = QString::fromStdString(encoding::normalizeAddress(query.value(0).toString().toStdString()));
                    const auto value = full.toStdString();
                    const bool usable = !storage && (value.rfind("M08", 0) == 0 || value.rfind("M16", 0) == 0)
                        && orbita::isValidChannelAddress(value);
                    addRow({query.value(1).toString(), address, query.value(14).toString(),
                        query.value(2).toString(), query.value(3).toString(),
                        storage ? QStringLiteral("ЗУ") : QStringLiteral("База Орбиты")}, usable ? full : QString());
                }
            }
        }
        QSqlDatabase::removeDatabase(connection);
        summary->setText(error.isEmpty() ? QStringLiteral("%1 · %2 строк · БРП и каталог Орбиты").arg(path).arg(table->rowCount())
                                         : QStringLiteral("%1 · %2").arg(path, error));
        QObject::connect(filter, &QLineEdit::textChanged, table, [table](const QString& text) {
            const auto needle = text.trimmed();
            for (int row = 0; row < table->rowCount(); ++row) {
                bool matches = needle.isEmpty();
                for (int column = 0; column < table->columnCount() && !matches; ++column)
                    matches = table->item(row, column)->text().contains(needle, Qt::CaseInsensitive);
                table->setRowHidden(row, !matches);
            }
        });
        auto* actions = new QHBoxLayout;
        auto* changeDatabase = new QPushButton(QStringLiteral("Открыть другую БД…"), dialog);
        auto* apply = new QPushButton(QStringLiteral("Показать выбранные параметры"), dialog);
        apply->setObjectName(QStringLiteral("brpApplyMonitorParameters"));
        actions->addWidget(changeDatabase);
        actions->addStretch();
        actions->addWidget(apply);
        layout->addLayout(actions);
        auto* selectionStatus = new QLabel(dialog);
        selectionStatus->setWordWrap(true);
        layout->addWidget(selectionStatus);

        QObject::connect(changeDatabase, &QPushButton::clicked, dialog, [this, dialog, path] {
            const auto file = QFileDialog::getOpenFileName(dialog, QStringLiteral("Открыть SQLite"),
                QFileInfo(path).absolutePath(), QStringLiteral("SQLite (*.db *.sqlite *.sqlite3);;Все файлы (*)"));
            if (!file.isEmpty()) {
                dialog->close();
                browseDatabase(file);
            }
        });
        QObject::connect(apply, &QPushButton::clicked, dialog, [this, dialog, table, selectionStatus] {
            if (bridge) {
                selectionStatus->setText(QStringLiteral("Остановите текущий приём, чтобы сменить параметры."));
                return;
            }
            QStringList addresses;
            QHash<QString, QString> names;
            QString prefix;
            for (const auto& index : table->selectionModel()->selectedRows()) {
                if (table->isRowHidden(index.row())) continue;
                const auto* item = table->item(index.row(), 0);
                const auto address = item->data(Qt::UserRole).toString();
                if (address.isEmpty() || (!prefix.isEmpty() && !address.startsWith(prefix))) {
                    selectionStatus->setText(QStringLiteral("Выберите параметры одного формата с полными адресами кадра."));
                    return;
                }
                prefix = address.left(3);
                if (!names.contains(address)) {
                    addresses.append(address);
                    names.insert(address, item->text());
                }
            }
            if (addresses.isEmpty()) {
                selectionStatus->setText(QStringLiteral("Выберите хотя бы один параметр."));
                return;
            }
            interfaceMode->setCurrentIndex(prefix == QStringLiteral("M08") ? 2 : 3);
            m8Addresses->setText(addresses.join(QLatin1Char(' ')));
            for (auto it = names.cbegin(); it != names.cend(); ++it)
                monitorNames.insert(it.key(), it.value());
            storeProfileAddresses();
            status->setText(QStringLiteral("Выбрано параметров: %1. Нажмите «Начать приём Орбиты».").arg(addresses.size()));
            dialog->accept();
        });
        dialog->open();
    }

    void checkManualEquipment()
    {
        if (bridge || stoppingStream || preparingIsd || probing || meterBusy) return;
        try {
            const auto profile = loadStand(root);
            probing = true;
            updateCaptureControls();
            appendLog(QStringLiteral("Диагностика Е20-10. ИСД, АКИП, В7 и COM здесь не опрашиваются."));
            auto* watcher = new QFutureWatcher<QString>(&window);
            QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
                const auto error = watcher->result();
                watcher->deleteLater();
                probing = false;
                appendLog(error.isEmpty() ? QStringLiteral("Е20-10: доступен по профилю.")
                                          : QStringLiteral("Е20-10: %1").arg(error));
                updateCaptureControls();
            });
            watcher->setFuture(QtConcurrent::run([profile]() -> QString {
                try {
                    auto adc = createE2010SampleSource(
                        profile["e2010"].as<std::map<std::string, std::string>>());
                    if (!adc->open()) return QStringLiteral("Не удалось открыть АЦП.");
                    adc->close();
                    return {};
                } catch (const std::exception& error) {
                    return QString::fromUtf8(error.what());
                }
            }));
        } catch (const std::exception& error) {
            probing = false;
            appendLog(QString::fromUtf8(error.what()));
            updateCaptureControls();
        }
    }

#endif

    void appendLog(const QString& message)
    {
        if (log) log->appendPlainText(message);
    }

    void readManualSupplies()
    {
        if (currentStage >= 0 || checkingRecovery || probing || preparingIsd || manualIsdBusy || meterBusy) return;
        probing = true;
        updateCaptureControls();
        auto* watcher = new QFutureWatcher<PowerTelemetry>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
            const auto sample = watcher->result();
            watcher->deleteLater();
            const std::array names{QStringLiteral("Генератор питания"), QStringLiteral("Генератор тестового напряжения")};
            for (std::size_t i = 0; i < names.size(); ++i) {
                const auto& state = sample.values[i];
                appendLog(state ? QStringLiteral("%1 · %2 · %3 В · %4 А").arg(names[i],
                    state->outputEnabled ? QStringLiteral("ON") : QStringLiteral("OFF"))
                    .arg(state->measuredVoltageV, 0, 'f', 3).arg(state->measuredCurrentA, 0, 'f', 3)
                    : QStringLiteral("%1 · %2").arg(names[i], sample.errors[i]));
            }
            probing = false;
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run([root = root, rs485 = selectedPort()] {
            try {
                return readPowerTelemetry(discoverPowerPorts(loadStand(root), rs485), rs485);
            } catch (const std::exception& error) {
                PowerTelemetry sample;
                sample.errors.fill(QString::fromUtf8(error.what()));
                return sample;
            }
        }));
    }

    void readManualMeter()
    {
        if (currentStage >= 0 || checkingRecovery || probing || meterBusy || pointActive || manualIsdBusy) return;
        meterBusy = true;
        updateCaptureControls();
        auto* watcher = new QFutureWatcher<MeterReading>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
            const auto sample = watcher->result();
            watcher->deleteLater();
            meterBusy = false;
            appendLog(sample.error.isEmpty() ? QStringLiteral("В7 · %1 В").arg(sample.volts, 0, 'f', 4)
                                             : QStringLiteral("В7 · %1").arg(sample.error));
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run(readMeter, root));
    }

    void triggerBbPr()
    {
        if (adcRecovery != AdcRecovery::Idle || stageAwaitingFifo || pendingDecision
            || equipmentFaultPaused || bbPrBusy || manualIsdBusy || preparingIsd || probing || pointActive
            || meterBusy || coverageActive || reading || stoppingStream
            || (currentStage >= 0 && currentStage < 3)) return;
        if (simulation) {
            appendLog(QStringLiteral("ББ ПР: ИМИТАЦИЯ запроса выдачи. Аппаратная команда не отправлялась."));
            return;
        }
        // Маршрут измерения аналогового входа ББ ПР описан отдельно
        // от цепи выдачи импульса. Для выдачи нужен подтверждённый
        // маршрут bb_pr_signal в профиле стенда.
        try {
            const auto profile = loadStand(root);
            if (!profile["bb_pr_signal"] || !profile["bb_pr_signal"].IsMap()) {
                appendLog(QStringLiteral("ББ ПР: отдельный выход bb_pr_signal не задан. "
                    "Команда не отправлена; для аналоговой диагностики отдельно выберите маршрут."));
                return;
            }
        } catch (const std::exception& error) {
            appendLog(QStringLiteral("ББ ПР: ошибка профиля: %1")
                .arg(QString::fromUtf8(error.what())));
            return;
        }
        if (!isdReady) {
            appendLog(QStringLiteral("ББ ПР: сначала выполните адресную подготовку OFF ИСД."));
            return;
        }
        if (currentStage >= 0 && !recordStageEvent("BB_PR_REQUEST",
                QStringLiteral("Запрошен импульс ББ ПР."))) return;
        bbPrBusy = true;
        cancelBbPr.store(false);
        if (bbPrButton) bbPrButton->setEnabled(false);
        updateScenario();
        auto* watcher = new QFutureWatcher<BbPrCommandResult>(&window);
        bbPrWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
            const auto reply = watcher->result();
            watcher->deleteLater();
            bbPrBusy = false;
            bbPrWatcher = nullptr;
            if (!reply.acknowledged) invalidateIsdPreparation();
            if (bbPrButton) bbPrButton->setEnabled(true);
            appendLog(reply.message);
            if (currentStage >= 0) {
                const tu::RunEvent event{std::chrono::system_clock::now(), run.steps[currentStage].nodeId,
                    "BB_PR_RESULT", reply.message.toStdString(),
                    reply.acknowledged ? RunVerdict::NotRun : RunVerdict::Error};
                run.events.push_back(event);
                page->appendRunEvent(event);
                persistRun();
            }
            if (bbPrStop) {
                const auto stopRequest = std::exchange(bbPrStop, std::nullopt);
                endSession(reply.acknowledged ? stopRequest->message : reply.message,
                           reply.acknowledged ? stopRequest->verdict : RunVerdict::Error,
                           reply.acknowledged && stopRequest->stageAlreadyRecorded);
                if (closeWhenStopped && !stoppingStream) {
                    closeWhenStopped = false;
                    if (reply.acknowledged)
                        QMetaObject::invokeMethod(&window, [this] { window.close(); }, Qt::QueuedConnection);
                    else
                        QMessageBox::warning(&window, QStringLiteral("Ошибка стенда"), reply.message);
                }
                return;
            }
            if (!reply.acknowledged && currentStage >= 0) {
                endSession(reply.message, RunVerdict::Error);
                return;
            }
            updateScenario();
        });
        const auto host = currentStage >= 0 || !isdHost ? scenarioIsdHost : isdHost->text().trimmed();
        auto previousPoll = powerTelemetryWatcher ? powerTelemetryWatcher->future()
                                                  : QFuture<PowerTelemetry>{};
        watcher->setFuture(QtConcurrent::run([root = root, host, rs485 = selectedPort(),
                                             scenarioOwnsStand = currentStage >= 0,
                                             previousPoll, cancel = &cancelBbPr]() mutable {
            if (previousPoll.isValid()) previousPoll.waitForFinished();
            return issueBbPrPulse(root, host, rs485, scenarioOwnsStand, *cancel);
        }));
    }

    void configureManchester()
    {
        try {
            std::string digest;
            const auto stand = loadStand(root, &digest);
            const auto profile = loadManchesterProfile(stand);
            QDialog dialog(&window);
            dialog.setObjectName(QStringLiteral("brpManchesterConfigurator"));
            dialog.setWindowTitle(QStringLiteral("ЯСМ · конфигуратор счётчика М2620"));
            dialog.setStyleSheet(QStringLiteral(
                "#brpManchesterConfigurator{background:#172129;}"
                "#brpManchesterConfigurator QLabel{color:#eaf4fb;}"
                "#brpManchesterConfigurator QLineEdit,#brpManchesterConfigurator QSpinBox,"
                "#brpManchesterConfigurator QComboBox,#brpManchesterConfigurator QTableWidget"
                "{color:#eaf4fb;background:#10202b;border:1px solid #384852;padding:4px;}"
                "#brpManchesterConfigurator QTableWidget{gridline-color:#384852;}"
                "#brpManchesterConfigurator QHeaderView::section{background:#20333e;color:#eaf4fb;padding:5px;border:0;}"
                "#brpManchesterConfigurator QPushButton{color:#eaf4fb;background:#20333e;"
                "border:1px solid #384852;border-radius:6px;padding:8px 14px;}"));
            dialog.resize(860, 440);
            QVBoxLayout layout(&dialog);
            QFormLayout form;
            layout.addLayout(&form);
            QLineEdit serial(profile.serial, &dialog);
            QSpinBox terminal(&dialog), subaddress(&dialog);
            terminal.setRange(0, 30);
            subaddress.setRange(1, 30);
            terminal.setValue(profile.messages.front().request.remoteTerminal);
            subaddress.setValue(profile.messages.front().request.subaddress);
            QComboBox channel(&dialog);
            channel.addItems({QStringLiteral("A"), QStringLiteral("B")});
            channel.setCurrentIndex(profile.messages.front().request.channelA ? 0 : 1);
            form.addRow(QStringLiteral("Серийный номер"), &serial);
            form.addRow(QStringLiteral("Адрес ОУ"), &terminal);
            form.addRow(QStringLiteral("Подадрес"), &subaddress);
            form.addRow(QStringLiteral("Канал"), &channel);
            QTableWidget messages(4, 2, &dialog);
            messages.setAccessibleName(QStringLiteral("Сообщения счётчика Манчестер"));
            messages.setHorizontalHeaderLabels({QStringLiteral("Интервал, мкс"), QStringLiteral("Слова DATA, HEX")});
            messages.setWordWrap(true);
            messages.setTextElideMode(Qt::ElideNone);
            messages.verticalHeader()->setDefaultSectionSize(46);
            messages.horizontalHeader()->setStretchLastSection(true);
            const auto initial = manchesterSettings(profile)["messages"];
            for (int i = 0; i < messages.rowCount(); ++i) {
                messages.setItem(i, 0, new QTableWidgetItem(QString::number(initial[i]["interval_us"].as<int>())));
                messages.setItem(i, 1, new QTableWidgetItem(QString::fromStdString(initial[i]["words"].as<std::string>())));
            }
            layout.addWidget(&messages);
            QDialogButtonBox buttons(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
            buttons.button(QDialogButtonBox::Save)->setText(QStringLiteral("Сохранить"));
            buttons.button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
            layout.addWidget(&buttons);
            QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
            QObject::connect(&buttons, &QDialogButtonBox::accepted, &dialog, [&] {
                try {
                    YAML::Node settings;
                    settings["mb2620"]["serial"] = serial.text().trimmed().toStdString();
                    settings["mb2620"]["rt_address"] = terminal.value();
                    settings["mb2620"]["subaddress"] = subaddress.value();
                    settings["mb2620"]["channel"] = channel.currentText().toStdString();
                    for (int i = 0; i < messages.rowCount(); ++i) {
                        YAML::Node item;
                        item["interval_us"] = messages.item(i, 0)->text().trimmed().toStdString();
                        item["words"] = messages.item(i, 1)->text().trimmed().toStdString();
                        settings["mb2620"]["messages"].push_back(item);
                    }
                    loadManchesterProfile(settings);
                    const auto path = root.filePath(QStringLiteral("data/stand_brp.yaml"));
                    const auto expected = QByteArray::fromStdString(digest);
                    const auto original = brp::ui::readProfileRevision(path, expected);
                    auto updated = QString::fromUtf8(original);
                    const QRegularExpression section(QStringLiteral("^mb2620:[^\\r\\n]*(?:\\r?\\n[ \t]+[^\\r\\n]*)*"),
                                                     QRegularExpression::MultilineOption);
                    const auto replacement = QString::fromStdString(YAML::Dump(settings));
                    if (section.match(updated).hasMatch()) updated.replace(section, replacement);
                    else updated += QLatin1Char('\n') + replacement + QLatin1Char('\n');
                    brp::ui::saveProfileRevision(path, expected, updated.toUtf8());
                    dialog.accept();
                } catch (const std::exception& error) {
                    QMessageBox::warning(&dialog, QStringLiteral("Настройки М2620"), QString::fromUtf8(error.what()));
                }
            });
            dialog.exec();
        } catch (const std::exception& error) {
            QMessageBox::warning(&window, QStringLiteral("Настройки М2620"), QString::fromUtf8(error.what()));
        }
    }

    int selectedMode() const
    {
        return interfaceMode ? interfaceMode->currentIndex() : 0;
    }

    bool atManchesterStage() const
    {
        return currentStage >= 0 && currentStage == manchesterStage;
    }

    int formalInterfaceMode() const
    {
        if (atManchesterStage()) return 1;
        // Выбор ручного приёма ЯСМ доступен только инженерному маршруту.
        return BRP_ENABLE_MANUAL_TESTS && !page->flow()->yasmCounterSelected() && selectedMode() == 1 ? 1 : 0;
    }

    QString selectedPort() const
    {
        return currentStage >= 0 || !port ? page->flow()->rs485Port() : port->currentText().trimmed();
    }

    void checkStand(const QString& serialNumber)
    {
        auto* flow = page->flow();
        const auto connection = QStringLiteral("Подключение");
        const auto isd = QStringLiteral("ИСД");
        const auto meter = QStringLiteral("Вольтметр");
        const auto supply = QStringLiteral("Генератор питания");
        const auto stimulus = QStringLiteral("Генератор тестового напряжения");
        const auto adc = QStringLiteral("Е20-10");
        const auto config = QStringLiteral("Конфигурация");
        const bool counterYasm = flow->yasmCounterSelected();
        QStringList equipment{connection, isd, supply, stimulus, adc, config};
        const bool needsMb2620 = !BRP_ENABLE_MANUAL_TESTS || counterYasm;
        if (!counterYasm) equipment.insert(2, meter);
        if (needsMb2620) equipment.insert(1, mb2620Equipment);
        flow->beginStandCheck(serialNumber, equipment);
        QString error;
        const int mode = formalInterfaceMode();
        discoveredYasmProfile.reset();
        // Временный флаг до завершения стендовой проверки ЯСМ. Удалить вместе с конфигурацией.
        try {
            const auto profile = loadStand(root);
            const auto scenario = profile["scenario"];
            skipYasm = !needsMb2620 && scenario && scenario["skip_yasm"].as<bool>(false);
        } catch (const std::exception& exception) {
            flow->setEquipmentStatus(config, false, QString::fromUtf8(exception.what()));
            return;
        }
        if (!simulation && mode == 0 && !BRP_COUNTER_BAREMETAL) {
            const auto selected = canonicalComPort(page->flow()->rs485Port());
            error = counterPortError(selected);
        }
        if (error.isEmpty() && mode == 1 && !counterYasm && !skipYasm && yasmCodes->text().trimmed().isEmpty())
            error = QStringLiteral("Укажите ожидаемые коды ЯСМ.");
        else if (error.isEmpty() && (bridge || stoppingStream || powerWatcher || powerTelemetryWatcher
                 || preparingIsd || manualIsdBusy || bbPrBusy || checkingRecovery || probing || meterBusy))
            error = QStringLiteral("Дождитесь завершения обращения к оборудованию.");
        if (!error.isEmpty()) {
            flow->setEquipmentStatus(connection, false, error);
            return;
        }
        flow->setEquipmentStatus(connection, true);
        if (simulation) {
            flow->setEquipmentStatus(isd, true);
            flow->setEquipmentStatus(meter, true);
            flow->setEquipmentStatus(supply, true);
            flow->setEquipmentStatus(stimulus, true);
            flow->setEquipmentStatus(adc, true);
            if (needsMb2620) flow->setEquipmentStatus(mb2620Equipment, true, QStringLiteral("М2620 — имитация"));
            flow->setEquipmentStatus(config, true, QStringLiteral("Имитация: профиль не изменяется"));
            return;
        }

        // Проверка готовности восстанавливает подтверждённый OFF после сбоя
        // и настраивает защиту активного источника. Основное питание не включается.
        YAML::Node profile;
        std::string standDigest;
        flow->setCurrentPreparationOperation(QStringLiteral("Чтение конфигурации стенда"));
        try {
            discoveredStand = YAML::Node{};
            discoveredStandDigest.clear();
            profile = loadStand(root, &standDigest);
            if (mode == 0 && BRP_COUNTER_BAREMETAL) readCounterInput(profile);
        } catch (const std::exception& exception) {
            flow->setEquipmentStatus(config, false, QString::fromUtf8(exception.what()));
            return;
        }
        std::optional<Mb2620CounterProfile> yasmProfile;
        if (needsMb2620) {
            try {
                yasmProfile = loadManchesterProfile(profile);
            } catch (const std::exception& exception) {
                flow->setEquipmentStatus(mb2620Equipment, false, QString::fromUtf8(exception.what()));
                return;
            }
        }
        try {
            scenarioIsdHost = QString::fromStdString(profile["isd"]["host"].as<std::string>()).trimmed();
            if (scenarioIsdHost.isEmpty()) throw std::runtime_error("В профиле отсутствует адрес ИСД.");
        } catch (const std::exception& exception) {
            flow->setEquipmentStatus(isd, false, QString::fromUtf8(exception.what()));
            return;
        }
        const auto host = scenarioIsdHost;
        bool baselineAlreadyConfirmed = false;
        try {
            baselineAlreadyConfirmed = preparedIsdState.matches(host.toStdString(), isdBaseline(profile));
        } catch (const std::exception& error) {
            flow->setEquipmentStatus(isd, false, QString::fromUtf8(error.what()));
            return;
        }
        probing = true;
        updateCaptureControls();
        auto* watcher = new QFutureWatcher<Readiness>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::progressTextChanged, &window,
                         [this, watcher](const QString& operation) {
            if (!watcher->isFinished()) page->flow()->setCurrentPreparationOperation(operation);
        });
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
                         [this, watcher, host, isd, meter, supply, stimulus, adc, config, standDigest, yasmProfile] {
            const auto result = watcher->result();
            watcher->deleteLater();
            probing = false;
            page->flow()->setCurrentPreparationOperation({});
            if (yasmProfile) {
                page->flow()->setEquipmentStatus(mb2620Equipment, result.mb2620Error.isEmpty(),
                    result.mb2620Error.isEmpty() ? result.mb2620Detail : result.mb2620Error);
                if (!result.mb2620Error.isEmpty()) {
                    updateCaptureControls();
                    return;
                }
                discoveredYasmProfile = yasmProfile;
            }
            if (!result.errors[0].isEmpty()) invalidateIsdPreparation();
            else if (result.confirmedIsdBaseline) {
                preparedIsdState.confirm(host.toStdString(), *result.confirmedIsdBaseline);
                isdReady = true;
            }
            if (result.mainChecked && result.errors[2].isEmpty()) unconfirmedPowerDevice.reset();
            const std::array codes{isd, meter, supply, adc};
            for (std::size_t i = 0; i < codes.size(); ++i) {
                if (i == 2 && !result.mainChecked && result.errors[2].isEmpty()) continue;
                page->flow()->setEquipmentStatus(codes[i], result.errors[i].isEmpty(),
                    i == 2 && result.errors[i].isEmpty() ? result.supplyDetail : result.errors[i]);
            }
            // If the common discovery failed, the second supply is unverified,
            // not silently marked ready or misreported as the main supply.
            if (result.stimulusChecked)
                page->flow()->setEquipmentStatus(stimulus, result.errors[4].isEmpty(),
                    result.errors[4].isEmpty() ? result.stimulusDetail : result.errors[4]);
            // Persist verified identities independently of subsequent readiness
            // or setpoint errors. A saved identity does not mean stand ready.
            if (result.powerIdentitiesResolved) {
                try {
                    const auto savedDigest = persistConfirmedConnections(
                        root, result.profile, standDigest, result.replacementConfirmed);
                    discoveredStand = result.profile;
                    discoveredStandDigest = savedDigest;
                    page->flow()->setEquipmentStatus(config, true);
                } catch (const std::exception& error) {
                    page->flow()->setEquipmentStatus(config, false, QString::fromUtf8(error.what()));
                }
            }
            // If another device failed, configuration remains unverified.
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run([host, root = root, profile, rs485 = flow->rs485Port(),
                                             unconfirmedDevice = unconfirmedPowerDevice,
                                             baselineAlreadyConfirmed, counterYasm, yasmProfile](QPromise<Readiness>& promise) {
            promise.setProgressRange(0, 256);
            int stage = 0;
            const auto reportOperation = [&promise, &stage](const QString& operation) {
                promise.setProgressValueAndText(++stage, operation);
            };
            promise.addResult(probeStand(root, profile, host, rs485, unconfirmedDevice,
                                        baselineAlreadyConfirmed, counterYasm, yasmProfile, reportOperation));
        }));
    }

    void startScenario(const QString& serialNumber)
    {
        if (tuAddressChannels.empty() || currentStage >= 0 || bridge || stoppingStream || powerWatcher || unconfirmedPowerDevice
            || powerTelemetryWatcher || preparingIsd || manualIsdBusy || bbPrBusy
            || checkingRecovery || probing || meterBusy) return;
        const bool includePowerLimits = BRP_ENABLE_MANUAL_TESTS && page->flow()->powerLimitsSelected();
        const bool counterYasm = page->flow()->yasmCounterSelected();
        const bool needsManchester = !BRP_ENABLE_MANUAL_TESTS || counterYasm;
        const int scope = counterYasm ? -2 : includePowerLimits ? 0 : page->flow()->testScope();
        const auto selectedAddresses = page->flow()->selectedTestAddresses();
        if (scope == -1 && selectedAddresses.isEmpty()) return;
        if (!simulation && needsManchester && !discoveredYasmProfile) {
            page->flow()->setEquipmentStatus(mb2620Equipment, false,
                QStringLiteral("Сначала подтвердите подключение М2620 в мастере."));
            return;
        }
        if (!simulation) {
            try {
                if (!discoveredStand.IsMap())
                    throw std::runtime_error("Сначала выполните обнаружение оборудования.");
                runPowerProfile = loadPowerProfile(discoveredStand, page->flow()->rs485Port());
                if (includePowerLimits && (runPowerProfile->external
                    || runPowerProfile->voltage != powerLimitNominalV
                    || runPowerProfile->device.overvoltageLimitV < powerLimitHighV))
                    throw std::runtime_error("Для проверки 24–35 В нужен управляемый АКИП с номиналом 27 В и OVP не ниже 35 В.");
            } catch (const std::exception& error) {
                page->flow()->setEquipmentStatus(QStringLiteral("Генератор питания"), false, QString::fromUtf8(error.what()));
                return;
            }
            try {
                swapRunServiceContacts = discoveredStand["isd"]["swap_service_contact_relays"].as<bool>(false);
            } catch (const std::exception& error) {
                page->flow()->setEquipmentStatus(QStringLiteral("ИСД"), false, QString::fromUtf8(error.what()));
                return;
            }
        }
        const bool yasmMode = formalInterfaceMode() == 1;
        const int interfaceRow = yasmMode ? 13 : 12;
        const auto input = std::find_if(checks.begin(), checks.end(), [interfaceRow](const auto& check) {
            return check.number == interfaceRow;
        });
        if (input == checks.end()) {
            page->flow()->setEquipmentStatus(QStringLiteral("Подключение"), false,
                QStringLiteral("В настройках отсутствует строка %1.").arg(interfaceRow));
            return;
        }

        if (!simulation) {
            try {
                auto lock = std::make_unique<QLockFile>(brpPowerLockPath());
                lock->setStaleLockTime(0);
                if (!lock->tryLock())
                    throw std::runtime_error("Управление питанием занято другим экземпляром БРП.");
                if (QFile::exists(pendingDryOffPath()))
                    throw std::runtime_error("Сначала подтвердите OFF ИСД на экране готовности.");
                if (readPendingPowerOff())
                    throw std::runtime_error("Сначала подтвердите OFF АКИП на экране готовности.");
                standPowerLock = std::move(lock);
            } catch (const std::exception& error) {
                page->flow()->setEquipmentStatus(QStringLiteral("Генератор питания"), false, QString::fromUtf8(error.what()));
                return;
            }
        }

        run = {};
        liveEpoch = std::chrono::steady_clock::now();
        liveV7.clear();
        liveM16.assign(tuAddressChannels.size(), {});
        lastAdcRecoveryStage = -1;
        powerLimitsRun = includePowerLimits;
        if (simulation && powerLimitsRun) {
            BrpPowerProfile profile{};
            profile.voltage = powerLimitNominalV;
            profile.nominalWindow = 0.4;
            runPowerProfile = profile;
        }
        run.configuration = {{"frame_checks_sha256", frameChecksDigest}, {"brp_addresses_sha256", addressGroupDigest}};
        if (!simulation) {
            run.configuration.emplace("stand_profile_discovery_sha256", discoveredStandDigest);
            run.configuration.emplace("isd_service_contact_relays",
                swapRunServiceContacts ? "P07=30; P08=29" : "P07=29; P08=30");
            QFile profile(root.filePath(QStringLiteral("data/stand_brp.yaml")));
            if (profile.open(QIODevice::ReadOnly)) {
                const auto contents = profile.readAll();
                if (profile.error() == QFileDevice::NoError)
                    run.configuration.emplace("stand_profile_run_start_sha256", sha256(contents));
            }
        }
        lastMainPowerSample.reset();
        automaticMeasurementShown = false;
        run.objectSerial = serialNumber.toStdString();
        run.scenarioId = simulation ? "brp.m16.sim" : "brp.m16";
        run.scenarioTitle = simulation ? "Имитация · кадровые проверки" : "Кадровые проверки";
        if (powerLimitsRun) {
            run.scenarioId += ".power_limits";
            run.scenarioTitle = simulation ? "Имитация · питание 24–35 В" : "Питание БРП · 24–35 В";
        } else if (counterYasm) {
            run.scenarioId += ".yasm_counter";
            run.scenarioTitle = simulation ? "Имитация · ЯСМ" : "ЯСМ · п. 3.2.1.12";
        } else if (scope == -1) {
            run.scenarioId += ".selected";
            run.scenarioTitle += " · Выборочный инженерный прогон (не весь БРП)";
            run.configuration.emplace("engineering_test_selection", selectedAddresses.join(QLatin1Char(';')).toStdString());
        } else if (scope != 0) {
            run.scenarioId += ".yagr" + std::to_string(scope);
            run.scenarioTitle += " · ЯГР-" + std::to_string(scope) + " (частичный инженерный прогон, не полный ТУ)";
        }
        if (needsManchester && discoveredYasmProfile) {
            run.configuration.emplace("mb2620_serial", discoveredYasmProfile->serial.toStdString());
            run.configuration.emplace("mb2620_settings_sha256",
                sha256(QByteArray::fromStdString(YAML::Dump(manchesterSettings(*discoveredYasmProfile)))));
        }
        run.startedAt = std::chrono::system_clock::now();
        run.runId = (QStringLiteral("BRP_") + (simulation ? QStringLiteral("SIM_") : QString())
            + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz_"))
            + QUuid::createUuid().toString(QUuid::Id128).left(8)).toStdString();
        run.steps.push_back({yasmMode ? "yasm" : "rs485",
            counterYasm ? "RS-485" : yasmMode ? "ЯСМ · сверка внешнего теста"
                : BRP_COUNTER_BAREMETAL ? "RS-485 · пила 0…N" : "RS-485 · счётчик 0–1023", input->requirement});
        run.steps.back().equipmentGroup = "ЯСМ";
        if (!counterYasm) {
            run.steps.push_back({"isd_off", "Сброс ИСД · ЦАП OFF", {}});
            run.steps.push_back({"m16_coverage", "M16 · наличие адресов БРП",
                "3.2.1.6–3.2.1.13"});
        }
        voltagePoints.clear();
        pointTargets.clear();
        digitalExpectations.clear();
        const auto equipmentGroup = [](const FrameCheck& check) -> std::string {
            // В ТУ ячейки названы ЯГР1/ЯГР2, на стенде кабели подписаны ЯГР‑3/ЯГР‑4.
            if (check.cell == "ЯГР1") return "ЯГР‑3";
            if (check.cell == "ЯГР2") return "ЯГР‑4";
            return check.cell;
        };
        const auto inScope = [&](const FrameCheck& check) {
            return !powerLimitsRun && (scope == 0 || scope == -1 || (scope == 3 && check.cell == "ЯГР1")
                || (scope == 4 && check.cell == "ЯГР2"));
        };
        const auto includesChannel = [&](const FrameCheck& check, std::size_t channel) {
            return scope != -1 || selectedAddresses.contains(QString::fromStdString(check.addresses.at(channel)));
        };
        std::vector<std::size_t> voltageOrder;
        for (std::size_t index = 0; index < checks.size(); ++index) {
            if (inScope(checks[index]) && !checks[index].voltagePointRequirement.empty()) voltageOrder.push_back(index);
        }
        // Внутри ЯГР-3 сохраняем порядок проверенного стендового маршрута:
        // ББ СУ, ББ ПР, затем ПОС. Готовность питания проверяется при запуске точки.
        std::stable_partition(voltageOrder.begin(), voltageOrder.end(),
            [this](std::size_t index) {
                return usesAutomaticVoltage(index) && checks[index].number != 1;
            });
        // Сначала полностью ЯГР-3, затем ЯГР-4. Внутри ячейки сохраняем порядок выше.
        std::stable_partition(voltageOrder.begin(), voltageOrder.end(), [&](std::size_t index) {
            return checks[index].cell == "ЯГР1";
        });
        for (const auto index : voltageOrder) {
            const auto& check = checks[index];
            const auto& targets = !simulation && !check.hardwarePointTargets.empty()
                ? check.hardwarePointTargets : check.pointTargets;
            for (std::size_t channel = 0; channel < check.addresses.size(); ++channel) {
                if (!includesChannel(check, channel)) continue;
                const auto& name = check.channelNames.empty() ? check.title : check.channelNames[channel];
                const std::size_t passes = targets.empty() ? 1 : targets.size();
                for (std::size_t point = 0; point < passes; ++point) {
                    const bool targeted = !targets.empty();
                    const auto title = targeted
                        ? QStringLiteral("%1 · %2 В")
                            .arg(QString::fromStdString(name))
                            .arg(targets[point], 0, 'f', 1)
                        : QStringLiteral("%1 · сравнение с В7").arg(QString::fromStdString(name));
                    run.steps.push_back({
                        QStringLiteral("row_%1_%2_point_%3").arg(check.number).arg(channel + 1)
                            .arg(point + 1).toStdString(), title.toStdString(), check.voltagePointRequirement});
                    run.steps.back().equipmentGroup = equipmentGroup(check);
                    voltagePoints.emplace_back(index, channel);
                    pointTargets.push_back(targeted ? std::optional<double>(targets[point])
                                                    : std::nullopt);
                    digitalExpectations.push_back(-1);
                }
            }
        }

        // Для дискретного входа формируем по шагу на состояние 0 и 1.
        // Оператор готовит вход, затем программа захватывает свежие группы M16.
        for (std::size_t index = 0; index < checks.size(); ++index) {
            const auto& check = checks[index];
            if (check.bits != 1 || !inScope(check)) continue;
            for (std::size_t channel = 0; channel < check.addresses.size(); ++channel) {
                if (!includesChannel(check, channel)) continue;
                const auto& name = check.channelNames.empty() ? check.title : check.channelNames[channel];
                for (int state = 0; state <= 1; ++state) {
                    run.steps.push_back({
                        QStringLiteral("bit_%1_%2_%3").arg(check.number).arg(channel + 1).arg(state).toStdString(),
                        QStringLiteral("%1 · состояние %2")
                            .arg(QString::fromStdString(name)).arg(state).toStdString(),
                        check.requirement});
                    run.steps.back().equipmentGroup = equipmentGroup(check);
                    voltagePoints.emplace_back(index, channel);
                    pointTargets.push_back(std::nullopt);
                    digitalExpectations.push_back(state);
                }
            }
        }

        if (powerLimitsRun) {
            run.steps.push_back({"power_low", "Нижняя граница питания · 24 В", "3.2.1.2"});
            run.steps.push_back({"power_high", "Верхняя граница питания · 35 В", "3.2.1.2"});
            run.steps[3].equipmentGroup = run.steps[4].equipmentGroup = "Границы питания";
        }

        // Временная запись пропуска ЯСМ для сценария, начинающегося с RS-485.
        if (skipYasm && !yasmMode) {
            run.steps.push_back({"yasm", "ЯСМ · проверка пропущена", "3.2.1.12.1"});
            auto& skipped = run.steps.back();
            skipped.equipmentGroup = "ЯСМ";
            skipped.verdict = RunVerdict::Incomplete;
            skipped.operatorSkipped = true;
            skipped.message = "ЯСМ временно пропущена по настройке scenario.skip_yasm. Проверка не выполнена.";
        }

        manchesterStage = -1;
        if (needsManchester) {
            const auto manchester = std::find_if(checks.begin(), checks.end(), [](const auto& check) {
                return check.number == 13;
            });
            if (manchester == checks.end()) {
                standPowerLock.reset();
                page->flow()->setEquipmentStatus(QStringLiteral("Конфигурация"), false,
                    QStringLiteral("В настройках отсутствует подпункт «Манчестер»."));
                return;
            }
            manchesterStage = static_cast<int>(run.steps.size());
            run.steps.push_back({"yasm", "Манчестер", manchester->requirement});
            run.steps.back().equipmentGroup = "ЯСМ";
        }

        // Проверяем запись первого протокола перед активацией оборудования.
        // При недоступном каталоге результатов испытание не запускается.
        QString saveError;
        if (!persistRun(&saveError)) {
            standPowerLock.reset();
            page->flow()->setEquipmentStatus(QStringLiteral("Подключение"), false,
                QStringLiteral("Не удалось открыть историю результатов БРП. %1").arg(saveError));
            return;
        }
        currentStage = 0;
        powerOffRecorded = true;
        waitingForPoint = false;
        pendingDecision = false;
        equipmentFaultPaused = false;
        forcedOkActive = false;
        page->beginRun(run);
        if (needsManchester) page->setYasmCountersVisible(true);
        powerMonitor.start(1000);
        page->setStage(0, QString::fromStdString(run.steps.front().title),
            yasmMode ? QStringLiteral("Последовательность ЯСМ в M16P1A22")
                     : QStringLiteral("Счётчик RS-485 · два периода 0–1023"),
            QStringLiteral("код"), QStringLiteral("Орбита M16"));
        setProgress(QStringLiteral("Подготовка питания БРП."));
        if (simulation) {
            simulatedPowerActive = true;
            samplePower();
            if (recordPower("POWER_ON", QStringLiteral("Имитация включения питания БРП."), RunVerdict::Ok))
                startFormalInterface();
            else
                endSession(QStringLiteral("Не удалось сохранить состояние питания БРП."), RunVerdict::Error);
            return;
        }
        const auto powerAction = runPowerProfile->external
            ? QStringLiteral("Запрошен замер уже включённого генератора питания.")
            : QStringLiteral("Запрошена подготовка выхода АКИП.");
        if (!recordPower("POWER_PREPARE", powerAction, RunVerdict::NotRun)) {
            endSession(QStringLiteral("Не удалось сохранить запрос на подготовку питания БРП."), RunVerdict::Error);
            return;
        }
        if (!runPowerProfile->external) {
            try {
                rememberPendingPowerOff(runPowerProfile->device);
            } catch (const std::exception& error) {
                endSession(QString::fromUtf8(error.what()), RunVerdict::Error);
                return;
            }
        }
        cancelPower.store(false);
        auto* watcher = new QFutureWatcher<PowerStartResult>(&window);
        powerWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
            auto result = watcher->result();
            powerWatcher = nullptr;
            watcher->deleteLater();
            if (result.needsOff) poweredDevice = runPowerProfile->device;
            else if (!runPowerProfile->external) {
                // До первой команды изменения выхода ошибка не оставляет
                // обязательства отключения.
                try {
                    clearPendingPowerOff(runPowerProfile->device);
                } catch (const std::exception& error) {
                    result.error = QString::fromUtf8(error.what());
                }
            }
            if (cancelPower.load()) {
                if (result.needsOff) recordPower("POWER_ON",
                    QStringLiteral("Подготовка питания прервана. Выход АКИП будет отключён."), RunVerdict::Aborted);
                endSession(cancelPowerMessage, RunVerdict::Aborted);
                if (closeWhenStopped && !stoppingStream) {
                    closeWhenStopped = false;
                    QMetaObject::invokeMethod(&window, [this] { window.close(); }, Qt::QueuedConnection);
                }
            } else if (!result.error.isEmpty()) {
                const auto message = QStringLiteral("Ошибка питания АКИП: %1").arg(result.error);
                recordPower("POWER_ON", message, RunVerdict::Error);
                endSession(message, RunVerdict::Error);
            } else {
                const auto message = QStringLiteral("АКИП подтвердил выход. Измерено %1 В, %2 А.")
                    .arg(result.state.measuredVoltageV, 0, 'f', 3)
                    .arg(result.state.measuredCurrentA, 0, 'f', 3);
                page->appendPowerSample(result.state, std::nullopt);
                const auto event = runPowerProfile->external ? "POWER_EXTERNAL" : "POWER_ON";
                if (recordPower(event, message, RunVerdict::Ok)) startFormalInterface();
                else endSession(QStringLiteral("Не удалось сохранить состояние питания БРП."), RunVerdict::Error);
            }
        });
        watcher->setFuture(QtConcurrent::run([profile = *runPowerProfile, cancel = &cancelPower] {
            return startBrpPower(profile, *cancel);
        }));
    }

    void startFormalInterface()
    {
        setProgress(QStringLiteral("Ожидание тестовой последовательности в кадре M16."));
        startInterface();
        if (formalInterfaceMode() == 1 && skipYasm
            && bridge && currentStage == 0) {
            const auto detail = QStringLiteral("ЯСМ временно пропущена по настройке scenario.skip_yasm. Проверка не выполнена.");
            gatePassed = true;
            if (!recordStage(RunVerdict::Incomplete, detail, {}, true)) {
                endSession(QStringLiteral("Не удалось сохранить пропуск проверки ЯСМ."), RunVerdict::Error, true);
                return;
            }
            appendLog(detail);
            advanceStage();
        }
    }

    void samplePower()
    {
        if (currentStage < 0 || stoppingStream || checkingRecovery || powerTelemetryWatcher
            || analogWatcher || powerWatcher || bbPrBusy || preparingIsd || pointActive
            || meterBusy || probing || !counterTransmissionStopped()) return;
        if (simulation) {
            if (!simulatedPowerActive) return;
            tu::hardware::PowerState main;
            main.measuredVoltageV = powerLimitsRun && powerLimitPhase == PowerLimitPhase::Holding
                ? powerLimitTarget() : powerLimitNominalV;
            main.measuredCurrentA = 0.4;
            main.outputEnabled = true;
            page->appendPowerSample(main, tu::hardware::PowerState{});
            observePowerLimitReading(main, {});
            return;
        }
        // Не открываем второй сеанс COM, пока приборами владеет проверка.
        const YAML::Node profile = discoveredStand;
        if (!profile.IsMap() || !profile["akip"]) return;
        auto* watcher = new QFutureWatcher<PowerTelemetry>(&window);
        powerTelemetryWatcher = watcher;
        const auto sampleEpoch = powerSampleEpoch;
        QObject::connect(watcher, &QFutureWatcher<PowerTelemetry>::finished, &window, [this, watcher, sampleEpoch] {
            const auto sample = watcher->result();
            powerTelemetryWatcher = nullptr;
            watcher->deleteLater();
            if (currentStage < 0 || stoppingStream || checkingRecovery || pointActive || powerWatcher
                || sampleEpoch != powerSampleEpoch) return;
            if (sample.values[0]) lastMainPowerSample = sample.values[0];
            observePowerLimitReading(sample.values[0], sample.errors[0]);
            page->appendPowerSample(sample.values[0], sample.values[1], sample.errors[0], sample.errors[1]);
        });
        watcher->setFuture(QtConcurrent::run([profile, rs485 = selectedPort()] {
            return readPowerTelemetry(profile, rs485);
        }));
    }

    bool recordStageEvent(const char* action, const QString& message)
    {
        const auto& step = run.steps[currentStage];
        const tu::RunEvent event{std::chrono::system_clock::now(), step.nodeId, action,
            message.toStdString(), step.verdict};
        run.events.push_back(event);
        if (persistRun()) {
            page->appendRunEvent(event);
            return true;
        }
        run.events.pop_back();
        endSession(QStringLiteral("Не удалось сохранить событие прогона."), RunVerdict::Error);
        return false;
    }

    bool recordPower(const char* action, const QString& message, RunVerdict result)
    {
        const tu::RunEvent event{std::chrono::system_clock::now(), "akip", action, message.toStdString(), result};
        run.events.push_back(event);
        page->appendRunEvent(event);
        appendLog(message);
        return persistRun();
    }

    bool pointCanStart() const
    {
        return adcRecovery == AdcRecovery::Idle && !stageAwaitingFifo && waitingForPoint && gatePassed && (simulation || (isdReady && runPowerProfile
            && (runPowerProfile->external || poweredDevice.has_value())))
            && !pointActive && !meterBusy && !preparingIsd && !probing && !bbPrBusy && !equipmentFaultPaused;
    }

    bool usesAutomaticVoltage(std::size_t check) const
    {
        // Этот признак нужен и при построении списка, пока основной АКИП ещё выключен.
        if (simulation || !checks.at(check).automaticVoltage || !runPowerProfile
            || !discoveredStand.IsMap()) return false;
        const YAML::Node profile = discoveredStand;
        const auto stimulus = profile["stimulus_akip"];
        return stimulus && stimulus["enabled"].as<bool>(true)
            && stimulus["port"].as<std::string>("").size() != 0;
    }

    QString digitalInstruction(std::size_t check, int expected) const
    {
        const auto& instruction = checks.at(check).stateInstructions.at(static_cast<std::size_t>(expected));
        return instruction.empty()
            ? QStringLiteral("Установите состояние %1 на выбранном входе и подтвердите действие.").arg(expected)
            : QString::fromStdString(instruction);
    }

    void retryCurrentStage()
    {
        if (!recordStageEvent("OPERATOR_RETRY", QStringLiteral("Оператор повторяет текущий пункт."))) return;
        equipmentFaultPaused = pendingDecision = forcedOkActive = false;
        page->setRetryAvailable(false);
        if (currentStage == 1) {
            const auto detail = QStringLiteral("ИСД: продолжение адресных OFF с позиции %1/%2.")
                .arg(isdPreparationProgress.acknowledged + 1).arg(isdPreparationProgress.total);
            if (!recordStageEvent("ISD_PREPARE_RETRY", detail)) return;
            setProgress(detail);
            startIsdPreparation(true);
            return;
        }
        if (currentStage == 2) {
            page->setStage(2, QString::fromStdString(run.steps[2].title),
                QStringLiteral("Общий план · контроль адресов M16"), QStringLiteral("код"),
                streamMode == 0 ? QStringLiteral("RS-485 / ЯФК") : QStringLiteral("ЯСМ"));
            beginCoverage();
            return;
        }
        enterMeasurementStage();
    }

    void verifyStandAndRetryPoint()
    {
        if (simulation) {
            retryCurrentStage();
            return;
        }
        const bool dryRetry = currentStage >= 3 && static_cast<std::size_t>(currentStage - 3) < voltagePoints.size()
            && !checks.at(voltagePoints.at(currentStage - 3).first).automaticDryRelays.empty();
        checkingRecovery = true;
        page->setRetryAvailable(false);
        setProgress(dryRetry ? QStringLiteral("Проверяется связь с ИСД и отсутствие неподтверждённого OFF реле.")
            : QStringLiteral("Проверяются OFF генератора тестового напряжения и ответ В7. Подключение кабеля проверьте отдельно."));
        auto* watcher = new QFutureWatcher<MeterReading>(&window);
        const auto session = interfaceSessionId;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, session, dryRetry] {
            const auto meter = watcher->result();
            watcher->deleteLater();
            checkingRecovery = false;
            if (session != interfaceSessionId || !equipmentFaultPaused) return;
            if (meter.error.isEmpty()) {
                const auto message = dryRetry
                    ? QStringLiteral("Повтор сухого контакта: ИСД отвечает, неподтверждённых OFF нет.")
                    : QStringLiteral("Повтор: генератор тестового напряжения OFF, В7 ответил %1 В.")
                        .arg(meter.volts, 0, 'f', 3);
                if (recordStageEvent("INSTRUMENTS_RECHECKED", message)) retryCurrentStage();
            } else {
                appendLog(meter.error);
                page->setRetryAvailable(true, false);
                setProgress(QStringLiteral("Пауза. Стенд пока не готов: %1").arg(meter.error));
            }
        });
        auto lastPowerRead = powerTelemetryWatcher ? powerTelemetryWatcher->future()
                                                   : QFuture<PowerTelemetry>{};
        watcher->setFuture(QtConcurrent::run([root = root, profile = discoveredStand,
                                             rs485 = selectedPort(), host = scenarioIsdHost,
                                             lastPowerRead, dryRetry]() mutable {
            if (!dryRetry && lastPowerRead.isValid()) lastPowerRead.waitForFinished();
            try {
                if (dryRetry) {
                    if (QFile::exists(pendingDryOffPath()))
                        throw std::runtime_error("Не подтверждено OFF сухого контакта ИСД.");
                    const auto obligations = readPendingPowerOffs();
                    if (std::any_of(obligations.begin(), obligations.end(),
                        [](const PendingPowerOff& item) { return item.route.has_value(); }))
                        throw std::runtime_error("Не подтверждено OFF предыдущего активного воздействия.");
                    tu::hardware::IsdRouter isd({host.toStdString()});
                    isd.probe();
                    return MeterReading{};
                }
                verifyStimulusSupplyOff(profile, rs485);
                const auto power = loadPowerProfile(profile, rs485);
                tu::hardware::Akip1160 mainSupply(power.device, true);
                mainSupply.probe();
                const auto state = mainSupply.readOutput();
                if (power.external) requireExternalPower(power.device, state);
                else requireManagedPower(power, state);
                return readMeter(root);
            } catch (const std::exception& error) {
                return MeterReading{0.0, QString::fromUtf8(error.what())};
            }
        }));
    }

    void setProgress(const QString& detail)
    {
        stageProgress = detail;
        updateScenario();
    }

    void updateScenario()
    {
        const bool idle = adcRecovery == AdcRecovery::Idle && !stageAwaitingFifo;
        const bool canPulse = idle && !powerLimitsRun && !atManchesterStage() && currentStage >= 3 && !pendingDecision && !equipmentFaultPaused && (simulation || isdReady)
            && !bbPrBusy && !pointActive && !meterBusy && !coverageActive && !reading
            && !preparingIsd && !probing;
        page->setBbPrSignalAvailable(canPulse);
        if (currentStage >= 0)
            page->setProgress(powerLimitsRun && currentStage >= 3 ? QString{} : stageProgress,
                pointCanStart(), idle && !powerLimitsRun && !atManchesterStage() && currentStage >= 3 && !pendingDecision && !forcedOkActive);
    }

    bool persistRun(QString* failure = nullptr)
    {
        try {
            writeTuProgress(run);
            return true;
        } catch (const std::exception& error) {
            if (failure) *failure = QString::fromUtf8(error.what());
            appendLog(QStringLiteral("ОШИБКА СОХРАНЕНИЯ РЕЗУЛЬТАТОВ: %1")
                .arg(QString::fromUtf8(error.what())));
            return false;
        }
    }

    bool recordStage(RunVerdict result, const QString& detail,
                     std::vector<tu::MeasurementResult> measurements = {}, bool skipped = false)
    {
        auto& step = run.steps[currentStage];
        tu::StepRunResult attempt;
        attempt.nodeId = step.nodeId + ".attempt_" + std::to_string(step.children.size() + 1);
        attempt.title = "Попытка " + std::to_string(step.children.size() + 1);
        attempt.tuRequirement = step.tuRequirement;
        attempt.verdict = result; // Сохраняем фактический вердикт до решения оператора.
        attempt.message = detail.toStdString();
        attempt.measurements = measurements;
        step.children.push_back(std::move(attempt));
        step.forcedOk = forcedOkActive && (result == RunVerdict::Fail || result == RunVerdict::Ok);
        step.verdict = step.forcedOk ? RunVerdict::Ok : result;
        step.message = detail.toStdString();
        if (step.forcedOk)
            step.message += " [ПРИНУДИТЕЛЬНЫЙ ОК; фактические измерения сохранены]";
        step.measurements = std::move(measurements);
        step.operatorSkipped = skipped;
        const tu::RunEvent event{std::chrono::system_clock::now(), step.nodeId,
            "FINISH", step.message, step.verdict};
        run.events.push_back(event);
        page->setStageResult(currentStage, step);
        page->appendRunEvent(event);
        return persistRun();
    }

    void advanceStage()
    {
        ++currentStage;
        if (static_cast<std::size_t>(currentStage) < run.steps.size()
            && run.steps[currentStage].nodeId == "yasm" && run.steps[currentStage].operatorSkipped)
            ++currentStage;
        forcedOkActive = false;
        pendingDecision = false;
        page->setRetryAvailable(false);
        if (static_cast<std::size_t>(currentStage) == run.steps.size()) {
            currentStage = -1;
            endSession(QStringLiteral("Сбор кадров завершён."));
            finishScenario();
        } else if (atManchesterStage()) {
            startManchesterStage();
        } else if (currentStage == 1) {
            page->setYasmCountersVisible(false);
            page->setStage(currentStage, QStringLiteral("Подготовка стенда · ИСД OFF"),
                QStringLiteral("Общий план · телеметрия во время сброса ИСД"), QStringLiteral("код"),
                streamMode == 0 ? QStringLiteral("RS-485 / ЯФК") : QStringLiteral("ЯСМ"));
            // A new test run is not a new ISD session. Reuse the confirmed
            // baseline only for the same controller and configuration.
            bool reuse = false;
            if (!simulation) {
                try {
                    reuse = preparedIsdState.matches(scenarioIsdHost.toStdString(), isdBaseline(discoveredStand));
                } catch (...) {
                    // Invalid/missing baseline is handled by the preparation worker.
                    reuse = false;
                }
            }
            if (reuse) {
                isdReady = true;
                const auto detail = QStringLiteral("ИСД: повторно используется подтверждённое состояние OFF реле и ЦАП. Сброс не требуется.");
                if (!recordStageEvent("ISD_PREPARE_REUSED", detail)) return;
                appendLog(detail);
                completeStage(RunVerdict::Ok, detail);
                return;
            }
            const auto detail = QStringLiteral("Сброс ИСД. Ожидание подтверждений OFF реле и ЦАП.");
            if (!recordStageEvent("ISD_PREPARE", detail)) return;
            setProgress(detail);
            if (simulation)
                completeStage(RunVerdict::Ok, QStringLiteral("Имитация подготовки ИСД."));
            else
                startIsdPreparation();
        } else if (currentStage == 2) {
            page->setStage(2, QString::fromStdString(run.steps[2].title),
                QStringLiteral("Общий план · контроль адресов M16"), QStringLiteral("код"),
                streamMode == 0 ? QStringLiteral("RS-485 / ЯФК") : QStringLiteral("ЯСМ"));
            beginCoverage();
        } else if (powerLimitsRun) {
            page->setStage(currentStage, QString::fromStdString(run.steps[currentStage].title), {});
            powerLimitOutcome.clear();
            powerLimitPassed = false;
            setPowerLimitVoltage(false);
        } else {
            enterMeasurementStage();
        }
    }

    double powerLimitTarget() const
    {
        return currentStage == 3 ? powerLimitLowV : powerLimitHighV;
    }

    void setPowerLimitVoltage(bool restore)
    {
        const double volts = restore ? powerLimitNominalV : powerLimitTarget();
        if (!recordStageEvent(restore ? "POWER_RETURN_NOMINAL" : "POWER_LIMIT_SET",
                QStringLiteral("Уставка питания %1 В.").arg(volts))) return;
        powerLimitPhase = PowerLimitPhase::Adjusting;
        ++powerSampleEpoch;
        powerLimitReadingError.clear();
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            powerFrames.reset();
        }
        setProgress({});
        page->setPowerLimitStatus(restore ? QStringLiteral("Возврат к 27 В")
                                          : QStringLiteral("Установка %1 В").arg(volts),
                                  QStringLiteral("Ожидание подтверждения фактического напряжения"));

        auto* watcher = new QFutureWatcher<PowerStartResult>(&window);
        powerWatcher = watcher;
        cancelPower.store(false);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, restore] {
            const auto result = watcher->result();
            powerWatcher = nullptr;
            watcher->deleteLater();
            if (auto stop = std::exchange(powerLimitStop, std::nullopt)) {
                endSession(stop->message, stop->verdict, stop->stageAlreadyRecorded);
                return;
            }
            if (adcRecovery == AdcRecovery::RestoringPower) {
                if (!result.error.isEmpty()) {
                    endSession(QStringLiteral("После переполнения АКИП не подтвердил 27 В: %1").arg(result.error));
                    return;
                }
                lastMainPowerSample = result.state;
                page->setMainPowerSample(result.state);
                resumeAdcPoint();
                return;
            }
            if (!result.error.isEmpty()) {
                const auto reason = QStringLiteral("Питание АКИП: %1").arg(result.error);
                if (restore) endSession(powerLimitOutcome + QStringLiteral(" Возврат на 27 В не подтверждён. ") + reason);
                else {
                    powerLimitOutcome = reason;
                    setPowerLimitVoltage(true);
                }
                return;
            }
            if (recoverAdcOverrun()) return;
            // Граница отсчётов берётся после аппаратного подтверждения напряжения.
            // Уже накопленные кадры не засчитываются ни на границе, ни после возврата.
            bool observing = false;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                const auto fence = simulation ? std::optional<uint64_t>(0)
                    : source ? source->freshSampleFence() : std::nullopt;
                if (fence) {
                    powerFrames.emplace();
                    powerFrames->fence = *fence;
                    observing = true;
                }
            }
            if (!observing) {
                if (restore) endSession(QStringLiteral("После возврата на 27 В не удалось начать свежий захват M16."));
                else {
                    powerLimitOutcome = QStringLiteral("Нет границы свежего захвата M16 на %1 В.").arg(powerLimitTarget());
                    setPowerLimitVoltage(true);
                }
                return;
            }
            if (!restore) powerLimitMeasuredV = result.state.measuredVoltageV;
            lastMainPowerSample = result.state;
            page->setMainPowerSample(result.state);
            powerLimitClock.start();
            powerLimitPhase = restore ? PowerLimitPhase::Recovering : PowerLimitPhase::Holding;
            updatePowerLimit();
        });
        auto lastPoll = powerTelemetryWatcher ? powerTelemetryWatcher->future() : QFuture<PowerTelemetry>{};
        watcher->setFuture(QtConcurrent::run([this, profile = *runPowerProfile, lastPoll, volts]() mutable {
            if (lastPoll.isValid()) lastPoll.waitForFinished();
            if (!simulation) return adjustBrpPower(profile, volts, cancelPower);
            PowerStartResult simulated;
            simulated.state.measuredVoltageV = volts;
            simulated.state.measuredCurrentA = 0.4;
            simulated.state.outputEnabled = true;
            return simulated;
        }));
    }

    void observePowerLimitReading(const std::optional<tu::hardware::PowerState>& state, const QString& error)
    {
        const bool holding = powerLimitPhase == PowerLimitPhase::Holding;
        if (!holding && powerLimitPhase != PowerLimitPhase::Recovering) return;
        auto profile = *runPowerProfile;
        profile.voltage = holding ? powerLimitTarget() : powerLimitNominalV;
        if (!state || !meetsManagedPower(profile, *state)) {
            powerLimitReadingError = !error.isEmpty() ? error
                : state && state->outputEnabled
                    ? QStringLiteral("выход АКИП вышел из окна, измерено %1 В").arg(state->measuredVoltageV, 0, 'f', 3)
                    : QStringLiteral("нет подтверждения включённого выхода АКИП");
        }
        if (holding && state) powerLimitMeasuredV = state->measuredVoltageV;
    }

    void updatePowerLimit()
    {
        const bool holding = powerLimitPhase == PowerLimitPhase::Holding;
        if (!holding && powerLimitPhase != PowerLimitPhase::Recovering) return;
        const auto elapsed = powerLimitClock.elapsed();
        const auto duration = holding ? powerLimitHoldMs : currentStage == 3 ? powerLimitIntermissionMs : 0;
        const auto remaining = std::max<qint64>(0, duration - elapsed);
        PowerLimitFrames frames;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            if (!powerFrames) return;
            frames = *powerFrames;
        }
        const bool fresh = frames.groups && std::chrono::steady_clock::now() - frames.last < std::chrono::seconds(1);
        const bool hasM16 = fresh && frames.seenCompleteWindow && frames.lastWindowHealthy;
        const auto receiveText = hasM16 ? QStringLiteral("M16 поступает") : QStringLiteral("ожидание свежих кадров M16");
        const auto phase = holding ? QStringLiteral("Выдержка · %1 В").arg(powerLimitTarget())
                                   : QStringLiteral("Штатные 27 В");
        const auto detail = remaining ? QStringLiteral("Осталось %1 с · %2").arg((remaining + 999) / 1000).arg(receiveText)
                                      : receiveText;
        page->setPowerLimitStatus(phase, detail);

        if (holding) {
            if (remaining > 0 && powerLimitReadingError.isEmpty()) return;
            powerLimitOutcome = QStringLiteral("Уставка %1 В, фактически %2 В. Выдержка %3 с. ")
                .arg(powerLimitTarget()).arg(powerLimitMeasuredV, 0, 'f', 3)
                .arg(double(std::min(elapsed, duration)) / 1000.0, 0, 'f', 1);
            powerLimitPassed = powerLimitReadingError.isEmpty() && hasM16 && frames.windowsHealthy;
            powerLimitOutcome += powerLimitPassed ? QStringLiteral("M16 подтверждён на границе.")
                : !powerLimitReadingError.isEmpty() ? QStringLiteral("Питание не подтверждено: %1.").arg(powerLimitReadingError)
                : QStringLiteral("Поток M16 на границе не подтверждён.");
            setPowerLimitVoltage(true);
            return;
        }

        if (!powerLimitReadingError.isEmpty()) {
            endSession(powerLimitOutcome + QStringLiteral(" Штатное питание не подтверждено: %1.").arg(powerLimitReadingError));
            return;
        }
        if (!remaining && hasM16) {
            powerLimitPhase = PowerLimitPhase::Idle;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                powerFrames.reset();
            }
            completeStage(powerLimitPassed ? RunVerdict::Ok : RunVerdict::Fail,
                powerLimitOutcome + QStringLiteral(" После возврата на 27 В получены свежие кадры M16."),
                {}, false, true);
        } else if (elapsed >= powerLimitRecoveryTimeoutMs) {
            endSession(powerLimitOutcome + QStringLiteral(" После возврата на 27 В свежие кадры M16 не подтверждены."),
                       RunVerdict::Fail);
        }
    }

    void enterMeasurementStage()
    {
        const auto index = currentStage - 3;
        const auto [check, channel] = voltagePoints.at(index);
        const auto& target = pointTargets.at(index);
        const int expected = digitalExpectations.at(index);
        const bool automatic = target && usesAutomaticVoltage(check);
        const auto& step = run.steps[currentStage];
        const auto& scale = checks[check].scale;
        page->setStage(currentStage, QString::fromStdString(step.title),
            QString::fromStdString(checks[check].addresses.at(channel)),
            expected < 0 ? QStringLiteral("В") : QStringLiteral("бит"),
            expected < 0 ? QStringLiteral("ЯГР мин., В") : QStringLiteral("M16 мин."),
            expected < 0 ? QStringLiteral("ЯГР макс., В") : QStringLiteral("M16 макс."),
            automatic && automaticMeasurementShown,
            scale ? std::optional(std::pair{scale->minVolts, scale->maxVolts}) : std::nullopt);
        if (expected >= 0) {
            const auto& input = checks[check];
            const auto stimulus = input.commandStimulus ? input.commandStimulus : input.pnaStimulus;
            page->setDiscreteExpectation(expected, stimulus
                ? std::optional(stimulus->target(static_cast<unsigned>(expected))) : std::nullopt);
        }
        renderLiveTrend();
        waitingForPoint = true;
        if (!simulation && expected >= 0 && (checks[check].pnaStimulus || checks[check].commandStimulus)) {
            if (!pointCanStart()) {
                endSession(QStringLiteral("Нет готовности перед проверкой ПНА."), RunVerdict::Error);
                return;
            }
            waitingForPoint = false;
            startAutomaticDiscreteVoltagePoint(check, channel, static_cast<unsigned>(expected));
            return;
        }
        if (!simulation && expected >= 0 && !checks[check].automaticDryRelays.empty()) {
            const auto relay = checks[check].automaticDryRelays.at(channel);
            if (!relay) {
                waitingForPoint = false;
                completeStage(RunVerdict::Incomplete, QStringLiteral("Для %1 в профиле отсутствует реле ИСД.")
                    .arg(QString::fromStdString(step.title)));
                return;
            }
            if (!pointCanStart()) {
                endSession(QStringLiteral("Нет готовности перед проверкой сухого контакта."), RunVerdict::Error);
                return;
            }
            waitingForPoint = false;
            startAutomaticDryPoint(check, channel, standDryRelay(relay, swapRunServiceContacts),
                static_cast<unsigned>(expected));
            return;
        }
        if (automatic) {
            if (!pointCanStart()) {
                endSession(QStringLiteral("Стенд потерял готовность перед автоматической точкой."), RunVerdict::Error);
                return;
            }
            waitingForPoint = false;
            startAutomaticVoltagePoint(check, channel, *target);
            return;
        }
        page->setPointActionText(QStringLiteral("Действие выполнено · измерить"));
        if (expected >= 0) {
            setProgress(digitalInstruction(check, expected));
        } else if (target) {
            setProgress(QStringLiteral("Подайте %1 В на выбранный вход и подключите В7 к точке замера.")
                .arg(*target, 0, 'f', 2));
        } else {
            setProgress(QStringLiteral("Подайте стабильное напряжение на выбранный вход и подключите В7 к точке замера."));
        }
    }

    void completeStage(RunVerdict result, const QString& detail,
                       std::vector<tu::MeasurementResult> measurements = {}, bool skipped = false,
                       bool continueAfterFail = false)
    {
        if (recoverAdcOverrun()) return;
        if (!simulation && source && (result == RunVerdict::Ok || result == RunVerdict::Fail)) {
            stageAwaitingFifo = PendingStage{result, detail, std::move(measurements), skipped, continueAfterFail};
            source->requestFifoCheck();
            setProgress(QStringLiteral("Проверяется целостность захвата Е20-10."));
            return;
        }
        commitStage(result, detail, std::move(measurements), skipped, continueAfterFail);
    }

    void commitStage(RunVerdict result, const QString& detail, std::vector<tu::MeasurementResult> measurements,
                     bool skipped, bool continueAfterFail)
    {
        if (currentStage < 2 && result != RunVerdict::Ok
            && !(currentStage == 0 && page->flow()->yasmCounterSelected()
                 && (result == RunVerdict::Fail || result == RunVerdict::Incomplete))) {
            endSession(detail, result);
            return;
        }
        if (!recordStage(result, detail, std::move(measurements), skipped)) {
            endSession(QStringLiteral("Не удалось сохранить результат этапа."), RunVerdict::Error, true);
            return;
        }
        if (currentStage >= 2 && result == RunVerdict::Fail
            && !run.steps[currentStage].forcedOk && !continueAfterFail) {
            pendingDecision = true;
            waitingForPoint = false;
            page->setRetryAvailable(true);
            setProgress(QStringLiteral("НЕ НОРМА: повторите пункт или продолжите с отказом."));
            return;
        }
        // Ошибка стенда блокирует принудительный ОК.
        if (currentStage >= 2 && result == RunVerdict::Error) {
            // Основное управляемое питание может оставаться включённым только
            // если снятие активного воздействия подтверждено и его запись OFF удалена.
            bool stimulusSafe = simulation;
            if (!simulation) {
                try {
                    const auto pending = readPendingPowerOffs();
                    stimulusSafe = std::none_of(pending.begin(), pending.end(), [](const auto& p) {
                        return p.route.has_value();
                    });
                } catch (...) { stimulusSafe = false; }
            }
            if (currentStage >= 3 && stimulusSafe && (simulation || (runPowerProfile
                && (runPowerProfile->external || poweredDevice.has_value())))) {
                pendingDecision = equipmentFaultPaused = true;
                waitingForPoint = false;
                forcedOkActive = false;
                page->setRetryAvailable(true, false);
                setProgress(QStringLiteral("Пауза. %1 Устраните указанную причину, затем повторите проверку стенда.")
                    .arg(detail));
                return;
            }
            endSession(detail, RunVerdict::Error, true);
            return;
        }
        advanceStage();
    }

    void measureStage()
    {
        if (!pointCanStart()) return;
        const auto [check, channel] = voltagePoints[currentStage - 3];
        if (!simulation
            && !recordStageEvent("OPERATOR_ACTION_CONFIRMED",
                QStringLiteral("Оператор подтвердил подготовку. %1").arg(stageProgress)))
            return;
        waitingForPoint = false;
        const int expectedBit = digitalExpectations[currentStage - 3];
        if (expectedBit < 0) page->startVoltagePlot();
        setProgress(expectedBit < 0 ? QStringLiteral("Считываются В7 и кадр M16.")
                                   : QStringLiteral("Проверяется состояние дискретного входа M16."));
        beginPoint(check, channel, expectedBit < 0 ? 0u : static_cast<unsigned>(expectedBit));
    }

    void startAutomaticDiscreteVoltagePoint(std::size_t check, std::size_t channel, unsigned expected)
    {
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            activeCheck = check;
            activeChannel = channel;
            simulatedVoltagePoint.reset();
            minimumTrace.clear();
            maximumTrace.clear();
            traceInterruptions.clear();
            traceSeconds.clear();
        }
        const auto spec = checks.at(check).pnaStimulus ? *checks.at(check).pnaStimulus : *checks.at(check).commandStimulus;
        const auto signalName = QString::fromStdString(checks.at(check).title);
        const auto route = checks.at(check).relayRoutes.at(channel);
        pointActive = true;
        ++pointId;
        const auto id = pointId;
        cancelAnalog.store(false);
        setProgress(QStringLiteral("%1: автоматическое состояние %2, уставка %3 В.").arg(signalName).arg(expected).arg(spec.target(expected)));
        auto* watcher = new QFutureWatcher<DrivenAnalogResult>(&window);
        analogWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
            [this, watcher, expected, spec, signalName] {
                const auto result = watcher->result();
                analogWatcher = nullptr;
                watcher->deleteLater();
                const auto stopRequest = std::exchange(analogStop, std::nullopt);
                if (result.cleanupPending) {
                    invalidateIsdPreparation();
                    closeWhenStopped = false;
                    endSession(QStringLiteral("%1: снятие воздействия не подтверждено. %2").arg(signalName, result.error), RunVerdict::Error);
                    return;
                }
                if (stopRequest) {
                    endSession(stopRequest->message, stopRequest->verdict, stopRequest->stageAlreadyRecorded);
                    return;
                }
                showCapturedPointTrace();
                if (result.codes.linkOutage && result.cleanupConfirmed && result.error.isEmpty()) {
                    finishPoint(pointName() + QStringLiteral(" Обрыв связи: все слова канала за 50 циклов M16 — заполнители 0x02AA."), RunVerdict::Fail);
                    return;
                }
                if (!result.error.isEmpty() || !result.cleanupConfirmed || result.codes.incomplete
                    || !result.before || !result.after || !result.codes.count) {
                    QString acquisition;
#if BRP_ENABLE_MANUAL_TESTS
                    acquisition = acquisitionDetail(result.codes);
                    const auto path = saveAnalogDiagnostic(result.codes, checks.at(activeCheck), activeChannel,
                        result.before, result.after, result.stimulus, spec.target(expected), result.cleanupConfirmed,
                        QStringLiteral("discrete_voltage_incomplete"));
                    if (!path.isEmpty()) acquisition += QStringLiteral(" Выборка: %1.").arg(path);
#endif
                    finishPoint(pointName() + QStringLiteral(" %1: измерение не завершено. %2").arg(signalName, result.error)
                        + receivedVoltages(result) + acquisition, RunVerdict::Error);
                    return;
                }
                const bool voltageOk = spec.voltageMatches(expected, *result.before)
                    && spec.voltageMatches(expected, *result.after);
                const bool bitOk = result.codes.matches(expected, expected);
                tu::MeasurementResult value;
                value.parameterKey = checks.at(activeCheck).addresses.at(activeChannel);
                value.title = "Состояние дискретного входа";
                value.reference = value.lowerLimit = value.upperLimit = expected;
                value.measured = result.codes.minimum;
                value.unit = "бит";
                value.verdict = voltageOk ? (bitOk ? RunVerdict::Ok : RunVerdict::Fail) : RunVerdict::Incomplete;
                value.attributes = {{"min", std::to_string(result.codes.minimum)}, {"max", std::to_string(result.codes.maximum)},
                    {"samples", std::to_string(result.codes.count)}, {"target_v", std::to_string(spec.target(expected))},
                    {"v7_before_v", std::to_string(*result.before)}, {"v7_after_v", std::to_string(*result.after)},
                    {"verification_scope", "functional"}, {"input_current_verified", "no"},
                    {"stimulus_on_confirmed", "yes"}, {"route_off_confirmed", "yes"}};
#if BRP_ENABLE_MANUAL_TESTS
                addAcquisitionAttributes(value.attributes, result.codes);
                const auto diagnosticPath = saveAnalogDiagnostic(result.codes, checks.at(activeCheck), activeChannel,
                    result.before, result.after, result.stimulus, spec.target(expected), result.cleanupConfirmed,
                    QStringLiteral("discrete_voltage"));
                if (!diagnosticPath.isEmpty()) value.attributes["diagnostic_csv"] = diagnosticPath.toStdString();
#endif
                const auto verdict = !voltageOk ? RunVerdict::Error
                    : !bitOk ? RunVerdict::Fail : RunVerdict::Ok;
                const auto detail = pointName()
                    + QStringLiteral(" Функциональная проверка: %1 отсч., состояния %2–%3, ожидалось %4. В7 %5 В. "
                                     "%6. Ток входа отдельно не измерялся. OFF подтверждён.")
                        .arg(result.codes.count).arg(result.codes.minimum).arg(result.codes.maximum).arg(expected)
                        .arg(*result.before, 0, 'f', 3)
                        .arg(voltageOk ? (bitOk ? QStringLiteral("Бит совпал") : QStringLiteral("Бит не совпал"))
                            : QStringLiteral("Напряжение вне диапазона"));
                finishPoint(detail
#if BRP_ENABLE_MANUAL_TESTS
                    + acquisitionDetail(result.codes)
#endif
                    , verdict, {std::move(value)});
            });
        auto previousPoll = powerTelemetryWatcher ? powerTelemetryWatcher->future() : QFuture<PowerTelemetry>{};
        watcher->setFuture(QtConcurrent::run([this, profile = discoveredStand, host = scenarioIsdHost,
            rs485 = selectedPort(), previousPoll, route, spec, expected, id, signalName]() mutable {
            if (previousPoll.isValid()) previousPoll.waitForFinished();
            return driveDiscreteVoltagePoint(root, profile, host, rs485, route, spec, expected, signalName, cancelAnalog, [this] {
                beginFrameCapture();
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lock(dataMutex);
                        if (cancelAnalog.load() || groupGap || captureTimedOut() || captureComplete()) {
                            reading = false;
                            return captureResult(!cancelAnalog.load() && !groupGap && captureComplete());
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }, [this, id](const QString& phase) {
                QMetaObject::invokeMethod(&window, [this, id, phase] {
                    if (analogWatcher && id == pointId && !analogStop) setProgress(phase);
                }, Qt::QueuedConnection);
            }, [this, id](double value) {
                queueLiveMeter(id, value);
            });
        }));
    }

    void startAutomaticDryPoint(std::size_t check, std::size_t channel, unsigned relay, unsigned expected)
    {
#if BRP_ENABLE_MANUAL_TESTS
        const auto& address = checks.at(check).addresses.at(channel);
        const bool captureService = (relay == 29 || relay == 30)
            && (address == "M16P1A30B40C21T05P07" || address == "M16P1A30B40C21T05P08");
        const auto runId = QString::fromStdString(run.runId);
        const auto stepId = QString::fromStdString(run.steps.at(currentStage).nodeId);
        const auto diagnosticAddress = QString::fromStdString(address);
        const auto yafkProfile = yafkSessionProcessor.profile();
#endif
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            activeCheck = check;
            activeChannel = channel;
            simulatedVoltagePoint.reset();
            minimumTrace.clear();
            maximumTrace.clear();
            traceInterruptions.clear();
            traceSeconds.clear();
        }
        pointActive = true;
        ++pointId;
        cancelAnalog.store(false);
        setProgress(QStringLiteral("ИСД · реле %1 · ожидаемое состояние %2.").arg(relay).arg(expected));
        // Остановка и закрытие окна ждут завершения рабочего потока и подтверждения OFF.
        auto* watcher = new QFutureWatcher<DrivenDryResult>(&window);
        analogWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
                         [this, watcher, expected, relay] {
            const auto result = watcher->result();
            analogWatcher = nullptr;
            watcher->deleteLater();
            const auto stopRequest = std::exchange(analogStop, std::nullopt);
#if BRP_ENABLE_MANUAL_TESTS
            if (!result.dryDiagnosticPath.isEmpty())
                appendLog(QStringLiteral("Диагностика сухого контакта: %1").arg(result.dryDiagnosticPath));
            if (!result.dryDiagnosticError.isEmpty())
                appendLog(QStringLiteral("Ошибка сохранения диагностики сухого контакта: %1").arg(result.dryDiagnosticError));
#endif
            if (result.cleanupPending) {
                invalidateIsdPreparation();
                closeWhenStopped = false;
                endSession(QStringLiteral("ИСД: OFF сухого контакта не подтверждён. %1").arg(result.error), RunVerdict::Error);
                return;
            }
            if (stopRequest) {
                endSession(stopRequest->message, stopRequest->verdict, stopRequest->stageAlreadyRecorded);
                return;
            }
            if (currentStage >= 3) showCapturedPointTrace();
            if (result.codes.linkOutage && result.cleanupConfirmed && result.error.isEmpty()) {
                finishPoint(pointName() + QStringLiteral(" Обрыв связи: все слова канала за 50 циклов M16 — заполнители 0x02AA."), RunVerdict::Fail);
                return;
            }
            if (!result.error.isEmpty() || !result.cleanupConfirmed || result.codes.incomplete || !result.codes.count) {
                QString acquisition;
#if BRP_ENABLE_MANUAL_TESTS
                acquisition = acquisitionDetail(result.codes);
                if (result.dryDiagnosticPath.isEmpty()) {
                    const auto path = saveAnalogDiagnostic(result.codes, checks.at(activeCheck), activeChannel,
                        {}, {}, {}, {}, result.cleanupConfirmed, QStringLiteral("dry_contact_incomplete"));
                    if (!path.isEmpty()) acquisition += QStringLiteral(" Выборка: %1.").arg(path);
                }
#endif
                finishPoint(pointName() + QStringLiteral(" Сухой контакт: выборка не оценена. %1").arg(result.error)
                    + acquisition, RunVerdict::Error);
                return;
            }
            const bool matched = result.codes.matches(expected, expected);
            tu::MeasurementResult value;
            value.parameterKey = checks.at(activeCheck).addresses.at(activeChannel);
            value.title = "Состояние дискретного входа";
            value.reference = value.lowerLimit = value.upperLimit = expected;
            value.measured = result.codes.minimum;
            value.unit = "бит";
            value.verdict = matched ? RunVerdict::Ok : RunVerdict::Fail;
            value.attributes = {{"min", std::to_string(result.codes.minimum)}, {"max", std::to_string(result.codes.maximum)},
                {"samples", std::to_string(result.codes.count)}, {"route_off_confirmed", "yes"},
                {"isd_relay", std::to_string(relay)}};
#if BRP_ENABLE_MANUAL_TESTS
            addAcquisitionAttributes(value.attributes, result.codes);
            if (!result.dryDiagnosticPath.isEmpty())
                value.attributes["diagnostic_csv"] = result.dryDiagnosticPath.toStdString();
            else {
                const auto diagnosticPath = saveAnalogDiagnostic(result.codes, checks.at(activeCheck), activeChannel,
                    {}, {}, {}, {}, result.cleanupConfirmed, QStringLiteral("dry_contact"));
                if (!diagnosticPath.isEmpty()) value.attributes["diagnostic_csv"] = diagnosticPath.toStdString();
            }
#endif
            const auto verdict = value.verdict;
            finishPoint(pointName() + QStringLiteral(" %1 отсч., состояния %2–%3, ожидалось %4. ИСД подтвердил OFF после захвата.")
                .arg(result.codes.count).arg(result.codes.minimum).arg(result.codes.maximum).arg(expected)
#if BRP_ENABLE_MANUAL_TESTS
                + acquisitionDetail(result.codes)
#endif
                , verdict, {std::move(value)});
        });
        watcher->setFuture(QtConcurrent::run([this, host = scenarioIsdHost, relay, expected
#if BRP_ENABLE_MANUAL_TESTS
                                              , captureService, runId, stepId, diagnosticAddress, yafkProfile
#endif
        ] {
            DrivenDryResult result;
#if BRP_ENABLE_MANUAL_TESTS
            ServiceContactTrace trace;
#endif
            try {
                // A dry-contact point must not configure or query an unrelated supply.
                // An unresolved active-stimulus OFF obligation still blocks switching.
                const auto obligations = readPendingPowerOffs();
                if (std::any_of(obligations.begin(), obligations.end(),
                    [](const PendingPowerOff& item) { return item.route.has_value(); }))
                    throw std::runtime_error("Не подтверждено OFF предыдущего активного воздействия.");
                tu::hardware::IsdRouter router({host.toStdString()});
                const DryPointIo io{
                    [&] { rememberDryOff(host, relay); result.cleanupPending = true; },
                    [&](bool on) {
#if BRP_ENABLE_MANUAL_TESTS
                        switchDryRelay(router, relay, on, captureService ? &trace : nullptr);
#else
                        router.setSwitch(2, relay, on);
#endif
                    },
                    [&] {
                        for (int i = 0; i < 20 && !cancelAnalog.load(); ++i)
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        if (cancelAnalog.load()) return;
#if BRP_ENABLE_MANUAL_TESTS
                        beginFrameCapture(captureService);
#else
                        beginFrameCapture();
#endif
                        for (;;) {
                            {
                                std::lock_guard<std::mutex> lock(dataMutex);
                                if (cancelAnalog.load() || groupGap || captureTimedOut() || captureComplete()) {
                                    reading = false;
                                    const bool complete = !cancelAnalog.load() && !groupGap && captureComplete();
#if BRP_ENABLE_MANUAL_TESTS
                                    if (captureService) recordServiceContactCapture(trace, complete);
#endif
                                    result.codes = captureResult(complete);
                                    break;
                                }
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    },
                    [&] { clearDryOff(); result.cleanupPending = false; result.cleanupConfirmed = true; }
                };
                executeDryPoint(io, expected, cancelAnalog);
            } catch (const std::exception& error) { result.error = QString::fromUtf8(error.what()); }
#if BRP_ENABLE_MANUAL_TESTS
            if (captureService && trace.exchangeCount) {
                try {
                    result.dryDiagnosticPath = saveServiceContactDiagnostic(trace, result.codes,
                        result.cleanupConfirmed, result.error, runId, stepId, diagnosticAddress, relay, expected, yafkProfile);
                } catch (const std::exception& error) {
                    result.dryDiagnosticError = QString::fromUtf8(error.what());
                }
            }
#endif
            return result;
        }));
    }

    void appendAnalogTimeline(const DrivenAnalogResult& result, const YagrRelayRoute& route,
                              const QString& diagnosticPath)
    {
        const auto& step = run.steps[currentStage];
        auto data = analogTimelineAttributes(result);
        data["point_id"] = std::to_string(pointId);
        data["attempt"] = std::to_string(step.children.size() + 1);
        data["m16_samples"] = std::to_string(result.codes.count);
#if BRP_ENABLE_MANUAL_TESTS
        addAcquisitionAttributes(data, result.codes);
#endif
        if (!diagnosticPath.isEmpty()) data["diagnostic_csv"] = diagnosticPath.toStdString();
        data["isd_connector"] = "X" + std::to_string(route.connector);
        data["isd_type2_signal"] = std::to_string(route.signalRelay);
        data["isd_type2_return"] = std::to_string(route.returnRelay);
        data["isd_type3_source"] = std::to_string(route.sourceBusRelay);
        data["isd_type3_target"] = std::to_string(route.targetBusRelay);
        if (result.captureRequested) {
            std::lock_guard<std::mutex> lock(dataMutex);
            data["capture_start_utc"] = captureStartedUtc.toString(Qt::ISODateWithMs).toStdString();
            data["freshness_rejected_groups"] = std::to_string(captureRejectedGroups);
            data["m16_gap_restarts"] = std::to_string(captureGapRestarts);
            if (captureLastBeforeFence) data["last_origin_before_fence"] = std::to_string(*captureLastBeforeFence);
            if (captureFenceProgressMs) data["last_fence_progress_ms"] = std::to_string(*captureFenceProgressMs);
            data["m16_accepted_groups"] = std::to_string(groupCount);
            if (captureFreshFence) data["freshness_fence_sample"] = std::to_string(*captureFreshFence);
            if (captureFirstOrigin) data["first_group_lower_sample"] = std::to_string(*captureFirstOrigin);
        }
        // Событие сохраняется вместе с результатом попытки, в том числе перед повтором В7.
        const tu::RunEvent event{std::chrono::system_clock::now(), step.nodeId, "ANALOG_TIMELINE",
            QStringLiteral("Фазы аналоговой точки: %1; точка В7 по профилю: %2.")
                .arg(result.timeline.size()).arg(result.v7ProfileLocation).toStdString(),
            RunVerdict::NotRun, std::move(data)};
        run.events.push_back(event);
        page->appendRunEvent(event);
    }

    void startAutomaticVoltagePoint(std::size_t check, std::size_t channel, double target,
                                    bool v7Retry = false, std::string v7Resource = {})
    {
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            activeCheck = check;
            activeChannel = channel;
            simulatedVoltagePoint.reset();
            minimumTrace.clear();
            maximumTrace.clear();
            traceInterruptions.clear();
            traceSeconds.clear();
        }
        page->startVoltagePlot();
        automaticMeasurementShown = false;
        stimulusShownForPoint = false;
        pointActive = true;
        ++pointId;
        const auto id = pointId;
        cancelAnalog.store(false);
        setProgress(QStringLiteral("Уставка %1 В. Проверяется отключение генератора тестового напряжения.")
            .arg(target, 0, 'f', 2));
        auto* watcher = new QFutureWatcher<DrivenAnalogResult>(&window);
        analogWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
                         [this, watcher, check, channel, target, v7Retry] {
            const auto result = watcher->result();
            analogWatcher = nullptr;
            watcher->deleteLater();
            auto stopRequest = std::exchange(analogStop, std::nullopt);
            const auto& route = checks[check].relayRoutes.at(channel);
            const bool captureLost = [this] {
                std::lock_guard<std::mutex> lock(dataMutex);
                return !acquisitionFault.isEmpty();
            }();
            QString diagnosticPath;
#if BRP_ENABLE_MANUAL_TESTS
            // Сохраняем исходную выборку до выхода из обработчика ошибки или повтора В7.
            if ((!result.codes.raw.empty() || result.codes.acquisition) && (stopRequest || captureLost || result.cleanupPending
                || result.codes.incomplete || !result.error.isEmpty() || !result.before || !result.after)) {
                diagnosticPath = saveAnalogDiagnostic(result.codes, checks[check], channel,
                    result.before, result.after, result.stimulus, target, result.cleanupConfirmed,
                    QStringLiteral("rejected_capture"), route, {}, &result);
            }
#endif
            appendAnalogTimeline(result, route, diagnosticPath);
            if (captureLost && !stopRequest && !result.cleanupPending && recoverAdcOverrun()) return;
            const bool captureHealthy = bridge && bridge->isRunning() && bridge->lastError().empty();
            if (tu::hardware::canRetryV7Point(result.v7Failed, result.cleanupPending,
                    v7Retry, stopRequest.has_value() || cancelAnalog.load(), captureHealthy)
                && currentStage >= 3) {
                const auto failure = pointName() + QStringLiteral(" Ошибка вольтметра, первая попытка: %1.")
                    .arg(result.error) + receivedVoltages(result);
                appendLog(failure);
                if (!recordStage(RunVerdict::Error, failure)) {
                    endSession(QStringLiteral("Не удалось сохранить результат перед повтором В7."),
                        RunVerdict::Error, true);
                    return;
                }
                const auto message = QStringLiteral("В7: одна повторная попытка текущей точки после OFF и восстановления обмена.");
                if (!recordStageEvent("V7_RECOVERY_RETRY", message)) return;
                appendLog(message);
                startAutomaticVoltagePoint(check, channel, target, true, result.v7Resource);
                return;
            }
            showCapturedPointTrace();
            showAutomaticMeasurement(result);
            if (result.settleMilliseconds)
                appendLog(QStringLiteral("Уровень установился по В7 за %1 мс.").arg(*result.settleMilliseconds));
            if (result.cleanupPending) {
                invalidateIsdPreparation();
                closeWhenStopped = false;
                endSession(QStringLiteral("Снятие воздействия не подтверждено. %1").arg(result.error)
                               + receivedVoltages(result),
                    RunVerdict::Error);
            } else if (stopRequest) {
                endSession(stopRequest->message, stopRequest->verdict, stopRequest->stageAlreadyRecorded);
            } else if (result.codes.linkOutage && result.cleanupConfirmed && result.error.isEmpty()) {
                finishPoint(pointName() + QStringLiteral(" Обрыв связи: все слова канала за 50 циклов M16 — заполнители 0x02AA."), RunVerdict::Fail);
            } else if (result.codes.linkMostlyMissing && result.before && !result.codes.usableLinkWindowCodes.empty()
                       && result.cleanupConfirmed && result.error.isEmpty()
                       && ([&] {
                           const auto& scale = *checks[check].scale;
                           const auto limit = (scale.maxVolts - scale.minVolts) * workingVoltageToleranceFraction;
                           const auto& observed = result.codes.usableLinkWindowCodes;
                           return std::all_of(observed.begin(), observed.end(),
                               [&](unsigned code) { return std::abs(scale.volts(code) - *result.before) > limit; });
                       })()) {
                finishPoint(pointName() + QStringLiteral(" Обрыв связи: за 50 циклов M16 не менее 90 % слов канала — заполнители 0x02AA. Пригодные показания вне допуска относительно В7."), RunVerdict::Fail);
            } else if (!result.error.isEmpty()) {
                QString detail = pointName() + QStringLiteral(" Ошибка стенда. %1").arg(result.error);
                if (result.stimulus) detail += stimulusDetail(*result.stimulus);
                finishPoint(detail + receivedVoltages(result), RunVerdict::Error);
            } else if (!result.before || !result.after || result.codes.incomplete || !result.codes.count) {
                QString freshness;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    freshness = QStringLiteral(" Барьер M16: %1; отброшено групп %2; без отметки происхождения %3;"
                                               " до барьера %4; принято %5/%6 групп; причина: %7.")
                        .arg(captureFreshFence ? QString::number(static_cast<qulonglong>(*captureFreshFence)) : QStringLiteral("не установлен"))
                        .arg(captureRejectedGroups).arg(captureMissingOrigin).arg(captureBeforeFence)
                        .arg(groupCount).arg(captureGroupTarget).arg(captureDiagnosticReason());
                }
                finishPoint(pointName() + QStringLiteral(" Нет полного набора свежих отсчётов M16. Воздействие снято.")
                    + freshness + receivedVoltages(result)
#if BRP_ENABLE_MANUAL_TESTS
                    + acquisitionDetail(result.codes)
#endif
                    , RunVerdict::Error);
            } else {
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    codes = result.codes;
                }
                referenceBefore = *result.before;
                meterResult({*result.after, {}}, true, &result);
            }
        });
        auto previousPoll = powerTelemetryWatcher ? powerTelemetryWatcher->future()
                                                       : QFuture<PowerTelemetry>{};
        watcher->setFuture(QtConcurrent::run([this, profile = discoveredStand, host = scenarioIsdHost,
                                             rs485 = selectedPort(), previousPoll, target, id,
                                             v7Resource = std::move(v7Resource), v7Retry, targetWindow = checks[check].stimulusWindow(target),
                                             route = checks[check].relayRoutes.at(channel)]() mutable {
            if (previousPoll.isValid()) previousPoll.waitForFinished();
            return driveAnalogPoint(root, profile, host, rs485, route, target, targetWindow, cancelAnalog, [this](const auto& pollV7) {
                beginFrameCapture();
                QElapsedTimer meterClock;
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lock(dataMutex);
                        if (cancelAnalog.load() || groupGap || captureTimedOut() || captureComplete()) {
                            reading = false;
                            return captureResult(!cancelAnalog.load() && captureComplete() && !groupGap);
                        }
                    }
                    if (!meterClock.isValid() || meterClock.elapsed() >= 150) {
                        meterClock.restart();
                        try { pollV7(); }
                        catch (...) { std::lock_guard<std::mutex> lock(dataMutex); reading = false; throw; }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }, [this, id](const DrivenAnalogResult& sample, const QString& phase) {
                QMetaObject::invokeMethod(&window, [this, id, sample, phase] {
                    if (!analogWatcher || id != pointId) return;
                    showAutomaticMeasurement(sample);
                    if (!analogStop) setProgress(phase);
                }, Qt::QueuedConnection);
            }, 0, false, v7Resource, v7Retry, [this, id](double value) { queueLiveMeter(id, value); });
        }));
    }

    static QString voltageText(const std::optional<double>& volts)
    {
        return volts ? QStringLiteral("%1 В").arg(*volts, 0, 'f', 3) : QString{};
    }

    static QString receivedVoltages(const DrivenAnalogResult& sample)
    {
        QString detail;
        if (sample.before) detail += QStringLiteral(" В7: %1.").arg(voltageText(sample.before));
        if (sample.codes.count)
            detail += QStringLiteral(" M16: код %1–%2, %3 отсч.")
                .arg(sample.codes.minimum).arg(sample.codes.maximum).arg(sample.codes.count);
        return detail;
    }

    void showCapturedPointTrace()
    {
        QVector<double> minimum, maximum, seconds;
        QVector<bool> interruptions;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            minimum = minimumTrace;
            maximum = maximumTrace;
            interruptions = traceInterruptions;
            seconds = traceSeconds;
        }
        if (!minimum.isEmpty()) page->setSeries(minimum, maximum, interruptions, seconds);
    }

    void showAutomaticMeasurement(const DrivenAnalogResult& sample)
    {
        if (sample.stimulus && !stimulusShownForPoint) {
            page->appendPowerSample(lastMainPowerSample, sample.stimulus, {}, {});
            stimulusShownForPoint = true;
        }
        if (!sample.before && !sample.liveV7) return;
        automaticMeasurementShown = true;
        QString difference;
        if (sample.after && sample.codes.count) {
            const auto compared = compareVoltage(*checks.at(activeCheck).scale, sample.codes,
                *sample.before, *sample.after);
            difference = voltageText(compared.maximumAveragedErrorVolts);
        }
        const auto displayed = !sample.after && sample.liveV7 ? sample.liveV7 : sample.before;
        page->setVoltage(voltageText(displayed), voltageText(sample.after), difference);
    }

    void finishScenario()
    {
        currentStage = -1;
        waitingForPoint = false;
        equipmentFaultPaused = false;
        if (stoppingStream) {
            finalizeAfterStop = true;
            page->setProgress(QStringLiteral("Завершение работы стенда. Ожидание подтверждения отключения."), false);
            return;
        }
        run.finishedAt = std::chrono::system_clock::now();
        run.verdict = RunVerdict::Ok;
        for (const auto& step : run.steps)
            run.verdict = tu::combineVerdicts(run.verdict,
                step.verdict == RunVerdict::NotRun ? RunVerdict::Incomplete : step.verdict);
        const bool adcOverrun = std::any_of(run.events.begin(), run.events.end(),
            [](const auto& event) { return event.stage == "ADC_OVERRUN"; });
        const bool manchesterStopError = std::any_of(run.events.begin(), run.events.end(), [](const auto& event) {
            return event.stage == "MB2620_STOP" && event.verdict == RunVerdict::Error;
        });
        if (adcOverrun || manchesterStopError || unconfirmedPowerDevice || !powerOffRecorded || !adcStopError.isEmpty())
            run.verdict = RunVerdict::Error;
        QString saveError;
        if (!persistRun(&saveError)) run.verdict = RunVerdict::Error;
        standPowerLock.reset();
        page->finishRun(run, saveError);
    }

    void updateCaptureControls()
    {
        if (!checkList) { updateScenario(); return; }
        const int index = checkList->currentIndex();
        bool ready = false;
        if (index >= 0 && channelList->currentIndex() >= 0) {
            const auto& check = checks.at(index);
            ready = check.bits != 1 || expectedState->currentIndex() > 0;
        }
        const bool frameReady = gatePassed || (bridge && streamMode == 3 && manualFramesReady);
        capture->setEnabled(ready && frameReady && (simulation || isdReady)
            && !pointActive && !meterBusy && !preparingIsd && !probing && !manualIsdBusy);
        capture->setToolTip(!simulation && frameReady && !isdReady
            ? QStringLiteral("Перед измерениями подтвердите адресные OFF ИСД и ЦАП.")
            : QString());
        if (noiseButton) noiseButton->setEnabled(currentStage < 0 && bridge && streamMode == 3
            && manualFramesReady && !pointActive && !manualIsdBusy
            && !meterBusy && !preparingIsd && !probing);
        if (prepare) {
            const bool free = !preparingIsd && !manualIsdBusy && !pointActive
                && !probing && currentStage < 0;
            prepare->setEnabled(free && !isdHost->text().trimmed().isEmpty());
            prepare->setText(isdReady ? QStringLiteral("ИСД подготовлен · повторить")
                                      : QStringLiteral("Подготовить ИСД · ЦАП OFF"));
            isdHost->setEnabled(free);
            if (manualIsdProbeButton)
                manualIsdProbeButton->setEnabled(free && !isdHost->text().trimmed().isEmpty());
            if (manualIsdRoute) manualIsdRoute->setEnabled(free);
            const int selected = manualIsdRoute ? manualIsdRoute->currentIndex() : -1;
            const bool direct = selected >= 0 && static_cast<std::size_t>(selected) < manualIsdRoutes.size()
                && manualIsdRoutes[selected].connector == 6
                && !manualIsdRoutes[selected].sourceBusRelay;
            if (manualIsdOffButton)
                manualIsdOffButton->setEnabled(free && direct);
            if (manualIsdPulseButton)
                manualIsdPulseButton->setEnabled(free && direct && isdReady && manualIsdArm
                    && manualIsdArm->isChecked());
            const int dryIndex = dryChannel ? dryChannel->currentIndex() : -1;
            const bool serviceDry = dryIndex >= 0 && static_cast<std::size_t>(dryIndex) < dryRoutes.size()
                && dryRoutes[dryIndex].relay >= 29;
            const bool dryCaptureReady = !simulation && !meterBusy && !stoppingStream && bridge && streamMode == 3
                && manualFramesReady && !isdHost->text().trimmed().isEmpty();
            if (manualIsdArm)
                manualIsdArm->setEnabled(free && (isdReady || (serviceDry && dryCaptureReady)));
            if (manualHoldTarget) manualHoldTarget->setEnabled(free);
            if (manualHoldMeterLocation) manualHoldMeterLocation->setEnabled(free);
            if (manualHoldStart) manualHoldStart->setEnabled(free && !meterBusy && isdReady
                && manualIsdArm && manualIsdArm->isChecked() && manualHoldTarget
                && manualHoldTarget->currentIndex() >= 0 && bridge && streamMode == 3 && manualFramesReady);
            if (manualHoldStop) manualHoldStop->setEnabled(manualHoldWatcher != nullptr);
            if (dryChannel) dryChannel->setEnabled(free);
            if (dryTest) dryTest->setEnabled(free && dryCaptureReady && (isdReady || serviceDry)
                && manualIsdArm->isChecked() && dryIndex >= 0);
        }
        updateScenario();
    }

#if BRP_ENABLE_MANUAL_TESTS
    void showBatteryNoise()
    {
        if (!noiseButton->isEnabled()) return;
        QDialog dialog(&window);
        dialog.setWindowTitle(QStringLiteral("Шум ЯГР · батарея 23 В"));
        auto* layout = new QVBoxLayout(&dialog);
        auto* channel = new QComboBox(&dialog);
        auto* hint = new QLabel(&dialog);
        hint->setWordWrap(true);
        auto* background = new QPushButton(QStringLiteral("Снять фон · батарея отключена"), &dialog);
        auto* supplied = new QPushButton(QStringLiteral("Измерить · батарея подключена"), &dialog);
        auto* results = new QPlainTextEdit(&dialog);
        channel->setObjectName(QStringLiteral("brpBatteryNoiseChannel"));
        background->setObjectName(QStringLiteral("brpBatteryNoiseBackground"));
        supplied->setObjectName(QStringLiteral("brpBatteryNoiseSupplied"));
        results->setObjectName(QStringLiteral("brpBatteryNoiseResults"));
        results->setReadOnly(true);
        layout->addWidget(channel);
        layout->addWidget(hint);
        layout->addWidget(background);
        layout->addWidget(supplied);
        layout->addWidget(results);

        struct NoiseChannel {
            std::size_t check;
            std::size_t input;
            QString pins;
        };
        std::vector<NoiseChannel> channels;
        for (const auto& [checkIndex, input] : tuAddressChannels) {
            const auto& check = checks.at(checkIndex);
            if (check.bits != 10) continue;
            const auto title = QString::fromStdString(check.channelNames.empty()
                ? check.title : check.channelNames.at(input));
            const auto cell = check.cell == "ЯГР1" ? QStringLiteral("ЯГР‑3") : QStringLiteral("ЯГР‑4");
            QString pins;
            if (check.scale && check.scale->minVolts == 0 && check.scale->maxVolts == 40) {
                // Номера относятся к X1 ячейки со стороны рассечки. ИСД в этой схеме отсутствует.
                if (check.number == 3) pins = QStringLiteral("X1/38 (+), X1/17 (возврат)");
                if (check.number == 4 || check.number == 5) pins = QStringLiteral("X1/41 (+), X1/20 (возврат)");
            }
            channels.push_back({checkIndex, input, pins});
            channel->addItem(QStringLiteral("%1 · %2").arg(cell, title));
        }
        if (channels.empty()) return;

        QTimer timer;
        timer.setInterval(80);
        const auto refreshButtons = [&] {
            const auto& selected = channels.at(static_cast<std::size_t>(channel->currentIndex()));
            const bool ready = !timer.isActive() && bridge && bridge->isRunning()
                && bridge->lastError().empty() && streamMode == 3;
            channel->setEnabled(!timer.isActive());
            background->setEnabled(ready);
            supplied->setEnabled(ready && !selected.pins.isEmpty());
            hint->setText(selected.pins.isEmpty()
                ? QStringLiteral("Только наблюдение кодов. Батарею 23 В к этому входу не подключать.")
                : QStringLiteral("Рассечка со стороны ЯГР: %1. Снимите фон, затем подключите батарею через "
                                 "защищённую цепь, изолированную от ИСД и АКИП. Перед сменой пары отключите батарею.")
                      .arg(selected.pins));
        };
        QObject::connect(channel, &QComboBox::currentIndexChanged, &dialog, refreshButtons);
        bool batteryConnected = false;
        const auto startCapture = [&](bool withBattery) {
            refreshButtons();
            const auto& selected = channels.at(static_cast<std::size_t>(channel->currentIndex()));
            if (!background->isEnabled() || (withBattery && !supplied->isEnabled())) return;
            batteryConnected = withBattery;
            {
                const std::lock_guard<std::mutex> lock(dataMutex);
                activeCheck = selected.check;
                activeChannel = selected.input;
                simulatedVoltagePoint.reset();
            }
            ++pointId;
            beginFrameCapture(true);
            timer.start();
            refreshButtons();
        };
        QObject::connect(background, &QPushButton::clicked, &dialog, [&] { startCapture(false); });
        QObject::connect(supplied, &QPushButton::clicked, &dialog, [&] { startCapture(true); });
        QObject::connect(&timer, &QTimer::timeout, &dialog, [&] {
            const bool streamLost = !bridge || !bridge->isRunning() || !bridge->lastError().empty();
            CodeRange sample;
            {
                const std::lock_guard<std::mutex> lock(dataMutex);
                if (!streamLost && !groupGap && !captureComplete()
                    && !captureTimedOut()) return;
                reading = false;
                if (!streamLost && !groupGap && captureComplete())
                    sample = std::move(codes);
            }
            timer.stop();
            const auto& selected = channels.at(static_cast<std::size_t>(channel->currentIndex()));
            const auto& check = checks.at(selected.check);
            QString summary = channel->currentText() + (batteryConnected
                ? QStringLiteral(" · батарея 23 В (номинал)") : QStringLiteral(" · фон"));
            const auto stats = sample.statistics();
            if (!stats) {
                results->appendPlainText(summary + QStringLiteral(" · нет полного окна M16."));
            } else {
                summary += QStringLiteral(" · %1 отсч. · мин.–макс. %2–%3 · среднее %4 · СКО %5 · размах %6 код.")
                    .arg(sample.count).arg(sample.minimum).arg(sample.maximum).arg(stats->mean, 0, 'f', 2)
                    .arg(stats->standardDeviation, 0, 'f', 2).arg(sample.maximum - sample.minimum);
                if (!selected.pins.isEmpty()) {
                    const auto millivolts = (check.scale->volts(1) - check.scale->volts(0)) * 1000;
                    summary += QStringLiteral(" · СКО %1 мВ").arg(stats->standardDeviation * millivolts, 0, 'f', 1);
                }
                results->appendPlainText(summary);
                appendLog(summary);
                const auto file = saveAnalogDiagnostic(sample, check, selected.input, {}, {}, {},
                    batteryConnected ? std::optional<double>(23.0) : std::nullopt, false,
                    batteryConnected ? QStringLiteral("battery_noise_23V") : QStringLiteral("battery_noise_background"));
                if (!file.isEmpty()) results->appendPlainText(file);
            }
            refreshButtons();
        });
        refreshButtons();
        dialog.resize(750, 360);
        dialog.exec();
        if (timer.isActive()) {
            const std::lock_guard<std::mutex> lock(dataMutex);
            reading = false;
        }
    }
#endif

    void loadYagrWiring()
    {
        const bool swapServiceContacts = loadStand(root)["isd"]["swap_service_contact_relays"].as<bool>(false);
        QFile file(root.filePath(QStringLiteral("data/yagr_wiring.yaml")));
        if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Не открыт data/yagr_wiring.yaml");
        const auto routes = YAML::Load(file.readAll().toStdString())["routes"];
        if (!routes.IsSequence()) throw std::runtime_error("Не найдены маршруты ЯГР");
        const QSignalBlocker blocker(dryChannel);
        QSet<unsigned> usedDryRelays;
        for (const auto& route : routes) {
            const auto value = [&](const char* key) {
                return QString::fromStdString(route[key].as<std::string>());
            };
            const auto relay = route["relay"].as<std::vector<unsigned>>();
            QStringList commands;
            for (const auto number : relay) {
                if (!number || number > 48) throw std::runtime_error("Недопустимый канал ИСД в карте ЯГР");
                const auto actual = standDryRelay(number, swapServiceContacts);
                if (actual == number)
                    commands.append(QStringLiteral("type=2 · num=%1").arg(number));
                else
                    commands.append(QStringLiteral("type=2 · по схеме %1 · на стенде %2").arg(number).arg(actual));
            }
            wiringRows.append({value("cable"), value("signal"), value("yagr_x1"),
                value("isd_input"), value("isd_internal"), commands.join(QStringLiteral(", "))});
            if (!route["dry_address"]) continue;
            const auto address = route["dry_address"].as<std::string>();
            if (relay.size() != 1 || !supportedDryRelay(relay.front())
                || usedDryRelays.contains(relay.front()))
                throw std::runtime_error("Неверное реле сухого контакта ЯГР‑4");
            const bool service = relay.front() >= 29;
            const auto check = std::find_if(checks.cbegin(), checks.cend(), [&](const auto& item) {
                return item.bits == 1 && (service
                    ? std::find(item.automaticDryRelays.cbegin(), item.automaticDryRelays.cend(), relay.front())
                        != item.automaticDryRelays.cend()
                    : item.number == 10);
            });
            if (check == checks.cend()) throw std::runtime_error("Нет проверки сухого контакта в карте M16");
            const auto channel = std::find(check->addresses.cbegin(), check->addresses.cend(), address);
            const auto channelIndex = std::distance(check->addresses.cbegin(), channel);
            if (channel == check->addresses.cend()
                || (!service && channelIndex != int(relay.front()) - 25)
                || (service && (static_cast<std::size_t>(channelIndex) >= check->automaticDryRelays.size()
                    || check->automaticDryRelays[channelIndex] != relay.front())))
                throw std::runtime_error("Адрес M16 не соответствует реле сухого контакта");
            usedDryRelays.insert(relay.front());
            dryRoutes.push_back({std::size_t(std::distance(checks.cbegin(), check)), std::size_t(channelIndex), relay.front()});
            dryChannel->addItem(value("signal"));
        }
    }

    void showYagrWiring()
    {
        auto* dialog = new QDialog(&window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Карта коммутации ЯГР‑3 / ЯГР‑4"));
        auto* layout = new QVBoxLayout(dialog);
        auto* description = new QLabel(QStringLiteral(
            "По кабельным SchDoc, ИСД Э3 (листы 1–2) и KMTable. "
            "X1 — разъём ячейки, X5/X6 — внешний разъём ИСД. "
            "Команды замыкания и размыкания используют val=1 и val=0."), dialog);
        description->setWordWrap(true);
        layout->addWidget(description);
        auto* table = new QTableWidget(wiringRows.size(), 6, dialog);
        table->setHorizontalHeaderLabels({QStringLiteral("Кабель"), QStringLiteral("Вход"),
            QStringLiteral("ЯГР X1"), QStringLiteral("Вход ИСД"),
            QStringLiteral("Плата · реле · контакты"), QStringLiteral("Команда ИСД")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setAlternatingRowColors(true);
        for (int row = 0; row < wiringRows.size(); ++row)
            for (int column = 0; column < table->columnCount(); ++column)
                table->setItem(row, column, new QTableWidgetItem(wiringRows.at(row).at(column)));
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        layout->addWidget(table);
        if (wiringRows.isEmpty()) description->setText(QStringLiteral("Карта отсутствует. См. журнал стенда."));
        dialog->resize(1010, 510);
        dialog->show();
    }

#if BRP_ENABLE_MANUAL_TESTS
    // Вызывается под dataMutex: метаданные относятся к той же принятой выборке.
    void recordServiceContactCapture(ServiceContactTrace& trace, bool complete)
    {
        trace.captureStartedUtc = captureStartedUtc;
        trace.fence = captureFreshFence;
        trace.firstGroupOrigin = captureFirstOrigin;
        trace.capturedGroups = groupCount;
        trace.rejectedGroups = captureRejectedGroups;
        if (decoder && decoder->isBoardTimeFresh(std::chrono::seconds(2)))
            trace.boardSeconds = decoder->getBoardTimeSeconds();
        if (!complete) {
            trace.captureError = cancelAnalog.load() ? QStringLiteral("Захват прерван.") : captureDiagnosticReason();
            trace.partialRaw = std::move(codes.raw);
        }
    }

    void testDryContact()
    {
        if (!dryTest->isEnabled()) return;
        auto route = dryRoutes.at(dryChannel->currentIndex());
        const auto name = dryChannel->currentText();
        const auto address = QString::fromStdString(checks.at(route.check).addresses.at(route.channel));
        const auto host = isdHost->text().trimmed();
        const auto rs485 = selectedPort();
        YAML::Node profile;
        try {
            profile = loadStand(root);
            route.relay = standDryRelay(route.relay, profile["isd"]["swap_service_contact_relays"].as<bool>(false));
        } catch (const std::exception& error) {
            appendLog(QString::fromUtf8(error.what()));
            return;
        }
        {
            const std::lock_guard<std::mutex> guard(dataMutex);
            activeCheck = route.check;
            activeChannel = route.channel;
            simulatedVoltagePoint.reset();
        }
        manualIsdBusy = true;
        cancelAnalog.store(false);
        updateCaptureControls();
        appendLog(QStringLiteral("%1 · реле %2: разомкнуть → замкнуть → разомкнуть.")
            .arg(name).arg(route.relay));
        auto* watcher = new QFutureWatcher<ManualIsdResult>(&window);
        analogWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, name] {
            const auto result = watcher->result();
            analogWatcher = nullptr;
            const auto stopRequest = std::exchange(analogStop, std::nullopt);
            const bool back = std::exchange(manualDryBack, false);
            watcher->deleteLater();
            manualIsdBusy = false;
            if (!result.confirmed) {
                invalidateIsdPreparation();
                closeWhenStopped = false;
            }
            manualIsdArm->setChecked(false);
            appendLog(QStringLiteral("%1 · %2").arg(name, result.message));
            if (stopRequest) endSession(stopRequest->message, stopRequest->verdict);
            if (back) page->showFlow();
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run([this, route, host, rs485, profile, address] {
            const bool service = route.relay >= 29;
            std::array<ServiceContactTrace, 3> traces;
            std::array<CodeRange, 3> windows;
            bool cleanupConfirmed = false;
            QString failure;
            try {
                QLockFile lock(brpPowerLockPath());
                lock.setStaleLockTime(0);
                if (!lock.tryLock() || readPendingPowerOff() || QFile::exists(pendingDryOffPath()))
                    throw std::runtime_error("Стенд занят или требуется восстановление OFF");
                verifyStimulusSupplyOff(discoverPowerPorts(profile, rs485), rs485, false);
                tu::hardware::IsdRouter router({host.toStdString()});
                // На стенде при 150 мс в окно попадали оба состояния Uск1 и Uск4.
                // При паузе 1 с оба канала дали устойчивые окна во всех повторных замерах.
                constexpr auto settle = std::chrono::seconds(1);
                const auto sample = [this, service](ServiceContactTrace& trace) {
                    if (cancelAnalog.load()) return CodeRange{};
                    beginFrameCapture(service);
                    for (;;) {
                        {
                            const std::lock_guard<std::mutex> guard(dataMutex);
                            if (cancelAnalog.load() || captureComplete() || groupGap || captureTimedOut()) {
                                reading = false;
                                const bool complete = !cancelAnalog.load() && captureComplete() && !groupGap;
                                if (service) recordServiceContactCapture(trace, complete);
                                return captureResult(complete);
                            }
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                };
                const auto command = [&](std::size_t phase, bool on) {
                    switchDryRelay(router, route.relay, on, service ? &traces[phase] : nullptr);
                };
                rememberDryOff(host, route.relay);
                command(0, false);
                clearDryOff();
                cleanupConfirmed = true;
                std::this_thread::sleep_for(settle);
                windows[0] = sample(traces[0]);
                if (!cancelAnalog.load() && windows[0].count) {
                    rememberDryOff(host, route.relay);
                    cleanupConfirmed = false;
                    std::exception_ptr captureFailure;
                    try {
                        if (!cancelAnalog.load()) {
                            command(1, true);
                            std::this_thread::sleep_for(settle);
                            windows[1] = sample(traces[1]);
                        }
                    } catch (...) { captureFailure = std::current_exception(); }
                    command(2, false);
                    clearDryOff();
                    cleanupConfirmed = true;
                    if (captureFailure) std::rethrow_exception(captureFailure);
                    if (!cancelAnalog.load()) {
                        std::this_thread::sleep_for(settle);
                        windows[2] = sample(traces[2]);
                    }
                }
            } catch (const std::exception& error) {
                failure = QString::fromUtf8(error.what());
            }
            QStringList paths;
            if (service) {
                const auto diagnosticId = QStringLiteral("MANUAL_%1").arg(
                    QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz")));
                for (std::size_t phase = 0; phase < traces.size(); ++phase) {
                    if (!traces[phase].exchangeCount) continue;
                    try {
                        paths << saveServiceContactDiagnostic(traces[phase], windows[phase], cleanupConfirmed,
                            failure, diagnosticId, QStringLiteral("relay_%1_phase_%2").arg(route.relay).arg(phase + 1),
                            address, route.relay, phase == 1 ? 0u : 1u, yafkSessionProcessor.profile());
                    } catch (const std::exception& error) {
                        paths << QStringLiteral("Диагностика не сохранена: %1").arg(QString::fromUtf8(error.what()));
                    }
                }
            }
            const auto describe = [](const CodeRange& sample) {
                if (!sample.count) return QStringLiteral("нет целого M16");
                return QStringLiteral("%1–%2 (%3 отсч.)").arg(sample.minimum).arg(sample.maximum).arg(sample.count);
            };
            const auto matches = [](const CodeRange& sample, unsigned expected) {
                return sample.matches(expected, expected);
            };
            const bool matched = matches(windows[0], 1) && matches(windows[1], 0) && matches(windows[2], 1);
            auto message = QStringLiteral("%1 · M16 %2 → %3 → %4 · %5")
                .arg(!failure.isEmpty() ? QStringLiteral("Ошибка стенда: %1").arg(failure)
                        : matched ? QStringLiteral("Переход выбранного бита подтверждён")
                                  : QStringLiteral("Ожидаемый переход 1 → 0 → 1 не подтверждён"),
                    describe(windows[0]), describe(windows[1]), describe(windows[2]),
                    cleanupConfirmed ? QStringLiteral("OFF подтверждён") : QStringLiteral("OFF не подтверждён"));
            if (!paths.isEmpty()) message += QLatin1Char('\n') + paths.join(QLatin1Char('\n'));
            return ManualIsdResult{cleanupConfirmed, message};
        }));
    }
#endif

    void updateManualHoldTargets()
    {
        if (!manualHoldTarget || !manualIsdRoute) return;
        const QSignalBlocker blocker(manualHoldTarget);
        manualHoldTarget->clear();
        const int selected = manualIsdRoute->currentIndex();
        if (selected < 0 || static_cast<std::size_t>(selected) >= manualRouteChannels.size()) return;
        const auto [checkIndex, channel] = manualRouteChannels[selected];
        const auto& check = checks.at(checkIndex);
        if (!check.automaticVoltage || !check.scale) return;
        const auto& targets = check.hardwarePointTargets.empty() ? check.pointTargets : check.hardwarePointTargets;
        for (const auto value : targets)
            manualHoldTarget->addItem(QStringLiteral("%1 В").arg(value, 0, 'f', 2), value);
        if (check.number == 5)
            manualHoldTarget->addItem(QStringLiteral("2 В · одна диагностическая выборка"), 2.0);
    }

#if BRP_ENABLE_MANUAL_TESTS
    void startManualHold()
    {
        if (simulation || currentStage >= 0 || manualIsdBusy || probing || preparingIsd || meterBusy
            || pointActive || !bridge || streamMode != 3 || !manualFramesReady || !isdReady
            || !manualIsdArm || !manualIsdArm->isChecked() || !manualHoldTarget
            || manualHoldTarget->currentIndex() < 0) return;
        const int selected = manualIsdRoute->currentIndex();
        if (selected < 0 || static_cast<std::size_t>(selected) >= manualRouteChannels.size()) return;
        const auto [checkIndex, channel] = manualRouteChannels[selected];
        const auto& check = checks.at(checkIndex);
        if (!check.automaticVoltage || !check.scale) return;
        const auto address = QString::fromStdString(check.addresses.at(channel));
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            const auto sample = monitorAnalog.constFind(address);
            if (sample == monitorAnalog.cend()
                || std::chrono::steady_clock::now() - sample->latestAt > std::chrono::seconds(1)) {
                appendLog(QStringLiteral("Нет свежих данных выбранного адреса M16."));
                return;
            }
        }
        if (!trendChannel || trendChannel->findData(address) < 0) {
            appendLog(QStringLiteral("Для удержания добавьте адрес %1 в текущий монитор M16.").arg(address));
            return;
        }
        trendChannel->setCurrentIndex(trendChannel->findData(address));
        // Разрешены заданные в профиле точки и отдельная диагностическая точка Ептм.
        const auto target = manualHoldTarget->currentData().toDouble();
        const auto& targets = check.hardwarePointTargets.empty() ? check.pointTargets : check.hardwarePointTargets;
        const bool singleDiagnostic = check.number == 5 && target == 2.0;
        if (!singleDiagnostic && std::find(targets.begin(), targets.end(), target) == targets.end()) return;
        YAML::Node profile;
        unsigned holdMs = 0;
        try {
            profile = loadStand(root);
            if (manualIsdRoutes.at(selected).connector == 5
                && !profile["isd"]["x5_cable_verified"].as<bool>(false))
                throw std::runtime_error("X5: сначала подтвердите редакцию физического кабеля в профиле стенда.");
            if (!profile["stimulus_akip"]["enabled"].as<bool>(false))
                throw std::runtime_error("Генератор тестового напряжения отключён в профиле.");
            holdMs = profile["stimulus_akip"]["manual_hold_ms"].as<unsigned>(20000);
            if (holdMs < 1000 || holdMs > 30000) throw std::runtime_error("Недопустимое время удержания.");
            auto lock = std::make_unique<QLockFile>(brpPowerLockPath());
            lock->setStaleLockTime(0);
            if (!lock->tryLock() || readPendingPowerOff())
                throw std::runtime_error("Стенд занят или требуется подтверждение OFF на экране готовности.");
            standPowerLock = std::move(lock);
        } catch (const std::exception& error) {
            appendLog(QString::fromUtf8(error.what()));
            return;
        }
        const auto host = isdHost->text().trimmed();
        const auto rs485 = selectedPort();
        const auto route = manualIsdRoutes.at(selected);
        const auto meterLocation = manualHoldMeterLocation->currentData().toString();
        const auto meterLabel = manualHoldMeterLocation->currentText();
        cancelManualHold.store(false);
        manualHoldStopStream = false;
        manualHoldBack = false;
        manualIsdBusy = true;
        manualHoldAddress = address;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            activeCheck = checkIndex;
            activeChannel = channel;
            simulatedVoltagePoint.reset();
        }
        ++pointId;
        manualHoldStatus->setText(QStringLiteral("%1 · подготовка %2 В").arg(address).arg(target));
        auto* watcher = new QFutureWatcher<DrivenAnalogResult>(&window);
        manualHoldWatcher = watcher;
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
            [this, watcher, target, route, meterLocation, singleDiagnostic] {
            const auto result = watcher->result();
            manualHoldWatcher = nullptr;
            watcher->deleteLater();
            manualIsdBusy = false;
            standPowerLock.reset();
            if (result.cleanupPending || !result.error.isEmpty()) invalidateIsdPreparation();
            if (manualIsdArm) manualIsdArm->setChecked(false);
            if (result.codes.count) {
                const auto& check = checks.at(activeCheck);
                if (result.before && result.after)
                    showVoltageComparison(check, result.codes, *result.before, *result.after,
                        compareVoltage(*check.scale, result.codes, *result.before, *result.after));
                const auto path = saveAnalogDiagnostic(result.codes, check, activeChannel,
                    result.before, result.after, result.stimulus, target, result.cleanupConfirmed,
                    QStringLiteral("manual_hold"), route, meterLocation, &result);
                if (!path.isEmpty()) appendLog(QStringLiteral("Диагностическая выборка: %1").arg(path));
            }
            const auto outcome = result.cleanupPending
                ? QStringLiteral("Снятие воздействия НЕ подтверждено. Требуется восстановление OFF: %1").arg(result.error)
                : result.cleanupConfirmed
                    ? (result.error.isEmpty()
                        ? (singleDiagnostic ? QStringLiteral("Выборка получена, OFF подтверждён.")
                                            : QStringLiteral("Удержание завершено, OFF подтверждён."))
                        : QStringLiteral("Диагностика завершилась с ошибкой, OFF подтверждён. %1").arg(result.error))
                    : QStringLiteral("Удержание не запущено или подготовка прервана: %1").arg(result.error);
            QStringList measurements;
            if (result.stimulus) measurements.append(QStringLiteral("АКИП %1 В · %2 А")
                .arg(result.stimulus->measuredVoltageV, 0, 'f', 3).arg(result.stimulus->measuredCurrentA, 0, 'f', 3));
            if (result.before) measurements.append(QStringLiteral("В7 %1 В").arg(*result.before, 0, 'f', 4));
            if (result.codes.count)
                measurements.append(QStringLiteral("M16 %1–%2 · %3 отсч.")
                    .arg(result.codes.minimum).arg(result.codes.maximum).arg(result.codes.count));
            const auto message = measurements.isEmpty() ? outcome
                : measurements.join(QStringLiteral(" · ")) + QLatin1Char('\n') + outcome;
            manualHoldStatus->setText(message);
            appendLog(message);
            if (result.cleanupPending) closeWhenStopped = false;
            if (manualHoldStopStream) endSession(message);
            if (manualHoldBack && !result.cleanupPending) page->showFlow();
            if (closeWhenStopped && !stoppingStream && !result.cleanupPending) {
                closeWhenStopped = false;
                QMetaObject::invokeMethod(&window, [this] { window.close(); }, Qt::QueuedConnection);
            }
            updateCaptureControls();
        });
        appendLog(QStringLiteral("ЯГР: %1 · уставка %2 В · В7 %3.")
            .arg(manualIsdRoute->currentText()).arg(target, 0, 'f', 2).arg(meterLabel.toLower()));
        if (meterLocation == QStringLiteral("akip_output"))
            appendLog(QStringLiteral("В7 измеряет источник. Напряжение на входе ЯГР этой записью не подтверждается."));
        updateCaptureControls();
        const auto windowV = check.stimulusWindow(target);
        watcher->setFuture(QtConcurrent::run([this, profile, host, rs485, route, target, windowV, holdMs, singleDiagnostic] {
            try {
                if (cancelManualHold.load()) return DrivenAnalogResult{};
                const auto discovered = discoverPowerPorts(profile, rs485);
                return driveAnalogPoint(root, discovered, host, rs485, route, target, windowV,
                    cancelManualHold, [this](const auto& pollV7) {
                        beginFrameCapture();
                        QElapsedTimer meterClock;
                        for (;;) {
                            {
                                std::lock_guard<std::mutex> lock(dataMutex);
                                if (cancelManualHold.load() || groupGap || captureTimedOut() || captureComplete()) {
                                    reading = false;
                                    return captureResult(!cancelManualHold.load() && captureComplete() && !groupGap);
                                }
                            }
                            if (!meterClock.isValid() || meterClock.elapsed() >= 150) {
                                meterClock.restart();
                                try { pollV7(); }
                                catch (...) { std::lock_guard<std::mutex> lock(dataMutex); reading = false; throw; }
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    },
                    [this](const DrivenAnalogResult&, const QString& phase) {
                        QMetaObject::invokeMethod(&window, [this, phase] {
                            if (manualHoldWatcher) manualHoldStatus->setText(manualHoldAddress + QStringLiteral(" · ") + phase);
                        }, Qt::QueuedConnection);
                    }, holdMs, singleDiagnostic);
            } catch (const std::exception& error) {
                DrivenAnalogResult result;
                result.error = QString::fromUtf8(error.what());
                return result;
            }
        }));
    }

#endif

    void startManualIsdProbe()
    {
        if (simulation || currentStage >= 0 || manualIsdBusy || preparingIsd || probing) return;
        const QString host = isdHost->text().trimmed();
        if (host.isEmpty()) {
            appendLog(QStringLiteral("ИСД: укажите IP адрес контроллера."));
            return;
        }
        manualIsdBusy = true;
        updateCaptureControls();
        appendLog(QStringLiteral("ИСД: проверяется TCP-доступность %1; команды не отправляются.").arg(host));
        auto* watcher = new QFutureWatcher<ManualIsdResult>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher] {
            const auto result = watcher->result();
            watcher->deleteLater();
            manualIsdBusy = false;
            if (!result.confirmed) {
                invalidateIsdPreparation();
                if (manualIsdArm) manualIsdArm->setChecked(false);
            }
            appendLog(result.message);
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run(manualIsdProbe, host));
    }

    void startManualIsdRoute(bool pulse)
    {
        if (simulation || currentStage >= 0 || manualIsdBusy || preparingIsd
            || probing || pointActive || meterBusy) return;
        const QString host = isdHost->text().trimmed();
        const int selected = manualIsdRoute ? manualIsdRoute->currentIndex() : -1;
        if (host.isEmpty() || selected < 0
            || static_cast<std::size_t>(selected) >= manualIsdRoutes.size()) {
            appendLog(QStringLiteral("ИСД: IP адрес или подтверждённая карта реле отсутствуют."));
            return;
        }
        if (pulse && (!isdReady || !manualIsdArm->isChecked())) {
            appendLog(QStringLiteral("ИСД: импульс заблокирован. "
                "Сначала выполните адресную подготовку OFF, затем подтвердите безопасное подключение."));
            return;
        }
        const auto route = manualIsdRoutes.at(static_cast<std::size_t>(selected));
        if (route.connector != 6 || route.sourceBusRelay) {
            appendLog(QStringLiteral("Маршрут X5 доступен только через контролируемое удержание."));
            return;
        }
        const QString label = manualIsdRoute->currentText();
        manualIsdBusy = true;
        updateCaptureControls();
        appendLog(QStringLiteral("ИСД: %1, %2")
            .arg(label, pulse ? QStringLiteral("коммутация на 200 мс")
                              : QStringLiteral("снятие реле OFF")));
        auto* watcher = new QFutureWatcher<ManualIsdResult>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, pulse] {
            const auto result = watcher->result();
            watcher->deleteLater();
            manualIsdBusy = false;
            if (!result.confirmed) invalidateIsdPreparation();
            // После импульса или OFF оператор подтверждает следующий запуск.
            if (manualIsdArm) manualIsdArm->setChecked(false);
            appendLog(result.message);
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run(executeManualIsdRoute, host, route, pulse));
    }

    void invalidateIsdPreparation()
    {
        isdReady = false;
        preparedIsdState.invalidate();
    }

    void startIsdPreparation(bool resume = false)
    {
        const auto host = currentStage >= 0 ? scenarioIsdHost : isdHost->text().trimmed();
        if (preparingIsd || manualIsdBusy || pointActive || probing || host.isEmpty()) return;
        invalidateIsdPreparation();
        if (!resume) isdPreparationProgress = {};
        preparingIsd = true;
        updateCaptureControls();
        appendLog(resume ? QStringLiteral("ИСД: повтор неподтверждённой операции подготовки.")
                         : QStringLiteral("Подготовка ИСД: проверка предварительных условий."));
        const auto session = interfaceSessionId;
        auto* watcher = new QFutureWatcher<IsdPreparation>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, session, host] {
            const auto result = watcher->result();
            watcher->deleteLater();
            preparingIsd = false;
            if (session != interfaceSessionId) {
                updateCaptureControls();
                return;
            }
            isdPreparationProgress = result.progress;
            const bool confirmed = result.error.isEmpty() && result.baseline.has_value()
                && result.progress.total > 0 && result.progress.acknowledged == result.progress.total;
            isdReady = confirmed;
            if (isdReady) preparedIsdState.confirm(host.toStdString(), *result.baseline);
            const auto message = brp::ui::preparationMessage(QStringLiteral("ИСД"), result.phase,
                confirmed, result.progress.acknowledged, result.progress.total, result.error);
            appendLog(message);
            if (currentStage == 1) {
                if (!confirmed && result.progress.retryable) {
                    if (!recordStage(RunVerdict::Error, message)) {
                        endSession(QStringLiteral("Не удалось сохранить ошибку ИСД."), RunVerdict::Error, true);
                        return;
                    }
                    pendingDecision = equipmentFaultPaused = true;
                    waitingForPoint = forcedOkActive = false;
                    page->setRetryAvailable(true, false);
                    setProgress(QStringLiteral("%1 Повторите неподтверждённую команду ИСД.")
                        .arg(message));
                } else {
                    completeStage(confirmed ? RunVerdict::Ok : RunVerdict::Error, message);
                }
            }
            updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run(prepareIsd, root, host, selectedPort(),
            currentStage >= 0 ? discoveredStand : YAML::Node{}, isdPreparationProgress, resume));
    }

#if BRP_ENABLE_MANUAL_TESTS
    void displayCheck(int index)
    {
        if (channelList) channelList->clear();
        if (index < 0) return;
        const auto& check = checks.at(index);
        for (std::size_t i = 0; i < check.addresses.size(); ++i) {
            const auto address = QString::fromStdString(check.addresses[i]);
            const auto name = metadata.name(address);
            const auto rate = groupWords / check.layouts[i].stride * groupsPerSecond;
            auto label = QStringLiteral("%1 · %2 слотов/с").arg(address).arg(rate);
            if (!check.channelNames.empty())
                label.prepend(QString::fromStdString(check.channelNames[i]) + QStringLiteral(" · "));
            else if (!name.isEmpty()) label += QStringLiteral(" · БД: %1").arg(name);
            channelList->addItem(label);
        }
        details->setText(QStringLiteral("%1. %2").arg(QString::fromStdString(check.requirement),
                                                         QString::fromStdString(check.note)));
        const bool discrete = check.bits == 1;
        checkForm->setRowVisible(expectedState, discrete);
        expectedState->setCurrentIndex(simulation && discrete ? 1 : 0);
        capture->setText(discrete ? QStringLiteral("Проверить состояние в кадре")
            : check.scale ? QStringLiteral("Сравнить с В7") : QStringLiteral("Считать коды из кадра"));
        updateCaptureControls();
    }

#endif

    void startInterface()
    {
        adcStopError.clear();
        try {
            interfaceForScenario = currentStage >= 0;
            streamMode = interfaceForScenario ? formalInterfaceMode() : selectedMode();
            const bool yasmMode = streamMode == 1;
            const bool m8Mode = streamMode == 2;
            const bool monitor = streamMode >= 2;
            if (stoppingStream) throw std::runtime_error("Орбита завершает предыдущий сеанс. Повторный запуск пока заблокирован.");
            if (probing) throw std::runtime_error("Дождитесь проверки приборов.");
#if BRP_ENABLE_MANUAL_TESTS
            if (!interfaceForScenario) {
                manualVoltagePlot->clear();
                manualVoltagePlot->hide();
                if (manualHoldStatus) manualHoldStatus->setText(QStringLiteral("Воздействие не запущено"));
            }
#endif
            const auto config = !simulation
                ? (interfaceForScenario && discoveredStand.IsMap() ? discoveredStand : loadStand(root)) : YAML::Node{};
            std::optional<Mb2620CounterProfile> txProfile;
            if (!simulation && yasmMode) {
                if (interfaceForScenario && atManchesterStage()) {
                    if (!discoveredYasmProfile) throw std::runtime_error("М2620 не проверен мастером.");
                    txProfile = discoveredYasmProfile;
                } else if (!interfaceForScenario && yasmUseController && yasmUseController->isChecked()) {
                    txProfile = loadManchesterProfile(config);
                }
            }
            yasmUsesController = txProfile.has_value();
            yasmTxFence.reset();
            passiveCounter = (!simulation && BRP_COUNTER_BAREMETAL && !yasmMode && !m8Mode)
                || (simulateBaremetal && (streamMode == 0 || streamMode == 3));
            const bool monitorCounter = passiveCounter && streamMode == 3;
            const bool sendCounter = !simulation && streamMode == 0 && !passiveCounter
                && (!interfaceForScenario || currentStage == 0);
#if BRP_ENABLE_MANUAL_TESTS
            auto sessionProfile = miltech::yafk::Profile::Unverified;
#endif
            double sampleRate = 10'000'000;
            if (yasmMode && !(interfaceForScenario && skipYasm)) {
                std::vector<unsigned> expected;
                if (txProfile) {
                    yasm = YasmCheck::fromBusWords(txProfile->words());
                } else if (simulation && interfaceForScenario && atManchesterStage()) {
                    yasm.emplace(std::vector<unsigned>(simulatedYasmPattern.begin(), simulatedYasmPattern.end()));
                } else {
                    for (const auto& item : yasmCodes->text().split(QRegularExpression(QStringLiteral("\\s+")),
                                                              Qt::SkipEmptyParts)) {
                        bool ok = false;
                        const auto value = item.toUInt(&ok, 16);
                        if (!ok) throw std::runtime_error("Коды внешнего теста ЯСМ задаются в HEX");
                        expected.push_back(value);
                    }
                    yasm.emplace(std::move(expected));
                }
            }
            const auto counterPort = sendCounter ? selectedPort() : QString{};
            if (sendCounter) {
                const auto error = counterPortError(canonicalComPort(counterPort));
                if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
            }
            if (passiveCounter) appendLog(QStringLiteral("RS-485 baremetal · M16P2 · только приём, COM TX не открывается."));
            if (interfaceForScenario && !yasmMode)
                run.configuration["rs485_counter_source"] = passiveCounter ? "baremetal" : "manual";
            if (simulation) {
                if (m8Mode) {
                    source = miltech::integration::createOrbitaM8SampleSimulator([](std::size_t word) {
                        return static_cast<uint16_t>(((word / 1024 + word % 1024) & 1023) << 1);
                    });
                } else {
                    source = miltech::integration::createOrbitaSampleSimulator(simulatedWord);
                }
                if (!source->open()) throw std::runtime_error("Имитатор Орбита не открылся");
            } else {
#if BRP_ENABLE_MANUAL_TESTS
                if (!m8Mode)
                    sessionProfile = diagnosticYafkProfile(interfaceForScenario && discoveredStand.IsMap()
                        ? discoveredStand : config);
#endif
                if (!config["e2010"].IsMap())
                    throw std::runtime_error("Неверная схема профиля E20-10");
                sampleRate = config["e2010"]["sample_rate_khz"].as<double>(10000.0) * 1000;
                auto adcConfig = config["e2010"].as<std::map<std::string, std::string>>();
                // Диагностика доступна в ТУ и в ручном приёме. Действующие
                // настройки стенда имеют приоритет, 0 отключает опрос или трассу.
                adcConfig.try_emplace("fifo_poll_ms", "500");
                adcConfig.try_emplace("timing_trace_batches", "131072");
                if (currentStage < 0 && adcChannel && adcChannel->currentIndex() >= 0)
                    adcConfig["channel"] = std::to_string(adcChannel->currentData().toInt());
                source = createE2010SampleSource(adcConfig);
            }

            // Состояние обнуляется до подключения callback. Перед любым следующим
            // запуском shutdown ждёт завершения потока, который изменяет эти поля.
#if BRP_ENABLE_MANUAL_TESTS
            yafkSessionProcessor = miltech::yafk::DataProcessor(sessionProfile);
            yafkCapture.reset();
            appendLog(QStringLiteral("DEV: профиль наблюдения ЯФК %1; исходные слова без изменений.")
                .arg(QString::fromLatin1(miltech::yafk::profileId(sessionProfile))));
#endif
            counter = passiveCounter
                ? CounterCheck(simulation ? CounterInput{CounterInput::Encoding::Tagged55, std::nullopt}
                                          : readCounterInput(config))
                : CounterCheck{};
            counterExpired = false;
            commonOverviewActive = interfaceForScenario;
            commonLatest.fill({}, static_cast<qsizetype>(tuAddressChannels.size()));
            commonStatistics.fill({}, commonLatest.size());
            overviewGroups.clear();
            commonCounterTrace.clear();
            commonLastGroup = {};
            commonOrdinal = -1;
            monitorCounterUpdatedAt = {};
            {
                std::lock_guard<std::mutex> lock(trendMutex);
                trendSamples.clear();
                trendLastUpdate.clear();
                trendOrigin = std::chrono::steady_clock::now();
                rawTrendLastGroup = {};
                rawTrendGroupStart = 0.0;
            }
            // При работе с COM коды счётчика читаются из ответной телеметрии.
            // Реальное оборудование и имитатор используют одинаковый декодер M16.
            observeCounter = shouldObserveCounter(yasmMode, monitor, monitorCounter);
            monitorCounterActive = monitorCounter;
            if (monitorCounterLabel) {
                monitorCounterLabel->setText(QStringLiteral("Счётчик RS-485 · M16P2 · ожидание данных"));
                monitorCounterLabel->setVisible(monitorCounter);
            }
            updateTrendVisibility();
            counterTimeoutLogged = false;
            counterResultLogged = false;
            counterTxStopRequested.store(false);
            pendingCounterPort = counterPort;
            counterBurstFence.reset();
            counterFenceReady = false;
            counterGateActive = sendCounter;
            coverageActive = false;
            acquisitionFault.clear();
            gatePassed = false;
            if (adcRecovery == AdcRecovery::Syncing) {
                adcRecoveryFrames.emplace();
                adcRecoveryFrameAt = {};
            }
#if BRP_ENABLE_MANUAL_TESTS
            if (monitor) {
                decoder = std::make_unique<orbita::Orbita>(
                    m8Mode ? orbita::Informativity::M8 : orbita::Informativity::M16, sampleRate);
                storeProfileAddresses();
                const auto prefix = monitorPrefix().toStdString();
                auto channels = combineProfiles->isChecked() ? profiles.combinedSpecs()
                                                            : profiles.at(profiles.activeIndex()).specs;
                channels.erase(std::remove_if(channels.begin(), channels.end(), [&prefix](const auto& spec) {
                    return spec.address.rfind(prefix, 0) != 0;
                }), channels.end());
                if (channels.empty()) throw std::invalid_argument("В выбранных профилях нет адресов " + prefix);
                decoder->setChannels(channels);
                if (decoder->getChannels().size() != channels.size())
                    throw std::invalid_argument("В профилях есть адреса за пределами кадра");
                activeMonitorNames.clear();
                monitorAnalog.clear();
                monitorOrdinal = -1;
                if (!m8Mode) {
                    for (const auto& spec : channels) {
                        for (const auto& check : checks) {
                            if (!check.scale) continue;
                            const auto found = std::find(check.addresses.begin(), check.addresses.end(), spec.address);
                            if (found == check.addresses.end()) continue;
                            const auto index = static_cast<std::size_t>(found - check.addresses.begin());
                            monitorAnalog.insert(QString::fromStdString(spec.address), {check.layouts[index], check.shifts[index]});
                        }
                        const auto address = QString::fromStdString(spec.address);
                        if (!monitorAnalog.contains(address) && address.endsWith(QStringLiteral("T01"))) {
                            if (const auto layout = orbita::m16GroupChannel(spec.address))
                                monitorAnalog.insert(address, {*layout, 1});
                        }
                    }
                }
                detailTrend->clear();
                monitorPlot->clear();
                const bool tenBitOnly = static_cast<std::size_t>(monitorAnalog.size()) == channels.size();
                monitorPlot->setFixedRange(0.0, monitorCounter || tenBitOnly ? 1023.0 : 0.0);
                monitorPlot->configure(QStringLiteral("Текущие коды Орбиты"), QStringLiteral("код"), {});
                {
                    QSignalBlocker block(trendChannel);
                    const QString previously = trendChannel->currentData().toString();
                    trendChannel->clear();
                    for (const auto& spec : channels) {
                        activeMonitorNames.insert(QString::fromStdString(spec.address), QString::fromStdString(spec.name));
                        const QString address = QString::fromStdString(spec.address);
                        if (monitorCounter && address == rs485Address) continue;
                        trendChannel->addItem(spec.name.empty() ? address
                            : QStringLiteral("%1 · %2").arg(QString::fromStdString(spec.name), address), address);
                    }
                    if (monitorCounter)
                        trendChannel->addItem(QStringLiteral("Счётчик RS-485 · M16P2"), rs485Address);
                    int selected = trendChannel->findData(previously);
                    if (selected < 0) {
                        for (int i = 0; i < trendChannel->count(); ++i)
                            if (trendChannel->itemText(i).contains(QStringLiteral("Ептм"), Qt::CaseInsensitive)) {
                                selected = i;
                                break;
                            }
                    }
                    if (selected >= 0) trendChannel->setCurrentIndex(selected);
                }
                // Коды обновляются с каждой группой. Интерфейс перерисовывается реже.
                // В график передаём исходные коды liborbita без сглаживания.
                QSet<QString> rawChannels;
                for (auto it = monitorAnalog.cbegin(); it != monitorAnalog.cend(); ++it)
                    rawChannels.insert(it.key());
                decoder->setDataCallback([this, rawChannels](const orbita::Snapshot& frame) {
                    std::lock_guard<std::mutex> lock(trendMutex);
                    for (const auto& channel : frame.values) {
                        if (rawChannels.contains(QString::fromStdString(channel.address))) continue;
                        if (!channel.valid || channel.updatedAt == std::chrono::steady_clock::time_point{}
                            || !std::isfinite(channel.value)) continue;
                        auto& last = trendLastUpdate[channel.address];
                        if (last == channel.updatedAt) continue;
                        last = channel.updatedAt;
                        const double t = std::chrono::duration<double>(
                            channel.updatedAt - trendOrigin).count();
                        if (t < 0) continue;
                        auto& series = trendSamples[channel.address];
                        series.emplace_back(t, channel.value);
                        while (!series.empty() && (series.size() > 2560
                            || series.front().x() < t - 15.0)) series.pop_front();
                    }
                });
                decoder->setInvertSignal(m8Invert->isChecked());
                if (!m8Mode) {
                    decoder->setGroupOriginCallback([this](const auto& words, int group, int cycle, std::optional<uint64_t> origin) {
                        consume(words, group, cycle, origin);
                    });
                }
            } else
#endif
            {
                decoder = std::make_unique<orbita::Orbita>(orbita::Informativity::M16, sampleRate);
                decoder->setGroupOriginCallback([this](const auto& words, int group, int cycle, std::optional<uint64_t> origin) {
                    consume(words, group, cycle, origin);
                });
            }
            bridge = std::make_unique<miltech::integration::OrbitaSampleBridge>(*source, *decoder);
            bridge->setErrorCallback([this](const std::string& message) {
                if (message.rfind("E2010: ADC buffer overrun;", 0) != 0) return;
                // Потеря отсчётов разрывает текущую выборку. Передачу и приём
                // не перезапускаем из потока чтения АЦП.
                std::lock_guard<std::mutex> lock(dataMutex);
                const auto detail = QString::fromStdString(message);
                if (reading) {
                    groupGap = true;
                    captureGapReason = detail;
                }
                if (counterGateActive) {
                    acquisitionFault = detail;
                    observeCounter = false;
                    stopCounterTransmission();
                }
                if (passiveCounter) acquisitionFault = detail;
                if (interfaceForScenario || coverageActive || (yasm && !gatePassed)) acquisitionFault = detail;
            });
            if (!bridge->start()) throw std::runtime_error(bridge->lastError());
            if (txProfile) startManchesterTransmission(std::move(*txProfile));
            if (start) start->setEnabled(false);
            if (stop) stop->setEnabled(true);
            if (port) port->setEnabled(false);
            if (adcChannel) adcChannel->setEnabled(false);
            if (counterToCom) counterToCom->setEnabled(false);
            if (interfaceMode) interfaceMode->setEnabled(false);
            if (yasmCodes) yasmCodes->setEnabled(false);
            if (yasmSettings) yasmSettings->setEnabled(false);
            if (m8Addresses) m8Addresses->setEnabled(false);
            if (profileBar) profileBar->setEnabled(false);
            if (m8Invert) m8Invert->setEnabled(false);
            if (graph) graph->clear();
            if (interfaceForScenario) page->setBoardTime(QStringLiteral("Бортовое время · ожидание маркера M16"));
            else if (manualBoardTime) manualBoardTime->setText(QStringLiteral("Бортовое время · ожидание приёма"));
            if (status) status->setText(monitor ? QStringLiteral("Ожидание синхронизации Орбиты") : yasmMode
                ? (yasmUsesController ? QStringLiteral("М2620 · подготовка передачи счётчика")
                                      : QStringLiteral("Ожидание кодов ЯСМ в M16P1A22"))
                : QStringLiteral("Ожидание двух непрерывных периодов счётчика 0–1023"));
            gateClock.start();
            refresh.start(60);
            if (sendCounter) {
                appendLog(QStringLiteral("RS-485: ожидание групп M16 перед передачей счётчика в %1.")
                    .arg(counterPort));
            }
            updateScenario();
        } catch (const std::exception& error) {
            endSession(QStringLiteral("Запуск не выполнен: %1").arg(QString::fromUtf8(error.what())));
        }
    }

    void startManchesterStage()
    {
        waitingForPoint = false;
        page->setYasmCountersVisible(true);
        try {
            const auto expected = simulation
                ? YasmCheck({simulatedYasmPattern.begin(), simulatedYasmPattern.end()})
                : YasmCheck::fromBusWords(discoveredYasmProfile.value().words());
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                streamMode = 1;
                observeCounter = false;
                passiveCounter = false;
                yasmUsesController = !simulation;
                yasmTxFence.reset();
                yasm = expected;
                gatePassed = false;
            }
            page->setStage(currentStage, QStringLiteral("Манчестер"), QStringLiteral("M16P1A22"),
                           QStringLiteral("код"), QStringLiteral("Манчестер"));
            gateClock.restart();
            setProgress(QStringLiteral("Манчестер · ожидание последовательности в M16P1A22."));
            if (!simulation) startManchesterTransmission(*discoveredYasmProfile);
        } catch (const std::exception& error) {
            endSession(QStringLiteral("Манчестер: %1").arg(QString::fromUtf8(error.what())));
        }
    }

    void startManchesterTransmission(Mb2620CounterProfile profile)
    {
        yasmTxStop.store(false);
        yasmTxStarted.store(false);
        appendLog(QStringLiteral("ЯСМ · М2620 SN %1 · %2 сообщений")
            .arg(profile.serial).arg(profile.messages.size()));
        yasmTx = QtConcurrent::run([this, profile = std::move(profile)] {
            QString error;
            tu::hardware::Mb2620Controller controller;
            if (!yasmTxStop.load() && controller.openSerial(profile.serial, &error))
                controller.transmitFrame(profile.messages, counterTimeoutMs + 2000, yasmTxStop,
                    [this] { yasmTxStarted.store(true); }, &error);
            return error;
        });
    }

    void stopCounterTransmission() noexcept
    {
        counterTxStopRequested.store(true);
    }

    bool counterTransmissionStopped() const
    {
        return pendingCounterPort.isEmpty() && (!counterTxWorker || counterTxWorker->isFinished());
    }

    // Вызывается со взятым dataMutex.
    QString passiveCounterStatus(std::chrono::steady_clock::time_point now) const
    {
        if (!counter.knowsEncoding())
            return QStringLiteral("RS-485 RX · M16P2 · групп %1 · байтов %2 · пропусков групп %3 · формат байтов не задан")
                .arg(counter.groupsReceived()).arg(counter.markedWords()).arg(counter.skippedGroups());
        const auto value = counter.latestValue();
        const bool fresh = value && now - monitorCounterUpdatedAt < std::chrono::seconds(1);
        const auto maximum = fresh ? counter.sawMaximum() : std::nullopt;
        return QStringLiteral("RS-485 RX · M16P2: %1 · %2 · принято %3 · непрерывно %4 · разрывов %5 · пропусков групп %6 · N: %7")
            .arg(value ? QString::number(*value) : QStringLiteral("—"))
            .arg(!value ? QStringLiteral("нет данных") : !fresh ? QStringLiteral("данные устарели")
                 : counter.passed() ? QStringLiteral("два периода подтверждены")
                 : counter.breaks() ? QStringLiteral("после разрыва") : QStringLiteral("свежие данные"))
            .arg(counter.decodedValues()).arg(fresh ? counter.contiguous() : 0)
            .arg(counter.breaks()).arg(counter.skippedGroups())
            .arg(maximum ? QString::number(*maximum) : QStringLiteral("—"));
    }

    void consume(const std::vector<uint16_t>& receivedWords, int group, int cycle, std::optional<uint64_t> origin)
    {
        std::lock_guard<std::mutex> lock(dataMutex);
        if (!acquisitionFault.isEmpty()) return;
#if BRP_ENABLE_MANUAL_TESTS
        const auto yafkGroup = yafkSessionProcessor.group(receivedWords, group, cycle, origin);
        const auto& words = yafkGroup.words();
#else
        const auto& words = receivedWords;
#endif
        if (adcRecoveryFrames && (simulation || origin) && words.size() == groupWords
            && group >= 1 && group <= 32 && cycle >= 1 && cycle <= 4) {
            const auto now = std::chrono::steady_clock::now();
            if (now - adcRecoveryFrameAt >= std::chrono::seconds(1)
                || (adcRecoveryFrames->complete() && !adcRecoveryFrames->healthy()))
                adcRecoveryFrames.emplace();
            adcRecoveryFrameAt = now;
            if (!adcRecoveryFrames->complete()) adcRecoveryFrames->observe(group, cycle, words.size());
        }
        if (powerFrames && (simulation || (origin && *origin >= powerFrames->fence))
            && group >= 1 && group <= 32 && cycle >= 1 && cycle <= 4 && words.size() == groupWords) {
            auto& frames = *powerFrames;
            const auto receivedAt = std::chrono::steady_clock::now();
            if (frames.groups && receivedAt - frames.last >= std::chrono::seconds(1))
                frames.windowsHealthy = false;
            frames.last = receivedAt;
            ++frames.groups;
            frames.window.observe(group, cycle, words.size());
            if (frames.window.complete()) {
                frames.seenCompleteWindow = true;
                frames.lastWindowHealthy = frames.window.healthy();
                frames.windowsHealthy &= frames.lastWindowHealthy;
                frames.window = {};
            }
        }
        if (yasm && (!yasmUsesController || (yasmTxFence && origin && *origin >= *yasmTxFence)))
            yasm->consume(words, group, cycle);
        if (counterBurstFence && origin && *origin >= *counterBurstFence)
            counterFenceReady = true;
        if (observeCounter && (!counterBurstFence || !counterFenceReady)) {
            const auto now = std::chrono::steady_clock::now();
            if (passiveCounter && !counterExpired && counter.latestValue()
                && now - monitorCounterUpdatedAt >= std::chrono::seconds(1)) {
                counter.gap();
                counterExpired = true;
            }
            const auto count = counter.decodedValues();
            counter.consume(words, group, cycle);
            if (count != counter.decodedValues()) {
                monitorCounterUpdatedAt = now;
                counterExpired = false;
                if (commonOverviewActive) {
                    const auto recent = counter.recent();
                    const auto added = std::min<std::size_t>(recent.size(), counter.decodedValues() - count);
                    commonCounterTrace.insert(commonCounterTrace.end(), recent.end() - added, recent.end());
                    while (commonCounterTrace.size() > 2049) commonCounterTrace.pop_front();
                }
            }
            if (counter.passed() && !passiveCounter) {
                observeCounter = false;
                // RX verdict is independent of the finite TX producer.
            }
        }
        if (commonOverviewActive && group >= 1 && group <= 32 && cycle >= 1 && cycle <= 4
            && words.size() == groupWords) {
            const int ordinal = (cycle - 1) * 32 + group - 1;
            const auto receivedAt = std::chrono::steady_clock::now();
            const bool gap = commonOrdinal >= 0 && (ordinal != (commonOrdinal + 1) % groupsPerSecond
                || receivedAt - commonLastGroup >= std::chrono::seconds(1));
            commonOrdinal = ordinal;
            commonLastGroup = receivedAt;
            // Очередь относится только к обзору. Задержавшийся UI может пропустить
            // старые группы для экрана, а измерение продолжает получать каждую группу.
            if (overviewGroups.size() == groupsPerSecond / 2) {
                overviewGroups.pop_front();
                overviewGroups.front().interrupted = true;
            }
            overviewGroups.push_back({words, gap, receivedAt});
        }
        if (!monitorAnalog.isEmpty() && group >= 1 && group <= 32 && cycle >= 1 && cycle <= 4
            && words.size() == groupWords) {
            const int ordinal = (cycle - 1) * 32 + group - 1;
            const bool gap = monitorOrdinal >= 0 && ordinal != (monitorOrdinal + 1) % groupsPerSecond;
            const int distance = monitorOrdinal < 0 ? 1
                : std::max(1, (ordinal - monitorOrdinal + groupsPerSecond) % groupsPerSecond);
            monitorOrdinal = ordinal;
            const auto receivedAt = std::chrono::steady_clock::now();
            constexpr double groupPeriod = 1.0 / groupsPerSecond;
            std::lock_guard<std::mutex> trendLock(trendMutex);
            const double observed = std::chrono::duration<double>(receivedAt - trendOrigin).count();
            if (rawTrendLastGroup == std::chrono::steady_clock::time_point{} || gap)
                rawTrendGroupStart = std::max(rawTrendGroupStart + groupPeriod * distance, observed - groupPeriod);
            else
                rawTrendGroupStart += groupPeriod;
            rawTrendLastGroup = receivedAt;
            for (auto it = monitorAnalog.begin(); it != monitorAnalog.end(); ++it) {
                auto& point = it.value();
                auto& raw = trendSamples[it.key().toStdString()];
                const double missing = std::numeric_limits<double>::quiet_NaN();
                if (gap) {
                    raw.emplace_back(rawTrendGroupStart, missing);
                    point.window = {};
#if BRP_ENABLE_MANUAL_TESTS
                    point.observationWindowCount = 0;
                    point.comparison = {};
                    point.completedComparison = {};
#endif
                }
                bool received = false;
                for (auto slot = point.layout.firstWord; slot < words.size(); slot += point.layout.stride) {
                    if (!simulation && words[slot] == 0x2aa) continue;
                    const auto word = words[slot] & 0x7ff;
                    const double stamp = rawTrendGroupStart + groupPeriod * slot / groupWords;
                    point.latest = (word >> point.shift) & 0x3ff;
#if BRP_ENABLE_MANUAL_TESTS
                    point.comparison.add(yafkGroup.observeAt(slot), point.latest);
#endif
                    raw.emplace_back(stamp, point.latest);
                    point.window.add(point.latest);
                    received = true;
                }
                if (received) point.latestAt = receivedAt;
                while (!raw.empty() && (raw.size() > 65536 || raw.front().x() < rawTrendGroupStart - 15.0))
                    raw.pop_front();
                if (point.window.finishGroup()) {
#if BRP_ENABLE_MANUAL_TESTS
                    point.observationWindowCount = point.window.completedCount;
                    point.completedComparison = point.comparison;
                    point.comparison = {};
#endif

                }
            }
        }
        if (coverageActive && (simulation || (coverageFreshFence && origin && *origin >= *coverageFreshFence))) {
            if (group >= 1 && group <= 32 && cycle >= 1 && cycle <= 4 && words.size() == groupWords) {
                coverageLastGroup = std::chrono::steady_clock::now();
                if (const auto window = coverageWindow.observe(group, cycle, words.size())) {
                    for (auto& point : coverage)
                        point.samples[*window].consume(words, checks[point.check], point.channel, group, cycle, 0, !simulation);
                }
            }
        }
        if (!reading || captureComplete() || groupGap || captureTimedOut()) return;
        // Время callback не является временем захвата. Не смешиваем старые группы.
        if (!simulation && (!captureFreshFence || !origin || *origin < *captureFreshFence)) {
            ++captureRejectedGroups;
            if (!origin) ++captureMissingOrigin;
            else if (captureFreshFence && *origin < *captureFreshFence) {
                ++captureBeforeFence;
                if (!groupCount && words.size() == groupWords && group >= 1 && group <= 32
                    && cycle >= 1 && cycle <= 4
                    && (!captureLastBeforeFence || *origin > *captureLastBeforeFence)) {
                    if (captureLastBeforeFence) captureFenceProgressMs = captureClock.elapsed();
                    captureLastBeforeFence = origin;
                }
            }
            if (groupCount) {
                groupGap = true;
                captureGapReason = QStringLiteral("отклонённая группа внутри выборки");
                restartCaptureAfterGapLocked();
            }
            return;
        }
        if (group < 1 || group > 32 || cycle < 1 || cycle > 4 || words.size() != groupWords) {
            groupGap = true;
            captureGapReason = QStringLiteral("неполная группа или некорректный индекс");
            restartCaptureAfterGapLocked();
            return;
        }
        const int ordinal = (cycle - 1) * 32 + group - 1;
        groupGap = groupCount && ordinal != (lastOrdinal + 1) % groupsPerSecond;
        if (groupGap) {
            captureGapReason = QStringLiteral("нарушение последовательности групп");
            restartCaptureAfterGapLocked();
            return;
        }
        lastOrdinal = ordinal;
        if (!groupCount) {
            captureFirstOrigin = origin;
            if (!freshCaptureClock.isValid()) freshCaptureClock.start();
        }
        ++groupCount;
        const auto& check = checks.at(activeCheck);
        bool missingWords = false;
        CodeRange groupCodes;
        groupCodes.collectRaw = codes.collectRaw;
        const auto elapsedNs = captureClock.nsecsElapsed();
        if (yafkCapture) {
            const auto layout = check.layouts.at(activeChannel);
            const auto mask = (1u << check.bits) - 1u;
            const auto shift = check.shifts.at(activeChannel);
            const auto start = yafkCapture->accepted().size();
            std::size_t examined = 0, missing = 0;
            for (auto slot = layout.firstWord; slot < words.size(); slot += layout.stride) {
                const auto word = miltech::yafk::DataProcessor(miltech::yafk::Profile::Unverified).observe(words[slot]);
                ++examined;
                if (word.matchesInitializationPattern) ++missing;
                const auto value = (word.payload >> shift) & mask;
                yafkCapture->append({word.rawWord, value, static_cast<unsigned>(slot), group, cycle, elapsedNs});
            }
            if (examined) captureLinkQuality.appendGroup(missing, examined);
            missingWords = missing > 0;
            const auto& accepted = yafkCapture->accepted();
            for (auto i = start; i < accepted.size(); ++i) {
                const auto& s = accepted[i];
                groupCodes.minimum = groupCodes.count ? std::min(groupCodes.minimum, s.code) : s.code;
                groupCodes.maximum = groupCodes.count ? std::max(groupCodes.maximum, s.code) : s.code;
                ++groupCodes.count;
                groupCodes.raw.push_back({static_cast<uint16_t>(s.rawWord & 0x7ffu), s.code,
                    s.wordIndex, s.group, s.cycle, s.elapsedNanoseconds});
            }
        } else
        if (simulatedVoltagePoint) {
            // Меняются только полезные биты выбранного канала в уже принятой группе.
            // Проверка номеров, полноты и сбор экстремумов идут обычным путём.
            auto groupWordsForPoint = words;
            const auto layout = check.layouts[activeChannel];
            const auto shift = check.shifts[activeChannel];
            const auto mask = ((1u << check.bits) - 1u) << shift;
            const auto data = (simulatedVoltagePoint->frameCode << shift) & mask;
            for (auto slot = layout.firstWord; slot < words.size(); slot += layout.stride)
                groupWordsForPoint[slot] = static_cast<uint16_t>((words[slot] & ~mask) | data);
            groupCodes.consume(groupWordsForPoint, check, activeChannel, group, cycle, elapsedNs);
        } else {
            groupCodes.consume(words, check, activeChannel, group, cycle, elapsedNs);
        }
        if (groupCodes.count) {
            const auto receivedAt = std::chrono::steady_clock::now();
            if (!codes.firstGroupAt) codes.firstGroupAt = receivedAt;
            codes.lastGroupAt = receivedAt;
        }
        codes.merge(groupCodes);
        // Пропуски сохраняют своё положение только в визуальном ряду.
        // Расчётная выборка по-прежнему формируется отдельно.
        if (check.scale) {
            const auto missing = std::numeric_limits<double>::quiet_NaN();
            minimumTrace.append(groupCodes.count ? check.scale->volts(groupCodes.minimum) : missing);
            maximumTrace.append(groupCodes.count ? check.scale->volts(groupCodes.maximum) : missing);
            traceInterruptions.append(missingWords || !groupCodes.count);
            traceSeconds.append(double(elapsedNs) / 1.0e9);
        } else if (groupCodes.count && check.bits == 1) {
            minimumTrace.append(groupCodes.minimum);
            maximumTrace.append(groupCodes.maximum);
        }
    }

    void updateTrendVisibility()
    {
        if (!detailTrend) return;
        const bool visible = selectedMode() >= 2 && plotEnabled->isChecked()
            && plotView->currentIndex() == 1;
        trendChannel->setVisible(visible);
        const bool counterTrend = monitorCounterActive && trendChannel->currentData().toString() == rs485Address;
        trendWindow->setVisible(visible && !counterTrend);
        detailTrend->configure(counterTrend ? QStringLiteral("RS-485 · последние значения")
                                             : QStringLiteral("Тренд · код Орбиты"), QStringLiteral("код"), {});
        detailTrend->setToolTip(counterTrend ? QString() : QStringLiteral("Ctrl + колесо — масштаб времени."));
        detailTrend->setVisible(visible);
    }

    void accumulateOverview(const OverviewGroup& group)
    {
        const auto& words = group.words;
        const auto gap = group.interrupted;
        const auto at = liveSeconds(group.at);
        for (std::size_t i = 0; i < tuAddressChannels.size(); ++i) {
            const auto [checkIndex, channel] = tuAddressChannels[i];
            const auto& check = checks[checkIndex];
            const auto layout = check.layouts[channel];
            const auto mask = (1u << check.bits) - 1;
            const auto shift = check.shifts[channel];
            auto& reading = commonLatest[static_cast<qsizetype>(i)];
            auto& window = commonStatistics[static_cast<qsizetype>(i)];
            const bool analog = check.bits != 1;
            if (gap) window = {};
            reading = {};
            reading.interrupted = gap;
            for (auto slot = layout.firstWord; slot < words.size(); slot += layout.stride) {
                const auto raw = words[slot];
                if (!simulation && raw == 0x02AA) {
                    reading.interrupted = true;
                    continue;
                }
                const auto code = ((raw & 0x7ffu) >> shift) & mask;
                reading.current = code;
                reading.minimum = std::min(reading.minimum.value_or(code), code);
                reading.maximum = std::max(reading.maximum.value_or(code), code);
                if (analog) window.add(code);
            }
            if (check.scale && i < liveM16.size()) {
                const auto missing = std::numeric_limits<double>::quiet_NaN();
                auto& points = liveM16[i];
                if (reading.interrupted) points.emplace_back(at, missing);
                // Пики внутри группы наносятся в одной временной позиции.
                if (reading.minimum != reading.maximum) {
                    points.emplace_back(at, check.scale->volts(*reading.minimum));
                    points.emplace_back(at, check.scale->volts(*reading.maximum));
                }
                points.emplace_back(at, reading.current ? check.scale->volts(*reading.current) : missing);
                while (!points.empty() && points.front().x() < at - 15.0) points.pop_front();
            }
            if (analog) {
                window.finishGroup();
                if (const auto& statistics = window.statistics; reading.current && statistics) {
                    reading.minimum = static_cast<unsigned>(statistics->minimum);
                    reading.maximum = static_cast<unsigned>(statistics->maximum);
                    reading.mean = statistics->mean;
                }
            }
        }
    }

    double liveSeconds(std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now()) const
    {
        return std::chrono::duration<double>(at - liveEpoch).count();
    }

    void appendLiveMeter(double value, std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now())
    {
        if (currentStage < 3 || !std::isfinite(value)) return;
        const auto second = liveSeconds(at);
        liveV7.emplace_back(second, value);
        while (!liveV7.empty() && liveV7.front().x() < second - 15.0) liveV7.pop_front();
    }

    void queueLiveMeter(unsigned id, double value)
    {
        const auto at = std::chrono::steady_clock::now();
        QMetaObject::invokeMethod(&window, [this, id, value, at] {
            if (id == pointId) {
                appendLiveMeter(value, at);
                if (currentStage >= 3) page->setLiveMeterReading(value);
            }
        }, Qt::QueuedConnection);
    }

    void renderLiveTrend()
    {
        if (currentStage < 3 || powerLimitsRun || atManchesterStage()) return;
        const auto point = voltagePoints.at(currentStage - 3);
        const auto channel = std::find(tuAddressChannels.begin(), tuAddressChannels.end(), point);
        QVector<QPointF> m16;
        if (channel != tuAddressChannels.end()) {
            const auto index = static_cast<std::size_t>(channel - tuAddressChannels.begin());
            if (index < liveM16.size()) m16 = QVector<QPointF>(liveM16[index].begin(), liveM16[index].end());
        }
        page->setLiveTrend(m16, QVector<QPointF>(liveV7.begin(), liveV7.end()), liveSeconds());
    }

    void updateCommonOverview()
    {
        if (!interfaceForScenario || currentStage < 0) return;
        QVector<double> saw;
        std::deque<OverviewGroup> groups;
        QVector<int> presence;
        QString summary;
        // Copy a coherent presentation snapshot while holding the model lock.
        // All QString formatting and widget calls are outside that critical section.
        const int stage = currentStage;
        bool fresh = false, gate = false;
        bool hadGroups = false;
        std::size_t coverageCount = 0, present = 0;
        QString counterStatus;
        M16PresenceWindow windowSnapshot;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            fresh = commonOverviewActive
                && commonLastGroup != std::chrono::steady_clock::time_point{}
                && now - commonLastGroup < std::chrono::seconds(1);
            const bool counterFresh = monitorCounterUpdatedAt != std::chrono::steady_clock::time_point{}
                && now - monitorCounterUpdatedAt < std::chrono::seconds(1);
            if (currentStage <= 2) {
                if (streamMode == 1 && yasm) {
                    const auto trace = yasm->trace();
                    if (fresh) saw = QVector<double>(trace.begin(), trace.end());
                } else if (gatePassed || counterFresh) {
                    saw = QVector<double>(commonCounterTrace.begin(), commonCounterTrace.end());
                }
            }
            if (passiveCounter && stage <= 2)
                counterStatus = gatePassed ? QStringLiteral("RS-485 RX · M16P2 · последовательность подтверждена")
                                           : QStringLiteral("RS-485 RX · M16P2 · ожидание");
            gate = gatePassed;
            hadGroups = commonOrdinal >= 0;
            groups.swap(overviewGroups);
            if (stage == 2) {
                present = static_cast<std::size_t>(std::count_if(coverage.begin(), coverage.end(), [](const auto& point) {
                    return presentInBothWindows(point.samples);
                }));
                coverageCount = coverage.size();
                windowSnapshot = coverageWindow;
                presence.reserve(static_cast<qsizetype>(coverageCount));
                for (const auto& point : coverage)
                    presence.append(int(point.samples[0].count > 0) + int(point.samples[1].count > 0));
            }
        }
        for (const auto& group : groups) accumulateOverview(group);
        QVector<TelemetryChannelReading> readings(commonLatest.size());
        for (qsizetype i = 0; i < readings.size(); ++i) {
            if (fresh) readings[i] = commonLatest[i];
            else readings[i].interrupted = hadGroups;
            if (i < presence.size()) readings[i].presenceWindows = presence[i];
        }
        summary = fresh ? QStringLiteral("M16 · приём данных")
            : hadGroups ? QStringLiteral("M16 · потеря связи") : QStringLiteral("M16 · ожидание данных");
        if (stage <= 2 && !counterStatus.isEmpty()) summary += QStringLiteral("  |  ") + counterStatus;
        else if (stage == 0 && gate) summary += QStringLiteral("  |  Последовательность подтверждена");
        if (stage == 2 && windowSnapshot.complete()) {
            const bool allPresent = coverageCount != 0 && present == coverageCount;
            summary += QStringLiteral("  |  ") + (fresh && windowSnapshot.healthy() && allPresent
                ? QStringLiteral("Все адреса присутствуют")
                : brp::ui::coverageMessage(fresh, windowSnapshot.healthy(), allPresent));
        }
        page->setTelemetrySnapshot(summary, readings);
        renderLiveTrend();
        // Keep the interface plot unchanged during measurements.
        if (currentStage > 0 && currentStage <= 2) page->setSeries(saw);
    }

    bool recoverAdcOverrun()
    {
        QString loss;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            if (simulatedAdcOverrun && ((reading && groupCount) || atManchesterStage())
                && acquisitionFault.isEmpty()
                && simulatedAdcOverrun(currentStage))
                acquisitionFault = QStringLiteral("E2010: ADC buffer overrun; имитация.");
            loss = acquisitionFault;
            if (!loss.isEmpty()) {
                groupGap = true;
                captureGapReason = loss;
            }
        }
        if (loss.isEmpty()) return false;
        const auto detail = QStringLiteral("Потеря отсчётов Орбиты: %1").arg(loss);
        if (currentStage < 0 || (streamMode != 0 && !atManchesterStage()) || lastAdcRecoveryStage == currentStage
            || adcRecovery != AdcRecovery::Idle) {
            endSession(detail, RunVerdict::Error);
            return true;
        }
        // Действующая операция должна закончить снятие воздействия. Её
        // обработчик сохраняет аппаратную ошибку, если OFF не подтверждён.
        if (analogWatcher || bbPrBusy || powerWatcher || preparingIsd || meterBusy) {
            if (analogWatcher) cancelAnalog.store(true);
            if (bbPrBusy) cancelBbPr.store(true);
            setProgress(QStringLiteral("Переполнение Е20-10. Ожидание завершения операции стенда."));
            return true;
        }
        lastAdcRecoveryStage = currentStage;
        stageAwaitingFifo.reset();
        pointActive = waitingForPoint = pendingDecision = equipmentFaultPaused = forcedOkActive = false;
        page->setRetryAvailable(false);
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            reading = coverageActive = false;
        }
        if (!recordStage(RunVerdict::Error, detail)
            || !recordStageEvent("ADC_POINT_OVERRUN", detail)) {
            if (currentStage >= 0) endSession(QStringLiteral("Не удалось сохранить прерванную попытку."), RunVerdict::Error, true);
            return true;
        }
        adcRecovery = AdcRecovery::Closing;
        setProgress(QStringLiteral("Переполнение Е20-10. Закрываем захват и очищаем очередь."));
        if (powerLimitsRun && currentStage >= 3)
            page->setPowerLimitStatus(QStringLiteral("Переполнение Е20-10"), QStringLiteral("Закрываем захват."));
        shutdown(true);
        return true;
    }

    void resumeAdcPoint()
    {
        adcRecovery = AdcRecovery::Idle;
        // Только пункт RS-485 заново подтверждает счётчик. Для остальных
        // остаётся ранее записанный результат интерфейсной проверки.
        gatePassed = currentStage != 0;
        gateClock.restart();
        if (!recordStageEvent("ADC_POINT_RETRY", QStringLiteral("Получены свежие M16. Повторяется только текущий пункт."))) return;
        if (currentStage == 0) setProgress(QStringLiteral("Повтор проверки RS-485 по свежим кадрам."));
        else if (atManchesterStage()) {
            gatePassed = false;
            setProgress(QStringLiteral("Повтор проверки «Манчестер» по свежим кадрам."));
        } else if (currentStage == 1) startIsdPreparation();
        else if (currentStage == 2) beginCoverage();
        else if (powerLimitsRun) {
            powerLimitOutcome.clear();
            powerLimitPassed = false;
            setPowerLimitVoltage(false);
        } else enterMeasurementStage();
    }

    void update()
    {
        if (recoverAdcOverrun()) return;
        if (counterTxWorker) {
            const auto txError = counterTxWorker->lastError();
            if (!txError.isEmpty()) {
                endSession(txError);
                return;
            }
        }
        if (bridge) {
            const auto warning = bridge->takeWarning();
            if (!warning.empty()) {
                appendLog(QStringLiteral("Е20-10 потерял отсчёты: %1. Для нового аппаратного сбора остановите и запустите приём.")
                    .arg(QString::fromStdString(warning)));
            }
        }
        const auto sourceError = bridge->lastError();
        if (manualHoldWatcher) {
            bool fresh = false;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                const auto sample = monitorAnalog.constFind(manualHoldAddress);
                fresh = sample != monitorAnalog.cend()
                    && std::chrono::steady_clock::now() - sample->latestAt <= std::chrono::seconds(1);
            }
            if (!fresh || !trendChannel || trendChannel->currentData().toString() != manualHoldAddress)
                cancelManualHold.store(true);
        }
        if (!sourceError.empty() || !bridge->isRunning()) {
            if (interfaceForScenario) page->clearTelemetrySnapshot();
            endSession(QStringLiteral("Ошибка потока Орбита: %1").arg(QString::fromStdString(sourceError)));
            return;
        }

        if (adcRecovery != AdcRecovery::Idle) {
            if (adcRecovery == AdcRecovery::Syncing) {
                bool fresh;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    fresh = adcRecoveryFrames && adcRecoveryFrames->healthy()
                        && std::chrono::steady_clock::now() - adcRecoveryFrameAt < std::chrono::seconds(1);
                    if (fresh) adcRecoveryFrames.reset();
                }
                if (fresh) {
                    if (powerLimitsRun && currentStage >= 3) {
                        adcRecovery = AdcRecovery::RestoringPower;
                        setPowerLimitVoltage(true);
                    } else resumeAdcPoint();
                } else if (gateClock.elapsed() >= powerLimitRecoveryTimeoutMs) {
                    endSession(QStringLiteral("После переоткрытия Е20-10 не подтверждены свежие M16."), RunVerdict::Error, true);
                }
            }
            return;
        }
        if (stageAwaitingFifo) {
            if (source->fifoCheckPending() || recoverAdcOverrun()) return;
            auto stage = std::exchange(stageAwaitingFifo, std::nullopt);
            commitStage(stage->verdict, stage->message, std::move(stage->measurements), stage->skipped,
                        stage->continueAfterFail);
            return;
        }

        if (!pendingCounterPort.isEmpty()) {
            bool synchronized = false;
            bool missingFence = false;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                if (!counterBurstFence && counter.groupsReceived() >= 2 && !counterTxStopRequested.load()) {
                    counterBurstFence = source ? source->freshSampleFence() : std::nullopt;
                    missingFence = !counterBurstFence;
                    observeCounter = false;
                }
                synchronized = counterBurstFence && counterFenceReady && !counterTxStopRequested.load();
                if (synchronized) {
                    counter = CounterCheck(true);
                    observeCounter = true;
                    counterBurstFence.reset();
                }
            }
            if (missingFence) {
                endSession(QStringLiteral("RS-485: не удалось установить границу свежих отсчётов M16"));
                return;
            }
            if (synchronized) {
                const auto txPort = std::exchange(pendingCounterPort, QString{});
                appendLog(QStringLiteral("RS-485: группы M16 получены, передаются два периода и завершающий ноль в %1.")
                    .arg(txPort));
                // Пустой vector может иметь нулевой data(). Qt считает
                // QByteArray(nullptr, 0) пустым маркером конца передачи.
                counterTxWorker = std::make_unique<tu::hardware::SerialTxWorker>(
                    txPort, counterBaud, 10, counterTxStopRequested,
                    [burst = CounterBurst{}]() mutable {
                        const auto bytes = burst.next(128);
                        if (bytes.empty()) return QByteArray{};
                        return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                                          static_cast<qsizetype>(bytes.size()));
                    }, counterTimeoutMs + 2000);
                gateClock.restart();
                counterTxWorker->start();
            }
        }

        const auto boardSeconds = decoder->getBoardTimeSeconds();
        const auto boardText = boardSeconds ? (decoder->isBoardTimeFresh(std::chrono::seconds(2))
            ? QStringLiteral("Бортовое время · %1 с").arg(*boardSeconds)
            : QStringLiteral("Бортовое время · %1 с (нет свежей отметки)").arg(*boardSeconds))
             : streamMode == 2 ? QStringLiteral("Бортовое время · M8: декодирование МТВ недоступно")
                                  : QStringLiteral("Бортовое время · ожидание маркера M16");
        if (interfaceForScenario) page->setBoardTime(boardText);
        else if (manualBoardTime && manualBoardTime->text() != boardText) manualBoardTime->setText(boardText);

        updateCommonOverview();
        if (powerLimitsRun && currentStage >= 3) {
            updatePowerLimit();
            return;
        }

        if (analogWatcher) {
            QVector<double> minimum, maximum, seconds;
            QVector<bool> interruptions;
            int groups, targetGroups;
            QString adaptiveProgress;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                if (!reading) return;
                minimum = minimumTrace;
                maximum = maximumTrace;
                interruptions = traceInterruptions;
                seconds = traceSeconds;
                groups = groupCount;
                targetGroups = captureGroupTarget;
#if BRP_ENABLE_MANUAL_TESTS
                if (yafkCapture)
                    adaptiveProgress = QStringLiteral("DEV: накопление %1/%2 отсч. · пропуски %3 · текущая серия %4")
                        .arg(static_cast<qulonglong>(yafkCapture->accepted().size()))
                        .arg(static_cast<qulonglong>(yafkCapture->target()))
                        .arg(static_cast<qulonglong>(yafkCapture->missing()))
                        .arg(static_cast<qulonglong>(yafkCapture->currentMissingRun()));
#endif
            }
            if (!minimum.isEmpty()) page->setSeries(minimum, maximum, interruptions, seconds);
            if (!analogStop)
                setProgress(adaptiveProgress.isEmpty()
                    ? QStringLiteral("Захват M16: %1 из %2 групп.").arg(groups).arg(targetGroups)
                    : adaptiveProgress);
            return;
        }

        if (streamMode >= 2) {
            const auto snapshot = decoder->getSnapshot();
            const auto now = std::chrono::steady_clock::now();
            QStringList values;
#if BRP_ENABLE_MANUAL_TESTS
            QStringList observations;
            const bool passiveObservation = !interfaceForScenario && currentStage < 0 && streamMode == 3
                && !manualHoldWatcher && !manualIsdBusy && !pointActive && !bbPrBusy;
            const int observationScope = experimentScope ? experimentScope->currentData().toInt() : 0;
            const auto observationInScope = [&](const std::string& address) {
                if (!observationScope) return true;
                return std::any_of(checks.cbegin(), checks.cend(), [&](const FrameCheck& check) {
                    const bool otherGroup = observationScope == 3 ? check.cell == "ЯГР2" : check.cell == "ЯГР1";
                    return !otherGroup && std::find(check.addresses.cbegin(), check.addresses.cend(), address) != check.addresses.cend();
                });
            };
#endif
            QVector<brp::ui::HistoryPlot::BarValue> bars;
            const bool compact = plotEnabled->isChecked() && snapshot.values.size() > 8;
            const auto selectedAddress = trendChannel->currentData().toString();
            int channelNumber = 0;
            QHash<QString, AnalogMonitorPoint> averages;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                // Копируем под блокировкой, чтобы изменение хеша в потоке
                // декодера не вызвало отложенное глубокое копирование.
                averages = monitorAnalog;
                averages.detach();
            }
            for (const auto& channel : snapshot.values) {
                const auto address = QString::fromStdString(channel.address);
                // M16P2 отображается по значениям декодера счётчика.
                if (monitorCounterActive && address == rs485Address) continue;
                ++channelNumber;
                const auto average = averages.constFind(address);
                const bool averaged = average != averages.cend();
                // Последний принятый код остаётся виден при паузе, с явной
                // пометкой возраста.
                const auto updatedAt = averaged ? average->latestAt : channel.updatedAt;
                const bool received = updatedAt != std::chrono::steady_clock::time_point{}
                    && (averaged || channel.valid);
                const auto age = now - updatedAt;
                const bool fresh = received && age < std::chrono::seconds(2);
                const double value = averaged ? average->latest : channel.value;
                const auto statistics = received && averaged ? average->window.statistics : std::nullopt;
                const auto name = activeMonitorNames.value(address);
                const auto label = name.isEmpty() ? address : QStringLiteral("%1 · %2").arg(name, address);
                QString measurement = received ? QString::number(value) : QStringLiteral("нет отсчёта");
                if (received && !fresh)
                    measurement += QStringLiteral(" (устарело, %1 с)")
                        .arg(std::chrono::duration<double>(age).count(), 0, 'f', 1);
                if (statistics && address == selectedAddress)
                    measurement += QStringLiteral(" · сред. %1 · полуразмах %2 · мин. %3 · макс. %4")
                        .arg(statistics->mean, 0, 'f', 1).arg(statistics->halfRange(), 0, 'f', 1)
                        .arg(statistics->minimum).arg(statistics->maximum);
                if (!compact || address == selectedAddress)
                    values.append(QStringLiteral("%1 = %2").arg(label, measurement));
#if BRP_ENABLE_MANUAL_TESTS
                if (passiveObservation && averaged && observationInScope(channel.address)) {
                    QString observation = received ? QString::number(value) : QStringLiteral("нет отсчёта");
                    if (received && !fresh) observation += QStringLiteral(" (устарело)");
                    if (statistics) {
                        observation += QStringLiteral(" · n=%1 · сред. %2 · мин. %3 · макс. %4")
                            .arg(average->observationWindowCount).arg(statistics->mean, 0, 'f', 1)
                            .arg(statistics->minimum).arg(statistics->maximum);
                        const auto& comparison = average->completedComparison;
                        observation += QStringLiteral(" · 0x2AA: %1/%2 · вне совпадений: %3")
                            .arg(static_cast<qulonglong>(comparison.matches))
                            .arg(static_cast<qulonglong>(comparison.all.count))
                            .arg(static_cast<qulonglong>(comparison.outsidePattern.count));
                    }
                    observations.append(QStringLiteral("%1 = %2").arg(label, observation));
                }
#endif
                if (plotEnabled->isChecked()) {
                    const auto barName = name.isEmpty() ? address : name;
                    bars.append({compact ? QStringLiteral("%1 · %2").arg(channelNumber).arg(barName) : barName,
                                 value, received, !fresh, address, statistics});
                }
            }
            QString counterStatus;
            QVector<double> counterTrend;
            if (monitorCounterActive) {
                std::lock_guard<std::mutex> lock(dataMutex);
                const auto latest = counter.latestValue();
                if (plotEnabled->isChecked())
                    bars.append({QStringLiteral("Счётчик RS-485"), double(latest.value_or(0)), latest.has_value(),
                        !latest || now - monitorCounterUpdatedAt >= std::chrono::seconds(2), rs485Address, {}});
                if (plotView->currentIndex() == 1 && selectedAddress == rs485Address
                    && latest && now - monitorCounterUpdatedAt < std::chrono::seconds(2)) {
                    const auto recent = counter.recent();
                    counterTrend = QVector<double>(recent.begin(), recent.end());
                }
                counterStatus = passiveCounterStatus(now);
            }
            if (monitorCounterLabel && monitorCounterActive && monitorCounterLabel->text() != counterStatus)
                monitorCounterLabel->setText(counterStatus);
            // TX lifetime is controlled by the counter consumer and dedicated test.
            if (plotEnabled->isChecked()) {
                monitorPlot->setBars(std::move(bars));
                if (plotView->currentIndex() == 1 && monitorCounterActive && selectedAddress == rs485Address) {
                    detailTrend->setSeries(counterTrend);
                } else if (plotView->currentIndex() == 1) {
                    const auto address = trendChannel->currentData().toString().toStdString();
                    QVector<QPointF> raw;
                    double elapsed = 0.0;
                    {
                        std::lock_guard<std::mutex> lock(trendMutex);
                        elapsed = std::chrono::duration<double>(now - trendOrigin).count();
                        const auto it = trendSamples.find(address);
                        const double windowSeconds = trendWindow->currentData().toDouble();
                        if (averages.contains(QString::fromStdString(address))
                            && rawTrendLastGroup != std::chrono::steady_clock::time_point{}) {
                            elapsed = rawTrendGroupStart + 1.0 / groupsPerSecond
                                + std::chrono::duration<double>(now - rawTrendLastGroup).count();
                        }
                        if (it != trendSamples.end()) {
                            const auto& points = it->second;
                            const auto first = std::lower_bound(points.begin(), points.end(), elapsed - windowSeconds,
                                [](const QPointF& point, double left) { return point.x() < left; });
                            raw = QVector<QPointF>(first, points.end());
                        }
                    }
                    detailTrend->setTimedSeries({trendChannel->currentText(), std::move(raw), elapsed,
                        trendWindow->currentData().toDouble()});
                }
            }
            // Для M16 getErrors() возвращает счётчики ошибок.
            // Для M8 выводим проценты, поскольку декодер возвращает долю ошибок.
            const bool m8 = streamMode == 2;
            const auto heading = m8
                ? QStringLiteral("M8 · групп %1 · ошибки фраз %2 %% · ошибки групп %3 %%")
                : QStringLiteral("M16 · групп %1 · счётчики ошибок: фразы %2, группы %3");
            const auto syncStatus = !m8 && snapshot.stats.frames_processed == 0 && gateClock.elapsed() >= 1500
                ? QStringLiteral("\nСинхронизация M16 не найдена. Проверьте сигнал на выбранном входе Е20-10 и полярность.")
                : QString();
            QString monitorStatus = heading.arg(snapshot.stats.frames_processed)
                .arg(snapshot.stats.phrase_error_percent).arg(snapshot.stats.group_error_percent)
                + syncStatus + QLatin1Char('\n') + values.join(QLatin1Char('\n'));
#if BRP_ENABLE_MANUAL_TESTS
            if (experimentText) {
                QString text = QStringLiteral("DEV ЯФК · %1 · числовые наблюдения без вердиктов")
                    .arg(QString::fromLatin1(miltech::yafk::profileId(yafkSessionProcessor.profile())));
                if (!passiveObservation)
                    text = QStringLiteral("Эксперимент доступен только при пассивном наблюдении M16.");
                else {
                    text += QLatin1Char('\n') + (observations.isEmpty()
                        ? QStringLiteral("Нет наблюдаемых числовых каналов выбранной группы.")
                        : observations.join(QLatin1Char('\n')));
                }
                if (experimentText->text() != text) experimentText->setText(text);
            }
#endif
            status->setText(monitorStatus);
            if (!m8 && !manualFramesReady && snapshot.stats.frames_processed > 0) {
                manualFramesReady = true;
                updateCaptureControls();
            }
            if (m8 || !pointActive) return;
        }

        // Ручной график счётчика показывает принятые пары сразу.
        // Он продолжает обновляться и после истечения времени контроля,
        // даже если серия из 2049 непрерывных значений ещё не получена.
        if (!interfaceForScenario && streamMode == 0) {
            std::vector<unsigned> recent;
            unsigned consecutive = 0, groups = 0, marked = 0, pairs = 0, breaks = 0;
            bool passed = false;
            std::optional<unsigned> latest;
            QString passiveStatus;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                recent = counter.recent();
                if (passiveCounter) passiveStatus = passiveCounterStatus(std::chrono::steady_clock::now());
                consecutive = counter.contiguous();
                groups = counter.groupsReceived();
                marked = counter.markedWords();
                pairs = counter.decodedValues();
                breaks = counter.breaks();
                latest = counter.latestValue();
                passed = counter.passed();
            }
            if (graph) graph->setSeries(QVector<double>(recent.begin(), recent.end()));
            if (!passiveStatus.isEmpty()) {
                status->setText(passiveStatus);
                return;
            }
            status->setText(QStringLiteral("Счётчик RS-485 · %1 · код %2 / 1023"
                "\nM16: групп %3 · слов с меткой %4 · принято кодов %5 · разрывов %6"
                "\nНепрерывно %7 / 2049 · %8")
                .arg(simulation ? QStringLiteral("ИМИТАЦИЯ") : selectedPort())
                .arg(latest ? QString::number(*latest) : QStringLiteral("нет принятого кода"))
                .arg(groups).arg(marked).arg(pairs).arg(breaks).arg(consecutive)
                .arg(passed ? QStringLiteral("ДВА ПЕРИОДА ПОДТВЕРЖДЕНЫ")
                    : counterTimeoutLogged ? QStringLiteral("ТАЙМАУТ · ПЕРЕДАЧА ОСТАНОВЛЕНА")
                                           : QStringLiteral("проверка продолжается")));
            if (passed && !counterResultLogged && counterTransmissionStopped()) {
                stopCounterTransmission();
                counterResultLogged = true;
                appendLog(QStringLiteral("RS-485: два периода 0–1023 подтверждены. Передача счётчика прекращена, приём M16 продолжается."));
            } else if (!passed && !counterTimeoutLogged && gateClock.elapsed() >= counterTimeoutMs) {
                counterTimeoutLogged = true;
                pendingCounterPort.clear();
                stopCounterTransmission();
                appendLog(QStringLiteral("RS-485: за 5 с критерий двух периодов не выполнен. "
                    "Передача счётчика остановлена, пассивный приём M16 продолжается."));
            }
            return;
        }

        if (currentStage == 2 && coverageActive) {
            bool finished = false;
            bool sufficient = false;
            bool fresh = false, windowHealthy = false;
            int missing = 0, received = 0, interruptions = 0;
            std::vector<CoveragePoint> captured;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                if (!acquisitionFault.isEmpty()) return;
                received = coverageWindow.received();
                windowHealthy = coverageWindow.healthy();
                finished = coverageWindow.complete() || coverageClock.elapsed() >= 20000;
                fresh = simulation || (coverageLastGroup != std::chrono::steady_clock::time_point{}
                    && std::chrono::steady_clock::now() - coverageLastGroup < std::chrono::seconds(1));
                sufficient = fresh && windowHealthy;
                missing = coverageWindow.missing();
                interruptions = coverageWindow.interruptions();
                if (finished) {
                    coverageActive = false;
                    captured = coverage;
                }
            }
            if (finished) {
                std::vector<tu::MeasurementResult> measurements;
                bool allPresent = sufficient && !captured.empty();
                bool allAddressesHaveData = !captured.empty();
                const auto boardSeconds = decoder->getBoardTimeSeconds();
                for (const auto& item : captured) {
                    const auto& check = checks[item.check];
                    tu::MeasurementResult m;
                    m.parameterKey = check.addresses[item.channel];
                    m.title = check.channelNames.empty() ? check.title : check.channelNames[item.channel];
                    m.measured = item.samples[0].count + item.samples[1].count;
                    m.unit = "отсч.";
                    m.attributes = {
                        {"accepted_samples", std::to_string(item.samples[0].count + item.samples[1].count)},
                        {"first_window_samples", std::to_string(item.samples[0].count)},
                        {"second_window_samples", std::to_string(item.samples[1].count)}
                    };
                    const bool addressHasData = presentInBothWindows(item.samples);
                    m.verdict = sufficient && addressHasData
                        ? RunVerdict::Ok : RunVerdict::Fail;
                    m.message = addressHasData ? "Адрес присутствует в обоих окнах." : "Адрес отсутствует хотя бы в одном окне.";
                    allAddressesHaveData = allAddressesHaveData && addressHasData;
                    allPresent = allPresent && m.verdict == RunVerdict::Ok;
                    measurements.push_back(std::move(m));
                }
                auto detail = QStringLiteral("M16: адресов %1, групп %2, пропусков %3, разрывов %4. %5.")
                    .arg(measurements.size()).arg(received).arg(missing).arg(interruptions)
                    .arg(!fresh ? QStringLiteral("Нет свежего потока M16") : !windowHealthy
                        ? QStringLiteral("Окна M16 неполны или нарушена последовательность") : allAddressesHaveData
                        ? QStringLiteral("Для каждого адреса получены данные") : QStringLiteral("Не все адреса передали данные"));
                if (boardSeconds && decoder->isBoardTimeFresh(std::chrono::seconds(2)))
                    detail += QStringLiteral(" Бортовое время %1 с.").arg(*boardSeconds);
                completeStage(allPresent ? RunVerdict::Ok : RunVerdict::Fail, detail, std::move(measurements));
            } else {
                setProgress(QStringLiteral("Наблюдение M16: %1 из %2 групп")
                    .arg(received).arg(M16PresenceWindow::target));
            }
            return;
        }

        if (!gatePassed && streamMode != 3) {
            const bool yasmMode = yasm.has_value();
            if (yasmMode && yasmUsesController) {
                if (yasmTx.isValid() && yasmTx.isFinished()) {
                    const auto error = yasmTx.result();
                    yasmTx = {};
                    if (!error.isEmpty()) {
                        endSession(QStringLiteral("Ошибка М2620: %1").arg(error));
                        return;
                    }
                }
                if (yasmTxStarted.exchange(false)) {
                    {
                        std::lock_guard<std::mutex> lock(dataMutex);
                        yasmTxFence = source->freshSampleFence();
                    }
                    if (!yasmTxFence) {
                        endSession(QStringLiteral("ЯСМ: не удалось установить границу свежих отсчётов M16."));
                        return;
                    }
                    gateClock.restart();
                    const auto detail = QStringLiteral("М2620 передаёт счётчик · ожидание M16P1A22");
                    if (status) status->setText(detail);
                    setProgress(detail);
                }
            }
            std::vector<unsigned> trace;
            std::optional<unsigned> sawMaximum;
            unsigned yasmGroups = 0;
            uint64_t yasmIdle = 0;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                if (!acquisitionFault.isEmpty()) return;
                // Не переходим к следующему этапу, пока worker не освободил COM.
                if (!yasmMode && counter.passed() && !counterTransmissionStopped()) return;
                if (yasmMode && yasmUsesController && yasm->passed() && yasmTx.isValid()) {
                    yasmTxStop.store(true);
                    return;
                }
                gatePassed = yasmMode ? yasm->passed() : counter.passed()
                    && (!passiveCounter || std::chrono::steady_clock::now() - monitorCounterUpdatedAt < std::chrono::seconds(1));
                if (gatePassed) counterGateActive = false;
                trace = yasmMode ? yasm->trace() : counter.trace();
                if (yasmMode) {
                    yasmGroups = yasm->groupsReceived();
                    yasmIdle = yasm->idleSlots();
                }
                if (passiveCounter) sawMaximum = counter.sawMaximum();
            }
            const QVector<double> series(trace.begin(), trace.end());
            const bool yasmBlock = interfaceForScenario && page->flow()->yasmCounterSelected();
            if (currentStage == 0 || atManchesterStage()) page->setSeries(series);
            if (manchesterStage >= 0 && interfaceForScenario && !trace.empty())
                page->setYasmCounterValue(yasmMode, trace.back());
            if (graph) graph->setSeries(series);
            if (gatePassed) {
                if (!yasmMode && !passiveCounter) stopCounterTransmission();
                const auto result = yasmMode
                    ? QStringLiteral("ЯСМ: полученная последовательность совпала с эталоном. Групп M16: %1. Слотов с кодом 341: %2.")
                        .arg(yasmGroups).arg(yasmIdle)
                    : passiveCounter ? QStringLiteral("RS-485 RX · M16P2: два периода подтверждены.")
                    : QStringLiteral("RS-485: получены два непрерывных периода счётчика. Передача счётчика прекращена, приём M16 продолжается.");
                const auto message = simulation ? QStringLiteral("Имитатор. ") + result : result;
                if (status) status->setText(message);
                appendLog(message);
                if (currentStage == 0 && !yasmMode && (!simulation || passiveCounter)) {
                    tu::MeasurementResult sequence;
                    sequence.title = "Счётчик M16P2, полные периоды";
                    sequence.measured = 2;
                    sequence.verdict = RunVerdict::Ok;
                    if (sawMaximum) sequence.attributes["observed_max"] = std::to_string(*sawMaximum);
                    completeStage(RunVerdict::Ok, message, {std::move(sequence)});
                } else if (currentStage == 0 || atManchesterStage()) {
                    completeStage(RunVerdict::Ok, message);
                }
                updateCaptureControls();
            } else if (gateClock.elapsed() >= counterTimeoutMs) {
                if (yasmMode) {
                    const auto detail = (yasmUsesController && !yasmTxFence)
                        ? QStringLiteral("М2620: запуск передачи счётчика не подтверждён.")
                        : yasmGroups == 0
                        ? QStringLiteral("ЯСМ: за %1 с для сверки не принято ни одной группы M16.")
                            .arg(counterTimeoutMs / 1000)
                        : QStringLiteral("ЯСМ: за %1 с эталон не найден. Групп M16: %2.")
                            .arg(counterTimeoutMs / 1000).arg(yasmGroups);
                    endSession(detail + QStringLiteral(" Слотов с кодом 341: %1.").arg(yasmIdle),
                        yasmUsesController && !yasmTxFence ? RunVerdict::Error : RunVerdict::Fail);
                    return;
                }
                QString counterDetail;
                bool inputIncomplete = false;
                {
                    std::lock_guard<std::mutex> lock(dataMutex);
                    inputIncomplete = passiveCounter && (!counter.knowsEncoding() || !counter.markedWords());
                    if (passiveCounter && !counter.knowsEncoding())
                        counterDetail += QStringLiteral(" Формат байтов аппаратного счётчика не задан.");
                    if (passiveCounter && counter.groupsReceived() && !counter.markedWords())
                        counterDetail += QStringLiteral(" M16 принимается, но в M16P2 нет отмеченных байтов счётчика.");
                    counterDetail += QStringLiteral(" Групп M16: %1, байтов: %2, значений: %3, подряд: %4, разрывов: %5.")
                        .arg(counter.groupsReceived()).arg(counter.markedWords()).arg(counter.decodedValues())
                        .arg(counter.contiguous()).arg(counter.breaks());
                }
                const auto detail = inputIncomplete
                    ? QStringLiteral("RS-485: проверка пилы не выполнена.") + counterDetail
                    : QStringLiteral("RS-485: за 5 с не получены два непрерывных периода.") + counterDetail;
                if (yasmBlock && currentStage == 0) {
                    pendingCounterPort.clear();
                    stopCounterTransmission();
                    gatePassed = true;
                    completeStage(inputIncomplete ? RunVerdict::Incomplete : RunVerdict::Fail, detail);
                } else {
                    endSession(detail, inputIncomplete ? RunVerdict::Incomplete : RunVerdict::Fail);
                }
            }
            return;
        }

        bool complete;
        bool finished;
        int groups, targetGroups;
        QVector<double> minimum, maximum, seconds;
        QVector<bool> interruptions;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            if (!reading) return;
            groups = groupCount;
            targetGroups = captureGroupTarget;
            finished = captureComplete() || groupGap || captureTimedOut();
            if (finished) reading = false;
            complete = !groupGap && captureComplete() && codes.count;
#if BRP_ENABLE_MANUAL_TESTS
            if (finished && yafkCapture) codes = captureResult(complete);
#endif
            if (currentStage >= 2) {
                minimum = minimumTrace;
                maximum = maximumTrace;
                interruptions = traceInterruptions;
                seconds = traceSeconds;
            }
        }
        if (currentStage >= 2) {
            page->setSeries(minimum, maximum, interruptions, seconds);
            setProgress(finished ? QStringLiteral("Считывается второе показание В7.")
                                 : QStringLiteral("Группы M16: %1 из %2").arg(groups).arg(targetGroups));
        }
        if (!finished) return;
        const auto& check = checks.at(activeCheck);
        if (!complete) {
#if BRP_ENABLE_MANUAL_TESTS
            if (codes.acquisition) {
                const auto path = saveAnalogDiagnostic(codes, check, activeChannel, {}, {}, {}, {}, false,
                    QStringLiteral("incomplete_capture"));
                auto detail = pointName() + acquisitionDetail(codes);
                if (!path.isEmpty()) detail += QStringLiteral(" Выборка: %1.").arg(path);
                finishPoint(detail, RunVerdict::Error);
                return;
            }
#endif
            finishPoint(pointName() + QStringLiteral(" Полный набор последовательных групп не получен."));
            return;
        }
        if (check.scale) {
            requestMeter(true);
        } else if (check.bits == 1) {
            const bool matched = codes.matches(state, state);
            tu::MeasurementResult value;
            value.parameterKey = check.addresses.at(activeChannel);
            value.title = "Состояние дискретного входа";
            value.reference = state;
            value.measured = codes.minimum;
            value.lowerLimit = state;
            value.upperLimit = state;
            value.unit = "бит";
            value.verdict = matched ? RunVerdict::Ok : RunVerdict::Fail;
            value.message = matched ? "Состояние соответствует воздействию" : "Состояние не соответствует";
            value.attributes = {{ "min", std::to_string(codes.minimum) },
                                { "max", std::to_string(codes.maximum) },
                                { "samples", std::to_string(codes.count) }};
#if BRP_ENABLE_MANUAL_TESTS
            addAcquisitionAttributes(value.attributes, codes);
            if (codes.acquisition) {
                const auto path = saveAnalogDiagnostic(codes, check, activeChannel, {}, {}, {}, {}, false,
                    QStringLiteral("discrete_capture"));
                if (!path.isEmpty()) value.attributes["diagnostic_csv"] = path.toStdString();
            }
#endif
            finishPoint(pointName() + QStringLiteral(" %1 отсч., состояния %2–%3, ожидалось %4. %5.")
                .arg(codes.count).arg(codes.minimum).arg(codes.maximum).arg(state)
                .arg(matched ? QStringLiteral("Совпало") : QStringLiteral("Расхождение"))
#if BRP_ENABLE_MANUAL_TESTS
                + acquisitionDetail(codes)
#endif
                , value.verdict, {std::move(value)});
        } else {
            finishPoint(pointName() + QStringLiteral(" %1 отсч., коды %2–%3. Шкала пересчёта в вольты не задана.")
                .arg(codes.count).arg(codes.minimum).arg(codes.maximum));
        }
    }

    void startCapture()
    {
        if (!capture->isEnabled()) return;
        const auto& check = checks.at(checkList->currentIndex());
        const auto expected = check.bits == 1 ? static_cast<unsigned>(expectedState->currentIndex() - 1) : 0u;
        beginPoint(checkList->currentIndex(), channelList->currentIndex(), expected);
    }

    void beginPoint(std::size_t check, std::size_t channel, unsigned expected)
    {
        std::optional<SimulatedVoltagePoint> simulatedPoint;
        const auto& spec = checks.at(check);
        if (simulation && currentStage >= 3 && pointTargets[currentStage - 3]) {
            const double target = *pointTargets[currentStage - 3];
            if (simulatedVoltageSource) {
                simulatedPoint = simulatedVoltageSource(spec.addresses.at(channel), target);
            } else if (spec.number == 1) {
                // В базовой имитации ПОС остаётся на 0 В. Это позволяет
                // увидеть неполный результат при отсутствии воздействия.
                simulatedPoint = SimulatedVoltagePoint{0, 0.0, 0.0};
            } else {
                const auto& scale = *spec.scale;
                const auto fraction = (target - scale.minVolts) / (scale.maxVolts - scale.minVolts);
                const auto code = static_cast<unsigned>(std::lround(
                    scale.minCode + fraction * (scale.maxCode - scale.minCode)));
                simulatedPoint = SimulatedVoltagePoint{code, target, target};
            }
        }
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            activeCheck = check;
            activeChannel = channel;
            state = expected;
            simulatedVoltagePoint = simulatedPoint;
        }
        pointActive = true;
        ++pointId;
        if (checkList) checkList->setEnabled(false);
        if (channelList) channelList->setEnabled(false);
        if (expectedState) expectedState->setEnabled(false);
        updateCaptureControls();
        if (checks.at(activeCheck).scale) requestMeter(false);
        else beginFrameCapture();
    }

    void beginCoverage()
    {
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            coverage.clear();
            for (const auto& [check, channel] : tuAddressChannels)
                coverage.push_back({check, channel, {}});
            coverageWindow = {};
            coverageLastGroup = {};
            coverageFreshFence = !simulation && source ? source->freshSampleFence() : std::nullopt;
            coverageActive = true;
            coverageClock.start();
        }
        setProgress(QStringLiteral("Собираются свежие адресные отсчёты M16 за несколько циклов."));
    }

    // Call only while holding dataMutex.
    bool captureComplete() const
    {
        if (yafkCapture) return yafkCapture->complete()
            && (!captureLinkQuality.observedMostlyMissing() || captureLinkQuality.complete());
        return groupCount == captureGroupTarget;
    }

    CodeRange captureResult(bool complete)
    {
        CodeRange result;
        result = std::move(codes);
        result.incomplete = !complete;
        result.linkOutage = captureLinkQuality.continuousOutage();
        result.linkMostlyMissing = captureLinkQuality.mostlyMissing();
        if (result.linkMostlyMissing && yafkCapture) {
            // Учитываем также слова после заполнения измерительной выборки,
            // если наблюдение связи продолжалось до конца окна.
            const auto& records = yafkCapture->records();
            const auto start = records.size() - captureLinkQuality.total();
            for (auto i = start; i < records.size(); ++i) {
                if (records[i].use != miltech::yafk::CaptureUse::Missing)
                    result.usableLinkWindowCodes.push_back(records[i].sample.code);
            }
        }
#if BRP_ENABLE_MANUAL_TESTS
        if (yafkCapture) {
            const auto& c = *yafkCapture;
            auto evidence = std::make_shared<AcquisitionEvidence>();
            evidence->profile = miltech::yafk::profileId(yafkSessionProcessor.profile());
            evidence->reason = complete ? "DEV: выборка накоплена" : captureDiagnosticReason().toStdString();
            evidence->required = c.target();
            evidence->accepted = c.accepted().size();
            evidence->missing = c.missing();
            evidence->longestMissingRun = c.longestMissingRun();
            evidence->currentMissingRun = c.currentMissingRun();
            evidence->recoveredRuns = c.recoveredRuns();
            evidence->incompleteWindowSamples = c.incompleteWindowSamples();
            evidence->windowSize = c.windowSize();
            evidence->complete = complete;
            evidence->observations.reserve(c.records().size());
            for (const auto& record : c.records()) {
                auto use = AcquisitionEvidence::Use::Pending;
                switch (record.use) {
                case miltech::yafk::CaptureUse::Accepted: use = AcquisitionEvidence::Use::Accepted; break;
                case miltech::yafk::CaptureUse::Missing: use = AcquisitionEvidence::Use::Missing; break;
                case miltech::yafk::CaptureUse::IncompleteWindow: use = AcquisitionEvidence::Use::IncompleteWindow; break;
                case miltech::yafk::CaptureUse::Pending: break;
                }
                const auto& sample = record.sample;
                evidence->observations.push_back({
                    {static_cast<uint16_t>(sample.rawWord & 0x7ffu), sample.code, sample.wordIndex,
                     sample.group, sample.cycle, sample.elapsedNanoseconds}, sample.rawWord, use});
            }
            result.acquisition = std::move(evidence);
        }
#endif
        return result;
    }

    void restartCaptureAfterGapLocked()
    {
        ++captureGapRestarts;
        beginFrameCaptureLocked(captureForceRaw, true);
    }

    QString captureDiagnosticReason() const
    {
        if (groupGap) return captureGapReason;
        if (!captureFreshFence && !simulation) return QStringLiteral("барьер не установлен");
#if BRP_ENABLE_MANUAL_TESTS
        if (yafkCapture && !yafkCapture->complete() && captureTimedOut()
            && groupCount >= captureGroupTarget && yafkCapture->missing())
            return QStringLiteral("DEV: отказ связи по недостатку данных ЯФК за время захвата (%1/%2, максимальная серия пропусков %3)")
                .arg(static_cast<qulonglong>(yafkCapture->accepted().size()))
                .arg(static_cast<qulonglong>(yafkCapture->target()))
                .arg(static_cast<qulonglong>(yafkCapture->longestMissingRun()));
#endif
        if (!captureComplete()) {
            if (captureTimedOut())
                return freshCaptureClock.isValid() ? QStringLiteral("таймаут накопления выборки")
                                                   : QStringLiteral("таймаут ожидания первой свежей группы");
            return QStringLiteral("выборка не завершена");
        }
        return QStringLiteral("полная выборка; результат измерения отсутствует");
    }

    bool captureTimedOut() const
    {
        // Ожидание первого свежего кадра ограничено отдельно от сбора
        // непрерывной выборки после границы захвата.
        if (yafkCapture && captureLinkQuality.continuousOutage()) return true;
        if (freshCaptureClock.isValid()) return freshCaptureClock.elapsed() >= (yafkCapture ? 16000 : captureTimeoutMs);
        return firstFreshGroupTimedOut(captureClock.elapsed(), captureFenceProgressMs);
    }

    void beginFrameCapture(bool forceRaw = false)
    {
        std::lock_guard<std::mutex> lock(dataMutex);
        beginFrameCaptureLocked(forceRaw);
        captureGapRestarts = 0;
    }

    void beginFrameCaptureLocked(bool forceRaw, bool restarting = false)
    {
        captureForceRaw = forceRaw;
        const auto& check = checks.at(activeCheck);
        codes = {};
        codes.collectRaw = forceRaw || check.scale.has_value();
#if BRP_ENABLE_MANUAL_TESTS
        // Preserve discrete observations too, without changing capture length.
        if (check.bits == 1) codes.collectRaw = true;
#endif
        captureGroupTarget = groupsPerSecond;
        if (check.scale && !forceRaw) {
            // ПОС и ББ дают разное число отсчётов на группу. Для сравнения с В7
            // берём одинаковый объём данных из целых непрерывных групп.
            const auto layout = check.layouts.at(activeChannel);
            const auto perGroup = (groupWords - 1 - layout.firstWord) / layout.stride + 1;
            captureGroupTarget = static_cast<int>(voltageCaptureSamples / perGroup);
            codes.raw.reserve(voltageCaptureSamples);
        }
        yafkCapture.reset();
        captureLinkQuality = {};
        if (!simulation && (check.scale || check.bits == 1)) {
            const auto layout = check.layouts.at(activeChannel);
            const auto perGroup = (groupWords - 1 - layout.firstWord) / layout.stride + 1;
            const auto required = check.scale ? voltageCaptureSamples
                : static_cast<std::size_t>(captureGroupTarget) * perGroup;
            yafkCapture.emplace(miltech::yafk::Profile::Unverified, required, check.scale ? voltageAverageSamples : 1);
            codes.collectRaw = true;
        }
        if (!restarting) captureStartedUtc = QDateTime::currentDateTimeUtc();
        captureFreshFence = !simulation && source ? source->freshSampleFence() : std::nullopt;
        captureFirstOrigin.reset();
        captureLastBeforeFence.reset();
        captureFenceProgressMs.reset();
        captureRejectedGroups = 0;
        captureMissingOrigin = 0;
        captureBeforeFence = 0;
        captureGapReason.clear();
        minimumTrace.clear();
        maximumTrace.clear();
        traceInterruptions.clear();
        traceSeconds.clear();
        groupCount = 0;
        groupGap = false;
        if (!restarting) {
            freshCaptureClock.invalidate();
            captureClock.start();
        }
        reading = true;
    }

    QString pointName() const
    {
        const auto& check = checks.at(activeCheck);
        const auto& requirement = currentStage >= 3 ? run.steps[currentStage].tuRequirement : check.requirement;
        const auto& channel = check.channelNames.empty() ? check.title : check.channelNames.at(activeChannel);
        return QStringLiteral("%1 · %2 · %3.")
            .arg(QString::fromStdString(requirement), QString::fromStdString(channel),
                QString::fromStdString(check.addresses.at(activeChannel)));
    }

    void finishPoint(const QString& message, RunVerdict result = RunVerdict::Incomplete,
                     std::vector<tu::MeasurementResult> measurements = {}, bool continueAfterFail = false)
    {
        appendLog(message);
        pointActive = false;
        if (checkList) checkList->setEnabled(true);
        if (channelList) channelList->setEnabled(true);
        if (expectedState) expectedState->setEnabled(true);
        if (currentStage >= 3) completeStage(result, message, std::move(measurements), false, continueAfterFail);
        updateCaptureControls();
    }

    void requestMeter(bool after)
    {
        if (simulation) {
            if (simulatedVoltagePoint) {
                const auto& volts = after ? simulatedVoltagePoint->referenceAfter
                                          : simulatedVoltagePoint->referenceBefore;
                meterResult(volts ? MeterReading{*volts, {}}
                                  : MeterReading{0, QStringLiteral("Имитация отказа чтения В7.")}, after);
            } else {
                meterResult({checks.at(activeCheck).scale->volts(512), {}}, after);
            }
            return;
        }
        // В7 опрашивается вне GUI. Номер точки не даёт запоздалому ответу
        // после остановки потока попасть в следующий запуск.
        meterBusy = true;
        const auto id = pointId;
        auto* watcher = new QFutureWatcher<MeterReading>(&window);
        QObject::connect(watcher, &QFutureWatcherBase::finished, &window, [this, watcher, id, after] {
            const auto result = watcher->result();
            watcher->deleteLater();
            meterBusy = false;
            if (pointActive && id == pointId) meterResult(result, after);
            else updateCaptureControls();
        });
        watcher->setFuture(QtConcurrent::run(readMeter, root));
    }

#if BRP_ENABLE_MANUAL_TESTS
    QString saveAnalogDiagnostic(const CodeRange& sample, const FrameCheck& check, std::size_t channel,
        std::optional<double> before, std::optional<double> after,
        const std::optional<tu::hardware::PowerState>& stimulus, std::optional<double> target,
        bool cleanupConfirmed, const QString& mode, std::optional<YagrRelayRoute> route = std::nullopt,
        const QString& meterLocation = {}, const DrivenAnalogResult* driven = nullptr)
    {
        if (sample.raw.empty() && !sample.acquisition) return {};
        try {
            const auto folder = QFileInfo(brpPowerLockPath()).dir().filePath(QStringLiteral("diagnostics"));
            if (!QDir().mkpath(folder)) throw std::runtime_error("Не удалось создать каталог диагностики.");
            const auto runId = currentStage >= 3 ? QString::fromStdString(run.runId) : QStringLiteral("MANUAL");
            const auto step = currentStage >= 3 ? QString::fromStdString(run.steps[currentStage].nodeId) : mode;
            const auto path = QDir(folder).filePath(QStringLiteral("%1_%2_%3.csv").arg(runId, step,
                QUuid::createUuid().toString(QUuid::Id128)));
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
                throw std::runtime_error("Не удалось открыть файл диагностики.");
            QTextStream out(&file);
            const auto val = [](const std::optional<double>& value) {
                return value ? QString::number(*value, 'g', 12) : QString{};
            };
            const auto compared = check.scale && sample.count && before && after
                ? std::optional(compareVoltage(*check.scale, sample, *before, *after)) : std::nullopt;
            const auto averages = compared ? compared->averagedVolts
                : check.scale ? averageVoltageWindows(*check.scale, sample) : std::vector<double>{};
            out << "# mode=" << mode << "\n# source=" << (simulation ? "simulation" : "stand")
                << "\n# address=" << QString::fromStdString(check.addresses.at(channel))
                << "\n# capture_start_utc=" << captureStartedUtc.toString(Qt::ISODateWithMs)
                << "\n# freshness_fence_sample=" << (captureFreshFence ? QString::number(static_cast<qulonglong>(*captureFreshFence)) : QString{})
                << "\n# first_group_lower_sample=" << (captureFirstOrigin ? QString::number(static_cast<qulonglong>(*captureFirstOrigin)) : QString{})
                << "\n# freshness_rejected_groups=" << captureRejectedGroups
                << "\n# run=" << runId << "\n# point=" << step << "\n# point_id=" << pointId
                << "\n# target_v=" << val(target) << "\n# v7_before_v=" << val(before)
                << "\n# v7_after_v=" << val(after)
                << "\n# sample_count=" << sample.count
                << "\n# evaluation_method=" << (useAveragedVoltage() ? "average16" : "instantaneous")
                << "\n# average_window_samples=" << static_cast<qulonglong>(voltageAverageSamples)
                << "\n# average_window_count=" << static_cast<qulonglong>(averages.size())
                << "\n# max_error_raw_v=" << val(compared ? std::optional(compared->maximumErrorVolts) : std::nullopt)
                << "\n# max_error_avg16_v=" << val(compared ? compared->maximumAveragedErrorVolts : std::nullopt)
                << "\n# route_off_confirmed=" << (cleanupConfirmed ? "yes" : "not_recorded");
            if (!meterLocation.isEmpty()) out << "\n# v7_location_operator=" << meterLocation;
            if (driven) {
                for (const auto& [key, value] : analogTimelineAttributes(*driven))
                    out << "\n# " << QString::fromStdString(key) << '=' << QString::fromStdString(value);
            }
            if (route)
                out << "\n# isd_connector=X" << route->connector
                    << "\n# isd_type2_signal=" << route->signalRelay
                    << "\n# isd_type2_return=" << route->returnRelay
                    << "\n# isd_type3_source=" << route->sourceBusRelay
                    << "\n# isd_type3_target=" << route->targetBusRelay;
            if (stimulus)
                out << "\n# akip_measured_v=" << stimulus->measuredVoltageV
                    << "\n# akip_measured_a=" << stimulus->measuredCurrentA
                    << "\n# akip_output=" << (stimulus->outputEnabled ? "ON" : "OFF");
            if (const auto stats = sample.statistics())
                out << "\n# mean=" << stats->mean << "\n# median=" << stats->median
                    << "\n# p95=" << stats->p95 << "\n# p99=" << stats->p99
                    << "\n# stddev_codes=" << stats->standardDeviation;
            out << '\n';
            writeYafkDiagnosticMetadata(out, sample.raw, yafkSessionProcessor.profile(), sample.acquisition.get());
            writeAcquisitionEvidence(out, path, sample);
            out << "index,group,cycle,word_index,group_elapsed_ns,payload,code,"
                   "voltage_v,window_index,window_average_v,raw_error_v,window_error_v,raw_out_of_tolerance\n";
            std::size_t index = 0;
            for (const auto& raw : sample.raw) {
                const auto windowIndex = index / voltageAverageSamples;
                const auto volts = check.scale
                    ? std::optional(check.scale->volts(raw.code)) : std::nullopt;
                const auto mean = windowIndex < averages.size() ? std::optional(averages[windowIndex]) : std::nullopt;
                const auto error = compared && volts ? std::optional(voltageError(*volts, *before, *after)) : std::nullopt;
                const auto meanError = compared && mean ? std::optional(voltageError(*mean, *before, *after)) : std::nullopt;
                out << static_cast<qulonglong>(index++) << ',' << raw.group << ',' << raw.cycle
                    << ',' << raw.wordIndex << ',' << static_cast<qlonglong>(raw.elapsedNanoseconds)
                    << ',' << raw.payload << ',' << raw.code
                    << ',' << val(volts) << ',';
                if (mean) out << static_cast<qulonglong>(windowIndex);
                out << ',' << val(mean) << ',' << val(error) << ',' << val(meanError) << ',';
                if (error && compared->toleranceVolts)
                    out << (*error > (check.scale->maxVolts - check.scale->minVolts)
                        * workingVoltageToleranceFraction ? 1 : 0);
                out << '\n';
            }
            out.flush();
            if (out.status() != QTextStream::Ok || !file.commit())
                throw std::runtime_error("Не удалось сохранить диагностическую выборку.");
            return path;
        } catch (const std::exception& error) {
            appendLog(QStringLiteral("Ошибка сохранения диагностической выборки: %1").arg(QString::fromUtf8(error.what())));
            return {};
        }
    }

#endif

    static QString stimulusDetail(const tu::hardware::PowerState& state)
    {
        return QStringLiteral(" АКИП при замере: %1, %2 В, %3 А.")
            .arg(state.outputEnabled ? QStringLiteral("ON") : QStringLiteral("OFF"))
            .arg(state.measuredVoltageV, 0, 'f', 3).arg(state.measuredCurrentA, 0, 'f', 3);
    }

    void showVoltageComparison(const FrameCheck& check, const CodeRange& sample, double before,
                               double after, const VoltageComparison& compared)
    {
        if (sample.raw.empty()) return;
        QVector<double> raw;
        raw.reserve(sample.raw.size());
        for (const auto& reading : sample.raw) raw.append(check.scale->volts(reading.code));
        const QVector<double> averages(compared.averagedVolts.begin(), compared.averagedVolts.end());
        if (currentStage >= 2) {
            const auto workingLimit = compared.toleranceVolts
                ? std::optional((check.scale->maxVolts - check.scale->minVolts) * workingVoltageToleranceFraction)
                : std::nullopt;
            QVector<double> minimum, maximum, seconds;
            QVector<bool> interruptions;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                interruptions = traceInterruptions;
                if (interruptions.contains(true)) {
                    minimum = minimumTrace;
                    maximum = maximumTrace;
                    seconds = traceSeconds;
                }
            }
            // Для захвата с пропусками сохраняем тренд по группам. Плотная
            // расчётная выборка здесь скрыла бы потерю связи на оси времени.
            if (interruptions.contains(true)) page->keepVoltageTrend(minimum, maximum, interruptions, seconds);
            else page->setVoltageSeries(raw, averages, before, after, workingLimit);
        }
#if BRP_ENABLE_MANUAL_TESTS
        else if (manualVoltagePlot) {
            manualVoltagePlot->configure(QString::fromStdString(check.addresses.at(activeChannel)),
                QStringLiteral("В"), {});
            manualVoltagePlot->setVoltageSeries({raw, averages, before, after, compared.toleranceVolts});
            manualVoltagePlot->show();
        }
#endif
    }

    bool useAveragedVoltage() const
    {
        // Вердикт ТУ всегда определяется усреднением. Переключатель относится к ручным замерам.
        return currentStage >= 0 || page->flow()->voltageAverageEnabled();
    }

    void meterResult(const MeterReading& result, bool after, const DrivenAnalogResult* driven = nullptr)
    {
        if (!result.error.isEmpty()) {
            finishPoint(pointName() + QStringLiteral(" Ошибка вольтметра. %1").arg(result.error), RunVerdict::Error);
            return;
        }
        if (!driven) appendLiveMeter(result.volts);
        if (!after) {
            referenceBefore = result.volts;
            if (currentStage >= 2) page->setVoltage(QStringLiteral("%1 В").arg(result.volts, 0, 'f', 3), {}, {});
            beginFrameCapture();
            return;
        }
        const auto& check = checks.at(activeCheck);
        const auto& scale = *check.scale;
        if (codes.raw.size() != voltageCaptureSamples || codes.count != voltageCaptureSamples) {
            finishPoint(pointName() + QStringLiteral(" Для оценки требуется %1 отсчётов M16, получено %2.")
                .arg(voltageCaptureSamples).arg(codes.raw.size()), RunVerdict::Error);
            return;
        }
        const auto compared = compareVoltage(scale, codes, referenceBefore, result.volts);
        const auto format = [](double volts) { return QString::number(volts, 'f', 3); };
        const bool average = useAveragedVoltage();
        const auto selectedError = average ? compared.maximumAveragedErrorVolts : std::optional(compared.maximumErrorVolts);
        const auto averagedText = compared.maximumAveragedErrorVolts
            ? format(*compared.maximumAveragedErrorVolts) + QStringLiteral(" В") : QStringLiteral("нет оценки");
        QString detail = QStringLiteral(" В7 %1 В. Код %2–%3 (%4 отсч.), ЯГР %5–%6 В. Макс. |Δ| мгнов. %7 В.")
            .arg(format(referenceBefore)).arg(codes.minimum).arg(codes.maximum).arg(codes.count)
            .arg(format(compared.minimumVolts), format(compared.maximumVolts), format(compared.maximumErrorVolts));
        detail += QStringLiteral(" Макс. |Δ| по 16: %1 (%2 окон). Метод допуска: %3.")
            .arg(averagedText).arg(compared.averagedVolts.size()).arg(average
                ? QStringLiteral("среднее по 16") : QStringLiteral("мгновенные отсчёты"));
        showVoltageComparison(check, codes, referenceBefore, result.volts, compared);
        auto verdict = RunVerdict::Incomplete;
        const double workingLimit = (scale.maxVolts - scale.minVolts) * workingVoltageToleranceFraction;
        bool workingOnly = false;
        const auto target = currentStage >= 3 ? pointTargets.at(currentStage - 3) : std::nullopt;
        const auto stimulus = driven ? driven->stimulus : std::nullopt;
        if (stimulus) detail += stimulusDetail(*stimulus);
#if BRP_ENABLE_MANUAL_TESTS
        detail += acquisitionDetail(codes);
        if (const auto stats = codes.statistics()) {
            detail += QStringLiteral(" Коды расчётной выборки: среднее %1, медиана %2, P95 %3, P99 %4.")
                .arg(format(stats->mean), format(stats->median)).arg(stats->p95).arg(stats->p99);
        }
        const auto route = driven ? std::optional(check.relayRoutes.at(activeChannel)) : std::nullopt;
        const auto diagnosticPath = saveAnalogDiagnostic(codes, check, activeChannel, referenceBefore,
            result.volts, stimulus, target, driven && driven->cleanupConfirmed, QStringLiteral("comparison"),
            route, {}, driven);
        if (!diagnosticPath.isEmpty()) detail += QStringLiteral(" Выборка: %1.").arg(diagnosticPath);
#endif
        const double stimulusWindow = target ? check.stimulusWindow(*target) : 0.0;
        const auto observedMin = driven && driven->captureReference ? driven->captureReference->minimum
            : std::min(referenceBefore, result.volts);
        const auto observedMax = driven && driven->captureReference ? driven->captureReference->maximum
            : std::max(referenceBefore, result.volts);
        if (target)
            detail += QStringLiteral(" Номинальная точка %1 В (окно воздействия ±%2 В); опора — фактические показания В7.")
                .arg(format(*target), format(stimulusWindow));
        if (target && (std::abs(observedMin - *target) > stimulusWindow
                          || std::abs(observedMax - *target) > stimulusWindow)) {
            if (!simulation) verdict = RunVerdict::Error;
            detail += QStringLiteral(" В7 не подтвердил воздействие %1 В (окно ±%2 В); точка не оценена.")
                .arg(format(*target), format(stimulusWindow));
        } else if (!simulation && check.unverifiedConversion) {
            detail += QStringLiteral(" Диагностическая точка: пересчёт кодов для этого исполнения не подтверждён.");
        } else if (compared.toleranceVolts) {
            const auto limit = *compared.toleranceVolts;
            // В крайних заданных точках окно В7 допускает смещение относительно 0 и 40 В.
            if (!target && currentStage >= 2 && (observedMin < scale.minVolts || observedMax > scale.maxVolts)) {
                detail += QStringLiteral(" Показания В7 за пределами шкалы. Точка не оценена.");
            } else if (observedMax - observedMin > workingLimit) {
                if (!simulation) verdict = RunVerdict::Error;
                detail += QStringLiteral(" Уровень В7 изменился за время захвата более чем на %1 В. Точка не оценена.").arg(format(workingLimit));
            } else if (!selectedError) {
                detail += QStringLiteral(" Нет целостной выборки для оценки по 16 отсчётам.");
            } else {
                const bool passed = *selectedError <= workingLimit;
                workingOnly = passed && *selectedError > limit;
                verdict = passed ? RunVerdict::Ok : RunVerdict::Fail;
                detail += QStringLiteral(" Оранжевая отметка 1 % — ±%1 В. Допуск 1,5 % — ±%2 В. %3.")
                    .arg(format(limit), QString::number(workingLimit, 'f', 4), workingOnly ? QStringLiteral("ПРОЙДЕНО · 1,5 %")
                        : passed ? QStringLiteral("Точка в допуске") : QStringLiteral("Точка вне допуска"));
            }
        } else {
            detail += QStringLiteral(" Диагностическое сравнение.");
        }
        std::vector<tu::MeasurementResult> measurements;
        if (currentStage >= 2) {
            const auto voltage = [](const QString& value) { return value + QStringLiteral(" В"); };
            QString referenceSource;
            if (driven && driven->captureReference) {
                const auto readings = driven->captureReference->readings;
                referenceSource = readings
                    ? QStringLiteral("Опора В7 · показаний в окне M16: %1").arg(readings)
                    : QStringLiteral("Опора В7 · стабильное показание перед захватом M16");
            }
            page->setVoltage(voltage(format(referenceBefore)), voltage(format(result.volts)),
                selectedError ? voltage(format(*selectedError)) : QStringLiteral("—"), referenceSource,
                compared.toleranceVolts ? voltage(QString::number(workingLimit, 'f', 4)) : QString{});
            const auto& address = checks.at(activeCheck).addresses.at(activeChannel);
            tu::MeasurementResult value;
            value.parameterKey = address;
            value.title = "Максимальное расхождение ЯГР и В7";
            value.measured = selectedError.value_or(0.0);
            value.upperLimit = compared.toleranceVolts ? workingLimit : 0.0;
            value.unit = "В";
            value.verdict = verdict;
            value.attributes = {
                {"tu_limit_v", compared.toleranceVolts ? format(*compared.toleranceVolts).toStdString() : ""},
                {"working_limit_v", compared.toleranceVolts ? QString::number(workingLimit, 'f', 4).toStdString() : ""},
                {"tolerance_band", workingOnly ? "working_only" : ""},
                {"nominal_target_v", target ? format(*target).toStdString() : ""},
                {"stimulus_window_v", target ? format(stimulusWindow).toStdString() : ""},
                {"reference_source", "V7"},
                {"scale_span_v", QString::number(scale.maxVolts - scale.minVolts, 'g', 12).toStdString()},
                {"v7_reference_v", driven && driven->captureReference
                    ? QString::number(driven->captureReference->volts, 'g', 12).toStdString()
                    : referenceBefore == result.volts ? QString::number(referenceBefore, 'g', 12).toStdString() : ""},
                {"v7_before_v", format(referenceBefore).toStdString()},
                {"v7_after_v", format(result.volts).toStdString()},
                {"code_min", std::to_string(codes.minimum)}, {"code_max", std::to_string(codes.maximum)},
                {"samples", std::to_string(codes.count)},
                {"yagr_min_v", format(compared.minimumVolts).toStdString()},
                {"yagr_max_v", format(compared.maximumVolts).toStdString()},
                {"max_error_raw_v", QString::number(compared.maximumErrorVolts, 'g', 12).toStdString()},
                {"max_error_avg16_v", compared.maximumAveragedErrorVolts
                    ? QString::number(*compared.maximumAveragedErrorVolts, 'g', 12).toStdString() : ""},
                {"evaluation_method", average ? "average16" : "instantaneous"},
                {"average_window_samples", std::to_string(voltageAverageSamples)},
                {"average_window_count", std::to_string(compared.averagedVolts.size())}
            };
            if (driven) {
                value.attributes["analog_timeline_point_id"] = std::to_string(pointId);
                value.attributes["v7_location_profile"] = driven->v7ProfileLocation.toStdString();
                const auto referenceAttributes = analogTimelineAttributes(*driven);
                value.attributes.insert(referenceAttributes.begin(), referenceAttributes.end());
            }
#if BRP_ENABLE_MANUAL_TESTS
            if (!diagnosticPath.isEmpty()) value.attributes["diagnostic_csv"] = diagnosticPath.toStdString();
            addAcquisitionAttributes(value.attributes, codes);
#endif
            if (const auto stats = codes.statistics()) {
                value.attributes["code_mean"] = format(stats->mean).toStdString();
                value.attributes["code_median"] = format(stats->median).toStdString();
                value.attributes["code_p95"] = std::to_string(stats->p95);
                value.attributes["code_p99"] = std::to_string(stats->p99);
            }
            if (stimulus) {
                value.attributes["akip_output"] = stimulus->outputEnabled ? "ON" : "OFF";
                value.attributes["akip_measured_v"] = format(stimulus->measuredVoltageV).toStdString();
                value.attributes["akip_measured_a"] = format(stimulus->measuredCurrentA).toStdString();
            }
            measurements.push_back(std::move(value));
        }
        finishPoint(pointName() + detail, verdict, std::move(measurements), driven != nullptr);
    }

    void shutdown(bool preserveStand = false)
    {
        powerLimitPhase = PowerLimitPhase::Idle;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            powerFrames.reset();
            adcRecoveryFrames.reset();
        }
        if (interfaceForScenario) page->clearTelemetrySnapshot();
        if (monitorCounterLabel) monitorCounterLabel->hide();
        if (monitorPlot) monitorPlot->clear();
        if (detailTrend) detailTrend->clear();
        if (graph) graph->clear();
        refresh.stop();
        pendingCounterPort.clear();
        stopCounterTransmission();
        yasmTxStop.store(true);
        if (!preserveStand) powerMonitor.stop();
        // Ожидание завершения тракта 10 Мвыб/с идёт в рабочем потоке.
        // Источник, декодер и адаптер остаются живы до конца остановки.
        // Адаптер сначала останавливает источник, затем декодер.
        // Новый сеанс запускается после завершения остановки предыдущего.
        if (!stoppingStream && (bridge || decoder || source || counterTxWorker || poweredDevice || simulatedPowerActive)) {
            stoppingStream = true;
            const auto last = decoder ? decoder->getBoardTimeSeconds() : std::nullopt;
            const auto stoppedTime = last ? QStringLiteral("Бортовое время · %1 с (приём остановлен)").arg(*last)
                                          : QStringLiteral("Бортовое время · приём остановлен");
            if (interfaceForScenario) page->setBoardTime(stoppedTime);
            else if (manualBoardTime) manualBoardTime->setText(stoppedTime);
            auto oldBridge = std::move(bridge);
            auto oldDecoder = std::move(decoder);
            std::unique_ptr<ISampleSource> oldSource;
            {
                std::lock_guard<std::mutex> lock(dataMutex);
                oldSource = std::move(source);
            }
            auto device = preserveStand ? std::nullopt : std::exchange(poweredDevice, std::nullopt);
            const bool simulatedPower = !preserveStand && std::exchange(simulatedPowerActive, false);
            const bool recordOff = device.has_value() || simulatedPower;
            auto lastPowerRead = powerTelemetryWatcher ? powerTelemetryWatcher->future()
                                                       : QFuture<PowerTelemetry>{};
            auto* watcher = new QFutureWatcher<CaptureStopResult>(&window);
            stopWatcher = watcher;
            const auto timingName = (interfaceForScenario && !run.runId.empty()
                ? QString::fromStdString(run.runId) : QStringLiteral("BRP-MANUAL"))
                + QLatin1Char('-') + QUuid::createUuid().toString(QUuid::Id128).left(12);
            QObject::connect(watcher, &QFutureWatcherBase::finished, &window,
                [this, watcher, recordOff, simulatedPower, device, preserveStand] {
                    const auto result = watcher->result();
                    const auto& powerError = result.powerError;
                    adcStopError = result.adcError;
                    if (!result.yasmTxError.isEmpty()) {
                        const auto detail = QStringLiteral("М2620: %1").arg(result.yasmTxError);
                        appendLog(detail);
                        if (finalizeAfterStop)
                            run.events.push_back({std::chrono::system_clock::now(), "yasm", "MB2620_STOP",
                                detail.toStdString(), RunVerdict::Error});
                    }
                    if (const auto& stats = result.adcDiagnostics) {
                        const auto detail = QStringLiteral("Е20-10: максимальные интервалы, мкс · ReadData %1 · callback %2 · запрос FIFO %3. "
                            "Опросов FIFO %4 · максимум %5/%6 байт · переполнений %7. Пауза до ReadData %8 мкс. USB: %9.")
                            .arg(stats->maxReadGapUs).arg(stats->maxCallbackUs).arg(stats->maxFifoPollUs)
                            .arg(stats->fifoPolls).arg(stats->fifoMaxBytes).arg(stats->fifoCapacityBytes).arg(stats->overruns)
                            .arg(stats->maxRequeueUs).arg(stats->usbHighSpeed.has_value()
                                ? (*stats->usbHighSpeed ? QStringLiteral("High-Speed") : QStringLiteral("Full-Speed"))
                                : QStringLiteral("не определён"));
                        appendLog(detail);
                        if (!run.runId.empty() && (finalizeAfterStop || preserveStand)) {
                            run.events.push_back({std::chrono::system_clock::now(), "rs485", "ADC_DIAGNOSTICS",
                                detail.toStdString(), RunVerdict::NotRun});
                            // Остановка может начаться до того, как UI увидит
                            // флаг переполнения. Учитываем и итог драйвера.
                            if (!preserveStand && stats->overruns && std::none_of(run.events.begin(), run.events.end(),
                                    [](const auto& event) { return event.stage == "ADC_OVERRUN"; }))
                                run.events.push_back({std::chrono::system_clock::now(), "adc", "ADC_OVERRUN",
                                    detail.toStdString(), RunVerdict::Error});
                        }
                    }
                    if (const auto& stats = result.decoderDiagnostics) {
                        const auto detail = QStringLiteral("Орбита: максимум очереди %1 отсчётов. Максимум обработки группы M16 %2 мкс.")
                            .arg(stats->peakQueuedSamples).arg(stats->maxGroupCallbackUs);
                        appendLog(detail);
                        if (!run.runId.empty() && (finalizeAfterStop || preserveStand))
                            run.events.push_back({std::chrono::system_clock::now(), "rs485", "DECODER_DIAGNOSTICS",
                                detail.toStdString(), RunVerdict::NotRun});
                    }
                    if (!result.timingTracePath.isEmpty() || !result.timingTraceError.isEmpty()) {
                        const bool saved = !result.timingTracePath.isEmpty();
                        const auto detail = saved ? QStringLiteral("Трасса чтения Е20-10: %1").arg(result.timingTracePath)
                            : QStringLiteral("Не удалось сохранить трассу чтения Е20-10: %1").arg(result.timingTraceError);
                        appendLog(detail);
                        if (!run.runId.empty() && (finalizeAfterStop || preserveStand))
                            run.events.push_back({std::chrono::system_clock::now(), "adc", "ADC_BATCH_TRACE",
                                detail.toStdString(), RunVerdict::NotRun});
                    }
                    if (recordOff) {
                        const bool offFailed = !powerError.isEmpty();
                        unconfirmedPowerDevice = offFailed ? device : std::nullopt;
                        const auto detail = offFailed
                            ? QStringLiteral("АКИП не подтвердил отключение: %1").arg(powerError)
                            : simulatedPower ? QStringLiteral("Имитация отключения питания БРП.")
                                             : QStringLiteral("АКИП подтвердил отключение выхода.");
                        powerOffRecorded = recordPower("POWER_OFF", detail,
                            offFailed ? RunVerdict::Error : RunVerdict::Ok);
                    }
                    counterTxWorker.reset();
                    if (stopWatcher == watcher) stopWatcher = nullptr;
                    stoppingStream = false;
                    watcher->deleteLater();
                    if (preserveStand) {
                        const auto requested = std::exchange(adcRecoveryStop, std::nullopt);
                        if (!adcStopError.isEmpty() || !result.yasmTxError.isEmpty()) {
                            adcRecovery = AdcRecovery::Idle;
                            const auto detail = !adcStopError.isEmpty()
                                ? QStringLiteral("Не подтверждено закрытие Е20-10: %1").arg(adcStopError)
                                : QStringLiteral("М2620 не подтвердил остановку передачи: %1").arg(result.yasmTxError);
                            recordStageEvent("ADC_REOPEN_FAILED", detail);
                            if (currentStage >= 0) endSession(detail, RunVerdict::Error, true);
                        } else if (requested || closeWhenStopped) {
                            adcRecovery = AdcRecovery::Idle;
                            endSession(requested ? requested->message : QStringLiteral("Окно закрыто при восстановлении захвата."),
                                       requested ? requested->verdict : RunVerdict::Aborted, true);
                        } else {
                            adcRecovery = AdcRecovery::Syncing;
                            if (!recordStageEvent("ADC_REOPEN", QStringLiteral("FIFO проверен, предыдущий захват Е20-10 закрыт."))) return;
                            setProgress(QStringLiteral("Е20-10 переоткрывается. Ожидание свежих M16."));
                            if (powerLimitsRun && currentStage >= 3)
                                page->setPowerLimitStatus(QStringLiteral("Восстановление захвата"), QStringLiteral("Ожидание свежих M16"));
                            startInterface();
                        }
                        return;
                    }
                    if (!adcStopError.isEmpty()) {
                        const auto detail = QStringLiteral("Остановка Е20-10 не подтверждена: %1").arg(adcStopError);
                        appendLog(detail);
                        if (!run.runId.empty() && finalizeAfterStop)
                            run.events.push_back({std::chrono::system_clock::now(), "adc", "ADC_STOP",
                                detail.toStdString(), RunVerdict::Error});
                    }
                    if (start) start->setEnabled(true);
                    if (stop) stop->setEnabled(false);
                    if (status) status->setText(!powerError.isEmpty()
                        ? QStringLiteral("Поток остановлен. Отключение АКИП не подтверждено: %1").arg(powerError)
                        : !adcStopError.isEmpty()
                            ? QStringLiteral("Остановка Е20-10 не подтверждена: %1").arg(adcStopError)
                            : QStringLiteral("Поток Орбиты остановлен; оборудование освобождено."));
                    if (finalizeAfterStop) {
                        finalizeAfterStop = false;
                        finishScenario();
                    }
                    updateCaptureControls();
                    if (closeWhenStopped) {
                        closeWhenStopped = false;
                        if (powerError.isEmpty()) {
                            QMetaObject::invokeMethod(&window, [this] { window.close(); }, Qt::QueuedConnection);
                        } else {
                            QMessageBox::warning(&window, QStringLiteral("Ошибка стенда"),
                                QStringLiteral("АКИП не подтвердил отключение выхода: %1").arg(powerError));
                        }
                    }
                });
            watcher->setFuture(QtConcurrent::run(
                [oldBridge = std::move(oldBridge), oldDecoder = std::move(oldDecoder),
                 oldSource = std::move(oldSource), device = std::move(device),
                 lastPowerRead = std::move(lastPowerRead), tx = counterTxWorker.get(), timingName,
                 mb2620 = std::exchange(yasmTx, QFuture<QString>{})]() mutable {
                    if (lastPowerRead.isValid()) lastPowerRead.waitForFinished();
                    auto powerError = device ? stopBrpPower(*device) : QString{};
                    if (device && powerError.isEmpty()) {
                        try {
                            clearPendingPowerOff(*device);
                        } catch (const std::exception& error) {
                            powerError = QString::fromUtf8(error.what());
                        }
                    }
                    if (tx) tx->wait();
                    if (oldBridge) oldBridge->stopDiscardPending();
                    if (oldSource) oldSource->close();
                    const auto* stopError = oldSource ? oldSource->stopError() : nullptr;
                    const auto adcError = stopError ? QString::fromUtf8(stopError) : QString{};
                    const auto diagnostics = oldSource ? oldSource->stopDiagnostics() : std::nullopt;
                    const auto decoderDiagnostics = oldDecoder ? std::optional(oldDecoder->captureDiagnostics()) : std::nullopt;
                    auto timingTrace = oldSource ? oldSource->takeTimingTrace() : orbita::stand::SampleSourceTimingTrace{};
                    oldBridge.reset();
                    oldDecoder.reset();
                    oldSource.reset();
                    CaptureStopResult result{powerError, adcError, diagnostics, decoderDiagnostics, {}, {},
                        mb2620.isValid() ? mb2620.result() : QString{}};
                    if (!timingTrace.batches.empty()) {
                        try { result.timingTracePath = saveBatchTiming(timingTrace, timingName); }
                        catch (const std::exception& error) { result.timingTraceError = QString::fromUtf8(error.what()); }
                    }
                    return result;
                }));
        }
        pointActive = false;
        manualFramesReady = false;
        ++pointId;
        ++interfaceSessionId;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            yasm.reset(); // consume() обращается к этому полю из потока декодера.
            reading = gatePassed = false;
            observeCounter = false;
            monitorCounterActive = false;
            coverageActive = false;
            commonOverviewActive = false;
        }
    }

    void endSession(const QString& message, RunVerdict result = RunVerdict::Error,
                    bool stageAlreadyRecorded = false)
    {
        if (adcRecovery == AdcRecovery::Closing) {
            adcRecoveryStop = DeferredStop{message, result, true};
            return;
        }
        stageAwaitingFifo.reset();
        if (manualHoldWatcher) {
            manualHoldStopStream = true;
            cancelManualHold.store(true);
            manualHoldStatus->setText(QStringLiteral("Ожидание подтверждения OFF."));
            return;
        }
        if (analogWatcher) {
            if (!analogStop || (result == RunVerdict::Error && analogStop->verdict != RunVerdict::Error))
                analogStop = DeferredStop{message, result, stageAlreadyRecorded};
            cancelAnalog.store(true);
            setProgress(QStringLiteral("Ожидание подтверждения снятия воздействия."));
            return;
        }
        if (bbPrBusy) {
            bbPrStop = DeferredStop{message, result, stageAlreadyRecorded};
            cancelBbPr.store(true);
            setProgress(QStringLiteral("Отмена импульса ББ ПР. Ожидание подтверждения OFF."));
            return;
        }
        if (powerWatcher) {
            if (powerLimitPhase == PowerLimitPhase::Adjusting) {
                if (!powerLimitStop || result == RunVerdict::Error)
                    powerLimitStop = DeferredStop{message, result, stageAlreadyRecorded};
                page->setPowerLimitStatus(QStringLiteral("Завершение"),
                                          QStringLiteral("Ожидание ответа АКИП"));
            }
            cancelPowerMessage = message;
            cancelPower.store(true);
            setProgress(QStringLiteral("Отмена подготовки питания. Ожидание подтверждения АКИП."));
            return;
        }
        adcRecovery = AdcRecovery::Idle;
        shutdown();
        if (status) status->setText(message);
        appendLog(message);
        if (start) start->setEnabled(!stoppingStream);
        if (stop) stop->setEnabled(false);
        if (port) port->setEnabled(true);
        if (adcChannel) adcChannel->setEnabled(true);
        if (counterToCom) counterToCom->setEnabled(true);
        if (interfaceMode) interfaceMode->setEnabled(true);
        if (yasmCodes) yasmCodes->setEnabled(true);
        if (yasmSettings) yasmSettings->setEnabled(true);
        if (m8Addresses) m8Addresses->setEnabled(true);
        if (profileBar) profileBar->setEnabled(true);
        if (m8Invert) m8Invert->setEnabled(true);
        if (checkList) checkList->setEnabled(true);
        if (channelList) channelList->setEnabled(true);
        if (expectedState) expectedState->setEnabled(true);
        // Подтверждённое состояние принадлежит контроллеру и переживает остановку
        // приёма Орбиты. Ошибки коммутации сбрасывают его в обработчиках ИСД.
        // This flag is the view for the selected host, not the cached
        // controller state. The operator build has no manual host widget.
        const auto selectedIsd = isdHost ? isdHost->text().trimmed() : scenarioIsdHost;
        isdReady = preparedIsdState.matchesHost(selectedIsd.toStdString());
        if (currentStage >= 0) {
            if (result == RunVerdict::Error && message.contains(QStringLiteral("E2010: ADC buffer overrun;"))) {
                // Прерванный прогон остаётся в журнале. Повтор идёт через штатную
                // подготовку как новый прогон с новым захватом и протоколом.
                run.events.push_back({std::chrono::system_clock::now(), "adc", "ADC_OVERRUN",
                    message.toStdString(), RunVerdict::Error});
            }
            if (!stageAlreadyRecorded && !recordStage(result, message))
                appendLog(QStringLiteral("Результат завершения не сохранён: проверьте журнал."));
            finishScenario();
        }
        updateCaptureControls();
    }

    BrpTuWindow& window;
    const bool simulation;
    const QDir root;
    const SimulatedVoltageSource simulatedVoltageSource;
    const bool simulateBaremetal;
    std::optional<SimulatedVoltagePoint> simulatedVoltagePoint;
    TestPage* page = nullptr;
    tu::ScenarioRunResult run;
    struct CoveragePoint {
        std::size_t check = 0;
        std::size_t channel = 0;
        std::array<CodeRange, 2> samples;
    };
    std::vector<CoveragePoint> coverage;
    std::vector<std::pair<std::size_t, std::size_t>> tuAddressChannels;
    std::vector<std::pair<std::size_t, std::size_t>> voltagePoints;
    std::vector<std::optional<double>> pointTargets;
    std::vector<int> digitalExpectations;
    // Записывается только под dataMutex, читается на UI-потоке снимком.
    bool commonOverviewActive = false;
    struct AnalogBarWindow {
        void add(unsigned code)
        {
            minimum = count ? std::min(minimum, code) : code;
            maximum = count ? std::max(maximum, code) : code;
            sum += code;
            ++count;
        }

        bool finishGroup()
        {
            if (++groups < 10) return false;
            completedCount = count;
            // После десятой группы публикуется фактически набранная статистика.
            // Непригодные слова не участвуют ни в среднем, ни в экстремумах.
            statistics = count ? std::optional(brp::ui::HistoryPlot::BarStatistics{
                double(sum) / count, double(minimum), double(maximum)}) : std::nullopt;
            groups = count = sum = 0;
            return true;
        }

        unsigned groups = 0, count = 0, sum = 0;
        unsigned minimum = 0, maximum = 0, completedCount = 0;
        std::optional<brp::ui::HistoryPlot::BarStatistics> statistics;
    };
    QVector<TelemetryChannelReading> commonLatest;
    QVector<AnalogBarWindow> commonStatistics;
    std::deque<OverviewGroup> overviewGroups;
    std::chrono::steady_clock::time_point liveEpoch{};
    std::vector<std::deque<QPointF>> liveM16;
    std::deque<QPointF> liveV7;
    std::deque<unsigned> commonCounterTrace;
    std::chrono::steady_clock::time_point commonLastGroup{};
    int commonOrdinal = -1;
    M16PresenceWindow coverageWindow;
    std::chrono::steady_clock::time_point coverageLastGroup{};
    QString acquisitionFault;
    bool counterGateActive = false;
    std::optional<uint64_t> coverageFreshFence;
    bool coverageActive = false;
    QElapsedTimer coverageClock;
    QVector<double> minimumTrace, maximumTrace;
    QVector<bool> traceInterruptions;
    QVector<double> traceSeconds;
    int currentStage = -1;
    bool waitingForPoint = false;
    bool pendingDecision = false;
    bool equipmentFaultPaused = false, checkingRecovery = false;
    bool forcedOkActive = false;
    QString stageProgress;
    QString scenarioIsdHost;
    tu::hardware::IsdPreparationProgress isdPreparationProgress;
    YAML::Node discoveredStand;
    bool swapRunServiceContacts = false;
    std::string frameChecksDigest, addressGroupDigest, discoveredStandDigest;
#if BRP_ENABLE_MANUAL_TESTS
    MetadataService metadata;
    miltech::yafk::DataProcessor yafkSessionProcessor{miltech::yafk::Profile::Unverified};
#endif
    std::optional<miltech::yafk::AdaptiveCapture> yafkCapture;
    miltech::yafk::LinkQualityWindow captureLinkQuality;
    QHash<QString, QString> monitorNames, activeMonitorNames;
    AddressSetModel profiles;
    QWidget* profileBar = nullptr;
    QComboBox* profileCombo = nullptr;
    QCheckBox *combineProfiles = nullptr, *plotEnabled = nullptr, *counterToCom = nullptr;
    QComboBox *plotView = nullptr, *trendChannel = nullptr, *trendWindow = nullptr;
    brp::ui::HistoryPlot* detailTrend = nullptr;
    QWidget* plotOptions = nullptr;
    brp::ui::HistoryPlot* monitorPlot = nullptr;
#if BRP_ENABLE_MANUAL_TESTS
    QGroupBox* experimentPanel = nullptr;
    QComboBox* experimentScope = nullptr;
    QLabel* experimentText = nullptr;
#endif
    struct AnalogMonitorPoint {
        orbita::M16GroupChannel layout;
        unsigned shift;
        AnalogBarWindow window;
        unsigned latest = 0;
        std::chrono::steady_clock::time_point latestAt{};
#if BRP_ENABLE_MANUAL_TESTS
        unsigned observationWindowCount = 0;
        miltech::yafk::DiagnosticComparison comparison, completedComparison;
#endif
    };
    QComboBox* adcChannel = nullptr;
    QHash<QString, AnalogMonitorPoint> monitorAnalog;
    int monitorOrdinal = -1;

    std::vector<FrameCheck> checks;
    QComboBox *interfaceMode = nullptr, *port = nullptr, *checkList = nullptr,
              *channelList = nullptr, *expectedState = nullptr;
    QLineEdit *isdHost = nullptr, *yasmCodes = nullptr, *m8Addresses = nullptr;
    QGroupBox* yasmSettings = nullptr;
    QCheckBox* yasmUseController = nullptr;
    QComboBox* manualIsdRoute = nullptr;
    QComboBox* dryChannel = nullptr;
    QPushButton* dryTest = nullptr;
    struct DryRoute { std::size_t check; std::size_t channel; unsigned relay; };
    std::vector<DryRoute> dryRoutes;
    QList<QStringList> wiringRows;
    QCheckBox* manualIsdArm = nullptr;
    QPushButton *manualIsdProbeButton = nullptr, *manualIsdOffButton = nullptr,
                *manualIsdPulseButton = nullptr;
    std::vector<YagrRelayRoute> manualIsdRoutes;
    std::vector<std::pair<std::size_t, std::size_t>> manualRouteChannels;
    QComboBox* manualHoldTarget = nullptr;
    QComboBox* manualHoldMeterLocation = nullptr;
    QPushButton *manualHoldStart = nullptr, *manualHoldStop = nullptr;
    QLabel* manualHoldStatus = nullptr;
    brp::ui::HistoryPlot* manualVoltagePlot = nullptr;
    QString manualHoldAddress;
    std::atomic_bool cancelManualHold{false};
    QFutureWatcher<DrivenAnalogResult>* manualHoldWatcher = nullptr;
    bool manualHoldStopStream = false, manualHoldBack = false;
    bool manualDryBack = false;
    bool manualIsdBusy = false;
    QCheckBox* m8Invert = nullptr;
    QGroupBox* checksPanel = nullptr;
    QPushButton *bbPrButton = nullptr;
    bool bbPrBusy = false;
    struct DeferredStop {
        QString message;
        RunVerdict verdict;
        bool stageAlreadyRecorded;
    };
    enum class AdcRecovery { Idle, Closing, Syncing, RestoringPower };
    AdcRecovery adcRecovery = AdcRecovery::Idle;
    int lastAdcRecoveryStage = -1;
    std::optional<DeferredStop> adcRecoveryStop;
    std::optional<M16PresenceWindow> adcRecoveryFrames;
    std::chrono::steady_clock::time_point adcRecoveryFrameAt{};
    SimulatedAdcOverrun simulatedAdcOverrun;
    struct PendingStage {
        RunVerdict verdict;
        QString message;
        std::vector<tu::MeasurementResult> measurements;
        bool skipped;
        bool continueAfterFail;
    };
    std::optional<PendingStage> stageAwaitingFifo;
    std::atomic_bool cancelBbPr{false};
    QFutureWatcher<BbPrCommandResult>* bbPrWatcher = nullptr;
    std::optional<DeferredStop> bbPrStop;
    std::atomic_bool cancelAnalog{false};
    QFutureWatcherBase* analogWatcher = nullptr;
    std::optional<DeferredStop> analogStop;
    QPushButton *start = nullptr, *stop = nullptr, *capture = nullptr, *prepare = nullptr;
    QLabel *status = nullptr, *details = nullptr, *manualBoardTime = nullptr;
    QLabel* monitorCounterLabel = nullptr;
    QFormLayout* checkForm = nullptr;
    QPlainTextEdit* log = nullptr;
    brp::ui::HistoryPlot* graph = nullptr;
    std::atomic_bool counterTxStopRequested{false};
    std::unique_ptr<tu::hardware::SerialTxWorker> counterTxWorker;
    QString pendingCounterPort;
    std::optional<std::uint64_t> counterBurstFence;
    bool counterFenceReady = false;
    QTimer refresh, powerMonitor;
    QElapsedTimer gateClock, captureClock, freshCaptureClock;
    QDateTime captureStartedUtc;
    std::optional<uint64_t> captureFreshFence, captureFirstOrigin, captureLastBeforeFence;
    std::optional<std::int64_t> captureFenceProgressMs;
    unsigned captureRejectedGroups = 0;
    unsigned captureGapRestarts = 0;
    unsigned captureMissingOrigin = 0;
    unsigned captureBeforeFence = 0;
    QString captureGapReason;
    std::unique_ptr<ISampleSource> source;
    std::unique_ptr<orbita::Orbita> decoder;
    std::unique_ptr<miltech::integration::OrbitaSampleBridge> bridge;
    QFutureWatcher<CaptureStopResult>* stopWatcher = nullptr;
    QString adcStopError;
    QFutureWatcher<PowerStartResult>* powerWatcher = nullptr;
    QFutureWatcher<PowerTelemetry>* powerTelemetryWatcher = nullptr;
    std::optional<tu::hardware::PowerState> lastMainPowerSample;
    bool automaticMeasurementShown = false;
    bool stimulusShownForPoint = false;
    std::optional<BrpPowerProfile> runPowerProfile;
    enum class PowerLimitPhase { Idle, Adjusting, Holding, Recovering };
    PowerLimitPhase powerLimitPhase = PowerLimitPhase::Idle;
    bool powerLimitsRun = false;
    bool powerLimitPassed = false;
    unsigned powerSampleEpoch = 0;
    QElapsedTimer powerLimitClock;
    QString powerLimitOutcome, powerLimitReadingError;
    double powerLimitMeasuredV = 0;
    std::optional<DeferredStop> powerLimitStop;
    // Наблюдение записывается только потоком декодера под dataMutex.
    struct PowerLimitFrames {
        uint64_t fence = 0;
        M16PresenceWindow window;
        std::chrono::steady_clock::time_point last{};
        bool seenCompleteWindow = false;
        bool lastWindowHealthy = false;
        bool windowsHealthy = true;
        unsigned groups = 0;
    };
    std::optional<PowerLimitFrames> powerFrames;
    std::optional<tu::hardware::AkipConfig> poweredDevice;
    std::atomic_bool cancelPower{false};
    QString cancelPowerMessage;
    bool simulatedPowerActive = false;
    bool powerOffRecorded = true;
    std::optional<tu::hardware::AkipConfig> unconfirmedPowerDevice;
    std::unique_ptr<QLockFile> standPowerLock;
    bool stoppingStream = false;
    bool closeWhenStopped = false;
    bool finalizeAfterStop = false;
    std::mutex dataMutex;
    // Декодер пишет ограниченный буфер отсчётов. Qt читает его с частотой перерисовки.
    std::mutex trendMutex;
    std::unordered_map<std::string, std::deque<QPointF>> trendSamples;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> trendLastUpdate;
    std::chrono::steady_clock::time_point trendOrigin{}, rawTrendLastGroup{};
    double rawTrendGroupStart = 0.0;
    CounterCheck counter;
    std::optional<YasmCheck> yasm;
    std::optional<Mb2620CounterProfile> discoveredYasmProfile;
    std::optional<uint64_t> yasmTxFence;
    QFuture<QString> yasmTx;
    std::atomic_bool yasmTxStop{false}, yasmTxStarted{false};
    bool yasmUsesController = false;
    bool observeCounter = false;
    bool monitorCounterActive = false;
    bool passiveCounter = false, counterExpired = false;
    QPushButton* noiseButton = nullptr;
    bool interfaceForScenario = false;
    int streamMode = 0;
    std::chrono::steady_clock::time_point monitorCounterUpdatedAt{};
    bool counterTimeoutLogged = false;
    bool counterResultLogged = false;
    bool gatePassed = false, manualFramesReady = false;
    bool skipYasm = false;
    int manchesterStage = -1;
    bool reading = false, groupGap = false;
    bool captureForceRaw = false;
    int groupCount = 0, lastOrdinal = 0, captureGroupTarget = groupsPerSecond;
    std::size_t activeCheck = 0, activeChannel = 0;
    unsigned state = 0;
    unsigned pointId = 0;
    unsigned interfaceSessionId = 0;
    bool isdReady = false, preparingIsd = false;
    tu::hardware::IsdPreparedState preparedIsdState;
    bool probing = false;
    bool pointActive = false, meterBusy = false;
    double referenceBefore = 0;
    CodeRange codes;
};

BrpTuWindow::BrpTuWindow(bool simulation, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(*this, simulation))
{}

BrpTuWindow::BrpTuWindow(SimulatedVoltageSource voltageSource, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(*this, true, std::move(voltageSource)))
{}

BrpTuWindow::BrpTuWindow(SimulatedCounterSource counterSource, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(*this, true, SimulatedVoltageSource{},
          counterSource == SimulatedCounterSource::Baremetal))
{}

BrpTuWindow::BrpTuWindow(SimulatedVoltageSource voltageSource, SimulatedAdcOverrun adcOverrun, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(*this, true, std::move(voltageSource), true,
          std::move(adcOverrun)))
{}

BrpTuWindow::~BrpTuWindow() = default;

void BrpTuWindow::closeEvent(QCloseEvent* event)
{
    if (impl_->manualHoldWatcher) {
        impl_->closeWhenStopped = true;
        impl_->endSession(QStringLiteral("Закрытие: снятие ручного воздействия."), RunVerdict::Aborted);
        event->ignore();
        return;
    }
    if (impl_->analogWatcher) {
        impl_->closeWhenStopped = true;
        impl_->endSession(QStringLiteral("Окно закрыто во время воздействия на ЯГР."), RunVerdict::Aborted);
        event->ignore();
        return;
    }
    if (impl_->bbPrBusy) {
        impl_->closeWhenStopped = true;
        impl_->endSession(QStringLiteral("Окно закрыто во время импульса ББ ПР."), RunVerdict::Aborted);
        event->ignore();
        return;
    }
    if (impl_->manualIsdBusy || impl_->preparingIsd) {
        // Перед закрытием ждём окончания команды ИСД.
        // Рабочий поток должен подтвердить OFF реле или сообщить об ошибке.
        event->ignore();
        return;
    }
    if (impl_->stoppingStream) {
        impl_->closeWhenStopped = true;
        event->ignore();
        return;
    }
    if (impl_->currentStage >= 0 || impl_->bridge) {
        impl_->endSession(QStringLiteral("Окно закрыто во время испытания или сбора."),
                          RunVerdict::Aborted, impl_->equipmentFaultPaused);
        if (impl_->stoppingStream || impl_->powerWatcher) {
            impl_->closeWhenStopped = true;
            event->ignore();
            return;
        }
    }
    QWidget::closeEvent(event);
}
