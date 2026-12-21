#include "frame_checks.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <set>
#include <stdexcept>
#include <chrono>
#include <thread>
#include <numeric>

namespace miltech::brp {
namespace {

uint8_t counterByte(unsigned value, bool high)
{
    return static_cast<uint8_t>(high ? 0x80 | ((value >> 5) & 0x1F)
                                     : 0x40 | (value & 0x1F));
}

} // namespace

void executeAnalogPoint(const AnalogPointIo& io, const std::atomic_bool& cancelled)
{
    if (cancelled.load()) return;
    io.rememberOff();
    std::exception_ptr failure;
    try {
        io.armSupply();
        if (!cancelled.load()) io.returnRelay(true);
        if (!cancelled.load()) io.signalRelay(true);
        if (!cancelled.load()) io.output(true);
        if (!cancelled.load()) io.measure();
    } catch (...) {
        failure = std::current_exception();
    }

    // Без подтверждения OFF нельзя размыкать реле под напряжением.
    io.output(false);
    std::exception_ptr relayFailure;
    try {
        io.signalRelay(false);
    } catch (...) {
        relayFailure = std::current_exception();
    }
    io.returnRelay(false);
    if (relayFailure) std::rethrow_exception(relayFailure);
    io.confirmCleanup();
    if (failure) std::rethrow_exception(failure);
}

void executeDryPoint(const DryPointIo& io, unsigned expected, const std::atomic_bool& cancelled)
{
    if (expected > 1) throw std::invalid_argument("Invalid dry contact state");
    if (cancelled.load()) return;
    io.rememberOff();
    std::exception_ptr failure;
    try {
        if (!cancelled.load()) io.relay(expected == 0);
        if (!cancelled.load()) io.measure();
    } catch (...) { failure = std::current_exception(); }
    // Потеря подтверждения ON не означает, что реле осталось разомкнутым; необходимо подтвердить OFF.
    io.relay(false);
    io.confirmOff();
    if (failure) std::rethrow_exception(failure);
}

unsigned standDryRelay(unsigned nominal, bool swapServiceContacts) noexcept
{
    if (swapServiceContacts && nominal == 29) return 30;
    if (swapServiceContacts && nominal == 30) return 29;
    return nominal;
}

bool PnaStimulus::voltageMatches(unsigned expected, double volts) const noexcept
{
    return std::isfinite(volts) && (expected == 0 ? std::abs(volts) <= 1.0
        : expected == 1 && volts >= highMinVoltageV && volts <= 35.0);
}

bool waitForStableVoltage(const std::function<bool()>& sampleInWindow,
                          const std::atomic_bool& cancelled, unsigned timeoutMs,
                          unsigned pollMs, unsigned consecutiveSamples)
{
    if (!sampleInWindow || !timeoutMs || !pollMs || !consecutiveSamples)
        throw std::invalid_argument("Invalid voltage stabilization parameters");
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    unsigned stable = 0, completed = 0;
    bool lastInWindow = false;
    while (!cancelled.load()) {
        if (Clock::now() >= deadline) break;
        const bool inWindow = sampleInWindow();
        ++completed;
        lastInWindow = inWindow;
        if (cancelled.load()) return false;
        if (Clock::now() >= deadline) {
            if (inWindow)
                throw std::runtime_error("В7: ответ в допустимом окне, но превышено время обмена; подтверждений "
                    + std::to_string(stable) + "/" + std::to_string(consecutiveSamples));
            break;
        }
        stable = inWindow ? stable + 1 : 0;
        if (stable >= consecutiveSamples) return true;
        const auto next = std::min(deadline, Clock::now() + std::chrono::milliseconds(pollMs));
        while (!cancelled.load() && Clock::now() < next)
            std::this_thread::sleep_until(std::min(next, Clock::now() + std::chrono::milliseconds(20)));
    }
    if (cancelled.load()) return false;
    throw std::runtime_error(std::string(lastInWindow ? "В7: уровень не успел установиться" :
        "В7: уровень не установился в окне точки") + "; подтверждений "
        + std::to_string(stable) + "/" + std::to_string(consecutiveSamples)
        + ", опросов " + std::to_string(completed));
}

std::vector<uint8_t> counterBytes(unsigned& next, unsigned count)
{
    std::vector<uint8_t> bytes;
    bytes.reserve(2 * count);
    for (unsigned i = 0; i < count; ++i) {
        bytes.push_back(counterByte(next, false));
        bytes.push_back(counterByte(next, true));
        next = (next + 1) & counterLimit;
    }
    return bytes;
}

std::vector<uint8_t> CounterBurst::next(unsigned maxValues)
{
    const auto count = std::min(remaining_, maxValues);
    remaining_ -= count;
    return counterBytes(value_, count);
}

uint16_t simulatedWord(std::size_t word)
{
    if (word % 4 == 2)
        return simulatedYasmPattern[(word / 4) % simulatedYasmPattern.size()] << 1;
    // У отсчётов ЯГР и МКО разные слоты. В чётных словах воспроизводим байты
    // RS-485 из ЯФК. Индекс word от нуля.
    if (word % 2 == 0) return 512 << 1;
    return (counterByte((word / 4) & counterLimit, word % 4 == 3) << 3) | 0x04;
}

YasmCheck::YasmCheck(std::vector<unsigned> expected) : expected_(std::move(expected))
{
    if (expected_.size() < 2 || expected_.size() > groupWords
        || std::any_of(expected_.begin(), expected_.end(), [](unsigned code) { return code > counterLimit; })
        || std::all_of(expected_.begin(), expected_.end(), [this](unsigned code) { return code == expected_.front(); }))
        throw std::invalid_argument("Нужна последовательность ЯСМ с хотя бы двумя разными 10-битными кодами");
}

YasmCheck YasmCheck::fromBusWords(const std::vector<uint16_t>& words)
{
    if (words.empty() || words.size() > groupWords / 2)
        throw std::invalid_argument("Неверная длина данных теста ЯСМ");
    std::vector<unsigned> littleEndian, bigEndian;
    littleEndian.reserve(words.size() * 2);
    bigEndian.reserve(words.size() * 2);
    for (const auto word : words) {
        littleEndian.push_back(word & 0xFF);
        littleEndian.push_back(word >> 8);
        bigEndian.push_back(word >> 8);
        bigEndian.push_back(word & 0xFF);
    }
    YasmCheck result(std::move(littleEndian));
    // .bcfrm описывает 16-разрядные слова контроллера. Сравниваем байтовое
    // содержимое всего теста, допуская установленный в исполнении порядок байтов.
    result.alternate_ = std::move(bigEndian);
    return result;
}

void YasmCheck::consume(const std::vector<uint16_t>& words, int group, int cycle)
{
    if (passed_) return;
    if (words.size() != groupWords || group < 1 || group > 32 || cycle < 1 || cycle > 4) {
        recent_.clear();
        lastOrdinal_ = -1;
        return;
    }
    const int ordinal = (cycle - 1) * 32 + group - 1;
    if (lastOrdinal_ >= 0 && ordinal != (lastOrdinal_ + 1) % 128) recent_.clear();
    lastOrdinal_ = ordinal;
    ++groupsReceived_;
    // M16P1A22, 65536 слотов/с. Первый слот — третье слово группы,
    // затем каждое четвёртое. MAIN.v хранит десять бит ЯСМ в разрядах 10:1.
    for (std::size_t slot = 2; slot < words.size(); slot += 4) {
        unsigned code = (words[slot] >> 1) & counterLimit;
        // 341 (0x155) — допустимый заполнитель между данными счётчика ЯСМ.
        if (code == 341 && !alternate_.empty()) {
            ++idleSlots_;
            continue;
        }
        if (!alternate_.empty()) {
            // main_fifo.v ЯСМ: бит 0 отмечает командное слово (также он
            // установлен в некоторых словах), биты 9:2 несут байт данных.
            if (code & 1) continue;
            code >>= 2;
        }
        recent_.push_back(code);
        if (recent_.size() > expected_.size()) recent_.pop_front();
        if (recent_.size() == expected_.size()
            && (std::equal(recent_.begin(), recent_.end(), expected_.begin())
                || (!alternate_.empty() && std::equal(recent_.begin(), recent_.end(), alternate_.begin())))) {
            passed_ = true;
            return;
        }
    }
}

CounterInput readCounterInput(const YAML::Node& stand)
{
    CounterInput input;
    // Аппаратный передатчик выдаёт одно значение на байт. Старые профили
    // могут не содержать формат: для них действует тот же формат стенда.
    input.encoding = CounterInput::Encoding::U8;
    const auto rs485 = stand["rs485"];
    if (!rs485) return input;
    const auto setting = rs485["counter_encoding"];
    if (setting && !setting.IsNull() && !setting.IsScalar())
        throw std::runtime_error("rs485.counter_encoding: ожидается строка.");
    const auto encoding = setting && setting.IsScalar() ? setting.Scalar() : std::string{};
    if (encoding == "tagged_5_5") input.encoding = CounterInput::Encoding::Tagged55;
    else if (encoding == "u16_le") input.encoding = CounterInput::Encoding::U16LittleEndian;
    else if (encoding == "u8") input.encoding = CounterInput::Encoding::U8;
    else if (!encoding.empty()) throw std::runtime_error("rs485.counter_encoding: неизвестный формат.");
    if (const auto maximum = rs485["counter_max"]; maximum && !maximum.IsNull()
        && !(maximum.IsScalar() && maximum.Scalar().empty())) {
        const auto limit = input.encoding == CounterInput::Encoding::Tagged55 ? counterLimit
            : input.encoding == CounterInput::Encoding::U8 ? 255u : 65535u;
        const auto value = maximum.as<unsigned>();
        if (!value || value > limit) throw std::runtime_error("rs485.counter_max: максимум вне диапазона выбранного формата.");
        input.expectedMaximum = value;
    }
    return input;
}

void CounterSaw::reset()
{
    observed_.reset();
    previous_.reset();
    wraps_ = 0;
}

bool CounterSaw::consume(unsigned value)
{
    if (!previous_) {
        if (!value) previous_ = value;
        return true;
    }
    const auto limit = expected_ ? expected_ : observed_;
    if (!value && *previous_ && (!limit || *limit == *previous_)) {
        observed_ = previous_;
        previous_ = value;
        if (wraps_ < 2) ++wraps_;
        return true;
    }
    if (value > *previous_ && value - *previous_ == 1 && (!limit || value <= *limit)) {
        previous_ = value;
        return true;
    }
    reset();
    if (!value) previous_ = value;
    return false;
}

void CounterCheck::interrupt()
{
    ++breaks_;
    // Уже подтверждённое наблюдение остаётся результатом этой сессии.
    // Разрыв до достижения критерия требует новую непрерывную последовательность.
    if (passed() && !continuous_) { low_.reset(); return; }
    low_.reset();
    pairAligned_ = false;
    if (saw_) saw_->reset();
    previous_.reset();
    contiguous_ = 0;
    trace_.clear();
}

void CounterCheck::acceptValue(unsigned value)
{
    ++decodedValues_;
    latestValue_ = value;
    recent_.push_back(value);
    if (recent_.size() > 512) recent_.pop_front();
    if (saw_) {
        if (!saw_->consume(value)) {
            ++breaks_;
            contiguous_ = 0;
        }
        if (saw_->started()) ++contiguous_;
        return;
    }
    if (previous_ && value != ((*previous_ + 1) & counterLimit)) interrupt();
    if (startAtZero_ && !previous_ && value != 0) return;
    previous_ = value;
    if (!passed()) {
        ++contiguous_;
        trace_.push_back(value);
    }
}

void CounterCheck::consume(const std::vector<uint16_t>& words, int group, int cycle)
{
    if (words.size() != groupWords || group < 1 || group > 32 || cycle < 1 || cycle > 4) {
        interrupt();
        group_ = cycle_ = 0;
        return;
    }
    const int expectedGroup = group_ % 32 + 1;
    const int expectedCycle = group_ == 32 ? cycle_ % 4 + 1 : cycle_;
    if (group_ && (group != expectedGroup || cycle != expectedCycle)) {
        const auto delta = ((cycle - cycle_) * 32 + group - group_ + 128) % 128;
        if (delta > 1) skippedGroups_ += delta - 1;
        interrupt();
    }
    group_ = group;
    cycle_ = cycle;
    ++groupsReceived_;

    // ROM_485 версии Actual последовательно выбирает чётные слова M16
    // (нечётные индексы). MAIN помещает байт в биты 10:3, признак данных — в 2,
    // признак паузы перед принятым байтом — в 1. Пустой слот не содержит байта.
    const bool singleByte = input_ && input_->encoding == CounterInput::Encoding::U8;
    if (singleByte && !(words[1] & 0x04) && saw_->started()) interrupt();
    for (std::size_t index = 1; index < words.size(); index += 2) {
        const auto word = words[index];
        if (!(word & 0x04)) break;
        ++markedWords_;
        if (!knowsEncoding()) continue;
        const auto byte = (word >> 3) & 0xFF;
        if (singleByte) {
            acceptValue(byte);
            continue;
        }
        if (input_ && input_->encoding == CounterInput::Encoding::U16LittleEndian) {
            // Выравнивание только по отмеченной ЯФК паузе перед младшим байтом.
            if (word & 0x02) {
                if (low_) interrupt();
                pairAligned_ = true;
            }
            if (!pairAligned_) continue;
            if (!low_) low_ = byte;
            else {
                const auto value = *low_ | (byte << 8);
                low_.reset();
                acceptValue(value);
            }
            continue;
        }
        if ((byte & 0xE0) == 0x40) {
            if (low_) interrupt();
            low_ = byte & 0x1F;
        } else if ((byte & 0xE0) == 0x80 && low_) {
            const auto value = ((byte & 0x1F) << 5) | *low_;
            low_.reset();
            acceptValue(value);
        } else {
            interrupt();
        }
    }
}

double FrameCheck::stimulusWindow(double target) const noexcept
{
    if (scale && target > scale->minVolts && target < scale->maxVolts && interiorTargetWindowVolts > 0)
        return std::max(targetWindowVolts, std::min(interiorTargetWindowVolts,
            std::min(target - scale->minVolts, scale->maxVolts - target)));
    return targetWindowVolts;
}

std::vector<FrameCheck> loadFrameChecks(const std::string& yaml)
{
    const auto root = YAML::Load(yaml);
    if (root["schema"].as<int>() != 1 || !root["checks"].IsSequence())
        throw std::runtime_error("Неверная схема списка кадровых проверок БРП");
    std::set<int> numbers;
    std::vector<FrameCheck> checks;
    for (const auto& node : root["checks"]) {
        FrameCheck check{};
        check.number = node["number"].as<int>();
        check.title = node["title"].as<std::string>();
        check.requirement = node["tu"].as<std::string>();
        check.voltagePointRequirement = node["voltage_point_tu"].as<std::string>("");
        check.cell = node["cell"].as<std::string>();
        check.note = node["note"].as<std::string>("");
        check.automaticVoltage = node["automatic_voltage"].as<bool>(false);
        check.unverifiedConversion = node["unverified_conversion"].as<bool>(false);
        if (node["addresses"]) check.addresses = node["addresses"].as<std::vector<std::string>>();
        check.bits = node["bits"].as<unsigned>(10);
        if (const auto instructions = node["state_instructions"]) {
            if (check.bits != 1 || !instructions.IsSequence() || instructions.size() != 2)
                throw std::runtime_error("Для указаний по состояниям требуются два значения и однобитный вход.");
            for (unsigned bit = 0; bit < 2; ++bit) {
                check.stateInstructions[bit] = instructions[bit].as<std::string>();
                if (check.stateInstructions[bit].empty())
                    throw std::runtime_error("Пустое указание по состоянию однобитного входа.");
            }
        }
        if (node["channel_names"])
            check.channelNames = node["channel_names"].as<std::vector<std::string>>();
        const auto fieldShift = node["shift"].as<unsigned>(1);
        if (check.number < 1 || !numbers.insert(check.number).second
            || check.title.empty() || check.requirement.empty()
            || check.cell.empty() || check.bits < 1 || check.bits > 10
            || fieldShift > 10 || fieldShift + check.bits > 11
            || (!check.channelNames.empty() && check.channelNames.size() != check.addresses.size()))
            throw std::runtime_error("Неверные поля строки № " + std::to_string(check.number));

        if (const auto spec = node["scale"]) {
            VoltageScale scale{spec["min_v"].as<double>(), spec["max_v"].as<double>(),
                               spec["min_code"].as<unsigned>(), spec["max_code"].as<unsigned>(), {}};
            if (spec["tolerance_percent"]) scale.tolerancePercent = spec["tolerance_percent"].as<double>();
            if (!std::isfinite(scale.minVolts) || !std::isfinite(scale.maxVolts)
                || scale.minVolts >= scale.maxVolts || scale.minCode >= scale.maxCode
                || scale.maxCode >= (1u << check.bits) || check.bits == 1
                || (scale.tolerancePercent && (!std::isfinite(*scale.tolerancePercent)
                    || *scale.tolerancePercent <= 0 || *scale.tolerancePercent > 100)))
                throw std::runtime_error("Неверная шкала строки № " + std::to_string(check.number));
            check.scale = scale;
        }
        if (node["point_targets_v"]) {
            check.pointTargets = node["point_targets_v"].as<std::vector<double>>();
            check.targetWindowVolts = node["point_target_window_v"].as<double>(0.5);
            check.interiorTargetWindowVolts = node["point_interior_window_v"].as<double>(0.0);
            if (!check.scale || check.pointTargets.size() < 2 || !std::isfinite(check.targetWindowVolts)
                || check.targetWindowVolts <= 0.0 || check.targetWindowVolts > 2.0
                || !std::isfinite(check.interiorTargetWindowVolts)
                || check.interiorTargetWindowVolts < 0.0 || check.interiorTargetWindowVolts > 2.0
                || std::any_of(check.pointTargets.begin(), check.pointTargets.end(), [&check](double value) {
                    return !std::isfinite(value) || value < check.scale->minVolts || value > check.scale->maxVolts;
                }))
                throw std::runtime_error("Неверная сетка измерительных точек строки № " + std::to_string(check.number));
        }
        if (const auto targets = node["hardware_point_targets_v"]) {
            check.hardwarePointTargets = targets.as<std::vector<double>>();
            const std::set<double> available(check.pointTargets.begin(), check.pointTargets.end());
            std::set<double> unique;
            if (check.hardwarePointTargets.empty()
                || std::any_of(check.hardwarePointTargets.begin(), check.hardwarePointTargets.end(),
                    [&available, &unique](double target) {
                        return !std::isfinite(target) || !available.count(target)
                            || !unique.insert(target).second;
                    }))
                throw std::runtime_error("Неверные стендовые точки строки № " + std::to_string(check.number));
        }
        if (!check.voltagePointRequirement.empty()
            && (!check.scale || !check.scale->tolerancePercent || check.addresses.empty()))
            throw std::runtime_error("Для проверки точки нужны адрес, шкала и допуск строки № "
                                     + std::to_string(check.number));
        if (const auto wiring = node["isd_relay_routes"]) {
            if (!wiring.IsSequence() || wiring.size() != check.addresses.size())
                throw std::runtime_error("Число пар реле ИСД не совпадает с числом адресов строки № "
                                         + std::to_string(check.number));
            for (const auto& route : wiring) {
                const YagrRelayRoute mapped{route["connector"].as<unsigned>(),
                    route["signal"].as<unsigned>(), route["return"].as<unsigned>(),
                    route["source_bus"].as<unsigned>(0), route["target_bus"].as<unsigned>(0)};
                const auto validRelay = [&mapped](unsigned relay) {
                    return mapped.connector == 5 ? relay >= 1 && relay <= 24
                        : mapped.connector == 6 && relay >= 25 && relay <= 48;
                };
                if (!validRelay(mapped.signalRelay) || !validRelay(mapped.returnRelay)
                    || mapped.signalRelay == mapped.returnRelay
                    || (bool(mapped.sourceBusRelay) != bool(mapped.targetBusRelay))
                    || mapped.sourceBusRelay > 96 || mapped.targetBusRelay > 96
                    || (mapped.sourceBusRelay && mapped.sourceBusRelay == mapped.targetBusRelay))
                    throw std::runtime_error("Неверная пара контактных реле ИСД строки № "
                                             + std::to_string(check.number));
                check.relayRoutes.push_back(mapped);
            }
        }
        if (const auto pna = node["pna_stimulus"]) {
            const PnaStimulus spec{pna["high_voltage_v"].as<double>(), 3.7};
            if (check.number != 2 || check.bits != 1 || check.automaticVoltage || check.scale
                || check.addresses != std::vector<std::string>{"M16P1A30B31T05P08"}
                || check.relayRoutes.size() != 1
                || check.relayRoutes.front().connector != 6
                || check.relayRoutes.front().signalRelay != 34 || check.relayRoutes.front().returnRelay != 38
                || check.relayRoutes.front().sourceBusRelay || check.relayRoutes.front().targetBusRelay
                || !std::isfinite(spec.highVoltageV) || spec.highVoltageV < 3.7 || spec.highVoltageV > 35.0)
                throw std::runtime_error("Некорректная автоматическая методика ПНА.");
            check.pnaStimulus = spec;
        }
        if (const auto command = node["command_stimulus"]) {
            const PnaStimulus spec{command["high_voltage_v"].as<double>(), 7.0};
            if (check.number != 6 || check.bits != 1 || check.automaticVoltage || check.scale
                || check.addresses != std::vector<std::string>{"M16P1A30B40C11T05P04"}
                || check.relayRoutes.size() != 1
                || check.relayRoutes.front().connector != 6
                || check.relayRoutes.front().signalRelay != 33
                || check.relayRoutes.front().returnRelay != 37
                || check.relayRoutes.front().sourceBusRelay || check.relayRoutes.front().targetBusRelay
                || !std::isfinite(spec.highVoltageV) || spec.highVoltageV < 7.0 || spec.highVoltageV > 35.0)
                throw std::runtime_error("Некорректная автоматическая методика Команда 1.");
            check.commandStimulus = spec;
        }
        if (const auto dry = node["automatic_dry_relays"]) {
            check.automaticDryRelays = dry.as<std::vector<unsigned>>();
            std::set<unsigned> unique;
            const bool knownGroup = check.number == 10 || check.number == 14 || check.number == 15;
            if (check.bits != 1 || !knownGroup || check.automaticVoltage
                || check.scale || check.automaticDryRelays.size() != check.addresses.size())
                throw std::runtime_error("Некорректная карта автоматических сухих контактов.");
            for (std::size_t i = 0; i < check.automaticDryRelays.size(); ++i) {
                const auto relay = check.automaticDryRelays[i];
                const auto mapped = check.number == 10 ? (i < 4 ? 25u + static_cast<unsigned>(i) : 0u)
                    : check.number == 14 ? 29u : 30u;
                if (relay && (relay != mapped || !unique.insert(relay).second))
                    throw std::runtime_error("Недопустимое реле сухого контакта ЯГР-4.");
            }
        }
        if (check.automaticVoltage && (!check.scale || check.pointTargets.empty()
            || check.relayRoutes.empty()))
            throw std::runtime_error("Для автоматического воздействия нужны диапазон, точки и реле.");
        std::set<std::string> addresses;
        for (const auto& address : check.addresses) {
            const auto layout = orbita::m16GroupChannel(address);
            if (!layout || !addresses.insert(address).second)
                throw std::runtime_error("Недопустимый или повторный адрес M16: " + address);
            check.layouts.push_back(*layout);
            auto shift = fieldShift;
            if (check.bits == 1) {
                const auto suffix = address.rfind("T05P");
                if (suffix == std::string::npos || suffix + 6 != address.size()
                    || address[suffix + 4] != '0'
                    || address.back() < '1' || address.back() > '8')
                    throw std::runtime_error("Для сигнала ЯГР требуется адрес T05P01–T05P08: " + address);
                // P01 — старший бит полезного кода. ЯФК кладёт байт сигналов
                // в биты 10:3 слова M16, поэтому младшему биту P08 отвечает бит 3.
                shift = 11 - static_cast<unsigned>(address.back() - '0');
            }
            check.shifts.push_back(shift);
        }
        checks.push_back(std::move(check));
    }
    if (checks.empty()) throw std::runtime_error("Список кадровых проверок пуст");
    return checks;
}

void CodeRange::consume(const std::vector<uint16_t>& words,
                        const FrameCheck& check, std::size_t channel, int group, int cycle,
                        std::int64_t elapsedNanoseconds, bool skipMissing)
{
    if (words.size() != groupWords) return;
    const auto layout = check.layouts.at(channel);
    const auto mask = (1u << check.bits) - 1;
    for (std::size_t word = layout.firstWord; word < words.size(); word += layout.stride) {
        const auto payload = words[word] & 0x7FF;
        if (skipMissing && words[word] == 0x2AA) continue;
        const auto value = (payload >> check.shifts[channel]) & mask;
        if (collectRaw)
            raw.push_back({static_cast<uint16_t>(payload), value, static_cast<unsigned>(word),
                group, cycle, elapsedNanoseconds});
        minimum = count ? std::min(minimum, value) : value;
        maximum = count ? std::max(maximum, value) : value;
        ++count;
    }
}

void CodeRange::merge(const CodeRange& group)
{
    if (!group.count) return;
    minimum = count ? std::min(minimum, group.minimum) : group.minimum;
    maximum = count ? std::max(maximum, group.maximum) : group.maximum;
    count += group.count;
    if (collectRaw) raw.insert(raw.end(), group.raw.begin(), group.raw.end());
}

std::optional<CodeStatistics> CodeRange::statistics() const
{
    if (raw.empty() || raw.size() != count) return std::nullopt;
    std::vector<unsigned> values;
    values.reserve(raw.size());
    for (const auto& sample : raw)
        values.push_back(sample.code);
    if (values.empty()) return std::nullopt;
    std::sort(values.begin(), values.end());
    const auto percentile = [&](unsigned p) {
        return values.at((p * values.size() + 99) / 100 - 1);
    };
    const auto n = values.size();
    const double mean = std::accumulate(values.begin(), values.end(), 0.0) / n;
    double squaredDeviation = 0;
    for (const auto value : values) {
        const double deviation = value - mean;
        squaredDeviation += deviation * deviation;
    }
    return CodeStatistics{mean,
        (static_cast<double>(values[(n - 1) / 2]) + values[n / 2]) / 2.0,
        percentile(95), percentile(99), std::sqrt(squaredDeviation / n)};
}

std::optional<int> M16PresenceWindow::observe(int group, int cycle, std::size_t wordCount)
{
    if (complete() || group < 1 || group > 32 || cycle < 1 || cycle > 4 || wordCount != groupWords)
        return std::nullopt;
    const int ordinal = (cycle - 1) * 32 + group - 1;
    if (previous_ >= 0) {
        const int distance = (ordinal - previous_ + groupsPerFrame) % groupsPerFrame;
        if (distance != 1) ++interruptions_;
        if (distance == 0) return std::nullopt;
        missing_ += distance - 1;
    }
    previous_ = ordinal;
    return received_++ / groupsPerFrame;
}

bool presentInBothWindows(const std::array<CodeRange, 2>& samples)
{
    return std::all_of(samples.begin(), samples.end(), [](const auto& window) {
        return window.count > 0;
    });
}

bool CodeRange::matches(unsigned expectedMin, unsigned expectedMax) const
{
    return count && minimum >= expectedMin && maximum <= expectedMax;
}

std::optional<V7Reference> referenceDuringCapture(const CodeRange& codes,
    const std::vector<V7Reading>& readings, std::optional<double> settledBefore)
{
    V7Reference reference{};
    if (codes.firstGroupAt && codes.lastGroupAt) {
        for (const auto& reading : readings) {
            if (reading.startedAt < *codes.firstGroupAt || reading.finishedAt > *codes.lastGroupAt
                || !std::isfinite(reading.volts)) continue;
            if (!reference.readings) reference.minimum = reference.maximum = reading.volts;
            reference.minimum = std::min(reference.minimum, reading.volts);
            reference.maximum = std::max(reference.maximum, reading.volts);
            reference.volts += reading.volts;
            ++reference.readings;
        }
    }
    if (reference.readings) {
        reference.volts /= reference.readings;
        return reference;
    }
    if (settledBefore && std::isfinite(*settledBefore))
        return V7Reference{*settledBefore, *settledBefore, *settledBefore, 0};
    return std::nullopt;
}

double VoltageScale::volts(unsigned code) const
{
    return minVolts + (static_cast<double>(code) - minCode)
        * (maxVolts - minVolts) / (maxCode - minCode);
}

std::vector<double> averageVoltageWindows(const VoltageScale& scale, const CodeRange& codes)
{
    // Окна формируются из накопленных пригодных отсчётов; пропущенные
    // слова в этой последовательности не сохраняют отдельную позицию.
    if (codes.raw.empty() || codes.raw.size() != codes.count
        || codes.raw.size() % voltageAverageSamples) return {};
    std::vector<double> averages;
    averages.reserve(codes.raw.size() / voltageAverageSamples);
    for (std::size_t start = 0; start < codes.raw.size(); start += voltageAverageSamples) {
        double sum = 0;
        for (std::size_t i = start; i < start + voltageAverageSamples; ++i)
            sum += scale.volts(codes.raw[i].code);
        averages.push_back(sum / voltageAverageSamples);
    }
    return averages;
}

double voltageError(double voltage, double before, double after)
{
    return std::max(std::abs(voltage - before), std::abs(voltage - after));
}

VoltageComparison compareVoltage(const VoltageScale& scale, const CodeRange& codes,
                                 double before, double after)
{
    if (!codes.count || !std::isfinite(before) || !std::isfinite(after))
        throw std::invalid_argument("Для сравнения нужны отсчёты кадра и два показания В7");
    VoltageComparison result{};
    result.minimumVolts = scale.volts(codes.minimum);
    result.maximumVolts = scale.volts(codes.maximum);
    result.maximumErrorVolts = std::max(voltageError(result.minimumVolts, before, after),
        voltageError(result.maximumVolts, before, after));
    result.averagedVolts = averageVoltageWindows(scale, codes);
    if (!result.averagedVolts.empty()) {
        const auto [low, high] = std::minmax_element(result.averagedVolts.begin(), result.averagedVolts.end());
        result.maximumAveragedErrorVolts = std::max(voltageError(*low, before, after), voltageError(*high, before, after));
    }
    if (scale.tolerancePercent)
        result.toleranceVolts = (scale.maxVolts - scale.minVolts) * *scale.tolerancePercent / 100.0;
    return result;
}

} // namespace miltech::brp
