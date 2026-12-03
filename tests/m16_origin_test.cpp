#include "miltech/orbita_sample_simulator.h"
#include "orbita.h"
#include "orbita_stand/sample_source.h"

#include <QCoreApplication>

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    using namespace std::chrono_literals;
    try {
        orbita::Orbita decoder(orbita::Informativity::M16);
        auto source = miltech::integration::createOrbitaSampleSimulator([](std::size_t word) {
            return static_cast<uint16_t>((word % 1024) << 1);
        });
        if (!source->open()) throw std::runtime_error("M16 simulator did not open");

        std::atomic<uint64_t> supplied{0};
        std::atomic_bool seenOld{false}, seenFresh{false}, invalid{false};
        constexpr uint64_t fence = 4000000;
        uint64_t last = 0;
        unsigned regularGroups = 0, originGroups = 0;
        decoder.setGroupCallback([&](const auto&, int, int) { ++regularGroups; });
        decoder.setGroupOriginCallback([&](const auto& words, int, int, std::optional<uint64_t> origin) {
            ++originGroups;
            if (regularGroups != originGroups || words.size() != 2048) invalid = true;
            if (!origin) return; // незавершённый flush не является свежей группой
            if (*origin < last || *origin >= supplied.load()) invalid = true;
            last = *origin;
            if (*origin < fence) seenOld = true;
            else seenFresh = true;
        });
        source->setSamplesCallback([&](std::vector<int16_t> samples) {
            supplied.fetch_add(samples.size());
            decoder.pushSamples(std::move(samples));
        });
        decoder.start();
        const bool started = source->start();
        const auto deadline = std::chrono::steady_clock::now() + 12s;
        while (started && !invalid && !(seenOld && seenFresh)
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        source->stop();
        decoder.stopDiscardPending();
        if (!started || invalid || !seenOld || !seenFresh)
            throw std::runtime_error("M16 origin callback did not distinguish old and fresh sample positions");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
