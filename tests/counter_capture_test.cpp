#include "orbita_stand/sample_source.h"
#include "procedures/counter_capture_recovery.h"
#include "hardware/capture_freshness.h"
#include "orbita/orbita_core/group_sample_origin.h"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

using miltech::brp::CounterCaptureRecovery;

constexpr auto overrun = "E2010: ADC buffer overrun";
constexpr auto timeout = "E2010: data wait timeout";
constexpr auto partial = "E2010: incomplete or invalid ADC read";

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void checkSingleRetry()
{
    for (const auto* error : {overrun, "E2010: ADC buffer overrun; completed_words=1048576", timeout, partial}) {
        CounterCaptureRecovery retry;
        require(retry.schedule(error, true, false, false), "recoverable failure did not arm retry");
        require(retry.pending(), "capture reopened without waiting for stop");
        require(!retry.schedule(error, true, false, false), "duplicate retry while stopping");
        require(retry.completeStop(true), "confirmed stop did not allow retry");
        require(!retry.completeStop(true), "same stop completion allowed a second retry");
        require(!retry.schedule(error, true, false, false), "second capture failure allowed retry");
    }
}

void checkDeniedRetry()
{
    CounterCaptureRecovery retry;
    require(!retry.completeStop(true), "stop completion without a pending retry started capture");
    require(!retry.schedule("E2010: GET_DATA_STATE failed", true, false, false), "unknown fault armed retry");
    require(!retry.schedule(overrun, false, false, false), "stand activity armed retry");
    require(!retry.schedule(overrun, true, true, false), "measurement armed retry");
    require(!retry.schedule(overrun, true, false, true), "confirmed counter values armed retry");
    require(retry.schedule(overrun, true, false, false), "retry was not armed before cancellation");
    retry.cancel();
    require(!retry.completeStop(true), "cancelled retry reopened capture");

    retry = {};
    require(retry.schedule(overrun, true, false, false), "retry was not armed before stop failure");
    require(!retry.completeStop(false), "failed stop reopened capture");
    require(!retry.schedule(overrun, true, false, false), "failed stop left retry available");
}

void checkFreshness()
{
    using orbita::stand::continuousCaptureFence;
    using orbita::stand::firstFreshGroupTimedOut;
    require(!firstFreshGroupTimedOut(2999, std::nullopt) && firstFreshGroupTimedOut(3000, std::nullopt),
            "missing origin changed initial capture timeout");
    require(!firstFreshGroupTimedOut(3000, 2800) && !firstFreshGroupTimedOut(5999, 5800),
            "progress in the decoder backlog did not preserve fresh capture");
    require(firstFreshGroupTimedOut(3550, 2800) && firstFreshGroupTimedOut(6000, 5999),
            "stalled or permanently backlogged stream escaped the capture limit");
    constexpr std::size_t batch = 1048576;
    const auto fence = continuousCaptureFence(batch * 2, batch, 4);
    require(fence && *fence == batch * 11, "fence does not include pending I/O and FIFO");
    constexpr std::uint64_t longRun = 4'668'260'352;
    require(continuousCaptureFence(longRun, batch, 4) == longRun + batch * 9,
            "the barrier distance grew with acquisition duration");
    require(!continuousCaptureFence(0, 0, 4), "invalid batch capacity accepted");
    require(!continuousCaptureFence(0, batch, 0), "invalid read depth accepted");
    require(!continuousCaptureFence((std::numeric_limits<std::uint64_t>::max)(), batch, 4),
            "overflow of the sample position accepted");
    orbita::GroupSampleOrigin origin;
    origin.append(0, 100, 0);
    require(origin.finishGroup(80) == 0, "first group origin wrong");
    origin.append(100, 200, 1000);
    require(origin.finishGroup(130) == 0, "straddling group marked fresh");
    require(origin.finishGroup(190) == 1000, "complete new group rejected");
    origin.append(200, 300, 1800);
    require(origin.finishGroup(220) == 1000, "old tail marked fresh");
    require(origin.finishGroup(280) == 1800, "fresh group origin lost");
    require(!origin.finishGroup(310), "untracked flush accepted");
    origin.reset();
    require(!origin.finishGroup(10), "previous session origin retained");
}

void checkFifoConfig()
{
    using orbita::stand::createE2010SampleSource;
    require(!createE2010SampleSource({})->isOpen(), "default config opened a device in the constructor");
    for (const auto* value : {"0", "500"}) {
        require(!createE2010SampleSource({{"fifo_poll_ms", value}})->isOpen(),
                "configured FIFO interval opened a device in the constructor");
    }
    for (const auto* value : {"", "-1", "500ms", "500.5", "999999999999999"}) {
        bool rejected = false;
        try {
            createE2010SampleSource({{"fifo_poll_ms", value}});
        } catch (const std::logic_error&) {
            rejected = true;
        }
        require(rejected, "invalid FIFO interval was accepted");
    }
}

void checkBufferConfig()
{
    using orbita::stand::createE2010SampleSource;
    for (const auto* value : {"1", "1048576"})
        require(!createE2010SampleSource({{"buffer_words", value}})->isOpen(),
                "configured buffer opened a device in the constructor");
    for (const auto* value : {"0", "-1", "256bytes", "1048577"}) {
        bool rejected = false;
        try {
            createE2010SampleSource({{"buffer_words", value}});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "invalid acquisition buffer size was accepted");
    }
}

} // namespace

int main()
{
    try {
        checkFreshness();
        checkSingleRetry();
        checkDeniedRetry();
        checkFifoConfig();
        checkBufferConfig();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
