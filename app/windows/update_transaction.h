#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>
#include <optional>
#include "release_manifest.h"

QUrl resolveBrpManifest(const QUrl& endpoint, bool api, const QString& channel);
std::optional<ReleaseManifest> queryBrpUpdate(const QString& package, const QUrl& manifest,
                                             const QByteArray& pin, const QString& channel);
void applyBrpUpdate(const QString& package, const QUrl& manifest, const QByteArray& pin, const QString& channel,
                    qint64 approvedSequence = 0);
void restoreBrpVersion(const QString& package, bool stable);
void repairBrpLaunchers(const QString& package);
QString brpUpdateStatus(const QString& package);
