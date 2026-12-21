#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace tu::hardware {

struct Mb2620DeviceInfo {
    int index = -1;
    QString boardName;
    QString serialNumber;
    QString busName;
    QString firmwareVersion;
    bool busy = false;
    bool supportsBusController = false;
};

struct Mb2620MessageRequest {
    int remoteTerminal = -1;      // 0..30; 31 is broadcast and is not accepted here.
    int subaddress = 0;          // 1..30; 0 and 31 are mode-code fields.
    QVector<quint16> dataWords;  // 1..32 words.
    bool channelA = false;
};

struct Mb2620FrameMessage {
    Mb2620MessageRequest request;
    quint16 intervalUs = 0;
};

struct Mb2620TraceRecord {
    bool completed = false;
    bool success = false;
    quint16 blockStatusWord = 0;
    quint16 remoteTerminalStatusWord = 0;
    quint16 timeTag = 0;
    QVector<quint16> transmittedWords;
    QString resultText;
};

class Mb2620Controller final {
public:
    Mb2620Controller();
    ~Mb2620Controller();

    Mb2620Controller(const Mb2620Controller&) = delete;
    Mb2620Controller& operator=(const Mb2620Controller&) = delete;

    static bool isValidRequest(const Mb2620MessageRequest& request, QString* reason = nullptr);

    bool enumerateDevices(QVector<Mb2620DeviceInfo>* devices, QString* error = nullptr);
    bool open(int deviceIndex, QString* error = nullptr);
    bool openSerial(const QString& serial, QString* error);
    bool isOpen() const;
    QString deviceDescription() const;
    QString firmwareVersion() const;

    bool sendOnce(const Mb2620MessageRequest& request,
                  Mb2620TraceRecord* trace,
                  int timeoutMs = 1500,
                  QString* error = nullptr);
    bool transmitFrame(const QVector<Mb2620FrameMessage>& messages, int timeoutMs,
                       const std::atomic_bool& stop, const std::function<void()>& started,
                       QString* error);

    void close() noexcept;

private:
    bool openDevice(int deviceIndex, const QString& serial, QString* error);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tu::hardware
