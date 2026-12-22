#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>

void applyBrpUpdate(const QString& package, const QUrl& manifest, const QByteArray& pin, const QString& channel);
void restoreBrpVersion(const QString& package, bool stable);
QString brpUpdateStatus(const QString& package);
