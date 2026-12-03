#pragma once

#include "hardware/visa_instrument.h"

namespace tu::hardware {

// Тот же DC-запрос В7-78/1 через VISA, что в поставке tu-minimal-clean.
struct V7Config {
    VisaConfig visa;
    std::string dcVoltageCommand;
};

// Reuse an already opened VISA session for a series of readings.
void prepareV7Session(VisaInstrument& instrument);
double readV7Voltage(VisaInstrument& instrument, const std::string& command);
double readV7Voltage(const V7Config& config);

} // namespace tu::hardware
