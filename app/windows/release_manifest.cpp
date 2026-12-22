#include "release_manifest.h"

#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <memory>
#include <stdexcept>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define CRYPT_VERIFY_MESSAGE_PARA_HAS_EXTRA_FIELDS
#include <windows.h>
#include <wincrypt.h>

QByteArray readReleaseFile(const QString& path, qint64 limit)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() < 1 || file.size() > limit)
        throw std::runtime_error("Missing or invalid file size: " + path.toStdString());
    const auto data = file.read(limit + 1);
    if (file.error() != QFileDevice::NoError || data.size() > limit)
        throw std::runtime_error("Cannot read: " + path.toStdString());
    return data;
}

namespace {
bool matches(const QString& value, const char* pattern)
{
    return QRegularExpression(QString::fromLatin1(pattern)).match(value).hasMatch();
}

void verifyCms(const QByteArray& manifest, const QByteArray& signature, const QByteArray& pin)
{
    if (pin.size() != 32) throw std::runtime_error("A trusted SHA-256 publisher pin is required.");
    CRYPT_VERIFY_MESSAGE_PARA parameters{};
    parameters.cbSize = sizeof(parameters);
    parameters.dwMsgAndCertEncodingType = X509_ASN_ENCODING | PKCS_7_ASN_ENCODING;
    char policy[] = szOID_CERT_STRONG_SIGN_OS_CURRENT;
    CERT_STRONG_SIGN_PARA strong{};
    strong.cbSize = sizeof(strong);
    strong.dwInfoChoice = CERT_STRONG_SIGN_OID_INFO_CHOICE;
    strong.pszOID = policy;
    parameters.pStrongSignPara = &strong;
    const BYTE* content = reinterpret_cast<const BYTE*>(manifest.constData());
    DWORD size = static_cast<DWORD>(manifest.size());
    PCCERT_CONTEXT signer = nullptr;
    if (!CryptVerifyDetachedMessageSignature(&parameters, 0,
            reinterpret_cast<const BYTE*>(signature.constData()), static_cast<DWORD>(signature.size()),
            1, &content, &size, &signer))
        throw std::runtime_error("Invalid detached release signature.");
    const std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>
        certificate(signer, CertFreeCertificateContext);
    if (!certificate || CertVerifyTimeValidity(nullptr, certificate->pCertInfo) != 0)
        throw std::runtime_error("Publisher certificate is missing or outside its validity period.");
    const auto der = QByteArray::fromRawData(reinterpret_cast<const char*>(certificate->pbCertEncoded),
                                             certificate->cbCertEncoded);
    if (QCryptographicHash::hash(der, QCryptographicHash::Sha256) != pin)
        throw std::runtime_error("Release signature belongs to another publisher.");
}
}

ReleaseManifest verifyReleaseManifest(const QByteArray& manifest, const QByteArray& signature,
                                      const QByteArray& certificatePin, const QString& channel,
                                      const QString& flavor, qint64 previousSequence, int dataSchema)
{
    verifyCms(manifest, signature, certificatePin);
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(manifest, &error);
    const auto json = document.object();
    const auto objectString = [&json](const char* key) { return json.value(QString::fromLatin1(key)).toString(); };
    if (error.error != QJsonParseError::NoError || !document.isObject() ||
        json.value(QStringLiteral("format")).toInteger(-1) != 1 ||
        objectString("product") != QStringLiteral("BRP") || objectString("architecture") != QStringLiteral("x64"))
        throw std::runtime_error("Unsupported release format. Separate legacy archives are not compatible.");
    if (!matches(channel, "^(stable|experimental)$") || objectString("channel") != channel)
        throw std::runtime_error("Release channel does not match the explicitly selected channel.");
    if (!matches(flavor, "^(Full|TU-only)$") || objectString("flavor") != flavor)
        throw std::runtime_error("Release flavor does not match the installation.");
    const auto sequence = json.value(QStringLiteral("sequence")).toInteger(-1);
    if (sequence <= previousSequence || sequence < 1)
        throw std::runtime_error("Release sequence is stale.");
    const auto schema = json.value(QStringLiteral("dataSchema")).toObject();
    const auto minimum = json.value(QStringLiteral("minimumUpdater")).toInteger(-1);
    if (minimum != 1 || schema.value(QStringLiteral("target")).toInteger(-1) != 1 ||
        schema.value(QStringLiteral("min")).toInteger(-1) < 0 ||
        schema.value(QStringLiteral("min")).toInteger() > dataSchema ||
        schema.value(QStringLiteral("max")).toInteger(-1) < dataSchema)
        throw std::runtime_error("Incompatible updater or user data schema.");
    const auto revision = objectString("revision");
    const auto version = objectString("version");
    const auto stable = objectString("baseStableRevision");
    const auto archive = objectString("archive");
    const auto hash = objectString("sha256");
    const auto size = json.value(QStringLiteral("size")).toInteger(-1);
    const auto expected = flavor == QStringLiteral("Full") ? QStringLiteral("BRP-Update-x64.zip")
                                                           : QStringLiteral("BRP-Update-TU-only-x64.zip");
    if (!matches(revision, "^[a-f0-9]{40}$") || !matches(version, "^[0-9]+\\.[0-9]+\\.[0-9]+$") ||
        (channel == QStringLiteral("experimental") ? !matches(stable, "^[a-f0-9]{40}$") : !stable.isEmpty()) ||
        archive != expected || !matches(hash, "^[a-fA-F0-9]{64}$") || size < 1 || size > 1024ll * 1024 * 1024)
        throw std::runtime_error("Invalid release metadata.");
    return {channel, flavor, version, revision, stable, archive, QByteArray::fromHex(hash.toLatin1()), size, sequence};
}

void verifyReleaseArchive(const QString& path, const ReleaseManifest& release)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || file.size() != release.size || !hash.addData(&file) ||
        hash.result() != release.sha256)
        throw std::runtime_error("Update ZIP differs from the signed size or SHA-256.");
}
