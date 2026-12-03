#include "hardware/v7_meter.h"
#include "hardware/v7_exchange.h"

#include <cmath>
#include <map>
#include <mutex>
#include <stdexcept>

namespace tu::hardware {
namespace {
// Один последовательный обмен на В7. После неуспешного запроса нельзя
// принимать следующий ответ, пока прибор не подтвердил очистку обмена.
std::mutex exchangeMutex;
std::map<std::string, bool> needsClear;
}

void prepareV7Session(VisaInstrument& instrument)
{
    std::lock_guard<std::mutex> lock(exchangeMutex);
    auto& dirty = needsClear[instrument.resourceName()];
    if (dirty) {
        instrument.clear();
        dirty = false;
    }
}

double readV7Voltage(VisaInstrument& instrument, const std::string& command)
{
    std::lock_guard<std::mutex> lock(exchangeMutex);
    auto& dirty = needsClear[instrument.resourceName()];
    return readV7Exchange(dirty, [&] { instrument.clear(); }, [&] {
        const auto response = instrument.query(command);
        std::size_t parsed = 0;
        const double result = std::stod(response, &parsed);
        if (response.find_first_not_of(" \t\r\n", parsed) != std::string::npos
            || !std::isfinite(result) || std::abs(result) >= 1e30)
            throw std::runtime_error("В7 вернул ошибку диапазона или некорректное напряжение");
        return result;
    });
}

double readV7Voltage(const V7Config& config)
{
    auto retry = config;
    std::string firstFailure;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        try {
            VisaInstrument instrument(retry.visa);
            // Повтор адресуется тому же прибору, а не другому совпадению маски.
            retry.visa.resources = {instrument.resourceName()};
            return readV7Voltage(instrument, retry.dcVoltageCommand);
        } catch (const std::exception& error) {
            if (attempt)
                throw std::runtime_error("В7: первый отказ: " + firstFailure
                    + "; повтор после восстановления: " + error.what());
            firstFailure = error.what();
        }
    }
    throw std::runtime_error("В7: недоступен");
}

} // namespace tu::hardware
