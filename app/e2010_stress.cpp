#include "brp_build_revision.h"
#include "frame_checks.h"
#include "miltech/orbita_sample_simulator.h"
#include "orbita.h"
#include "orbita_stand/sample_source.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTextStream>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using orbita::stand::ISampleSource;

volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }

enum class Pipeline { Read, Decode, Parse };

struct Options {
    bool simulate;
    bool simulatedOverrun;
    bool m8;
    Pipeline pipeline;
    int coldStarts;
    int hotStarts;
    int startSeconds;
    int soakSeconds;
    int intervalMs;
    int workers;
    int fifoPollMs;
    int timingBatches;
    QString profilePath;
    QString channelsPath;
    QString outputPath;
};

Options readOptions(QCoreApplication& app)
{
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral(
        "Приём Е20-10 и нагрузка декодера. Для физического теста нужен явный профиль. "
        "Приёмник АЦП должен быть свободен."));

    parser.addHelpOption();
    parser.addOptions({
        {QStringLiteral("simulate"), QStringLiteral("Использовать локальный имитатор Орбиты.")},
        {QStringLiteral("simulate-overrun"), QStringLiteral("В имитации один раз за сеанс подать событие переполнения.")},
        {QStringLiteral("profile"), QStringLiteral("YAML с разделом e2010 для физического теста."), QStringLiteral("файл")},
        {QStringLiteral("channels"), QStringLiteral("JSON с каналами для parse."), QStringLiteral("файл"),
            QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data/brp_addresses.json"))},
        {QStringLiteral("format"), QStringLiteral("Информативность M16 или M8."), QStringLiteral("формат"), QStringLiteral("M16")},
        {QStringLiteral("pipeline"), QStringLiteral("read — АЦП, decode — декодер, parse — декодер и адреса."),
            QStringLiteral("режим"), QStringLiteral("parse")},
        {QStringLiteral("cold-starts"), QStringLiteral("Число открытий нового подключения."), QStringLiteral("число"), QStringLiteral("2")},
        {QStringLiteral("hot-starts"), QStringLiteral("Число остановок и стартов на открытом АЦП."), QStringLiteral("число"), QStringLiteral("3")},
        {QStringLiteral("start-seconds"), QStringLiteral("Длительность одного цикла старта."), QStringLiteral("секунды"), QStringLiteral("15")},
        {QStringLiteral("soak-seconds"), QStringLiteral("Длительность непрерывной части."), QStringLiteral("секунды"), QStringLiteral("300")},
        {QStringLiteral("interval-ms"), QStringLiteral("Интервал записи характеристик."), QStringLiteral("мс"), QStringLiteral("500")},
        {QStringLiteral("fifo-poll-ms"), QStringLiteral("Интервал чтения FIFO Е20-10."), QStringLiteral("мс"), QStringLiteral("500")},
        {QStringLiteral("timing-batches"), QStringLiteral("Размер кольца трассы ReadData на сеанс."), QStringLiteral("пакеты"), QStringLiteral("16384")},
        {QStringLiteral("workers"), QStringLiteral("Дополнительные потоки с заполнением 30%, до четырёх."), QStringLiteral("число"), QStringLiteral("0")},
        {QStringLiteral("out"), QStringLiteral("Новый каталог трассировки."), QStringLiteral("каталог"),
            QDir::current().filePath(QStringLiteral("stress-%1").arg(
                QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"))))}
    });
    parser.process(app);
    const auto bounded = [&parser](const QString& key, int minimum, int maximum) {
        bool ok = false;
        const int value = parser.value(key).toInt(&ok);
        if (!ok || value < minimum || value > maximum) {
            throw std::runtime_error(QStringLiteral("--%1 должен быть в диапазоне %2…%3")
                .arg(key).arg(minimum).arg(maximum).toUtf8().toStdString());
        }
        return value;
    };

    const bool simulate = parser.isSet(QStringLiteral("simulate"));
    const bool inject = parser.isSet(QStringLiteral("simulate-overrun"));
    const auto profile = parser.value(QStringLiteral("profile"));
    const auto format = parser.value(QStringLiteral("format")).toUpper();
    const auto pipeline = parser.value(QStringLiteral("pipeline"));
    if (format != QStringLiteral("M16") && format != QStringLiteral("M8"))
        throw std::runtime_error("--format: M16 or M8");
    if (pipeline != QStringLiteral("read") && pipeline != QStringLiteral("decode") && pipeline != QStringLiteral("parse"))
        throw std::runtime_error("--pipeline: read, decode or parse");
    if (simulate == !profile.isEmpty())
        throw std::runtime_error("Specify exactly one of --simulate and --profile");
    if (inject && !simulate) throw std::runtime_error("--simulate-overrun requires --simulate");
    const int available = std::max(0, int(std::thread::hardware_concurrency()) - 2);
    return {simulate, inject, format == QStringLiteral("M8"),
            pipeline == QStringLiteral("parse") ? Pipeline::Parse :
                pipeline == QStringLiteral("decode") ? Pipeline::Decode : Pipeline::Read,
            bounded(QStringLiteral("cold-starts"), 0, 20), bounded(QStringLiteral("hot-starts"), 0, 20),
            bounded(QStringLiteral("start-seconds"), 1, 120), bounded(QStringLiteral("soak-seconds"), 1, 43200),
            bounded(QStringLiteral("interval-ms"), 200, 10000),
            bounded(QStringLiteral("workers"), 0, std::min(available, 4)),
            bounded(QStringLiteral("fifo-poll-ms"), 100, 10000),
            bounded(QStringLiteral("timing-batches"), 0, 131072), profile,
            parser.value(QStringLiteral("channels")), parser.value(QStringLiteral("out"))};
}

QByteArray readAll(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error(file.errorString().toUtf8().toStdString());
    return file.readAll();
}

std::vector<orbita::ChannelSpec> readChannels(const Options& options)
{
    QJsonParseError error;
    const auto root = QJsonDocument::fromJson(readAll(options.channelsPath), &error).object();
    if (error.error != QJsonParseError::NoError) throw std::runtime_error(error.errorString().toUtf8().toStdString());
    const auto sets = root.value(QStringLiteral("sets")).toArray();
    const auto active = root.value(QStringLiteral("active")).toInt();
    if (active < 0 || active >= sets.size()) throw std::runtime_error("The channel profile has no active set");
    const auto channels = sets.at(active).toObject().value(QStringLiteral("channels")).toArray();
    std::vector<orbita::ChannelSpec> result;
    const auto prefix = options.m8 ? QStringLiteral("M08") : QStringLiteral("M16");
    for (const auto& value : channels) {
        const auto channel = value.toObject();
        const auto address = channel.value(QStringLiteral("address")).toString().trimmed().toUpper();
        if (!channel.value(QStringLiteral("enabled")).toBool(true) || !address.startsWith(prefix)) continue;
        if (!orbita::isValidChannelAddress(address.toStdString()))
            throw std::runtime_error(("Invalid channel: " + address).toUtf8().toStdString());
        result.push_back({address.toStdString(), channel.value(QStringLiteral("name")).toString().toStdString(),
                          channel.value(QStringLiteral("category")).toString().toStdString()});
    }
    if (result.empty() || result.size() > 256) throw std::runtime_error("Expected 1–256 enabled addresses for this format");
    return result;
}

class Trace {
public:
    explicit Trace(const QDir& output) : file_(output.filePath(QStringLiteral("trace.jsonl"))),
        batchFile_(output.filePath(QStringLiteral("adc-timing.csv")))
    {
        if (!file_.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw std::runtime_error(file_.errorString().toUtf8().toStdString());
        if (!batchFile_.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw std::runtime_error(batchFile_.errorString().toUtf8().toStdString());
        write(batchFile_, "segment,start_unix_us,completed_us,request,read_gap_us,wait_us,copy_us,submit_us,callback_us,"
            "poll_us,completed_words,fifo_polled,fifo_bytes,fifo_max_bytes,fifo_capacity_bytes,fifo_overrun\n");
    }

    void append(QString type, QJsonObject data = {}, qint64 timestampUs = -1)
    {
        const bool fault = type == QStringLiteral("adc_overrun") || type == QStringLiteral("capture_error");
        data.insert(QStringLiteral("event"), std::move(type));
        data.insert(QStringLiteral("elapsed_us"), timestampUs >= 0 ? timestampUs : elapsedUs());
        const auto line = QJsonDocument(data).toJson(QJsonDocument::Compact) + '\n';
        // Ограничение места распространяется на поток трассы. Итог пишется отдельно.
        if (file_.pos() + line.size() > 32 * 1024 * 1024) {
            ++omitted_;
            return;
        }
        write(file_, line);
        if (fault && !file_.flush()) throw std::runtime_error(file_.errorString().toUtf8().toStdString());
    }

    uint64_t appendTiming(uint64_t segment, const orbita::stand::SampleSourceTimingTrace& timing)
    {
        uint64_t omitted = timing.discardedBatches;
        QByteArray buffer;
        for (const auto& batch : timing.batches) {
            const QByteArray prefix = QByteArray::number(qulonglong(segment)) + ','
                + QByteArray::number(qlonglong(timing.startUnixUs));
            const std::array<uint64_t, 14> columns{batch.completedUs, batch.request, batch.readGapUs,
                batch.waitUs, batch.copyUs, batch.submitUs, batch.callbackUs, batch.pollUs, batch.completedWords,
                batch.fifoPolled, batch.fifoBytes, batch.fifoMaxBytes, batch.fifoCapacityBytes, batch.fifoOverrun};
            QByteArray row = prefix;
            for (const auto value : columns) row += ',' + QByteArray::number(qulonglong(value));
            row += '\n';
            if (batchFile_.pos() + buffer.size() + row.size() > 32 * 1024 * 1024) {
                ++omitted;
                continue;
            }
            buffer += row;
            if (buffer.size() >= 32768) {
                write(batchFile_, buffer);
                buffer.clear();
            }
        }
        if (!buffer.isEmpty()) write(batchFile_, buffer);
        return omitted;
    }

    qint64 elapsedUs() const
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_).count();
    }

    uint64_t omitted() const { return omitted_; }

private:
    static void write(QFile& file, const QByteArray& data)
    {
        if (file.write(data) != data.size()) throw std::runtime_error(file.errorString().toUtf8().toStdString());
    }

    QFile file_;
    QFile batchFile_;
    Clock::time_point start_ = Clock::now();
    uint64_t omitted_ = 0;
};

class BackgroundLoad {
public:
    void start(int count)
    {
        for (int i = 0; i < count; ++i) {
            workers_.emplace_back([this] {
                volatile uint64_t state = 1;
                while (!stop_) {
                    const auto workUntil = Clock::now() + 3ms;
                    do {
                        for (int n = 0; n < 512; ++n) state = state * UINT64_C(2862933555777941757) + 1;
                    } while (Clock::now() < workUntil);
                    std::this_thread::sleep_for(7ms);
                }
            });
        }
    }

    ~BackgroundLoad()
    {
        stop_ = true;
        for (auto& worker : workers_) worker.join();
    }

private:
    std::atomic_bool stop_{false};
    std::vector<std::thread> workers_;
};

struct Fault {
    qint64 timestampUs;
    uint64_t received;
    std::string detail;
    bool overrun;
};

struct Totals {
    uint64_t segments = 0;
    uint64_t received = 0;
    uint64_t fifoOverruns = 0;
    uint64_t recoveries = 0;
    uint64_t errors = 0;
    uint64_t omittedEvents = 0;
    uint64_t omittedTiming = 0;
};

std::unique_ptr<ISampleSource> makeSource(const Options& options,
    const std::map<std::string, std::string>& configuration)
{
    if (!options.simulate) return orbita::stand::createE2010SampleSource(configuration);
    if (options.m8) {
        return miltech::integration::createOrbitaM8SampleSimulator([](std::size_t word) {
            return static_cast<uint16_t>(((word / 1024 + word % 1024) & 1023) << 1);
        });
    }
    // Используем то же заполнение кадра, что и в имитации БРП, для штатной синхронизации M16.
    return miltech::integration::createOrbitaSampleSimulator(miltech::brp::simulatedWord);
}

bool runSegment(ISampleSource& source, orbita::Orbita* decoder, const Options& options,
                Clock::duration duration, QString phase, Trace& trace, Totals& totals)
{
    ++totals.segments;
    const auto segment = static_cast<qint64>(totals.segments);
    auto context = [&](QJsonObject data = {}) {
        data.insert(QStringLiteral("segment"), segment);
        return data;
    };
    std::mutex faultsMutex;
    std::deque<Fault> faults;
    std::atomic<uint64_t> received{0}, forwarded{0}, batches{0}, groups{0}, receivedAtOverrun{0};
    std::atomic<uint64_t> overruns{0}, droppedFaults{0}, maxBatchGapUs{0};
    std::atomic_bool failed{false};
    auto record = [&](const std::string& error) {
        const bool overrun = error.rfind("E2010: ADC buffer overrun;", 0) == 0;
        const auto count = received.load(std::memory_order_relaxed);
        if (overrun) {
            ++overruns;
            receivedAtOverrun = count;
        } else {
            failed = true;
        }
        std::lock_guard<std::mutex> lock(faultsMutex);
        if (faults.size() < 256)
            faults.push_back({trace.elapsedUs(), count, error, overrun});
        else ++droppedFaults;
    };
    auto flushFaults = [&] {
        std::deque<Fault> pending;
        {
            std::lock_guard<std::mutex> lock(faultsMutex);
            pending.swap(faults);
        }
        for (const auto& fault : pending)
            trace.append(fault.overrun ? QStringLiteral("adc_overrun") : QStringLiteral("capture_error"),
                context({{QStringLiteral("received_samples"), static_cast<qint64>(fault.received)},
                         {QStringLiteral("detail"), QString::fromStdString(fault.detail)}}), fault.timestampUs);
    };
    struct StopCapture {
        ISampleSource& source;
        orbita::Orbita* decoder;
        bool cleaned = false;
        void stop()
        {
            source.stop();
            source.setErrorCallback({});
            source.setSamplesCallback({});
            if (decoder) {
                decoder->stopDiscardPending();
                decoder->setGroupOriginCallback({});
            }
            cleaned = true;
        }
        ~StopCapture() { if (!cleaned) { try { stop(); } catch (...) {} } }
    } cleanup{source, decoder};

    auto lastBatch = Clock::time_point{};
    source.setErrorCallback(record);
    source.setSamplesCallback([&](std::vector<int16_t> samples) {
        const auto now = Clock::now();
        if (lastBatch != Clock::time_point{}) {
            const auto gap = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - lastBatch).count());
            if (gap > maxBatchGapUs.load(std::memory_order_relaxed)) maxBatchGapUs.store(gap, std::memory_order_relaxed);
        }
        lastBatch = now;
        const auto count = samples.size();
        received += count;
        const auto batch = ++batches;
        if (options.simulatedOverrun && batch == 2) record("E2010: ADC buffer overrun; synthetic event");
        if (!decoder || failed) return;
        try {
            decoder->pushSamples(std::move(samples));
            forwarded += count;
        } catch (const std::exception& error) {
            record(std::string("Decoder queue: ") + error.what());
        }
    });
    if (decoder) {
        decoder->setGroupOriginCallback([&](const auto&, int, int, auto) { ++groups; });
        decoder->start();
    }
    const auto started = Clock::now();
    const bool openBefore = source.isOpen();
    trace.append(QStringLiteral("segment_start"),
        context({{QStringLiteral("phase"), std::move(phase)}, {QStringLiteral("handle_already_open"), openBefore}}));
    bool startedOk = source.open() && source.start();
    if (!startedOk && !failed) record("Capture did not start");
    auto next = Clock::now() + std::chrono::milliseconds(options.intervalMs);
    const auto deadline = started + duration;
    while (startedOk && !interrupted && !failed && Clock::now() < deadline) {
        flushFaults();
        if (!source.isRunning()) {
            record("Capture reader stopped unexpectedly");
            break;
        }
        const auto now = Clock::now();
        if (now >= next) {
            QJsonObject data{{QStringLiteral("received_samples"), static_cast<qint64>(received.load())},
                             {QStringLiteral("forwarded_samples"), static_cast<qint64>(forwarded.load())},
                             {QStringLiteral("batches"), static_cast<qint64>(batches.load())},
                             {QStringLiteral("max_batch_gap_us"), static_cast<qint64>(maxBatchGapUs.load())}};
            if (decoder) {
                const auto diagnostics = decoder->captureDiagnostics();
                const auto snapshot = decoder->getSnapshot();
                const auto valid = std::count_if(snapshot.values.begin(), snapshot.values.end(),
                                                 [](const auto& value) { return value.valid; });
                data.insert(QStringLiteral("groups"), static_cast<qint64>(groups.load()));
                data.insert(QStringLiteral("valid_addresses"), static_cast<qint64>(valid));
                data.insert(QStringLiteral("group_error_percent"), snapshot.stats.group_error_percent);
                data.insert(QStringLiteral("phrase_error_percent"), snapshot.stats.phrase_error_percent);
                data.insert(QStringLiteral("decoder_queue_peak_samples"), static_cast<qint64>(diagnostics.peakQueuedSamples));
                data.insert(QStringLiteral("group_callback_peak_us"), static_cast<qint64>(diagnostics.maxGroupCallbackUs));
            }
            trace.append(QStringLiteral("checkpoint"), context(data));
            next = now + std::chrono::milliseconds(options.intervalMs);
        }
        std::this_thread::sleep_for(25ms);
    }

    cleanup.stop();
    if (const auto* error = source.stopError()) record(error);
    if (startedOk && !interrupted && !failed && received == 0) record("No ADC samples received");
    if (startedOk && !interrupted && !failed && decoder && groups == 0) record("No groups decoded");
    if (startedOk && !interrupted && !failed && decoder && options.pipeline == Pipeline::Parse) {
        const auto snapshot = decoder->getSnapshot();
        if (std::none_of(snapshot.values.begin(), snapshot.values.end(), [](const auto& value) { return value.valid; }))
            record("No configured channel produced a value");
    }
    flushFaults();
    QJsonObject state{{QStringLiteral("received_samples"), static_cast<qint64>(received.load())},
                      {QStringLiteral("forwarded_samples"), static_cast<qint64>(forwarded.load())},
                      {QStringLiteral("groups"), static_cast<qint64>(groups.load())},
                      {QStringLiteral("fifo_overruns"), static_cast<qint64>(overruns.load())},
                      {QStringLiteral("samples_after_last_overrun"), overruns
                          ? static_cast<qint64>(received.load() - receivedAtOverrun.load()) : 0},
                      {QStringLiteral("failed"), failed.load()}};
    if (const auto diagnostics = source.stopDiagnostics()) {
        state.insert(QStringLiteral("adc_read_gap_peak_us"), static_cast<qint64>(diagnostics->maxReadGapUs));
        state.insert(QStringLiteral("adc_requeue_peak_us"), static_cast<qint64>(diagnostics->maxRequeueUs));
        if (diagnostics->usbHighSpeed.has_value())
            state.insert(QStringLiteral("usb_high_speed"), *diagnostics->usbHighSpeed);
        state.insert(QStringLiteral("adc_callback_peak_us"), static_cast<qint64>(diagnostics->maxCallbackUs));
        state.insert(QStringLiteral("fifo_poll_peak_us"), static_cast<qint64>(diagnostics->maxFifoPollUs));
        state.insert(QStringLiteral("fifo_max_bytes"), static_cast<qint64>(diagnostics->fifoMaxBytes));
        state.insert(QStringLiteral("fifo_capacity_bytes"), static_cast<qint64>(diagnostics->fifoCapacityBytes));
        state.insert(QStringLiteral("fifo_polls"), static_cast<qint64>(diagnostics->fifoPolls));
    }
    const auto timing = source.takeTimingTrace();
    const auto omittedTiming = trace.appendTiming(segment, timing);
    state.insert(QStringLiteral("omitted_adc_timing_batches"), static_cast<qint64>(omittedTiming));
    trace.append(QStringLiteral("segment_finish"), context(state));
    totals.received += received;
    totals.fifoOverruns += overruns;
    totals.omittedEvents += droppedFaults;
    totals.omittedTiming += omittedTiming;
    if (failed) ++totals.errors;
    return !failed;
}

void writeSummary(const QDir& dir, const QJsonObject& summary)
{
    QSaveFile file(dir.filePath(QStringLiteral("summary.json")));
    const auto json = QJsonDocument(summary).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(json) != json.size() || !file.commit())
        throw std::runtime_error(file.errorString().toUtf8().toStdString());
}

