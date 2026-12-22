#include "release_manifest.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTextStream>
#include <stdexcept>

int main(int argc, char** argv)
{
    const QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("command"), QStringLiteral("verify"));
    parser.addOptions({
        {{QStringLiteral("manifest")}, QStringLiteral("Manifest JSON"), QStringLiteral("path")},
        {{QStringLiteral("pin")}, QStringLiteral("Trusted DER certificate SHA-256"), QStringLiteral("hex")},
        {{QStringLiteral("channel")}, QStringLiteral("stable or experimental"), QStringLiteral("channel")},
        {{QStringLiteral("flavor")}, QStringLiteral("Full or TU-only"), QStringLiteral("flavor")},
        {{QStringLiteral("since")}, QStringLiteral("Last accepted sequence"), QStringLiteral("integer"), QStringLiteral("0")},
    });
    parser.process(app);
    try {
        if (parser.positionalArguments() != QStringList{QStringLiteral("verify")})
            throw std::runtime_error("Expected the verify command.");
        const auto manifest = parser.value(QStringLiteral("manifest"));
        const auto pin = parser.value(QStringLiteral("pin"));
        if (!QRegularExpression(QStringLiteral("^[a-fA-F0-9]{64}$")).match(pin).hasMatch())
            throw std::runtime_error("Expected a trusted SHA-256 certificate pin.");
        bool validSequence = false;
        const auto previous = parser.value(QStringLiteral("since")).toLongLong(&validSequence);
        if (!validSequence || previous < 0) throw std::runtime_error("Invalid previous sequence.");
        const auto release = verifyReleaseManifest(readReleaseFile(manifest, 64 * 1024),
            readReleaseFile(manifest + QStringLiteral(".p7s"), 256 * 1024), QByteArray::fromHex(pin.toLatin1()),
            parser.value(QStringLiteral("channel")), parser.value(QStringLiteral("flavor")), previous, 1);
        verifyReleaseArchive(QFileInfo(manifest).absoluteDir().filePath(release.archive), release);
        QTextStream(stdout) << "Verified " << release.channel << ' ' << release.flavor
                            << ' ' << release.version << ' ' << release.sequence << '\n';
        return 0;
    } catch (const std::exception& error) {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
}
