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
    return 0;
}
