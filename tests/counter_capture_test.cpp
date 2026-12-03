#include "orbita_stand/sample_source.h"
#include "procedures/counter_capture_recovery.h"

#include <iostream>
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
    for (const auto* error : {overrun, timeout, partial}) {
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
