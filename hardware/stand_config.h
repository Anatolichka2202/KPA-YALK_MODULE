#pragma once

#include <cstdint>
#include <string>

namespace tu::hardware {

struct AkipConfig {
    std::string portName;
    int baudRate = 115200;
    unsigned timeoutMilliseconds = 1200;
    std::string expectedIdentity = "AKIP-1160/6";
    double maximumVoltageV = 60.0;
    double overvoltageLimitV = 40.0;
    double maximumCurrentA = 10.0;
    double voltageSetpointToleranceV = 0.011;
    double currentProtectionToleranceA = 0.002;
    unsigned outputConfirmAttempts = 4;
    unsigned outputConfirmSettleMilliseconds = 150;
    std::string expectedSerial;
};

struct IsdConfig {
    std::string host;
    std::uint16_t port = 80;
    unsigned timeoutMilliseconds = 1500;
    unsigned serviceTimeoutMilliseconds = 10000;
    unsigned requestAttempts = 3;
    unsigned retryDelayMilliseconds = 100;
};

} // namespace tu::hardware
