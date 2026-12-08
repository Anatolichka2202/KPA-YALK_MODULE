#include "miltech/yafk/data_processor.h"
#include <algorithm>
#include <stdexcept>

namespace miltech::yafk {
namespace {
constexpr std::uint16_t payloadMask = 0x07ff;
constexpr std::uint16_t initializationPattern = 0x02aa;
}

const char* profileId(Profile profile) noexcept
{
    switch (profile) {
    case Profile::AstraInitObservationV1: return "astra-init-observation-v1";
    case Profile::AstraAdaptiveDevV1: return "astra-init-adaptive-dev-v1";
    case Profile::Unverified: return "unverified";
    }
    return "unverified";
}

std::optional<Profile> parseProfile(std::string_view id) noexcept
{
    if (id == profileId(Profile::Unverified)) return Profile::Unverified;
    if (id == profileId(Profile::AstraInitObservationV1)) return Profile::AstraInitObservationV1;
    if (id == profileId(Profile::AstraAdaptiveDevV1)) return Profile::AstraAdaptiveDevV1;
    return std::nullopt;
}

WordObservation DataProcessor::observe(std::uint16_t word) const noexcept
{
    const auto payload = static_cast<std::uint16_t>(word & payloadMask);
    const bool match = payload == initializationPattern;
    auto quality = Quality::UnverifiedProfile;
    if (profile_ == Profile::AstraInitObservationV1 || adaptiveDev(profile_))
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

AdaptiveCapture::AdaptiveCapture(Profile profile, std::size_t target, std::size_t window)
    : processor_(profile), target_(target), window_(window)
{
    if (!adaptiveDev(profile) || !target || !window || target % window)
        throw std::invalid_argument("Invalid adaptive DEV capture configuration");
    accepted_.reserve(target);
    records_.reserve(target);
}

void AdaptiveCapture::append(const CaptureSample& sample)
{
    if (complete()) return;
    const bool missing = processor_.observe(sample.rawWord).matchesInitializationPattern;
    if (missing) {
        ++missing_;
        longestRun_ = std::max(longestRun_, ++run_);
        windowMissing_ = true;
    } else if (run_) {
        ++recovered_;
        run_ = 0;
    }
    records_.push_back({sample, missing ? CaptureUse::Missing : CaptureUse::Pending});
    // Preserve original window boundaries. A gap must never turn partial
    // neighboring windows into a synthetic contiguous average.
    if (records_.size() % window_) return;
    const auto start = records_.size() - window_;
    for (std::size_t i = start; i < records_.size(); ++i) {
        auto& record = records_[i];
        if (record.use == CaptureUse::Missing) continue;
        if (windowMissing_) {
            record.use = CaptureUse::IncompleteWindow;
            ++incomplete_;
        } else {
            record.use = CaptureUse::Accepted;
            accepted_.push_back(record.sample);
        }
    }
    windowMissing_ = false;
}

} // namespace miltech::yafk
