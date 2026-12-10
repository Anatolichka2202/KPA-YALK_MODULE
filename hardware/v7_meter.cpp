#include "hardware/v7_meter.h"
#include "hardware/v7_exchange.h"

#include <cmath>
#include <map>
#include <stdexcept>

namespace tu::hardware {
namespace {
std::mutex sessionMutex;
// Неуспешный обмен остаётся отмеченным и после закрытия сессии.
std::map<std::string, bool> needsClear;

std::unique_lock<std::mutex> acquireSession()
{
    std::unique_lock<std::mutex> lock(sessionMutex, std::try_to_lock);
    if (!lock.owns_lock())
        throw std::runtime_error("В7: прибор занят другим сеансом");
    return lock;
}
}

V7Session::V7Session(const V7Config& config)
    : ownership_(acquireSession()), instrument_(config.visa), voltageCommand_(config.dcVoltageCommand)
{
}

const std::string& V7Session::resourceName() const
{
    return instrument_.resourceName();
}

void V7Session::prepare()
{
    auto& dirty = needsClear[resourceName()];
    if (dirty) {
        instrument_.clear();
        dirty = false;
    }
}

double V7Session::readVoltage()
{
    auto& dirty = needsClear[resourceName()];
    return readV7Exchange(dirty, [&] { instrument_.clear(); }, [&] {
        const auto response = instrument_.query(voltageCommand_);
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
            V7Session session(retry);
            // Повтор адресуется тому же прибору, а не другому совпадению маски.
            retry.visa.exactResource = session.resourceName();
            return session.readVoltage();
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
