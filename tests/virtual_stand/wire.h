#pragma once

#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpSocket>
#include <stdexcept>

namespace virtual_stand {

inline QByteArray exchange(const QByteArray& request, int timeout = 1000)
{
    bool valid = false;
    const int port = qEnvironmentVariableIntValue("BRP_VIRTUAL_DEVICE_PORT", &valid);
    if (!valid || port < 1 || port > 65535)
        throw std::runtime_error("Virtual device endpoint is unavailable");
    QElapsedTimer clock;
    clock.start();
    const auto remaining = [&] { return qMax(0, timeout - int(clock.elapsed())); };
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, quint16(port));
    if (!socket.waitForConnected(remaining()))
        throw std::runtime_error("Virtual device connection failed");
    const QByteArray wire = request + '\n';
    if (socket.write(wire) != wire.size())
        throw std::runtime_error("Virtual device write failed");
    while (socket.bytesToWrite() && socket.waitForBytesWritten(remaining())) {}
    QByteArray reply = socket.readAll();
    while (!reply.contains('\n') && remaining() && socket.waitForReadyRead(remaining()))
        reply += socket.readAll();
    if (!reply.endsWith('\n') || reply.count('\n') != 1)
        throw std::runtime_error("Incomplete virtual device reply");
    return reply.chopped(1);
}

} // namespace virtual_stand
