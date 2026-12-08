#pragma once

#include <QString>
#include <QList>
#include <optional>

namespace brp::ui {

// Read-only identity matching. A candidate is never a confirmed assignment.
struct ObservedDeviceIdentity {
    QString port;
    QString model;
    QString serial;
};

struct ExpectedDeviceIdentity {
    QString model;
    QString serial;
};

struct IdentityCandidates {
    std::optional<ObservedDeviceIdentity> known;
    QList<ObservedDeviceIdentity> candidates;
    bool ambiguous = false;
};

inline bool sameDeviceModel(const QString& a, const QString& b)
{
    return !a.trimmed().isEmpty() && a.trimmed().compare(b.trimmed(), Qt::CaseInsensitive) == 0;
}

inline bool sameDeviceIdentity(const ObservedDeviceIdentity& observed, const ExpectedDeviceIdentity& expected)
{
    return sameDeviceModel(observed.model, expected.model)
        && !observed.serial.trimmed().isEmpty()
        && observed.serial.trimmed() == expected.serial.trimmed();
}

// Do not offer devices reserved by another role as replacement candidates.
// Duplicate ports or identities are ambiguous, not proof of assignment.
inline IdentityCandidates classifyDeviceCandidates(
    const ExpectedDeviceIdentity& expected,
    const QList<ExpectedDeviceIdentity>& reserved,
    const QList<ObservedDeviceIdentity>& observed)
{
    IdentityCandidates result;
    for (const auto& item : observed) {
        if (item.port.trimmed().isEmpty() || item.serial.trimmed().isEmpty()
            || !sameDeviceModel(item.model, expected.model)) continue;
        bool reservedElsewhere = false;
        for (const auto& other : reserved) {
            if (sameDeviceIdentity(item, other)) {
                reservedElsewhere = true;
                break;
            }
        }
        if (reservedElsewhere) {
            if (sameDeviceIdentity(item, expected)) result.ambiguous = true;
            continue;
        }
        int matchingIdentities = 0;
        int matchingPorts = 0;
        for (const auto& other : observed) {
            if (sameDeviceIdentity(other, {item.model, item.serial})) ++matchingIdentities;
            if (item.port.trimmed().compare(other.port.trimmed(), Qt::CaseInsensitive) == 0) ++matchingPorts;
        }
        if (matchingIdentities != 1 || matchingPorts != 1) {
            result.ambiguous = true;
            continue;
        }
        if (sameDeviceIdentity(item, expected)) result.known = item;
        else result.candidates.append(item);
    }
    if (result.ambiguous) {
        result.known.reset();
        result.candidates.clear();
    }
    return result;
}

} // namespace brp::ui
