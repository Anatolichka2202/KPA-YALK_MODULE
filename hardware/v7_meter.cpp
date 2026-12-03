#include "hardware/v7_meter.h"

#include <cmath>
#include <stdexcept>

namespace tu::hardware {

double readV7Voltage(VisaInstrument& instrument, const std::string& command)
{
    const auto response = instrument.query(command);
    std::size_t parsed = 0;
    const double result = std::stod(response, &parsed);
    if (response.find_first_not_of(" \t\r\n", parsed) != std::string::npos
        || !std::isfinite(result) || std::abs(result) >= 1e30)
        throw std::runtime_error("В7 вернул ошибку диапазона или некорректное напряжение");
    return result;
}

double readV7Voltage(const V7Config& config)
{
    VisaInstrument instrument(config.visa);
    return readV7Voltage(instrument, config.dcVoltageCommand);
}

} // namespace tu::hardware
