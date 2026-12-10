#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

namespace orbita {
class Orbita;
namespace stand {
class ISampleSource;
}
} // namespace orbita

namespace miltech::integration {

// Адаптер между источником сырых отсчётов станции и декодером Орбиты.
// Источник и декодер используют общие интерфейсы.
class OrbitaSampleBridge final {
public:
    using ErrorCallback = std::function<void(const std::string&)>;

    OrbitaSampleBridge(orbita::stand::ISampleSource& source, orbita::Orbita& decoder);
    ~OrbitaSampleBridge();

    OrbitaSampleBridge(const OrbitaSampleBridge&) = delete;
    OrbitaSampleBridge& operator=(const OrbitaSampleBridge&) = delete;

    // Сначала запускает liborbita в режиме декодирования, затем источник.
    // При ошибке запуска возвращает false.
    // Подробности доступны через lastError().
    bool start();

    // Сначала останавливает источник, затем декодер,
    // чтобы обработчик не передал отсчёты остановленному декодеру.
    void stop() noexcept;
    // Быстрая остановка предназначена для монитора. При записи используйте полную остановку.
    void stopDiscardPending() noexcept;

    bool isRunning() const noexcept;

    void setErrorCallback(ErrorCallback callback);
    std::string lastError() const;
    std::string takeWarning();

private:
    void recordError(const std::string& message) noexcept;
    void detachCallbacks() noexcept;

    orbita::stand::ISampleSource& source_;
    orbita::Orbita& decoder_;
    std::atomic_bool running_{false};
    std::atomic_bool deliveryFailed_{false};

    mutable std::mutex errorMutex_;
    std::string lastError_;
    std::string warning_;
    ErrorCallback errorCallback_;
};

} // namespace miltech::integration
