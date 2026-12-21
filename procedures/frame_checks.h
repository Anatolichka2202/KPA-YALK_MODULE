#pragma once

#include "orbita.h"

#include <cstdint>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace YAML { class Node; }

namespace miltech::brp {

constexpr unsigned counterLimit = 1023;
constexpr int counterBaud = 500000;
constexpr std::size_t groupWords = 2048;
constexpr std::array<unsigned, 4> simulatedYasmPattern{0x12, 0x1B2, 0x15C, 0x67};

// Декодируем принятый счётчик и на стенде, и в имитаторе.
// Для обоих источников действуют одинаковые критерии последовательности.
constexpr bool shouldObserveCounter(bool yasmMode, bool monitorMode, bool monitorCounter)
{
    return (!yasmMode && !monitorMode) || monitorCounter;
}

// Два байта со взаимно исключающими признаками младшей и старшей частей.
// Это шаблон стендового воздействия для прозрачного RS-485, а не протокол БРП.
std::vector<uint8_t> counterBytes(unsigned& next, unsigned count);

class CounterBurst {
public:
    std::vector<uint8_t> next(unsigned maxValues);

private:
    unsigned value_ = 0;
    unsigned remaining_ = 2 * (counterLimit + 1) + 1;
};

uint16_t simulatedWord(std::size_t word);

struct CounterInput {
    enum class Encoding { Unspecified, Tagged55, U16LittleEndian, U8 };
    Encoding encoding = Encoding::Unspecified;
    std::optional<unsigned> expectedMaximum;
};
CounterInput readCounterInput(const YAML::Node& stand);

class CounterSaw {
public:
    explicit CounterSaw(std::optional<unsigned> expected) : expected_(expected) {}
    bool consume(unsigned value);
    void reset();
    bool passed() const { return wraps_ >= 2; }
    bool started() const { return previous_.has_value(); }
    std::optional<unsigned> maximum() const { return observed_; }

private:
    std::optional<unsigned> expected_, observed_, previous_;
    unsigned wraps_ = 0;
};

class CounterCheck {
public:
    CounterCheck() = default;
    explicit CounterCheck(bool startAtZero, bool continuous = false)
        : startAtZero_(startAtZero), continuous_(continuous) {}
    explicit CounterCheck(CounterInput input)
        : continuous_(true), input_(input), saw_(input.expectedMaximum) {}
    void consume(const std::vector<uint16_t>& words, int group, int cycle);
    void gap() { interrupt(); group_ = cycle_ = 0; }
    bool passed() const { return saw_ ? saw_->passed() : contiguous_ >= 2 * (counterLimit + 1) + 1; }
    bool knowsEncoding() const { return !input_ || input_->encoding != CounterInput::Encoding::Unspecified; }
    std::optional<unsigned> sawMaximum() const { return saw_ ? saw_->maximum() : std::nullopt; }
    std::vector<unsigned> trace() const { return saw_ ? recent() : std::vector<unsigned>{trace_.begin(), trace_.end()}; }
    // Последние коды остаются доступны для живого графика после разрыва последовательности.
    std::vector<unsigned> recent() const { return {recent_.begin(), recent_.end()}; }
    unsigned contiguous() const { return contiguous_; }
    unsigned groupsReceived() const { return groupsReceived_; }
    unsigned markedWords() const { return markedWords_; }
    unsigned decodedValues() const { return decodedValues_; }
    unsigned breaks() const { return breaks_; }
    unsigned skippedGroups() const { return skippedGroups_; }
    std::optional<unsigned> latestValue() const { return latestValue_; }

private:
    void interrupt();
    void acceptValue(unsigned value);
    bool startAtZero_ = false;
    bool continuous_ = false;
    int group_ = 0;
    int cycle_ = 0;
    std::optional<unsigned> low_;
    std::optional<CounterInput> input_;
    std::optional<CounterSaw> saw_;
    bool pairAligned_ = false;
    std::optional<unsigned> previous_;
    unsigned contiguous_ = 0;
    std::deque<unsigned> trace_;
    std::deque<unsigned> recent_;
    unsigned groupsReceived_ = 0;
    unsigned markedWords_ = 0;
    unsigned decodedValues_ = 0;
    unsigned breaks_ = 0;
    unsigned skippedGroups_ = 0;
    std::optional<unsigned> latestValue_;
};

// Сверка данных на адресе МКО в кадре M16 с ожидаемым воздействием.
class YasmCheck {
public:
    explicit YasmCheck(std::vector<unsigned> expected);
    static YasmCheck fromBusWords(const std::vector<uint16_t>& words);
    void consume(const std::vector<uint16_t>& words, int group, int cycle);
    bool passed() const { return passed_; }
    unsigned groupsReceived() const { return groupsReceived_; }
    uint64_t idleSlots() const { return idleSlots_; }
    std::vector<unsigned> trace() const { return {recent_.begin(), recent_.end()}; }

private:
    std::vector<unsigned> expected_;
    std::vector<unsigned> alternate_;
    std::deque<unsigned> recent_;
    int lastOrdinal_ = -1;
    unsigned groupsReceived_ = 0;
    uint64_t idleSlots_ = 0;
    bool passed_ = false;
};

struct VoltageScale {
    double minVolts;
    double maxVolts;
    unsigned minCode;
    unsigned maxCode;
    std::optional<double> tolerancePercent;

