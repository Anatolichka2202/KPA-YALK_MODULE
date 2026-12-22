#pragma once

#include <QByteArray>
#include <QString>

struct ReleaseManifest {
    QString channel;
    QString flavor;
    QString version;
    QString revision;
    QString baseStableRevision;
    QString archive;
    QByteArray sha256;
    qint64 size = 0;
    qint64 sequence = 0;
};

ReleaseManifest verifyReleaseManifest(const QByteArray& manifest, const QByteArray& signature,
                                      const QByteArray& certificatePin, const QString& channel,
                                      const QString& flavor, qint64 previousSequence, int dataSchema);
void verifyReleaseArchive(const QString& path, const ReleaseManifest& release);
QByteArray readReleaseFile(const QString& path, qint64 limit);
