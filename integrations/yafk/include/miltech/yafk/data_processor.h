#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <optional>
#include <string_view>

namespace miltech::yafk {

inline constexpr unsigned observationSchemaVersion = 1;

// Interpretation profiles are not firmware version identifiers.
// Select a non-default profile only after verifying the installed firmware.
enum class Profile { Unverified, AstraInitObservationV1 };
enum class Quality { UnverifiedProfile, NoKnownAmbiguity, Ambiguous };

struct WordObservation {
    std::uint16_t rawWord;
    std::uint16_t payload;
    bool matchesInitializationPattern;
    Quality quality;
};

const char* profileId(Profile profile) noexcept;
std::optional<Profile> parseProfile(std::string_view id) noexcept;

// Non-owning group view, valid only during the decoder callback.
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

// Descriptive statistics for a DEV sensitivity comparison only.
// The numeric subset does not establish validity or determine acceptance.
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

    // Observes a decoded word. Does not remove, substitute or validate a sample.
    WordObservation observe(std::uint16_t word) const noexcept;
    GroupView group(const std::vector<std::uint16_t>& words, int group, int cycle,
                    std::optional<std::uint64_t> origin) const noexcept
    { return GroupView(words, group, cycle, origin, profile_); }

private:
    Profile profile_;
};

} // namespace miltech::yafk
