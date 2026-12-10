#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <optional>
#include <string_view>
#include <deque>

namespace miltech::yafk {

inline constexpr unsigned observationSchemaVersion = 1;

// Профиль интерпретации не является идентификатором прошивки.
// Adaptive DEV обозначает предварительную интерпретацию, а не проверенную версию прошивки.
enum class Profile { Unverified, AstraInitObservationV1, AstraAdaptiveDevV1 };
constexpr bool adaptiveDev(Profile profile) noexcept { return profile == Profile::AstraAdaptiveDevV1; }
enum class Quality { UnverifiedProfile, NoKnownAmbiguity, Ambiguous };

struct WordObservation {
    std::uint16_t rawWord;
    std::uint16_t payload;
    bool matchesInitializationPattern;
    Quality quality;
};

const char* profileId(Profile profile) noexcept;
std::optional<Profile> parseProfile(std::string_view id) noexcept;

// Представление группы без владения данными; действует только во время вызова декодера.
class GroupView {
public:
    GroupView(const std::vector<std::uint16_t>& words, int group, int cycle,
              std::optional<std::uint64_t> origin, Profile profile) noexcept
        : words_(words), group_(group), cycle_(cycle), origin_(origin), profile_(profile) {}
    const std::vector<std::uint16_t>& words() const noexcept { return words_; }
    int group() const noexcept { return group_; }
    int cycle() const noexcept { return cycle_; }
    std::optional<std::uint64_t> origin() const noexcept { return origin_; }
    Profile profile() const noexcept { return profile_; }
    WordObservation observeAt(std::size_t index) const;
private:
    const std::vector<std::uint16_t>& words_;
    int group_, cycle_;
    std::optional<std::uint64_t> origin_;
    Profile profile_;
};

// Статистика для сравнения чувствительности в инженерном режиме;
// числовое подмножество не определяет достоверность и вердикт.
struct NumericSummary {
    std::uint64_t count = 0, sum = 0;
    unsigned minimum = 0, maximum = 0;
    void add(unsigned value) noexcept;
};

struct DiagnosticComparison {
    NumericSummary all, outsidePattern;
    std::uint64_t matches = 0, ambiguous = 0;
    void add(const WordObservation& observation, unsigned code) noexcept;
};

class DataProcessor {
public:
    explicit DataProcessor(Profile profile) noexcept : profile_(profile) {}
    Profile profile() const noexcept { return profile_; }

    // Наблюдает декодированное слово без удаления, замены или проверки отсчёта.
    WordObservation observe(std::uint16_t word) const noexcept;
    GroupView group(const std::vector<std::uint16_t>& words, int group, int cycle,
                    std::optional<std::uint64_t> origin) const noexcept
    { return GroupView(words, group, cycle, origin, profile_); }

private:
    Profile profile_;
};

// Сборщик исключает слово 0x2AA; длительность обрыва и свежесть потока
// контролируются вызывающим сценарием отдельно от накопления отсчётов.
enum class CaptureUse { Pending, Accepted, Missing, IncompleteWindow };
struct CaptureSample {
    std::uint16_t rawWord;
    unsigned code, wordIndex;
    int group, cycle;
    std::int64_t elapsedNanoseconds;
};
struct CaptureRecord { CaptureSample sample; CaptureUse use; };

class AdaptiveCapture {
public:
    AdaptiveCapture(Profile profile, std::size_t target, std::size_t window);
    void append(const CaptureSample& sample);
    bool complete() const noexcept { return accepted_.size() == target_; }
    std::size_t target() const noexcept { return target_; }
    std::size_t windowSize() const noexcept { return window_; }
    std::size_t missing() const noexcept { return missing_; }
    std::size_t longestMissingRun() const noexcept { return longestRun_; }
    std::size_t currentMissingRun() const noexcept { return run_; }
    std::size_t recoveredRuns() const noexcept { return recovered_; }
    std::size_t incompleteWindowSamples() const noexcept { return incomplete_; }
    const std::vector<CaptureSample>& accepted() const noexcept { return accepted_; }
    const std::vector<CaptureRecord>& records() const noexcept { return records_; }
private:
    DataProcessor processor_;
    std::size_t target_, window_;
    std::size_t missing_ = 0, run_ = 0, longestRun_ = 0, recovered_ = 0, incomplete_ = 0;
    std::vector<CaptureRecord> records_;
    std::vector<CaptureSample> accepted_;
};

// Пятьдесят циклов M16 включают 1600 групп; окно сдвигается по группам,
// независимо от количества слов выбранного адреса в каждой группе.
class LinkQualityWindow {
public:
    static constexpr std::size_t groupLimit = 50 * 32;
    void appendGroup(std::size_t missing, std::size_t total);
    bool complete() const noexcept { return groups_.size() == groupLimit; }
    bool continuousOutage() const noexcept { return complete() && total_ && missing_ == total_; }
    bool mostlyMissing() const noexcept { return complete() && total_ && missing_ >= total_ - total_ / 10; }
    bool observedMostlyMissing() const noexcept { return total_ && missing_ >= total_ - total_ / 10; }
    std::size_t missing() const noexcept { return missing_; }
    std::size_t total() const noexcept { return total_; }
private:
    struct Group { std::size_t missing, total; };
    std::deque<Group> groups_;
    std::size_t missing_ = 0, total_ = 0;
};

} // namespace miltech::yafk
