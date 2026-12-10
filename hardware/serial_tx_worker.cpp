#include "serial_tx_worker.h"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QSerialPort>
#include <QTimer>

#include <exception>
#include <utility>

namespace tu::hardware {

SerialTxWorker::SerialTxWorker(QString portName, int baudRate, int intervalMs,
                               std::atomic_bool& stopRequested, PacketFactory nextPacket,
                               int maxRunMs)
    : portName_(std::move(portName)), baudRate_(baudRate), intervalMs_(intervalMs),
      maxRunMs_(maxRunMs), stopRequested_(stopRequested), nextPacket_(std::move(nextPacket))
{
    setObjectName(QStringLiteral("RS485 TX"));
}

SerialTxWorker::~SerialTxWorker()
{
    stopRequested_.store(true);
    wait();
}

QString SerialTxWorker::lastError() const
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    return error_;
}

void SerialTxWorker::setError(QString error)
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    error_ = std::move(error);
}

void SerialTxWorker::run()
{
    if (stopRequested_.load()) return;
    try {
        QSerialPort port;
        port.setPortName(portName_);
        if (!port.setBaudRate(baudRate_) || !port.setDataBits(QSerialPort::Data8)
            || !port.setParity(QSerialPort::NoParity) || !port.setStopBits(QSerialPort::OneStop)
            || !port.setFlowControl(QSerialPort::NoFlowControl)
            || !port.open(QIODevice::WriteOnly)) {
            setError(QStringLiteral("Ошибка открытия COM-порта %1: %2 (QSerialPort error %3)")
                         .arg(portName_, port.errorString())
                         .arg(static_cast<int>(port.error())));
            return;
        }

        QEventLoop loop;
        QElapsedTimer duration;
        duration.start();
        QTimer timer;
        timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
            if (stopRequested_.load()) {
                loop.quit();
                return;
            }
            // Safety limit belongs to the TX thread, not the GUI refresh loop.
            if (maxRunMs_ > 0 && duration.elapsed() >= maxRunMs_) {
                setError(QStringLiteral("RS-485: превышен предел времени передачи (%1 мс)").arg(maxRunMs_));
                loop.quit();
                return;
            }
            if (port.error() != QSerialPort::NoError) {
                setError(QStringLiteral("Ошибка COM-порта: %1").arg(port.errorString()));
                loop.quit();
                return;
            }
            // Не накапливаем порции, пока предыдущая ещё в очереди Qt.
            if (port.bytesToWrite()) return;
            try {
                const auto packet = nextPacket_();
                if (stopRequested_.load()) {
                    loop.quit();
                    return;
                }
                // Empty packet is the finite producer's end-of-stream marker.
                // bytesToWrite() was checked above; do not discard normal TX.
                if (packet.isEmpty()) {
                    loop.quit();
                    return;
                }
                if (port.write(packet) != packet.size()) {
                    setError(QStringLiteral("Не удалось записать всю порцию в COM-порт: %1")
                                 .arg(port.errorString()));
                    loop.quit();
                }
            } catch (const std::exception& e) {
                setError(QStringLiteral("Ошибка формирования TX: %1").arg(QString::fromUtf8(e.what())));
                loop.quit();
            } catch (...) {
                setError(QStringLiteral("Неизвестная ошибка формирования TX"));
                loop.quit();
            }
        });
        if (!stopRequested_.load()) {
            timer.start(intervalMs_);
            loop.exec();
        }
        timer.stop();
        if (stopRequested_.load() || !lastError().isEmpty())
            port.clear(QSerialPort::Output);
        port.close();
    } catch (const std::exception& e) {
        setError(QStringLiteral("Ошибка потока COM: %1").arg(QString::fromUtf8(e.what())));
    } catch (...) {
        setError(QStringLiteral("Неизвестная ошибка потока COM"));
    }
}

} // namespace tu::hardware
