#pragma once

#include "tu/hardware/mb2620_controller.h"

#include <QByteArray>
#include <QString>

namespace tu::hardware {

// Versioned, operator-authored one-shot profile. It deliberately contains no
// repetition period or implicit Orbita command mapping.
struct Mb2620MessageProfile {
    QString name;
    Mb2620MessageRequest request;

    bool isValid(QString* reason = nullptr) const;
    bool toJson(QByteArray* json, QString* error = nullptr) const;
    static bool fromJson(const QByteArray& json,
                         Mb2620MessageProfile* profile,
                         QString* error = nullptr);
};

struct Mb2620CounterProfile {
    QString serial;
    QVector<Mb2620FrameMessage> messages;

    std::vector<uint16_t> words() const;
};

} // namespace tu::hardware
