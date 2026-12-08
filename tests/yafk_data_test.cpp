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
    return 0;
}
