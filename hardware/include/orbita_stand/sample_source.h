#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace orbita::stand {

struct SampleSourceDiagnostics {
    std::uint64_t maxReadGapUs = 0, maxCallbackUs = 0, maxFifoPollUs = 0;
    std::uint64_t fifoPolls = 0, fifoMaxBytes = 0, fifoCapacityBytes = 0, overruns = 0;
    std::uint64_t maxRequeueUs = 0;
    std::optional<bool> usbHighSpeed;
};

struct SampleBatchTiming {
    std::uint64_t completedUs = 0, readGapUs = 0, waitUs = 0, copyUs = 0, submitUs = 0;
    std::uint64_t callbackUs = 0, pollUs = 0, completedWords = 0;
    std::uint64_t fifoBytes = 0, fifoMaxBytes = 0, fifoCapacityBytes = 0;
    unsigned request = 0;
    bool fifoPolled = false, fifoOverrun = false;
};

struct SampleSourceTimingTrace {
    std::int64_t startUnixUs = 0;
    std::uint64_t discardedBatches = 0;
    std::vector<SampleBatchTiming> batches;
};

// Потоковый источник сырых 16-битных отсчётов принадлежит станции, а не
// декодеру конкретного протокола. liborbita является потребителем такого
// потока и не должна знать, E20-10 это, replay-файл или другой АЦП.
class ISampleSource {
public:
    using SamplesCallback = std::function<void(std::vector<int16_t>)>;
    using ErrorCallback = std::function<void(const std::string&)>;

    virtual ~ISampleSource() = default;

    virtual bool open() = 0;
    virtual void close() noexcept = 0;
    virtual bool isOpen() const noexcept = 0;

    virtual bool start() = 0;
    virtual void stop() noexcept = 0;
    // Проверяется владельцем после завершения stop(), отдельно от ошибки чтения.
    virtual const char* stopError() const noexcept { return nullptr; }
    // Снимок доступен после остановки рабочего потока.
    virtual std::optional<SampleSourceDiagnostics> stopDiagnostics() const noexcept { return std::nullopt; }
    // Владелец забирает кольцевую трассу после завершения stop().
    virtual SampleSourceTimingTrace takeTimingTrace() noexcept { return {}; }
    virtual bool isRunning() const noexcept = 0;
    // Проверка буфера после отбора выборки выполняется в потоке считывателя.
    virtual void requestFifoCheck() noexcept {}
    virtual bool fifoCheckPending() const noexcept { return false; }
    // Консервативная граница отсчётов текущего сеанса; nullopt — неизвестна.
    virtual std::optional<std::uint64_t> freshSampleFence() const noexcept { return std::nullopt; }

    virtual void setSamplesCallback(SamplesCallback callback) = 0;
    virtual void setErrorCallback(ErrorCallback callback) = 0;
};

// Физическая реализация для АЦП E20-10 вынесена из декодера Орбита.
std::unique_ptr<ISampleSource> createE2010SampleSource(
    const std::map<std::string, std::string>& configuration);

} // namespace orbita::stand
