#include "hardware/akip1160.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QSerialPort>
#include <QString>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace tu::hardware {
namespace {

std::runtime_error serialError(const std::string& prefix, const QString& detail)
{
    return std::runtime_error(prefix + ": " + detail.toUtf8().toStdString());
}

std::string fixed(double value)
{
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << std::fixed << std::setprecision(3) << value;
    return text.str();
}

std::string uppercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char item) { return static_cast<char>(std::toupper(item)); });
    return value;
}

} // namespace

class Akip1160::Serial final {
public:
    explicit Serial(AkipConfig config, bool keepSession)
        : config_(std::move(config)), keepSession_(keepSession) {}

    std::string exchange(const std::string& command, bool expectReply) const
    {
        QElapsedTimer exchangeClock;
        exchangeClock.start();
        std::unique_ptr<QSerialPort> temporary;
        try {
            if (!keepSession_ || !port_ || !port_->isOpen()) {
                auto opened = std::make_unique<QSerialPort>(QString::fromStdString(config_.portName));
                opened->setBaudRate(config_.baudRate);
                opened->setDataBits(QSerialPort::Data8);
                opened->setParity(QSerialPort::NoParity);
                opened->setStopBits(QSerialPort::OneStop);
                opened->setFlowControl(QSerialPort::NoFlowControl);
                if (!opened->open(QIODevice::ReadWrite))
                    throw serialError("AKIP-1160/6 COM open failed", opened->errorString());
                // Сохраняем обязательную паузу CH340 при реальном открытии.
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (!opened->clear(QSerialPort::AllDirections))
                    throw serialError("AKIP-1160/6 COM clear failed", opened->errorString());
                if (keepSession_) port_ = std::move(opened);
                else temporary = std::move(opened);
            }
            auto& port = keepSession_ ? *port_ : *temporary;
            if (keepSession_ && !port.clear(QSerialPort::Input))
                throw serialError("AKIP-1160/6 COM input clear failed", port.errorString());
            QByteArray wire = QByteArray::fromStdString(command);
            if (!wire.endsWith('\n')) wire.append('\n');
            if (port.write(wire) != wire.size())
                throw serialError("AKIP-1160/6 COM write failed", port.errorString());
            QElapsedTimer writeClock;
            writeClock.start();
            while (port.bytesToWrite() > 0) {
                const auto remaining = static_cast<int>(config_.timeoutMilliseconds)
                    - static_cast<int>(writeClock.elapsed());
                if (remaining <= 0 || !port.waitForBytesWritten(remaining))
                    throw serialError("AKIP-1160/6 COM write timeout", port.errorString());
            }
            if (!expectReply) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                return {};
            }
            QElapsedTimer timer;
            timer.start();
            QByteArray reply = port.readAll();
            while (!reply.contains('\n')) {
                const int remaining = static_cast<int>(config_.timeoutMilliseconds)
                    - static_cast<int>(timer.elapsed());
                if (remaining <= 0 || !port.waitForReadyRead(remaining)) break;
                reply += port.readAll();
            }
            const auto newline = reply.indexOf('\n');
            if (newline < 0)
                throw std::runtime_error("AKIP-1160/6 incomplete or missing SCPI reply");
            if (!reply.mid(newline + 1).trimmed().isEmpty())
                throw std::runtime_error("AKIP-1160/6 unexpected additional SCPI reply");
            reply.truncate(newline);
            if (reply.trimmed().isEmpty())
                throw std::runtime_error("AKIP-1160/6 empty SCPI reply");
            return reply.trimmed().toStdString();
        } catch (const std::exception& error) {
            // После нарушения обмена не переиспользуем открытый порт.
            port_.reset();
            throw std::runtime_error("АКИП: " + command + " (" +
                std::to_string(exchangeClock.elapsed()) + " мс): " + error.what());
        }
    }

    double number(const std::string& command, const char* valueName) const
    {
        std::string lastFailure;
        const unsigned attempts = keepSession_ ? 1u : 3u;
        for (unsigned attempt = 0; attempt < attempts; ++attempt) {
            try {
                const std::string reply = exchange(command, true);
                std::size_t parsed = 0;
                const double value = std::stod(reply, &parsed);
                if (parsed != reply.size() || !std::isfinite(value)) {
                    throw std::runtime_error(std::string("AKIP-1160/6 returned invalid ")
                        + valueName + ": " + reply);
                }
                return value;
            } catch (const std::exception& error) {
                lastFailure = error.what();
                port_.reset();
                if (attempt + 1 < attempts)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        throw std::runtime_error(lastFailure);
    }

    std::string identity() const { return exchange("*IDN?", true); }
    double voltageSetpoint() const { return number("VOLT?", "voltage setpoint"); }
    double overvoltageLimit() const { return number("VOLT:LIM?", "overvoltage limit"); }
    double currentSetpoint() const { return number("CURR?", "current setpoint"); }
    double overcurrentProtection() const { return number("CURR:LIM?", "overcurrent protection"); }
    double measuredVoltage() const { return number("MEAS:VOLT?", "measured voltage"); }
    double measuredCurrent() const { return number("MEAS:CURR?", "measured current"); }

    bool outputEnabled() const
    {
        std::string reply = exchange("OUTP?", true);
        reply = uppercase(std::move(reply));
        if (reply == "ON" || reply == "1") return true;
        if (reply == "OFF" || reply == "0") return false;
        throw std::runtime_error("AKIP-1160/6 returned invalid output state: " + reply);
    }

    void setVoltage(double volts) const { exchange("VOLT " + fixed(volts), false); }
    void setOvervoltageLimit(double volts) const { exchange("VOLT:LIM " + fixed(volts), false); }
    void setOvercurrentProtection(double amperes) const { exchange("CURR:LIM " + fixed(amperes), false); }
    void setCurrentLimit(double amperes) const { exchange("CURR " + fixed(amperes), false); }
    void setOutput(bool enabled) const { exchange(std::string("OUTP ") + (enabled ? "ON" : "OFF"), false); }

private:
    AkipConfig config_;
    bool keepSession_;
    mutable std::unique_ptr<QSerialPort> port_;
};

Akip1160::Akip1160(AkipConfig config, bool keepSession)
    : config_(std::move(config)), serial_(std::make_unique<Serial>(config_, keepSession))
{
    if (config_.portName.empty()) throw std::invalid_argument("AKIP-1160/6 COM port is empty");
    if (config_.baudRate <= 0) throw std::invalid_argument("AKIP-1160/6 baud rate is invalid");
    if (!config_.timeoutMilliseconds) throw std::invalid_argument("AKIP-1160/6 timeout is zero");
}

Akip1160::~Akip1160() = default;

bool matchesAkipIdentity(const std::string& identity, const AkipConfig& config)
{
    const auto fields = QByteArray::fromStdString(identity).split(',');
    return fields.size() >= 3
        && fields[1].trimmed().toUpper() == QByteArray::fromStdString(config.expectedIdentity).toUpper()
        && fields[2].trimmed().toStdString() == config.expectedSerial;
}

std::string Akip1160::probe() const
{
    const std::string identity = serial_->identity();
    if (!config_.expectedIdentity.empty()
        && uppercase(identity).find(uppercase(config_.expectedIdentity)) == std::string::npos) {
        throw std::runtime_error("На " + config_.portName
            + " идентифицирован не ожидаемый АКИП-1160/6: " + identity);
    }
    if (!config_.expectedSerial.empty() && !matchesAkipIdentity(identity, config_))
        throw std::runtime_error("Серийный номер АКИП не совпадает с профилем на " + config_.portName);
    return identity;
}

PowerState Akip1160::readState() const
{
    auto state = readOutput();
    state.voltageSetpointV = serial_->voltageSetpoint();
    state.overvoltageLimitV = serial_->overvoltageLimit();
    state.currentSetpointA = serial_->currentSetpoint();
    return state;
}

PowerState Akip1160::readOutput() const
{
    PowerState state;
    state.measuredVoltageV = serial_->measuredVoltage();
    state.measuredCurrentA = serial_->measuredCurrent();
    state.outputEnabled = serial_->outputEnabled();
    return state;
}

bool Akip1160::outputEnabled() const
{
    return serial_->outputEnabled();
}

double Akip1160::overcurrentProtection() const
{
    return serial_->overcurrentProtection();
}

void Akip1160::configureProtectionOff(double ovpVolts, double ocpAmperes)
{
    if (!std::isfinite(ovpVolts) || ovpVolts <= 0 || ovpVolts > config_.maximumVoltageV
        || !std::isfinite(ocpAmperes) || ocpAmperes < 0.005 || ocpAmperes > config_.maximumCurrentA)
        throw std::invalid_argument("АКИП: неверные уставки OVP/OCP в профиле");
    // Проверка идентичности и OFF перед записью. Не снимаем защиту и не
    // включаем выход из процедуры готовности.
    probe();
    if (serial_->outputEnabled())
        throw std::runtime_error("АКИП: изменение OVP/OCP запрещено при ON");
    voltageArmed_ = false;
    currentArmed_ = false;
    const double oldOvp = serial_->overvoltageLimit();
    const double oldOcp = serial_->overcurrentProtection();
    const auto near = [](double actual, double expected, double tolerance) {
        return std::isfinite(actual) && std::abs(actual - expected) <= tolerance;
    };
    if (!near(oldOvp, ovpVolts, config_.voltageSetpointToleranceV)) {
        if (serial_->outputEnabled()) throw std::runtime_error("АКИП: выход включился перед настройкой OVP");
        serial_->setOvervoltageLimit(ovpVolts);
    }
    if (!near(oldOcp, ocpAmperes, config_.currentSetpointToleranceA)) {
        if (serial_->outputEnabled()) throw std::runtime_error("АКИП: выход включился перед настройкой OCP");
        serial_->setOvercurrentProtection(ocpAmperes);
    }
    verifyNear(serial_->overvoltageLimit(), ovpVolts, config_.voltageSetpointToleranceV, "OVP");
    verifyNear(serial_->overcurrentProtection(), ocpAmperes, config_.currentSetpointToleranceA, "OCP");
    if (serial_->outputEnabled()) throw std::runtime_error("АКИП: после настройки защиты не подтверждён OFF");
}

void Akip1160::verifyNear(double actual, double expected, double tolerance,
                          const std::string& what) const
{
    if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
        throw std::runtime_error("АКИП не подтвердил " + what + ": задано "
            + std::to_string(expected) + ", прочитано " + std::to_string(actual));
    }
}

