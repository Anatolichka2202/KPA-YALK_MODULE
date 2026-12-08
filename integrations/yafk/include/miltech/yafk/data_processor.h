#pragma once

#include <cstdint>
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

class DataProcessor {
public:
    explicit DataProcessor(Profile profile) noexcept : profile_(profile) {}
    Profile profile() const noexcept { return profile_; }

    // Observes a decoded word. Does not remove, substitute or validate a sample.
    WordObservation observe(std::uint16_t word) const noexcept;

private:
    Profile profile_;
};

} // namespace miltech::yafk
