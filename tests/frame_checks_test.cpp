#include "frame_checks.h"
#include "miltech/orbita_sample_bridge.h"
#include "miltech/orbita_sample_simulator.h"
#include "orbita_stand/sample_source.h"
#include <yaml-cpp/yaml.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>

using namespace miltech::brp;
using namespace std::chrono_literals;

namespace {
void require(bool result, const char* message)
{
    if (!result) throw std::runtime_error(message);
}

class WarningSampleSource final : public orbita::stand::ISampleSource
{
public:
    explicit WarningSampleSource(bool fail = false) : fail_(fail) {}
    bool open() override { open_ = true; return true; }
    void close() noexcept override { stop(); open_ = false; }
    bool isOpen() const noexcept override { return open_; }
    bool start() override
    {
        if (fail_) {
            if (errorCallback_) errorCallback_("E2010: OpenLDevice failed for slot 0");
            return false;
        }
        running_ = true;
        if (errorCallback_) errorCallback_("E2010: ADC buffer overrun; completed_words=1024");
        return true;
    }
    void stop() noexcept override { running_ = false; }
    bool isRunning() const noexcept override { return running_; }
    void setSamplesCallback(SamplesCallback callback) override { samplesCallback_ = std::move(callback); }
    void setErrorCallback(ErrorCallback callback) override { errorCallback_ = std::move(callback); }

private:
    bool fail_ = false;
    bool open_ = true;
    std::atomic_bool running_{false};
    SamplesCallback samplesCallback_;
    ErrorCallback errorCallback_;
};

void testRecoverableOverrunBridge()
{
    WarningSampleSource source;
    orbita::Orbita decoder;
    decoder.setGroupCallback([](const auto&, int, int) {});
    miltech::integration::OrbitaSampleBridge bridge(source, decoder);
    require(bridge.start(), "bridge rejected a recoverable sample overrun");
    require(bridge.isRunning(), "recoverable overrun stopped telemetry");
    require(bridge.lastError().empty(), "recoverable overrun became a fatal bridge error");
    require(bridge.takeWarning() == "E2010: ADC buffer overrun; completed_words=1024",
            "sample overrun warning was lost");
    require(bridge.takeWarning().empty(), "sample overrun warning was reported twice");
    bridge.stop();
    WarningSampleSource failedSource(true);
    orbita::Orbita failedDecoder;
    failedDecoder.setGroupCallback([](const auto&, int, int) {});
    miltech::integration::OrbitaSampleBridge failedBridge(failedSource, failedDecoder);
    require(!failedBridge.start(), "failed source was reported as started");
    require(failedBridge.lastError() == "E2010: OpenLDevice failed for slot 0",
            "source startup error was replaced by a generic message");
}

std::vector<uint16_t> groupWordsAt(std::size_t index)
{
    std::vector<uint16_t> words(groupWords);
    for (std::size_t word = 0; word < words.size(); ++word)
        words[word] = simulatedWord(index * groupWords + word);
    return words;
}

void testYasmLpiPayload()
{
    // Три посылки из требования старого ТУ моделируем синтетическими данными.
    // Проверяем запись в M16, без слов состояния ОУ и без открытия контроллера.
    std::vector<uint16_t> expected;
    std::vector<std::vector<uint16_t>> groups;
    for (const auto wordCount : {32, 32, 16}) {
        // Служебные слоты между данными должны быть исключены при сравнении.
        auto& group = groups.emplace_back(groupWords, 341 << 1);
        std::size_t slot = 6;
        for (int i = 0; i < wordCount; ++i) {
            const auto word = static_cast<uint16_t>(0x4000 + expected.size());
            expected.push_back(word);
            group[slot] = static_cast<uint16_t>((word & 0xFF) << 3);
            group[slot + 4] = static_cast<uint16_t>((word >> 8) << 3);
            slot += 8;
        }
        group[2] = 2;
    }

    auto complete = YasmCheck::fromBusWords(expected);
    complete.consume(groups[0], 1, 1);
    complete.consume(groups[1], 2, 1);
    require(!complete.passed(), "YASM accepted an incomplete LPI payload");
    complete.consume(groups[2], 3, 1);
    require(complete.passed(), "YASM did not accept the complete synthetic LPI payload");
    require(complete.idleSlots() > 0, "YASM did not count inter-message filler 341");

    auto idleOnly = YasmCheck::fromBusWords(expected);
    idleOnly.consume(std::vector<uint16_t>(groupWords, 341 << 1), 1, 1);
    require(!idleOnly.passed() && idleOnly.idleSlots() == groupWords / 4,
            "YASM treated filler without payload as a valid sequence");

    auto reordered = YasmCheck::fromBusWords(expected);
    reordered.consume(groups[1], 1, 1);
    reordered.consume(groups[0], 2, 1);
    reordered.consume(groups[2], 3, 1);
    require(!reordered.passed(), "YASM accepted reordered LPI data");

    auto broken = YasmCheck::fromBusWords(expected);
    broken.consume(groups[0], 1, 1);
    broken.consume(groups[1], 3, 1);
    broken.consume(groups[2], 4, 1);
    require(!broken.passed(), "YASM matched an LPI payload across a gap in M16");
    std::cout << "Synthetic LPI payload: complete data accepted, incomplete/reordered/interrupted data rejected\n";
}

void testDryPointExecution()
{
    using miltech::brp::DryPointIo;
    using miltech::brp::executeDryPoint;
    std::atomic_bool cancel{false};
    std::vector<std::string> calls;
    bool rejectOn = false;
    bool rejectOff = false;
    DryPointIo io{
        [&] { calls.push_back("remember"); },
        [&](bool on) {
            calls.push_back(on ? "ON" : "OFF");
            if ((on && rejectOn) || (!on && rejectOff)) throw std::runtime_error("NACK");
        },
        [&] { calls.push_back("measure"); },
        [&] { calls.push_back("confirmed"); }
    };
    executeDryPoint(io, 0, cancel);
    require(calls == std::vector<std::string>{"remember", "ON", "measure", "OFF", "confirmed"}, "dry contact closed state");
    calls.clear();
    executeDryPoint(io, 1, cancel);
    require(calls == std::vector<std::string>{"remember", "OFF", "measure", "OFF", "confirmed"}, "dry contact open state");
    calls.clear();
    rejectOn = true;
    bool failed = false;
    try { executeDryPoint(io, 0, cancel); } catch (...) { failed = true; }
    require(failed && calls == std::vector<std::string>{"remember", "ON", "OFF", "confirmed"}, "lost ON ACK not cleaned");
    calls.clear();
    rejectOff = true;
    failed = false;
    try { executeDryPoint(io, 0, cancel); } catch (...) { failed = true; }
    require(failed && calls == std::vector<std::string>{"remember", "ON", "OFF"}, "unconfirmed OFF lost recovery marker");
}

void testVoltageStabilization()
{
    std::atomic_bool cancelled{false};
    const std::vector<bool> ramp{false, false, true, false, true, true, true};
    std::size_t index = 0;
    require(waitForStableVoltage([&] { return ramp.at(index++); }, cancelled, 1000, 1, 3)
        && index == ramp.size(), "ramp or transient in-window sample accepted too early");
    bool timedOut = false;
    try {
        waitForStableVoltage([] { return false; }, cancelled, 15, 1, 3);
    } catch (const std::runtime_error&) { timedOut = true; }
    require(timedOut, "unreachable voltage did not time out");
    unsigned polls = 0;
    require(waitForStableVoltage([&] { ++polls; return true; }, cancelled, 1000, 1, 1)
        && polls == 1, "one confirmed source reading must allow measurement");
    bool late = false;
    try {
        waitForStableVoltage([] { std::this_thread::sleep_for(30ms); return true; }, cancelled, 5, 1, 1);
    } catch (const std::runtime_error& e) { late = std::string(e.what()).find("время обмена") != std::string::npos; }
    require(late, "late valid response was confused with unstable voltage");
    require(!waitForStableVoltage([&] { cancelled.store(true); return true; },
        cancelled, 1000, 1, 3), "cancelled stabilization accepted");
    cancelled.store(false);
    bool failed = false;
    try {
        waitForStableVoltage([]() -> bool { throw std::runtime_error("lost instrument"); },
            cancelled, 1000, 1, 3);
    } catch (const std::runtime_error& e) { failed = std::string(e.what()) == "lost instrument"; }
    require(failed, "instrument error was hidden by stabilization");
}

void testAutomaticVoltage()
{
    std::vector<std::string> calls;
    std::atomic_bool cancelled{false};
    bool measurementFailure = false, offFailure = false, cancelDuringMeasurement = false;
    const AnalogPointIo io{
        [&] { calls.emplace_back("remember"); },
        [&] { calls.emplace_back("arm"); },
        [&](bool on) { calls.emplace_back(on ? "return on" : "return off"); },
        [&](bool on) { calls.emplace_back(on ? "signal on" : "signal off"); },
        [&](bool on) {
            calls.emplace_back(on ? "supply on" : "supply off");
            if (!on && offFailure) throw std::runtime_error("OFF timeout");
        },
        [&] {
            calls.emplace_back("measure");
            if (cancelDuringMeasurement) cancelled.store(true);
            if (measurementFailure) throw std::runtime_error("no samples");
        },
        [&] { calls.emplace_back("release"); }
    };
    const std::vector<std::string> expected{"remember", "arm", "return on", "signal on",
        "supply on", "measure", "supply off", "signal off", "return off", "release"};
    executeAnalogPoint(io, cancelled);
    require(calls == expected, "voltage point must energize only a complete relay path and clean up");
    calls.clear();
    cancelDuringMeasurement = true;
    executeAnalogPoint(io, cancelled);
    require(calls == expected, "cancellation must still confirm OFF");
    calls.clear();
    executeAnalogPoint(io, cancelled);
    require(calls.empty(), "pre-cancelled point touched the hardware");

    cancelDuringMeasurement = false;
    cancelled.store(false);
    measurementFailure = true;
    const auto runFault = [&] {
        try {
            executeAnalogPoint(io, cancelled);
        } catch (const std::runtime_error& error) {
            return std::string(error.what());
        }
        return std::string{};
    };
    require(runFault() == "no samples" && calls == expected,
        "point lost its measurement error or left the output enabled");
    calls.clear();
    offFailure = true;
    require(runFault() == "OFF timeout" && calls.size() == 7 && calls.back() == "supply off",
        "failed OFF must preserve the pending marker and leave relay state untouched");
}
}

