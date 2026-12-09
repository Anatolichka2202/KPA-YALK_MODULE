#pragma once

#include "hardware/stand_config.h"

#include <array>
#include <atomic>
#include <optional>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tu::hardware {

struct IsdRequestTrace {
    std::uint64_t sequence = 0;
    unsigned type = 0;
    unsigned channel = 0;
    std::uint64_t latencyMilliseconds = 0;
    int httpStatus = 0;
    bool timeout = false;
    bool accepted = false;
    std::string path;
    std::string response;
};

// Position in the addressed OFF sequence; advance only after positive ACK.
// A fresh preparation starts with a default-constructed progress object.
struct IsdPreparationProgress {
    unsigned acknowledged = 0;
    unsigned total = 0;
    bool retryable = false;
};

// In-process knowledge of a fully acknowledged OFF baseline. Independent
// of the acquisition session and of the scenario's final verdict.
struct IsdPreparedState {
    using Baseline = std::array<unsigned, 4>; // type2, type3, DAC, gap
    std::string host;
    std::optional<Baseline> baseline;

    void invalidate() { host.clear(); baseline.reset(); }
    void confirm(const std::string& address, Baseline value) {
        host = address;
        baseline = value;
    }
    bool matchesHost(const std::string& address) const {
        return baseline.has_value() && !address.empty() && host == address;
    }
    bool matches(const std::string& address, const Baseline& value) const {
        return matchesHost(address) && *baseline == value;
    }
};

class IsdRouter final
{
public:
    using TraceSink = std::function<void(const IsdRequestTrace& trace)>;
    using RecoveryHandler = std::function<bool(const std::string& reason)>;
    using RecoveryRestoredSink = std::function<void()>;

    explicit IsdRouter(IsdConfig config);
    ~IsdRouter();

    IsdRouter(const IsdRouter&) = delete;
    IsdRouter& operator=(const IsdRouter&) = delete;

    std::string probe();
    unsigned prepareYagr(unsigned type2Last, unsigned type3Last, unsigned dacLast,
                         unsigned commandGapMs, IsdPreparationProgress* progress = nullptr,
                         const std::function<void(unsigned, unsigned)>& onProgress = {});
    void setSwitch(unsigned type, unsigned channel, bool enabled);
    bool pulseSwitch(unsigned type, unsigned channel, unsigned milliseconds,
                     const std::atomic_bool& cancelled);
    void setAnalog(unsigned channel, unsigned value, bool enabled);
    void setYalkVoltage(unsigned channel, double volts);
    void disableYalkOutput(unsigned channel);
    // Обработчик только получает сведения о попытке.
    // Повтор и решение об ACK остаются внутри транспорта.
    void setTraceSink(TraceSink sink);
    // Вызывается при отсутствии HTTP-ответа ИСД.
    // Значение true подтверждает перезапуск ИСД оператором.
    // После этого можно восстановить последнее подтверждённое адресное состояние.
    void setRecoveryHandler(RecoveryHandler handler);
    void setRecoveryRestoredSink(RecoveryRestoredSink sink);
    void safeStop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tu::hardware
