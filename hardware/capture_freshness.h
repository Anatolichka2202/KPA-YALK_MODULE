#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace orbita::stand {
// Lusbapi 3.3 §4.5.6: внутренний FIFO 8 Мбайт. Верхняя оценка
// старых отсчётов учитывает завершённые чтения, FIFO, pending I/O и запас
// в один батч. Дополнительная оценка по времени START_ADC учитывает backlog.
// Не аппаратный timestamp; предполагает непрерывный поток и корректную частоту.
inline std::optional<std::uint64_t> continuousCaptureFence(
    std::uint64_t completed, std::size_t batchWords, std::size_t requestCount,
    double elapsedSeconds, double actualRateHz) noexcept
{
    if (!batchWords || !requestCount || !std::isfinite(elapsedSeconds)
        || elapsedSeconds < 0 || !std::isfinite(actualRateHz) || actualRateHz <= 0)
        return std::nullopt;
    constexpr long double fifoWords = 8.0L * 1024 * 1024 / sizeof(std::int16_t);
    const long double byBuffers = static_cast<long double>(completed) + fifoWords
        + (static_cast<long double>(requestCount) + 1) * batchWords;
    const long double byClock = std::ceil(static_cast<long double>(elapsedSeconds) * actualRateHz)
        + batchWords;
    const long double fence = byBuffers > byClock ? byBuffers : byClock;
    if (fence >= static_cast<long double>((std::numeric_limits<std::uint64_t>::max)()))
        return std::nullopt;
    return static_cast<std::uint64_t>(fence);
}
} // namespace orbita::stand
