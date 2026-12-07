#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace orbita::stand {
// Декодеру можно дать время разобрать очередь до барьера. Продлеваем ожидание
// только пока появляются группы с возрастающим происхождением, не более 6 с.
inline bool firstFreshGroupTimedOut(std::int64_t elapsedMs, std::optional<std::int64_t> lastProgressMs) noexcept
{
    constexpr std::int64_t normalLimitMs = 3000;
    constexpr std::int64_t hardLimitMs = 6000;
    constexpr std::int64_t recentProgressMs = 750;
    return elapsedMs >= hardLimitMs
        || (elapsedMs >= normalLimitMs && (!lastProgressMs || elapsedMs - *lastProgressMs >= recentProgressMs));
}

// Lusbapi 3.3 §4.5.6: внутренний FIFO 8 Мбайт. Отсчёты, полученные
// до начала точки, уже в завершённых чтениях либо в FIFO и очереди ReadData.
// Учитываем их максимальную ёмкость и резервируем ещё один батч.
// Переданные в очередь декодера батчи уже входят в завершённые чтения.
inline std::optional<std::uint64_t> continuousCaptureFence(
    std::uint64_t completed, std::size_t batchWords, std::size_t requestCount) noexcept
{
    constexpr std::uint64_t fifoWords = 8u * 1024 * 1024 / sizeof(std::int16_t);
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    if (!batchWords || !requestCount || completed > max - fifoWords) return std::nullopt;
    const auto available = max - completed - fifoWords;
    if (requestCount >= available / batchWords) return std::nullopt;
    return completed + fifoWords + (static_cast<std::uint64_t>(requestCount) + 1) * batchWords;
}
} // namespace orbita::stand
