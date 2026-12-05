#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace orbita::stand {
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
