#include "miltech/orbita_sample_bridge.h"

#include "orbita.h"
#include "orbita_stand/sample_source.h"

#include <exception>
#include <string_view>
#include <utility>

namespace miltech::integration {

OrbitaSampleBridge::OrbitaSampleBridge(
    orbita::stand::ISampleSource& source,
    orbita::Orbita& decoder)
    : source_(source), decoder_(decoder)
{
}

OrbitaSampleBridge::~OrbitaSampleBridge()
{
    stop();
}

bool OrbitaSampleBridge::start()
{
    if (running_.load()) return true;

    {
        std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_.clear();
        warning_.clear();
    }

    deliveryFailed_ = false;
    source_.setSamplesCallback([this](std::vector<int16_t> samples) {
        if (deliveryFailed_) return;
        try {
            decoder_.pushSamples(std::move(samples));
        } catch (const std::exception& error) {
            deliveryFailed_ = true;
            recordError(std::string("Orbita sample delivery failed: ") + error.what());
        } catch (...) {
            deliveryFailed_ = true;
            recordError("Orbita sample delivery failed: unknown error");
        }
    });
    source_.setErrorCallback([this](const std::string& message) {
        recordError(message);
    });

    try {
        // Декодер запускается без собственного подключения к аппаратуре.
        // Отсчёты поступают из единственного источника, переданного этому адаптеру.
        decoder_.start();
    } catch (const std::exception& error) {
        recordError(std::string("Orbita decoder start failed: ") + error.what());
        detachCallbacks();
        return false;
    } catch (...) {
        recordError("Orbita decoder start failed: unknown error");
        detachCallbacks();
        return false;
    }

    try {
        if (!source_.start()) {
            if (lastError().empty()) recordError("Station sample source failed to start");
            source_.stop();
            detachCallbacks();
            decoder_.stop();
            return false;
        }
    } catch (const std::exception& error) {
        recordError(std::string("Station sample source start failed: ") + error.what());
        source_.stop();
        detachCallbacks();
        decoder_.stop();
        return false;
    } catch (...) {
        recordError("Station sample source start failed: unknown error");
        source_.stop();
        detachCallbacks();
        decoder_.stop();
        return false;
    }

    running_ = true;
    return true;
}

void OrbitaSampleBridge::stop() noexcept
{
    // ISampleSource::stop() гарантирует завершение потока источника
    // до отсоединения обработчиков отсчётов.
    source_.stop();
    detachCallbacks();
    try {
        decoder_.stop();
    } catch (...) {
        // Исключение при завершении декодера не должно выходить из stop().
    }
    running_ = false;
}

void OrbitaSampleBridge::stopDiscardPending() noexcept
{
    // Перед удалением очереди декодера ждём завершения потока источника.
    source_.stop();
    detachCallbacks();
    try {
        decoder_.stopDiscardPending();
    } catch (...) {
        try { decoder_.stop(); } catch (...) {}
    }
    running_ = false;
}

bool OrbitaSampleBridge::isRunning() const noexcept
{
    return running_.load() && source_.isRunning() && decoder_.isRunning();
}

void OrbitaSampleBridge::setErrorCallback(ErrorCallback callback)
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    errorCallback_ = std::move(callback);
}

std::string OrbitaSampleBridge::lastError() const
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

std::string OrbitaSampleBridge::takeWarning()
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    return std::exchange(warning_, {});
}

void OrbitaSampleBridge::recordError(const std::string& message) noexcept
{
    ErrorCallback callback;
    try {
        {
            std::lock_guard<std::mutex> lock(errorMutex_);
            constexpr std::string_view overrunPrefix = "E2010: ADC buffer overrun;";
            if (std::string_view(message).substr(0, overrunPrefix.size()) == overrunPrefix)
                warning_ = message;
            else
                lastError_ = message;
            callback = errorCallback_;
        }
        if (callback) callback(message);
    } catch (...) {
        // Ошибка при уведомлении не должна завершать поток захвата исключением.
    }
}

void OrbitaSampleBridge::detachCallbacks() noexcept
{
    try {
        source_.setSamplesCallback({});
    } catch (...) {
    }
    try {
        source_.setErrorCallback({});
    } catch (...) {
    }
}

} // namespace miltech::integration
