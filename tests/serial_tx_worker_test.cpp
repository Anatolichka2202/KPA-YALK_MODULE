#include "hardware/serial_tx_worker.h"
#include "frame_checks.h"

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QThread>
#include <QSerialPort>
#include <algorithm>

#include <atomic>
#include <iostream>
#include <stdexcept>

#ifdef Q_OS_LINUX
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#endif

using tu::hardware::SerialTxWorker;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir directory;
        require(directory.isValid(), "temporary directory unavailable");
        const auto missingPort = directory.filePath(QStringLiteral("nonexistent-serial-port"));
        std::atomic_bool stop{false};
        std::atomic_int packets{0};
        const auto factory = [&] {
            ++packets;
            return QByteArray("abc");
        };
        {
            SerialTxWorker worker(missingPort, 500000, 10, stop, factory);
            worker.start();
            require(worker.wait(3000), "invalid-port worker did not finish");
            require(worker.lastError().contains(missingPort)
                    && worker.lastError().contains(QStringLiteral("QSerialPort error")),
                    "COM open failure did not identify the port and Qt error code");
            require(packets.load() == 0, "packet generated after open failure");
        }
        stop.store(true);
        {
            SerialTxWorker worker(missingPort, 500000, 10, stop, factory);
            worker.start();
            require(worker.wait(3000), "pre-cancelled worker did not finish");
            require(worker.lastError().isEmpty() && packets.load() == 0,
                    "pre-cancelled worker attempted I/O");
        }
#ifdef Q_OS_LINUX
        // Псевдотерминал: проверяем реальный путь QSerialPort без стенда.
        const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        require(master >= 0, "cannot create PTY");
        struct FdGuard { int fd; ~FdGuard() { close(fd); } } guard{master};
        require(grantpt(master) == 0 && unlockpt(master) == 0, "cannot unlock PTY");
        const char* slave = ptsname(master);
        require(slave != nullptr, "cannot resolve PTY");
        stop.store(false);
        std::atomic_bool offGui{false};
        SerialTxWorker worker(QString::fromLocal8Bit(slave), 500000, 10, stop, [&] {
            offGui.store(QThread::currentThread() != app.thread());
            ++packets;
            return QByteArray("abc");
        });
        worker.start();
        QElapsedTimer clock;
        clock.start();
        QByteArray received;
        while (clock.elapsed() < 3000 && received.size() < 3 && !worker.isFinished()) {
            char buffer[128];
            const auto n = read(master, buffer, sizeof(buffer));
            if (n > 0) received.append(buffer, static_cast<qsizetype>(n));
            QThread::msleep(5);
        }
        stop.store(true);
        require(worker.wait(3000), "TX worker did not stop");
        require(worker.lastError().isEmpty(), "PTY TX failed");
        require(received.startsWith("abc"), "PTY did not receive generated packet");
        require(offGui.load(), "packet generation ran in GUI thread");
        const auto completed = packets.load();
        QThread::msleep(30);
        require(packets.load() == completed, "packets generated after worker completion");

        // Finite producer: normal completion must not need a stop signal.
        stop.store(false);
        unsigned remaining = 17;
        SerialTxWorker finite(QString::fromLocal8Bit(slave), 500000, 10, stop, [&] {
            if (!remaining) return QByteArray{};
            --remaining;
            return QByteArray("xyz");
        }, 2000);
        finite.start();
        require(finite.wait(3000), "finite TX did not close");
        require(!stop.load() && remaining == 0 && finite.lastError().isEmpty(),
                "finite TX did not complete normally");
        QByteArray finiteReceived;
        char finiteBuffer[256];
        for (;;) {
            const auto n = read(master, finiteBuffer, sizeof(finiteBuffer));
            if (n <= 0) break;
            finiteReceived.append(finiteBuffer, static_cast<qsizetype>(n));
        }
        require(finiteReceived.count("xyz") == 17, "finite TX lost or duplicated packets");

        // Model a slow receiver with a deliberately tiny software FIFO.
        // The sender must still stop at the exact burst boundary.
        stop.store(false);
        miltech::brp::CounterBurst counterBurst;
        SerialTxWorker burst(QString::fromLocal8Bit(slave), 500000, 10, stop, [&] {
            const auto bytes = counterBurst.next(128);
            if (bytes.empty()) return QByteArray{};
            return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                              static_cast<qsizetype>(bytes.size()));
        }, 3000);
        burst.start();
        QByteArray wire;
        unsigned fifoUsed = 0, dropped = 0;
        QElapsedTimer burstClock;
        burstClock.start();
        while (burstClock.elapsed() < 4000) {
            char buffer[256];
            const auto n = read(master, buffer, sizeof(buffer));
            if (n > 0) {
                wire.append(buffer, static_cast<qsizetype>(n));
                for (int i = 0; i < n; ++i) {
                    if (fifoUsed == 64) ++dropped;
                    else ++fifoUsed;
                }
                fifoUsed -= std::min(fifoUsed, 8u);
            } else if (burst.isFinished()) break;
            QThread::msleep(20);
        }
        require(burst.wait(1000), "burst did not release COM");
        require(burst.lastError().isEmpty() && !stop.load(), "burst required cancellation");
        require(dropped > 0, "slow receiver did not simulate FIFO overflow");
        require(wire.size() == 4098, "wrong finite burst length");
        for (unsigned i = 0; i < 2049; ++i) {
            const unsigned value = i % 1024;
            require(static_cast<unsigned char>(wire.at(2*i)) == (0x40 | (value & 31))
                && static_cast<unsigned char>(wire.at(2*i+1)) == (0x80 | (value >> 5)),
                "wrong counter sequence");
        }
        QSerialPort reopened;
        reopened.setPortName(QString::fromLocal8Bit(slave));
        require(reopened.open(QIODevice::WriteOnly), "COM remained locked after burst");
        reopened.close();

        // An unresponsive UI or missing decoded reply must never leave TX endless.
        stop.store(false);
        std::atomic_int limitedPackets{0};
        SerialTxWorker limited(QString::fromLocal8Bit(slave), 500000, 10, stop, [&] {
            ++limitedPackets;
            return QByteArray("abc");
        }, 120);
        limited.start();
        require(limited.wait(3000), "TX safety deadline did not stop the worker");
        require(!stop.load() && limitedPackets.load() > 0,
                "deadline test did not exercise autonomous active transmission");
        require(limited.lastError().contains(QStringLiteral("превышен предел времени")),
                "TX safety deadline reason was lost");
        const auto expiredCount = limitedPackets.load();
        QThread::msleep(30);
        require(limitedPackets.load() == expiredCount, "packets continued after deadline");
#endif
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
