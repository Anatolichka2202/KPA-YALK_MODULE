#pragma once

#include "model/run_types.h"
#include "hardware/stand_config.h"

#include <QFileInfoList>
#include <QJsonObject>
#include <QString>
#include <optional>

// Durable pre-report snapshot. Every run has its own immutable identifier;
// a crash must not erase completed measurements.
QString writeTuCheckpoint(const tu::ScenarioRunResult& result);
QFileInfoList listTuCheckpoints();
QJsonObject readTuCheckpoint(const QString& path);

// Маркер пишется до управления выходом, переживает остановку процесса
// и удаляется после подтверждения OFF.
void rememberPendingPowerOff(const tu::hardware::AkipConfig& supply);
std::optional<tu::hardware::AkipConfig> readPendingPowerOff();
void clearPendingPowerOff();
QString brpPowerLockPath();

QString writeTuReport(const tu::ScenarioRunResult& result, const QString& operatorName);