void Akip1160::setVoltage(double volts)
{
    if (!std::isfinite(volts) || volts < 0.0 || volts > config_.maximumVoltageV) {
        throw std::invalid_argument("Напряжение АКИП вне разрешённого профилем диапазона");
    }
    if (config_.overvoltageLimitV < volts
        || config_.overvoltageLimitV > config_.maximumVoltageV) {
        throw std::invalid_argument("OVP АКИП должен быть не ниже уставки и не выше предела профиля");
    }

    try {
        // АКИП/SPE может молча удержать VOLT на границе OVP, поэтому сначала
        // выставляем и проверяем OVP, затем саму уставку напряжения.
        serial_->setOvervoltageLimit(config_.overvoltageLimitV);
        verifyNear(serial_->overvoltageLimit(), config_.overvoltageLimitV,
                   config_.voltageSetpointToleranceV, "предел OVP");
        serial_->setVoltage(volts);
        verifyNear(serial_->voltageSetpoint(), volts,
                   config_.voltageSetpointToleranceV, "напряжение");
        voltageArmed_ = true;
    } catch (...) {
        safeOff();
        throw;
    }
}

void Akip1160::setCurrentLimit(double amperes)
{
    if (!std::isfinite(amperes) || amperes < 0.005 || amperes > config_.maximumCurrentA) {
        throw std::invalid_argument("Ограничение тока АКИП вне разрешённого профилем диапазона");
    }
    currentArmed_ = false;
    try {
        serial_->setCurrentLimit(amperes);
        // The write has no device acknowledgement. Allow a bounded interval
        // for the new setpoint to become visible without relaxing verification.
        constexpr unsigned readbackAttempts = 3;
        for (unsigned attempt = 0; attempt < readbackAttempts; ++attempt) {
            try {
                const double actual = serial_->currentSetpoint();
                if (actual <= 0.0)
                    throw std::runtime_error("АКИП: прочитана нулевая уставка тока при задании "
                        + std::to_string(amperes) + " А");
                verifyNear(actual, amperes, config_.currentSetpointToleranceA, "ограничение тока");
                currentArmed_ = true;
                return;
            } catch (const std::exception&) {
                if (attempt + 1 == readbackAttempts) throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        }
    } catch (...) {
        safeOff();
        throw;
    }
}

void Akip1160::confirmOutputOff()
{
    const unsigned attempts = std::max(1u, config_.outputConfirmAttempts);
    std::string lastFailure;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (config_.outputConfirmSettleMilliseconds) {
            std::this_thread::sleep_for(std::chrono::milliseconds(
                config_.outputConfirmSettleMilliseconds));
        }
        try {
            if (!serial_->outputEnabled()) return;
            lastFailure = "АКИП не подтвердил отключение выхода";
        } catch (const std::exception& error) {
            lastFailure = error.what();
        }
    }
    throw std::runtime_error(lastFailure.empty()
        ? "АКИП не подтвердил отключение выхода" : lastFailure);
}

void Akip1160::setOutput(bool enabled)
{
    if (!enabled) {
        serial_->setOutput(false);
        confirmOutputOff();
        voltageArmed_ = false;
        currentArmed_ = false;
        return;
    }
    if (!voltageArmed_ || !currentArmed_) {
        throw std::runtime_error(
            "Включение АКИП запрещено: текущий запуск должен сначала задать напряжение и ограничение тока");
    }
    try {
        serial_->setOutput(true);
        if (!serial_->outputEnabled())
            throw std::runtime_error("АКИП не подтвердил включение выхода");
    } catch (...) {
        safeOff();
        throw;
    }
}

void Akip1160::safeOff() noexcept
{
    try { serial_->setOutput(false); } catch (...) {}
    voltageArmed_ = false;
    currentArmed_ = false;
}

} // namespace tu::hardware
