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

    // Проверяем сохранение сырых слов и независимость численного совпадения от признака обрыва.
    for (unsigned word = 0; word <= 0xffff; ++word) {
        const auto a = unknown.observe(static_cast<std::uint16_t>(word));
        const auto b = candidate.observe(static_cast<std::uint16_t>(word));
        const auto payload = word & 0x07ffu;
        const bool match = word == 0x02aau;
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
    if (stats.all.count != 4 || stats.all.sum != 1193 || stats.matches != 1 ||
        stats.ambiguous != 1 || stats.outsidePattern.count != 3 ||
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
    for (unsigned i = 0; i < 33; ++i) add(analog, i == 2 ? 0x2aa : 0x2ab, i);
    if (!analog.complete() || analog.missing() != 1 ||
        analog.incompleteWindowSamples() != 0 || analog.accepted().front().wordIndex != 0 ||
        analog.accepted().front().code != 341 || analog.records().size() != 33 ||
        analog.records()[2].use != CaptureUse::Missing ||
        analog.records()[0].use != CaptureUse::Accepted) return 9;
    add(analog, 0x155, 33);
    add(analog, 0x2aa, 34);
    if (analog.accepted().size() != 32 || analog.records().size() != 35
        || analog.records()[33].use != CaptureUse::Pending
        || analog.records()[34].use != CaptureUse::Missing || analog.missing() != 2) return 19;
    AdaptiveCapture lost(adaptive, 32, 16);
    for (unsigned i = 0; i < 63; ++i) add(lost, 0x2aa, i);
    if (lost.complete() || !lost.accepted().empty() ||
        lost.longestMissingRun() != 63 || lost.currentMissingRun() != 63 ||
        lost.recoveredRuns()) return 10;
    add(lost, 0x002, 63);
    if (lost.currentMissingRun() || lost.recoveredRuns() != 1 ||
        lost.incompleteWindowSamples() != 0 || lost.accepted().size() != 1 || lost.complete()) return 11;
    AdaptiveCapture unverified(Profile::Unverified, 3, 1);
    add(unverified, 0x2aa, 0);
    add(unverified, 0x2ab, 1);
    add(unverified, 0x82aa, 2);
    add(unverified, 0x002, 3);
    if (!unverified.complete() || unverified.missing() != 1 ||
        unverified.accepted()[0].rawWord != 0x2ab ||
        unverified.accepted()[1].rawWord != 0x82aa ||
        unverified.accepted()[2].rawWord != 0x002) return 12;
    LinkQualityWindow quality;
    for (std::size_t i = 0; i < LinkQualityWindow::groupLimit - 1; ++i) quality.appendGroup(10, 10);
    if (quality.complete() || quality.continuousOutage()) return 13;
    quality.appendGroup(9, 10);
    if (!quality.complete() || !quality.mostlyMissing() || quality.continuousOutage()) return 14;
    for (std::size_t i = 0; i < LinkQualityWindow::groupLimit; ++i) quality.appendGroup(10, 10);
    if (!quality.continuousOutage()) return 15;
    quality.appendGroup(0, 10);
    if (quality.continuousOutage() || !quality.mostlyMissing()) return 16;
    LinkQualityWindow threshold;
    for (std::size_t i = 0; i < LinkQualityWindow::groupLimit; ++i) threshold.appendGroup(9, 10);
    if (!threshold.mostlyMissing()) return 17;
    threshold.appendGroup(8, 10);
    if (threshold.mostlyMissing()) return 18;
    return 0;
}
