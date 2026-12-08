#pragma once

#include <QByteArray>
#include <QString>
#include <QThread>

#include <atomic>
#include <functional>
#include <mutex>

namespace tu::hardware {

// Одноразовый TX worker. QSerialPort и таймер создаются, используются и
// уничтожаются исключительно в run(), в собственном потоке с event loop.
// stopRequested живёт до завершения worker; его можно выставить из любого потока.
class SerialTxWorker final : public QThread {
public:
    using PacketFactory = std::function<QByteArray()>;

    SerialTxWorker(QString portName, int baudRate, int intervalMs,
                   std::atomic_bool& stopRequested, PacketFactory nextPacket,
                   int maxRunMs = 0);
    ~SerialTxWorker() override;

    QString lastError() const;

protected:
    void run() override;

private:
    void setError(QString error);

    QString portName_;
    int baudRate_;
    int intervalMs_;
    int maxRunMs_;
    std::atomic_bool& stopRequested_;
    PacketFactory nextPacket_;
    mutable std::mutex errorMutex_;
    QString error_;
};

} // namespace tu::hardware
