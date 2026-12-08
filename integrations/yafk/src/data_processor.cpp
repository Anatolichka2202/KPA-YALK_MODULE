#include "miltech/yafk/data_processor.h"

namespace miltech::yafk {
namespace {
constexpr std::uint16_t payloadMask = 0x07ff;
constexpr std::uint16_t initializationPattern = 0x02aa;
}

const char* profileId(Profile profile) noexcept
{
    switch (profile) {
    case Profile::AstraInitObservationV1: return "astra-init-observation-v1";
    case Profile::Unverified: return "unverified";
    }
    return "unverified";
}

std::optional<Profile> parseProfile(std::string_view id) noexcept
{
    if (id == profileId(Profile::Unverified)) return Profile::Unverified;
    if (id == profileId(Profile::AstraInitObservationV1)) return Profile::AstraInitObservationV1;
    return std::nullopt;
}

WordObservation DataProcessor::observe(std::uint16_t word) const noexcept
{
    const auto payload = static_cast<std::uint16_t>(word & payloadMask);
    const bool match = payload == initializationPattern;
    auto quality = Quality::UnverifiedProfile;
    if (profile_ == Profile::AstraInitObservationV1)
        quality = match ? Quality::Ambiguous : Quality::NoKnownAmbiguity;
    return {word, payload, match, quality};
}

WordObservation GroupView::observeAt(std::size_t index) const
{
    return DataProcessor(profile_).observe(words_.at(index));
}

void NumericSummary::add(unsigned value) noexcept
{
    if (!count) minimum = maximum = value;
    else {
        if (value < minimum) minimum = value;
        if (value > maximum) maximum = value;
    }
    ++count;
    sum += value;
}

void DiagnosticComparison::add(const WordObservation& observation, unsigned code) noexcept
{
    all.add(code);
    if (observation.matchesInitializationPattern) ++matches;
    else outsidePattern.add(code);
    if (observation.quality == Quality::Ambiguous) ++ambiguous;
}

} // namespace miltech::yafk
