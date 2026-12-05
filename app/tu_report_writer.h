#pragma once

#include "model/run_types.h"
#include "hardware/stand_config.h"

#include <QFileInfoList>
#include <QJsonObject>
#include <QString>
#include <optional>
#include <vector>

// Текстовый протокол обновляется в ходе ТУ. JSON для просмотра истории ведётся в инженерной сборке.
void writeTuProgress(const tu::ScenarioRunResult& result);
#if BRP_ENABLE_MANUAL_TESTS
QFileInfoList listTuCheckpoints();
QJsonObject readTuCheckpoint(const QString& path);
#endif

// Маркер пишется до управления выходом, переживает остановку процесса
// и удаляется после подтверждения OFF.
struct PendingIsdRoute {
    QString host;
    unsigned signalRelay;
    unsigned returnRelay;
    unsigned sourceBusRelay = 0;
    unsigned targetBusRelay = 0;
};

struct PendingPowerOff {
    tu::hardware::AkipConfig supply;
    std::optional<PendingIsdRoute> route;
};

void rememberPendingPowerOff(const tu::hardware::AkipConfig& supply,
                             std::optional<PendingIsdRoute> route = std::nullopt);
std::optional<PendingPowerOff> readPendingPowerOff();
std::vector<PendingPowerOff> readPendingPowerOffs();
void clearPendingPowerOff(const tu::hardware::AkipConfig& supply);
QString brpPowerLockPath();

QString writeTuReport(const tu::ScenarioRunResult& result, const QString& operatorName);