    double volts(unsigned code) const;
};

struct YagrRelayRoute {
    unsigned connector;
    unsigned signalRelay;
    unsigned returnRelay;
    unsigned sourceBusRelay = 0;
    unsigned targetBusRelay = 0;
};

struct AnalogPointIo {
    std::function<void()> rememberOff;
    std::function<void()> armSupply;
    std::function<void(bool)> returnRelay;
    std::function<void(bool)> signalRelay;
    std::function<void(bool)> output;
    std::function<void()> measure;
    std::function<void()> confirmCleanup;
};

void executeAnalogPoint(const AnalogPointIo& io, const std::atomic_bool& cancelled);

struct DryPointIo {
    std::function<void()> rememberOff;
    std::function<void(bool)> relay;
    std::function<void()> measure;
    std::function<void()> confirmOff;
};
void executeDryPoint(const DryPointIo& io, unsigned expected, const std::atomic_bool& cancelled);
unsigned standDryRelay(unsigned nominal, bool swapServiceContacts) noexcept;

// Вызывающий код отвечает за соединение с прибором и подтверждение OFF.
// Отмена возвращает false. Таймаут или потеря выхода прерывают операцию до захвата.
bool waitForStableVoltage(const std::function<bool()>& sampleInWindow,
                          const std::atomic_bool& cancelled, unsigned timeoutMs,
                          unsigned pollMs, unsigned consecutiveSamples);

struct PnaStimulus {
    double highVoltageV;
    double highMinVoltageV = 3.7;
    double target(unsigned expected) const noexcept { return expected ? highVoltageV : 0.0; }
    bool voltageMatches(unsigned expected, double volts) const noexcept;
};

struct FrameCheck {
    int number;
    std::string title;
    std::string requirement;
    std::string cell;
    std::string note;
    std::vector<std::string> addresses;
    std::vector<std::string> channelNames;
    std::vector<YagrRelayRoute> relayRoutes;
    std::array<std::string, 2> stateInstructions;
    std::vector<unsigned> automaticDryRelays; // 0: no automatic route for this channel
    std::optional<PnaStimulus> pnaStimulus;
    std::optional<PnaStimulus> commandStimulus;
    bool automaticVoltage = false;
    bool unverifiedConversion = false;
    std::vector<orbita::M16GroupChannel> layouts;
    std::vector<unsigned> shifts;
    unsigned bits;
    std::optional<VoltageScale> scale;
    std::string voltagePointRequirement;
    std::vector<double> pointTargets; // Точки перебора, заданные в профиле.
    std::vector<double> hardwarePointTargets; // Подмножество точек, доступных на стенде.
    double targetWindowVolts = 0.5; // Окно крайних точек. Допуск ТУ задан отдельно.
    double interiorTargetWindowVolts = 0.0; // 0: использовать обычное окно.
    double stimulusWindow(double target) const noexcept;
};

std::vector<FrameCheck> loadFrameChecks(const std::string& yaml);

struct RawAnalogSample {
    uint16_t payload;
    unsigned code;
    unsigned wordIndex;
    int group;
    int cycle;
    std::int64_t elapsedNanoseconds;
};

struct CodeStatistics {
    double mean;
    double median;
    unsigned p95;
    unsigned p99;
    double standardDeviation; // СКО всех кодов окна относительно их среднего.
};

// Диагностика приёма хранится отдельно от отсчётов, используемых для оценки.
// Методика не интерпретирует маркеры отсутствия данных конкретного источника.
struct AcquisitionEvidence {
    enum class Use { Pending, Accepted, Missing, IncompleteWindow };
    struct Observation { RawAnalogSample sample; uint16_t rawWord; Use use; };
    std::string profile, reason;
    std::size_t required = 0, accepted = 0, missing = 0, longestMissingRun = 0,
        currentMissingRun = 0, recoveredRuns = 0, incompleteWindowSamples = 0, windowSize = 0;
    bool complete = false;
    std::vector<Observation> observations;
};

struct CodeRange {
    unsigned count = 0;
    unsigned minimum = 0;
    unsigned maximum = 0;
    bool collectRaw = false;
    bool linkOutage = false;
    bool linkMostlyMissing = false;
    bool incomplete = false;
    std::optional<std::chrono::steady_clock::time_point> firstGroupAt, lastGroupAt;
    std::vector<RawAnalogSample> raw;
    std::vector<unsigned> usableLinkWindowCodes;
    std::shared_ptr<const AcquisitionEvidence> acquisition;
    void consume(const std::vector<uint16_t>& words, const FrameCheck& check, std::size_t channel,
                 int group = 0, int cycle = 0, std::int64_t elapsedNanoseconds = 0,
                 bool skipMissing = false);
    std::optional<CodeStatistics> statistics() const;
    void merge(const CodeRange& group);
    bool matches(unsigned expectedMin, unsigned expectedMax) const;
};

struct V7Reading {
    std::chrono::steady_clock::time_point startedAt, finishedAt;
    double volts;
};

struct V7Reference {
    double volts, minimum, maximum;
    std::size_t readings;
};

std::optional<V7Reference> referenceDuringCapture(const CodeRange& codes,
    const std::vector<V7Reading>& readings, std::optional<double> settledBefore);

// Два окна по 128 реально принятых групп. Допускается один краткий разрыв.
// Повторная группа считается разрывом и не добавляет новый отсчёт.
class M16PresenceWindow {
public:
    static constexpr int groupsPerFrame = 128;
    static constexpr int target = 2 * groupsPerFrame;
    static constexpr int missingBudget = 4;

    std::optional<int> observe(int group, int cycle, std::size_t wordCount);
    int received() const { return received_; }
    int missing() const { return missing_; }
    int interruptions() const { return interruptions_; }
    bool complete() const { return received_ == target; }
    bool healthy() const { return complete() && missing_ <= missingBudget && interruptions_ <= 1; }

private:
    int received_ = 0;
    int missing_ = 0;
    int interruptions_ = 0;
    int previous_ = -1;
};

bool presentInBothWindows(const std::array<CodeRange, 2>& samples);

struct VoltageComparison {
    double minimumVolts;
    double maximumVolts;
    double maximumErrorVolts;
    std::optional<double> toleranceVolts;
    std::vector<double> averagedVolts;
    std::optional<double> maximumAveragedErrorVolts;
};

inline constexpr std::size_t voltageAverageSamples = 16;
inline constexpr std::size_t voltageCaptureSamples = 512;
inline constexpr double workingVoltageToleranceFraction = 0.015;
std::vector<double> averageVoltageWindows(const VoltageScale& scale, const CodeRange& codes);
double voltageError(double voltage, double before, double after);
VoltageComparison compareVoltage(const VoltageScale& scale, const CodeRange& codes,
                                 double before, double after);

} // namespace miltech::brp