int run(const Options& options)
{
    if (QFileInfo::exists(options.outputPath) || !QDir().mkpath(options.outputPath))
        throw std::runtime_error("Trace output must be a new directory");
    const QDir output(options.outputPath);
    Trace trace(output);
    QByteArray profileBytes;
    std::map<std::string, std::string> configuration;
    double rateKHz = 10000;
    if (!options.simulate) {
        profileBytes = readAll(options.profilePath);
        const auto yaml = YAML::Load(profileBytes.toStdString());
        const auto adc = yaml["e2010"];
        configuration = adc.as<std::map<std::string, std::string>>();
        rateKHz = adc["sample_rate_khz"].as<double>(10000);
        configuration["fifo_poll_ms"] = std::to_string(options.fifoPollMs);
        configuration["timing_trace_batches"] = std::to_string(options.timingBatches);
    }

    std::unique_ptr<orbita::Orbita> decoder;
    std::size_t channelCount = 0;
    if (options.pipeline != Pipeline::Read) {
        decoder = std::make_unique<orbita::Orbita>(options.m8 ? orbita::Informativity::M8 : orbita::Informativity::M16,
                                                  rateKHz * 1000);
        if (options.pipeline == Pipeline::Parse) {
            const auto channels = readChannels(options);
            channelCount = channels.size();
            decoder->setChannels(channels);
        }
    }
    const auto pipeline = options.pipeline == Pipeline::Read ? QStringLiteral("read")
        : options.pipeline == Pipeline::Decode ? QStringLiteral("decode") : QStringLiteral("parse");
    QJsonObject provenance{{QStringLiteral("build_revision"), QStringLiteral(BRP_BUILD_REVISION)},
                           {QStringLiteral("build_worktree"), QStringLiteral(BRP_BUILD_WORKTREE)},
                           {QStringLiteral("utc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
                           {QStringLiteral("simulated"), options.simulate},
                           {QStringLiteral("simulated_overrun"), options.simulatedOverrun},
                           {QStringLiteral("profile_sha256"), QString::fromLatin1(QCryptographicHash::hash(
                               profileBytes, QCryptographicHash::Sha256).toHex())},
                           {QStringLiteral("pipeline"), pipeline},
                           {QStringLiteral("format"), options.m8 ? QStringLiteral("M8") : QStringLiteral("M16")},
                           {QStringLiteral("channels"), static_cast<qint64>(channelCount)},
                           {QStringLiteral("sample_rate_khz"), rateKHz},
                           {QStringLiteral("fifo_poll_ms"), options.fifoPollMs},
                           {QStringLiteral("timing_trace_batches"), options.timingBatches},
                           {QStringLiteral("workers"), options.workers}};
    trace.append(QStringLiteral("test_start"), provenance);
    QTextStream(stdout) << QStringLiteral("Трасса: ") << output.absolutePath() << Qt::endl;

    BackgroundLoad load;
    load.start(options.workers);
    Totals totals;
    for (int i = 0; i < options.coldStarts && !interrupted; ++i) {
        auto source = makeSource(options, configuration);
        runSegment(*source, decoder.get(), options, std::chrono::seconds(options.startSeconds),
                   QStringLiteral("cold_open"), trace, totals);
        source->close();
    }
    auto source = makeSource(options, configuration);
    if (options.hotStarts && !interrupted) {
        bool ok = runSegment(*source, decoder.get(), options, std::chrono::seconds(options.startSeconds),
                             QStringLiteral("hot_prepare"), trace, totals);
        for (int i = 0; ok && i < options.hotStarts && !interrupted; ++i)
            ok = runSegment(*source, decoder.get(), options, std::chrono::seconds(options.startSeconds),
                            QStringLiteral("hot_restart"), trace, totals);
    }
    source->close();
    const auto stopAt = Clock::now() + std::chrono::seconds(options.soakSeconds);
    for (int attempt = 0; attempt < 4 && !interrupted && Clock::now() < stopAt; ++attempt) {
        if (attempt) {
            ++totals.recoveries;
            std::this_thread::sleep_for(250ms);
        }
        if (Clock::now() >= stopAt) break;
        const bool ok = runSegment(*source, decoder.get(), options, stopAt - Clock::now(),
                                   attempt ? QStringLiteral("soak_recovery") : QStringLiteral("soak"), trace, totals);
        source->close();
        if (ok) break;
    }

    QJsonObject summary = provenance;
    summary.insert(QStringLiteral("segments"), static_cast<qint64>(totals.segments));
    summary.insert(QStringLiteral("received_samples"), static_cast<qint64>(totals.received));
    summary.insert(QStringLiteral("fifo_overruns"), static_cast<qint64>(totals.fifoOverruns));
    summary.insert(QStringLiteral("capture_errors"), static_cast<qint64>(totals.errors));
    summary.insert(QStringLiteral("reopened_soak"), static_cast<qint64>(totals.recoveries));
    summary.insert(QStringLiteral("omitted_trace_lines"), static_cast<qint64>(trace.omitted()));
    summary.insert(QStringLiteral("omitted_faults"), static_cast<qint64>(totals.omittedEvents));
    summary.insert(QStringLiteral("omitted_adc_timing_batches"), static_cast<qint64>(totals.omittedTiming));
    summary.insert(QStringLiteral("interrupted"), bool(interrupted));
    const bool clean = totals.received && !totals.errors && !totals.fifoOverruns && !totals.omittedEvents && !trace.omitted();
    summary.insert(QStringLiteral("result"), interrupted ? QStringLiteral("interrupted") :
                  clean ? QStringLiteral("clean") : QStringLiteral("degraded"));
    writeSummary(output, summary);
    QTextStream(stdout) << QStringLiteral("Сеансы: ") << totals.segments
        << QStringLiteral(". Переполнения Е20-10: ") << totals.fifoOverruns
        << QStringLiteral(". Ошибки захвата: ") << totals.errors << Qt::endl;
    return interrupted ? 130 : clean ? 0 : 2;
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("brp_e2010_stress"));
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    try {
        return run(readOptions(app));
    } catch (const std::exception& error) {
        QTextStream(stderr) << QString::fromUtf8(error.what()) << Qt::endl;
        return 1;
    }
}
