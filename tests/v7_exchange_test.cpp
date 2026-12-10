#include "hardware/v7_exchange.h"

#include <iostream>
#include <stdexcept>
#include <string>

using tu::hardware::readV7Exchange;
using tu::hardware::canRetryV7Point;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

int main()
{
    try {
        bool dirty = false;
        std::string calls;
        const auto clear = [&] { calls += 'C'; };
        require(readV7Exchange(dirty, clear, [&] { calls += 'R'; return 20.0; }) == 20.0,
                "normal read failed");
        require(!dirty && calls == "R", "normal read unexpectedly cleared");
        bool timeoutThrown = false;
        try {
            readV7Exchange(dirty, clear, [&]() -> double {
                calls += 'T';
                throw std::runtime_error("timeout");
            });
        } catch (const std::runtime_error& error) {
            timeoutThrown = std::string(error.what()) == "timeout";
        }
        require(timeoutThrown, "expected transport timeout was not propagated");
        require(dirty && calls == "RT", "failed query not marked dirty");
        bool readCalled = false, clearFailed = false;
        try {
            readV7Exchange(dirty, [] { throw std::runtime_error("clear failed"); },
                           [&] { readCalled = true; return 0.0; });
        } catch (const std::runtime_error&) { clearFailed = true; }
        require(clearFailed && dirty && !readCalled, "read attempted after failed clear");
        require(readV7Exchange(dirty, clear, [&] { calls += 'R'; return 21.0; }) == 21.0,
                "recovery failed");
        require(!dirty && calls == "RTCR", "recovery did not clear before fresh query");
        require(canRetryV7Point(true, false, false, false, true), "first failure not recoverable");
        require(!canRetryV7Point(false, false, false, false, true), "non-meter fault retried");
        require(!canRetryV7Point(true, true, false, false, true), "unknown OFF retried");
        require(!canRetryV7Point(true, false, true, false, true), "second retry allowed");
        require(!canRetryV7Point(true, false, false, true, true), "cancelled point retried");
        require(!canRetryV7Point(true, false, false, false, false), "failed capture retried");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
