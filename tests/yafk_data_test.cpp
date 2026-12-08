#include "miltech/yafk/data_processor.h"
#include <iostream>

using namespace miltech::yafk;

int main()
{
    const DataProcessor unknown(Profile::Unverified);
    const DataProcessor candidate(Profile::AstraInitObservationV1);
    if (parseProfile("unknown") || parseProfile("") ||
        parseProfile(profileId(candidate.profile())) != candidate.profile() ||
        parseProfile(profileId(unknown.profile())) != unknown.profile()) return 1;

    // Exhaustively verify raw preservation, marker independence and the fact
    // that a numeric match never becomes an unconditional invalid verdict.
    for (unsigned word = 0; word <= 0xffff; ++word) {
        const auto a = unknown.observe(static_cast<std::uint16_t>(word));
        const auto b = candidate.observe(static_cast<std::uint16_t>(word));
        const auto payload = word & 0x07ffu;
        const bool match = payload == 0x02aau;
        if (a.rawWord != word || b.rawWord != word ||
            a.payload != payload || b.payload != payload ||
            a.matchesInitializationPattern != match || b.matchesInitializationPattern != match ||
            a.quality != Quality::UnverifiedProfile ||
            b.quality != (match ? Quality::Ambiguous : Quality::NoKnownAmbiguity)) {
            std::cerr << "Unexpected observation for word " << word << '\n';
            return 2;
        }
    }
    const std::vector<std::uint16_t> words{0x82aa, 0x0000, 0x02aa, 0x03fe};
    const auto view = candidate.group(words, 17, 3, 123456);
    if (&view.words() != &words || view.group() != 17 || view.cycle() != 3 ||
        view.origin() != 123456 || view.profile() != candidate.profile()) return 3;
    DiagnosticComparison stats;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto obs = view.observeAt(i);
        stats.add(obs, obs.payload >> 1);
    }
    if (stats.all.count != 4 || stats.all.sum != 1193 || stats.matches != 2 ||
        stats.ambiguous != 2 || stats.outsidePattern.count != 2 ||
        stats.outsidePattern.minimum != 0 || stats.outsidePattern.maximum != 511) return 4;
    DiagnosticComparison onlyPattern;
    onlyPattern.add(candidate.observe(0x2aa), 341);
    if (onlyPattern.outsidePattern.count != 0 || onlyPattern.all.count != 1) return 5;
    const auto adaptive = Profile::AstraAdaptiveDevV1;
    if (!adaptiveDev(adaptive) || adaptiveDev(candidate.profile()) ||
        parseProfile(profileId(adaptive)) != adaptive) return 6;
    const auto add = [](AdaptiveCapture& c, std::uint16_t word, unsigned index) {
        c.append({word, unsigned((word & 0x7ffu) >> 1), index, 1, 1, index});
    };
    AdaptiveCapture discrete(adaptive, 1024, 1);
    for (unsigned i = 0; i < 1024; ++i) add(discrete, i == 17 ? 0x2aa : 0x002, i);
    if (discrete.complete() || discrete.accepted().size() != 1023 ||
        discrete.missing() != 1 || discrete.recoveredRuns() != 1) return 7;
    add(discrete, 0x002, 1024);
    if (!discrete.complete() || discrete.records().size() != 1025) return 8;
    AdaptiveCapture analog(adaptive, 32, 16);
    for (unsigned i = 0; i < 48; ++i) add(analog, i == 2 ? 0x2aa : 0x2ab, i);
    if (!analog.complete() || analog.missing() != 1 ||
        analog.incompleteWindowSamples() != 15 || analog.accepted().front().wordIndex != 16 ||
        analog.accepted().front().code != 341 || analog.records().size() != 48 ||
        analog.records()[2].use != CaptureUse::Missing ||
        analog.records()[0].use != CaptureUse::IncompleteWindow) return 9;
    AdaptiveCapture lost(adaptive, 32, 16);
    for (unsigned i = 0; i < 63; ++i) add(lost, 0x2aa, i);
    if (lost.complete() || !lost.accepted().empty() ||
        lost.longestMissingRun() != 63 || lost.currentMissingRun() != 63 ||
        lost.recoveredRuns()) return 10;
    add(lost, 0x002, 63);
    if (lost.currentMissingRun() || lost.recoveredRuns() != 1 ||
        lost.incompleteWindowSamples() != 1 || lost.complete()) return 11;
    return 0;
}