int main(int argc, char** argv)
{
    try {
        testDryPointExecution();
        testVoltageStabilization();
        testAutomaticVoltage();
        testRecoverableOverrunBridge();
        require(argc == 2, "missing checks config");
        std::ifstream file(argv[1], std::ios::binary);
        require(file.good(), "cannot open checks config");
        const std::string yaml{std::istreambuf_iterator<char>(file), {}};
        const auto checks = loadFrameChecks(yaml);
        require(checks.size() == 12, "unexpected table coverage");
        require(checks.front().layouts.size() == 4, "missing POS channels");
        require(checks.front().layouts.front().firstWord == 16, "wrong 2026 address index");
        require(checks.front().layouts.front().stride == 128, "wrong 2026 address stride");
        const auto byNumber = [&](int number) -> const FrameCheck& {
            const auto found = std::find_if(checks.begin(), checks.end(),
                [number](const FrameCheck& check) { return check.number == number; });
            require(found != checks.end(), "required row is missing");
            return *found;
        };
        require(!byNumber(1).unverifiedConversion && byNumber(1).automaticVoltage
            && byNumber(3).automaticVoltage && byNumber(4).automaticVoltage && byNumber(5).automaticVoltage,
            "automatic stimulus must include the configured POS acceptance points");
        const auto& pna = byNumber(2);
        require(pna.pnaStimulus && pna.bits == 1 && !pna.scale && !pna.automaticVoltage,
            "PNA must be a voltage-driven discrete input");
        const auto pnaSpec = *pna.pnaStimulus;
        require(pnaSpec.target(0) == 0.0 && pnaSpec.target(1) == 27.0,
            "PNA nominal stimulus changed");
        require(pnaSpec.voltageMatches(0, 1.0) && !pnaSpec.voltageMatches(0, 1.01)
            && pnaSpec.voltageMatches(1, 3.7) && pnaSpec.voltageMatches(1, 35.0)
            && !pnaSpec.voltageMatches(1, 3.69) && !pnaSpec.voltageMatches(1, 35.01),
            "PNA voltage criteria");
        const auto& commandCheck = byNumber(6);
        require(commandCheck.commandStimulus && commandCheck.bits == 1 && !commandCheck.scale,
                "Command 1 must use a discrete voltage method");
        const auto cmd = *commandCheck.commandStimulus;
        require(cmd.target(0) == 0 && cmd.target(1) == 27
            && cmd.voltageMatches(1, 7.0)
            && !cmd.voltageMatches(1, 6.99) && cmd.voltageMatches(1, 35.0)
            && !cmd.voltageMatches(1, 35.01),
            "Command 1 voltage thresholds changed");
        require(byNumber(14).automaticDryRelays == std::vector<unsigned>{29}
            && byNumber(15).automaticDryRelays == std::vector<unsigned>{30},
            "service input relay mapping must match the approved X6 routes");
        require(standDryRelay(29, false) == 29 && standDryRelay(30, false) == 30
            && standDryRelay(29, true) == 30 && standDryRelay(30, true) == 29
            && standDryRelay(27, true) == 27 && standDryRelay(0, true) == 0,
            "bench service mapping changed the nominal map or other relay channels");
        require(!byNumber(10).stateInstructions[0].empty() && !byNumber(10).stateInstructions[1].empty(),
            "dry contact method has no instructions for both states");

        require(shouldObserveCounter(false, false, false),
                "real RS485 mode must decode M16 returned counter (not simulation-only)");
        const auto observeOrdinal = [](M16PresenceWindow& window, int ordinal) {
            return window.observe(ordinal % 32 + 1, ordinal / 32 % 4 + 1, groupWords);
        };
        M16PresenceWindow missingStream;
        require(!missingStream.healthy() && !missingStream.observe(1, 1, 0), "missing M16 was accepted");
        M16PresenceWindow repeated;
        for (int i = 0; i < M16PresenceWindow::target; ++i) observeOrdinal(repeated, 0);
        require(repeated.received() == 1 && !repeated.healthy(), "repeated group looked fresh");
        for (const int skipped : {0, 1, 5}) {
            M16PresenceWindow window;
            observeOrdinal(window, 0);
            for (int position = 1 + skipped; !window.complete(); ++position)
                observeOrdinal(window, position);
            require(window.missing() == skipped && window.healthy() == (skipped <= 4),
                    "M16 quality depends on count of jumps instead of missing groups");
        }
        for (const bool duplicate : {false, true}) {
            M16PresenceWindow interrupted;
            for (int position = 0; !interrupted.complete(); ++position) {
                if (!duplicate && (position == 12 || position == 36)) continue;
                observeOrdinal(interrupted, position);
                if (duplicate && (position == 12 || position == 36)) observeOrdinal(interrupted, position);
            }
            require(interrupted.interruptions() == 2 && !interrupted.healthy(),
                    "repeated interruptions looked like a single short interruption");
        }
        std::array<CodeRange, 2> observations{};
        for (auto& window : observations) window.consume(groupWordsAt(0), checks.front(), 0);
        require(presentInBothWindows(observations), "constant signal in fresh groups was rejected");
        auto missingWords = groupWordsAt(0);
        const auto slot = checks.front().layouts.at(0).firstWord;
        missingWords.at(slot) = 0x2aa;
        CodeRange filtered;
        filtered.collectRaw = true;
        filtered.consume(missingWords, checks.front(), 0, 1, 1, 0, true);
        require(std::none_of(filtered.raw.begin(), filtered.raw.end(), [](const auto& sample) {
            return sample.payload == 0x2aa;
        }), "missing marker was counted as a measurement");
        missingWords.at(slot) = 0x2ab;
        CodeRange valid341;
        valid341.collectRaw = true;
        valid341.consume(missingWords, checks.front(), 0, 1, 1, 0, true);
        require(std::any_of(valid341.raw.begin(), valid341.raw.end(), [](const auto& sample) {
            return sample.payload == 0x2ab;
        }), "valid 0x2ab was discarded");
        observations[1] = CodeRange{};
        require(!presentInBothWindows(observations), "first window masked missing data in the second");
        observations[1].consume(groupWordsAt(0), checks.front(), 0);
        observations[0] = CodeRange{};
        require(!presentInBothWindows(observations), "second window masked missing data in the first");
        require(shouldObserveCounter(false, true, true)
                && !shouldObserveCounter(false, true, false)
                && !shouldObserveCounter(true, false, false),
                "counter telemetry guard must distinguish passive monitor and YASM");

        unsigned next = 1023;
        const auto bytes = counterBytes(next, 2);
        require(bytes == std::vector<uint8_t>{0x5F, 0x9F, 0x40, 0x80} && next == 1,
                "wrong COM layout at wrap");

        CounterBurst burst;
        std::vector<uint8_t> transmitted;
        for (;;) {
            auto packet = burst.next(128);
            if (packet.empty()) break;
            transmitted.insert(transmitted.end(), packet.begin(), packet.end());
        }
        require(transmitted.size() == 2 * 2049 && burst.next(128).empty(),
                "finite counter burst must end after 2049 values");
        unsigned expected = 0;
        require(transmitted == counterBytes(expected, 2049),
                "finite counter burst contains a missing, repeated or reordered value");

        CounterCheck strictCounter(true);
        strictCounter.consume(groupWordsAt(1), 2, 1);
        require(strictCounter.contiguous() == 0,
                "finite counter accepted a partial sequence without initial zero");
        for (int group = 1; group <= 5; ++group)
            strictCounter.consume(groupWordsAt(group - 1), group, 2);
        require(strictCounter.passed() && strictCounter.trace().front() == 0
                && strictCounter.trace().back() == 0,
                "finite counter did not confirm zero-to-zero sequence");

        CounterCheck counter;
        for (int group = 1; group <= 4; ++group)
            counter.consume(groupWordsAt(group - 1), group, 1);
        require(!counter.passed(), "two complete periods and their final wrap are required");
        counter.consume(groupWordsAt(4), 5, 1);
        require(counter.passed() && counter.trace().size() == 2049, "good ramp rejected");
        require(counter.trace().at(1023) == 1023 && counter.trace().at(1024) == 0,
                "graph must show the wrap");
        require(counter.recent().size() == 512 && counter.latestValue()
                && *counter.latestValue() == 511 && counter.decodedValues() == 2560
                && counter.recent().front() == 0 && counter.recent().back() == 511,
                "live counter must retain the final 512 codes after the two-period verdict");
        counter.consume(groupWordsAt(5), 6, 1);
        require(counter.passed() && counter.trace().size() == 2049
                && counter.recent().size() == 512 && counter.decodedValues() > 2049,
                "confirmed TU result must stay valid while live counter continues");
        CounterCheck passive(true, true);
        passive.consume(groupWordsAt(1), 1, 1);
        require(!passive.passed() && passive.contiguous() == 0, "passive counter must wait for an initial zero");
        for (int group = 2; group <= 6; ++group)
            passive.consume(groupWordsAt(group - 2), group, 1);
        require(passive.passed(), "passive counter did not confirm two periods");
        passive.consume(groupWordsAt(5), 8, 1);
        require(!passive.passed() && passive.skippedGroups() == 1
            && passive.latestValue() == 1023 && passive.recent().size() == 512,
            "live confirmation survived an acquisition gap or lost the last value");
        passive.gap();
        require(!passive.passed() && passive.contiguous() == 0, "stale session preserved confirmation");
        CounterCheck hardwareUnverified(CounterInput{});
        for (int group = 1; group <= 5; ++group)
            hardwareUnverified.consume(groupWordsAt(group - 1), group, 1);
        require(hardwareUnverified.markedWords() > 0 && !hardwareUnverified.latestValue()
            && !hardwareUnverified.passed(), "unverified hardware payload was treated as the legacy counter");
        const auto inferred = readCounterInput(YAML::Load("rs485: {counter_encoding: u16_le, counter_max: null}"));
        require(inferred.encoding == CounterInput::Encoding::U16LittleEndian && !inferred.expectedMaximum,
            "empty maximum did not enable saw detection");
        const auto hardware = readCounterInput(YAML::Load("rs485: {counter_encoding: u8, counter_max: null}"));
        require(hardware.encoding == CounterInput::Encoding::U8 && !hardware.expectedMaximum
            && readCounterInput(YAML::Load("rs485: {}")).encoding == CounterInput::Encoding::U8
            && readCounterInput(YAML::Load("rs485: {counter_encoding: null}")).encoding == CounterInput::Encoding::U8,
            "hardware byte format or old profile default is incorrect");
        CounterCheck hardwareCounter(hardware);
        unsigned hardwareValue = 117;
        const auto byteGroup = [&hardwareValue](unsigned count) {
            std::vector<uint16_t> groupSamples(groupWords, 0x02AA);
            for (unsigned i = 0; i < count; ++i) {
                groupSamples[2 * i + 1] = static_cast<uint16_t>((hardwareValue << 3) | 4);
                hardwareValue = (hardwareValue + 1) % 255;
            }
            return groupSamples;
        };
        hardwareCounter.consume(byteGroup(390), 1, 1);
        require(!hardwareCounter.passed(), "hardware counter passed after only one wrap from a partial period");
        hardwareCounter.consume(byteGroup(391), 2, 1);
        require(hardwareCounter.passed() && hardwareCounter.sawMaximum() == 254
            && hardwareCounter.decodedValues() == 781 && hardwareCounter.breaks() == 0,
            "hardware byte counter without pause flags did not confirm both full periods");
        hardwareCounter.consume(byteGroup(0), 3, 1);
        require(!hardwareCounter.passed() && hardwareCounter.contiguous() == 0
            && hardwareCounter.decodedValues() == 781 && hardwareCounter.breaks() == 1,
            "empty M16P2 group preserved an old continuity verdict");
        CounterSaw variable(std::nullopt);
        for (auto value : {3u, 4u, 0u, 1u, 2u, 0u, 1u, 2u, 3u, 0u}) variable.consume(value);
        require(!variable.passed(), "different maxima produced a false saw");
        CounterSaw known(7);
        for (auto value : {0u, 1u, 2u, 0u, 1u, 2u, 0u}) known.consume(value);
        require(!known.passed(), "incorrect configured maximum produced a false saw");
        CounterCheck elevenBit(inferred);
        unsigned value = 0;
        for (int group = 1; group <= 9; ++group) {
            std::vector<uint16_t> groupSamples(groupWords);
            for (std::size_t slot = 1; slot < groupSamples.size() && value <= 4096; slot += 4, ++value) {
                const auto code = value % 2048;
                groupSamples[slot] = static_cast<uint16_t>(((code & 255) << 3) | 4 | (value == 0 ? 2 : 0));
                groupSamples[slot + 2] = static_cast<uint16_t>(((code >> 8) << 3) | 4);
            }
            elevenBit.consume(groupSamples, group, 1);
        }
        require(elevenBit.passed() && elevenBit.sawMaximum() == 2047 && elevenBit.latestValue() == 0,
            "configured word decoder did not observe both repetitions and infer 2047");
        CounterCheck runningCounter(false, true);
        for (int group = 1; group <= 5; ++group)
            runningCounter.consume(groupWordsAt(group), group, 1);
        require(runningCounter.passed() && runningCounter.trace().front() != 0,
                "running counter must confirm two periods from an arbitrary initial value");

        // Без запущенного потребителя блоки гарантированно остаются в очереди.
        // Проверяем границу на реальной очереди декодера без USB и гонки с отрисовкой.
        orbita::Orbita queuedDecoder;
        for (int block = 0; block < 16; ++block) queuedDecoder.pushSamples(std::vector<int16_t>(1024u * 1024u));
        bool rejectedQueueOverflow = false;
        try {
            queuedDecoder.pushSamples(std::vector<int16_t>{0});
        } catch (const std::exception&) { rejectedQueueOverflow = true; }
        require(rejectedQueueOverflow, "decoder queue accepted more than its configured bound");

        CounterCheck interrupted;
        interrupted.consume(groupWordsAt(0), 1, 1);
        interrupted.consume(groupWordsAt(1), 3, 1);
        require(interrupted.contiguous() == 512, "missing group preserved a stale sequence");
        auto corrupt = groupWordsAt(2);
        corrupt[1001] ^= 0x08;
        interrupted.consume(corrupt, 4, 1);
        require(interrupted.contiguous() < 512, "wrong byte preserved a stale sequence");
        require(!interrupted.recent().empty() && interrupted.decodedValues() > 512
                && interrupted.breaks() > 0,
                "live graph discarded all samples when sequence continuity was lost");
        CounterCheck noReply;
        noReply.consume(std::vector<uint16_t>(groupWords, 0), 1, 1);
        require(noReply.groupsReceived() == 1 && noReply.markedWords() == 0
                && noReply.decodedValues() == 0 && noReply.recent().empty(),
                "diagnostic must distinguish M16 groups from actual RS485 payload");

        CodeRange codes;
        codes.collectRaw = true;
        require(!codes.matches(0, 1023), "missing samples cannot pass");
        codes.consume(groupWordsAt(0), checks.front(), 0);
        require(codes.count == 16 && codes.matches(512, 512) && !codes.matches(0, 511),
                "wrong code range or count");
        const auto stats = codes.statistics();
        require(codes.raw.size() == codes.count && stats && stats->mean == 512
            && stats->median == 512 && stats->p95 == 512 && stats->p99 == 512 && stats->standardDeviation == 0,
            "diagnostic raw samples or statistics are incorrect");
        auto mixed = codes;
        for (std::size_t i = 0; i < mixed.raw.size(); ++i)
            mixed.raw[i].code = i % 2 == 0 ? 510 : 514;
        require(mixed.statistics()->standardDeviation == 2, "incorrect noise deviation");
        CodeRange combined;
        combined.collectRaw = true;
        combined.merge(codes);
        combined.merge(codes);
        require(combined.raw.size() == 32 && combined.statistics()->mean == 512,
            "merging frame groups discarded diagnostic samples");

        const auto point = compareVoltage(*byNumber(3).scale, codes, 20.10, 20.10);
        require(point.toleranceVolts && std::abs(*point.toleranceVolts - 0.4) < 1e-9,
                "1 percent of 40 V must be 0.4 V");
        require(std::abs(point.maximumErrorVolts - (20.10 - 40.0 * 512 / 1023)) < 1e-9,
                "V7 comparison uses the wrong conversion");
        const auto drift = compareVoltage(*byNumber(3).scale, codes, 20.02, 20.51);
        require(drift.maximumErrorVolts > *drift.toleranceVolts,
                "V7 drift must affect the comparison");
        const auto start = std::chrono::steady_clock::time_point{};
        const auto at = [&](int ms) { return start + std::chrono::milliseconds(ms); };
        CodeRange timed;
        timed.firstGroupAt = at(10);
        timed.lastGroupAt = at(90);
        std::vector<V7Reading> readings{{at(0), at(20), 90}, {at(80), at(100), 80}};
        const auto fallback = referenceDuringCapture(timed, readings, 1.25);
        require(fallback && fallback->volts == 1.25 && fallback->readings == 0,
                "V7 readings crossing either capture boundary must not be used");
        require(!referenceDuringCapture(timed, readings, std::nullopt),
                "missing V7 reference must not become a fabricated value");
        for (int count = 1; count <= 4; ++count) {
            readings.push_back({at(10 * count), at(10 * count + 2), static_cast<double>(count)});
            const auto reference = referenceDuringCapture(timed, readings, 1.25);
            require(reference && reference->readings == static_cast<std::size_t>(count)
                && reference->volts == (count + 1) * 0.5
                && reference->minimum == 1 && reference->maximum == count,
                "V7 must use every in-window reading without a fixed minimum");
        }
        const auto scale = *byNumber(3).scale;
        auto rawWindow = codes;
        rawWindow.raw.resize(voltageCaptureSamples, rawWindow.raw.front());
        rawWindow.count = rawWindow.raw.size();
        rawWindow.raw[15].code = rawWindow.maximum = 528;
        rawWindow.raw[16].code = rawWindow.minimum = 496;
        const auto baseline = scale.volts(512);
        const auto expectedStep = (scale.volts(528) - baseline) / voltageAverageSamples;
        const auto averaged = compareVoltage(scale, rawWindow, baseline, baseline + 0.02);
        require(averaged.averagedVolts.size() == 32
            && std::abs(averaged.averagedVolts[0] - (baseline + expectedStep)) < 1e-9
            && std::abs(averaged.averagedVolts[1] - (baseline - expectedStep)) < 1e-9
            && std::abs(averaged.averagedVolts[31] - baseline) < 1e-9,
            "16-point windows overlap, shift or omit readings");
        require(averaged.maximumAveragedErrorVolts && averaged.toleranceVolts
            && std::abs(*averaged.maximumAveragedErrorVolts - (expectedStep + 0.02)) < 1e-9
            && *averaged.maximumAveragedErrorVolts < *averaged.toleranceVolts
            && averaged.maximumErrorVolts > *averaged.toleranceVolts
            && rawWindow.raw.size() == 512 && rawWindow.raw[15].code == 528 && rawWindow.raw[16].code == 496,
            "two-reference error, raw outliers or the distinction between evaluation methods is lost");
        rawWindow.raw.pop_back();
        --rawWindow.count;
        require(!compareVoltage(scale, rawWindow, baseline, baseline).maximumAveragedErrorVolts,
            "partial window was used in evaluation");
        rawWindow.raw.push_back(rawWindow.raw.front());
        ++rawWindow.count;
        require(compareVoltage(scale, rawWindow, baseline, baseline).averagedVolts.size() == 32,
            "restoring a complete window did not restore the averages");
        rawWindow.raw.pop_back();
        require(!compareVoltage(scale, rawWindow, baseline, baseline).maximumAveragedErrorVolts,
            "inconsistent raw sample count was used in evaluation");
        require(byNumber(1).scale->minVolts == 0.0 && byNumber(1).scale->maxVolts == 3.3
                && byNumber(1).scale->tolerancePercent
                && byNumber(1).pointTargets == std::vector<double>{0.0, 3.3}
                && std::abs(byNumber(1).targetWindowVolts - 0.033) < 1e-9,
                "POS must use the TU range 0 to 3.3 V");
        for (const int row : {3, 4, 5})
            require(byNumber(row).pointTargets == std::vector<double>{0.0, 20.0, 40.0},
                    "0 to 40 V channels must measure both endpoints and midpoint");
        for (const int row : {3, 4, 5}) {
            const auto& check = byNumber(row);
            require(check.stimulusWindow(20.0) == 2.0 && check.stimulusWindow(0.0) == 0.4
                && check.stimulusWindow(40.0) == 0.4, "interior and endpoint windows must remain distinct");
            require(std::abs(compareVoltage(*check.scale, codes, 19.995, 19.995).maximumErrorVolts
                - std::abs(check.scale->volts(512) - 19.995)) < 1e-9, "nominal setpoint substituted for V7");
        }
        const auto requireRelayRoute = [&](int row, std::size_t channel, unsigned connector,
                                           unsigned signal, unsigned returnRelay,
                                           unsigned sourceBus = 0, unsigned targetBus = 0) {
            const auto& route = byNumber(row).relayRoutes.at(channel);
            require(route.connector == connector && route.signalRelay == signal
                && route.returnRelay == returnRelay && route.sourceBusRelay == sourceBus
                && route.targetBusRelay == targetBus, "frame address has the wrong YAGR route");
        };
        for (unsigned channel = 0; channel < 4; ++channel)
            requireRelayRoute(1, channel, 5, 1 + channel, 5 + channel);
        requireRelayRoute(2, 0, 6, 34, 38);
        requireRelayRoute(3, 0, 5, 9, 13);
        requireRelayRoute(4, 0, 5, 10, 14);
        requireRelayRoute(5, 0, 6, 41, 45);
        require(byNumber(10).relayRoutes.empty(), "unverified dry-contact route must remain manual");

        auto discrete = groupWordsAt(0);
        const auto& contacts = byNumber(10);
        require(contacts.automaticDryRelays == std::vector<unsigned>{25, 26, 27, 28},
                "all four Usk contacts must run with their assigned relays");
        const auto layout = contacts.layouts[0];
        require(contacts.shifts == std::vector<unsigned>{3, 4, 5, 6}, "wrong dry contact bit order");
        for (auto i = layout.firstWord; i < discrete.size(); i += layout.stride)
            discrete[i] = (1u << 3) | (1u << 5) | (1u << 7);
        for (unsigned channel = 0; channel < 4; ++channel) {
            CodeRange state;
            state.consume(discrete, contacts, channel);
            require(state.matches(channel % 2 == 0, channel % 2 == 0), "wrong dry contact value");
        }
        // Четыре слова группы из ROM ЯФК. Независимые переходы выявляют перестановку P07/P08.
        const std::array<unsigned, 4> serviceSlots{180, 692, 1204, 1716};
        const std::array<uint16_t, 4> servicePayloads{0x00, 0x10, 0x08, 0x18};
        auto serviceWords = std::vector<uint16_t>(groupWords, 0);
        for (std::size_t i = 0; i < serviceSlots.size(); ++i)
            serviceWords[serviceSlots[i]] = 0x800u | servicePayloads[i];
        const auto requireServiceBit = [&](int row, const std::array<unsigned, 4>& expected) {
            CodeRange state;
            state.collectRaw = true;
            state.consume(serviceWords, byNumber(row), 0, 3, 2, 140);
            require(state.count == expected.size() && state.raw.size() == expected.size(),
                "service contact did not retain four M16 samples");
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto& sample = state.raw[i];
                require(sample.wordIndex == serviceSlots[i] && sample.payload == servicePayloads[i],
                    "service contact read the wrong M16 slot or payload");
                require(sample.code == expected[i] && sample.group == 3 && sample.cycle == 2
                    && sample.elapsedNanoseconds == 140, "service contact value or sample metadata is incorrect");
            }
        };
        requireServiceBit(14, {0, 1, 0, 1});
        requireServiceBit(15, {0, 0, 1, 1});
        CodeRange command;
        command.consume(discrete, byNumber(6), 0);
        require(command.matches(1, 1), "wrong Command 1 bit");
        CodeRange ordinary;
        ordinary.collectRaw = true;
        ordinary.consume(std::vector<uint16_t>(groupWords, 0x2AA), byNumber(2), 0);
        require(ordinary.count && ordinary.raw.size() == ordinary.count
                && ordinary.matches(1, 1) && !ordinary.matches(0, 0),
                "ordinary payload did not follow the addressed bit and range");

        YasmCheck absent({0x01, 0x02, 0x03});
        absent.consume({}, 1, 1);
        require(!absent.groupsReceived(), "YASM counted an invalid group as received");
        absent.consume(groupWordsAt(0), 1, 1);
        require(!absent.passed() && absent.groupsReceived() == 1, "YASM failed to distinguish unrelated data from missing data");
        auto busFixture = YasmCheck::fromBusWords({0x1234, 0x45AB});
        std::vector<uint16_t> yasmSlots(groupWords, 0x2AA);
        // Вставляем командный слот между двумя словами данных контроллера.
        const std::vector<unsigned> yasmCodes{0x34 << 2, (0x12 << 2) | 2,
                                               (0x20 << 2) | 1,
                                               0xAB << 2, (0x45 << 2) | 2};
        for (std::size_t i = 0; i < yasmCodes.size(); ++i)
            yasmSlots[2 + 4 * i] = static_cast<uint16_t>(yasmCodes[i] << 1);
        busFixture.consume(yasmSlots, 1, 1);
        require(busFixture.passed(), "BC fixture did not match YASM payload");
        auto corruptBus = YasmCheck::fromBusWords({0x1234, 0x45AB});
        yasmSlots[14] ^= 1 << 3;
        corruptBus.consume(yasmSlots, 1, 1);
        require(!corruptBus.passed(), "BC fixture accepted a corrupted payload");
        testYasmLpiPayload();

        // Сквозной прогон использует штатный тракт отсчёты → декодер M16.
        // Никакие COM-порты, источники питания и ИСД здесь не открываются.
        auto source = miltech::integration::createOrbitaSampleSimulator(simulatedWord);
        require(source->open(), "could not open simulator");
        CounterCheck decoded;
        YasmCheck decodedYasm({simulatedYasmPattern.begin(), simulatedYasmPattern.end()});
        CodeRange decodedCodes;
        std::atomic_bool completed{false};
        std::atomic_uint groups{0};
        unsigned measuredGroups = 0;
        orbita::Orbita decoder;
        const auto& m16Address = checks.front().addresses.front();
        const auto& eptmAddress = byNumber(5).addresses.front();
        decoder.setChannels({{m16Address, {}, {}}, {eptmAddress, {}, {}}});
        unsigned eptmSamples = 0;
        unsigned eptmMinimum = 1024, eptmMaximum = 0;
        std::chrono::steady_clock::time_point previousEptm{};
        decoder.setDataCallback([&](const orbita::Snapshot& frame) {
            if (frame.values.size() < 2) return;
            const auto& channel = frame.values[1];
            if (!channel.valid || channel.updatedAt == previousEptm) return;
            previousEptm = channel.updatedAt;
            const unsigned raw = static_cast<unsigned>(channel.value);
            eptmMinimum = std::min(eptmMinimum, raw);
            eptmMaximum = std::max(eptmMaximum, raw);
            ++eptmSamples;
        });
        decoder.setGroupCallback([&](const auto& words, int group, int cycle) {
            decodedYasm.consume(words, group, cycle);
            if (!decoded.passed()) {
                decoded.consume(words, group, cycle);
            } else if (measuredGroups < 128) {
                decodedCodes.consume(words, checks.front(), 0);
                completed = ++measuredGroups == 128;
            }
            ++groups;
        });
        miltech::integration::OrbitaSampleBridge bridge(*source, decoder);
        if (!bridge.start()) throw std::runtime_error(bridge.lastError());
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (!completed && bridge.lastError().empty() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        bridge.stop();
        if (!completed) {
            std::cerr << "decoded groups=" << groups << " contiguous=" << decoded.contiguous()
                      << " measured groups=" << measuredGroups
                      << " bridge error=" << bridge.lastError() << '\n';
        }
        require(decoded.passed(), "synthetic M16 did not reproduce the counter");
        require(decodedYasm.passed(), "synthetic M16 did not reproduce the YASM sequence");
        require(completed && decodedCodes.count == 2048 && decodedCodes.matches(512, 512),
                "addressed M16 samples changed after the interface gate");
        require(decoder.getValueByAddress(m16Address) == 512, "M16 channel snapshot changed");
        require(decoder.getValueByAddress(eptmAddress) == 512,
                "Eptm raw code mismatches a constant M16 fixture");
        require(eptmSamples >= 12 && eptmMinimum == 512 && eptmMaximum == 512,
                "M16 Eptm callback introduced spurious variation in a constant input");

        const auto& eptmCheck = byNumber(5);
        const auto eptmLayout = eptmCheck.layouts.at(0);
        // Меняем только слова Ептм, сохраняя физическое кодирование и маркеры групп.
        auto valueSource = miltech::integration::createOrbitaSampleSimulator([eptmLayout](std::size_t word) {
            const auto offset = word % groupWords;
            if (offset >= eptmLayout.firstWord && (offset - eptmLayout.firstWord) % eptmLayout.stride == 0)
                return uint16_t{0x2AA};
            return simulatedWord(word);
        });
        require(valueSource->open(), "could not open M16 value simulator");
        orbita::Orbita valueDecoder;
        CodeRange valueCapture;
        valueCapture.collectRaw = true;
        CodeRange adjacentCapture;
        std::atomic_uint valueGroups{0};
        bool contiguousValueGroups = true;
        int previousOrdinal = -1;
        valueDecoder.setGroupCallback([&](const auto& words, int group, int cycle) {
            if (valueGroups == 128) return;
            const int ordinal = (cycle - 1) * 32 + group - 1;
            if (previousOrdinal >= 0 && ordinal != (previousOrdinal + 1) % 128)
                contiguousValueGroups = false;
            previousOrdinal = ordinal;
            valueCapture.consume(words, eptmCheck, 0, group, cycle);
            adjacentCapture.consume(words, byNumber(3), 0);
            ++valueGroups;
        });
        miltech::integration::OrbitaSampleBridge valueBridge(*valueSource, valueDecoder);
        if (!valueBridge.start()) throw std::runtime_error(valueBridge.lastError());
        const auto valueDeadline = std::chrono::steady_clock::now() + 8s;
        while (valueGroups < 128 && valueBridge.lastError().empty() && std::chrono::steady_clock::now() < valueDeadline)
            std::this_thread::sleep_for(10ms);
        valueBridge.stop();
        require(valueBridge.lastError().empty() && valueGroups == 128 && contiguousValueGroups,
                "the synthetic value must travel in a healthy, contiguous M16 stream");
        require(valueCapture.count == 512 && valueCapture.raw.size() == 512
                && valueCapture.matches(341, 341) && !valueCapture.matches(512, 512),
                "Eptm code was not retained in the decoder and collector");
        require(adjacentCapture.count && adjacentCapture.matches(512, 512),
                "a different channel was affected by the synthetic Eptm value");
        const auto eptmStatistics = valueCapture.statistics();
        require(eptmStatistics && eptmStatistics->mean == 341 && eptmStatistics->median == 341
                && eptmStatistics->standardDeviation == 0,
                "ordinary Eptm samples were lost from statistics");
        require(eptmCheck.scale.has_value(), "missing Eptm voltage scale");
        const auto eptmAverages = averageVoltageWindows(*eptmCheck.scale, valueCapture);
        require(eptmAverages.size() == voltageCaptureSamples / voltageAverageSamples
                && std::all_of(eptmAverages.begin(), eptmAverages.end(), [&](double value) {
                    return std::abs(value - eptmCheck.scale->volts(341)) < 1e-9;
                }), "ordinary Eptm samples were lost from average-16 windows");

        auto invertedSource = miltech::integration::createOrbitaSampleSimulator(simulatedWord);
        require(invertedSource->open(), "could not open inverted M16 simulator");
        orbita::Orbita invertedDecoder;
        invertedDecoder.setChannels({{eptmAddress, {}, {}}});
        invertedDecoder.setInvertSignal(true);
        invertedSource->setSamplesCallback([&](const std::vector<int16_t>& samples) {
            auto reversed = samples;
            for (auto& sample : reversed) sample = -sample;
            invertedDecoder.pushSamples(reversed);
        });
        invertedDecoder.start();
        invertedDecoder.pushSamples(std::vector<int16_t>(100000, 12000));
        require(invertedSource->start(), "could not start inverted M16 simulator");
        const auto invertedDeadline = std::chrono::steady_clock::now() + 6s;
        while (!invertedDecoder.getValueByAddress(eptmAddress)
               && std::chrono::steady_clock::now() < invertedDeadline)
            std::this_thread::sleep_for(10ms);
        invertedSource->stop();
        invertedDecoder.stop();
        require(invertedDecoder.getValueByAddress(eptmAddress) == 512,
                "M16 did not recover inverted telemetry after a flat start");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
