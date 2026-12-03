#pragma once
#include <cstdint>
#include <deque>
#include <optional>

namespace orbita {
// Нижняя граница группы берётся с конца предыдущей группы: поисковые
// пропуски маркеров могут только отодвинуть её фактическое начало.
class GroupSampleOrigin {
public:
    void reset() { spans_.clear(); previousEnd_ = 0; }
    void append(std::uint64_t firstBit, std::uint64_t endBit, std::uint64_t firstSample)
    {
        if (endBit <= firstBit) return;
        spans_.push_back({firstBit, endBit, firstSample});
        if (spans_.size() > 4096) spans_.pop_front();
    }
    std::optional<std::uint64_t> finishGroup(std::uint64_t endBit)
    {
        const auto firstBit = previousEnd_;
        previousEnd_ = endBit;
        while (!spans_.empty() && spans_.front().end <= firstBit)
            spans_.pop_front();
        if (endBit <= firstBit || spans_.empty() || firstBit < spans_.front().begin
            || endBit > spans_.back().end)
            return std::nullopt;
        return spans_.front().sample;
    }
private:
    struct Span { std::uint64_t begin, end, sample; };
    std::deque<Span> spans_;
    std::uint64_t previousEnd_ = 0;
};
} // namespace orbita
