#pragma once

#include "hardware/visa_instrument.h"

#include <mutex>

namespace tu::hardware {

// Тот же DC-запрос В7-78/1 через VISA, что в поставке tu-minimal-clean.
struct V7Config {
    VisaConfig visa;
    std::string dcVoltageCommand;
};

class V7Session final
{
public:
    explicit V7Session(const V7Config& config);

    const std::string& resourceName() const;
    void prepare();
    double readVoltage();

private:
    // Захватываем владение до viOpen и освобождаем после деструктора VISA.
    // Другой опрос не может открыть В7 или очистить обмен посреди точки.
    std::unique_lock<std::mutex> ownership_;
    VisaInstrument instrument_;
    std::string voltageCommand_;
};

double readV7Voltage(const V7Config& config);

} // namespace tu::hardware
