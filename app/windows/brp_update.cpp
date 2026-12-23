#include "release_manifest.h"
#include "update_transaction.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QProcess>
#include <QTextStream>
#include <QThread>
#include <memory>
#include <stdexcept>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

int main(int argc, char** argv)
{
    const QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("command"), QStringLiteral("verify | check | apply | status | rollback | stable | repair"));
    parser.addOptions({
        {{QStringLiteral("manifest")}, QStringLiteral("Manifest JSON"), QStringLiteral("path")},
        {{QStringLiteral("pin")}, QStringLiteral("Trusted DER certificate SHA-256"), QStringLiteral("hex")},
        {{QStringLiteral("channel")}, QStringLiteral("stable or experimental"), QStringLiteral("channel")},
        {{QStringLiteral("flavor")}, QStringLiteral("Full or TU-only"), QStringLiteral("flavor")},
        {{QStringLiteral("package")}, QStringLiteral("BRP installation root"), QStringLiteral("path")},
        {{QStringLiteral("feeds")}, QStringLiteral("Local publisher policy JSON"), QStringLiteral("path")},
        {{QStringLiteral("resume")}, QStringLiteral("Start an edition after launcher recovery"), QStringLiteral("edition")},
        {{QStringLiteral("after-pid")}, QStringLiteral("Wait for the running BRP before activation"), QStringLiteral("pid")},
        {{QStringLiteral("since")}, QStringLiteral("Last accepted sequence"), QStringLiteral("integer"), QStringLiteral("0")},
    });
    parser.process(app);
    try {
        if (parser.positionalArguments().size() != 1) throw std::runtime_error("Expected an update command.");
        const auto command = parser.positionalArguments().constFirst();
        auto package = parser.value(QStringLiteral("package"));
        if (package.isEmpty()) {
            QDir folder(QCoreApplication::applicationDirPath());
            folder.cdUp();
            if (folder.dirName() == QStringLiteral(".brp-versions")) folder.cdUp();
            package = folder.absolutePath();
        }
        // The bootstrap updater remains the recovery path even if the active updater is broken.
        if (command == QStringLiteral("apply") && qEnvironmentVariableIsEmpty("BRP_UPDATE_FORWARD")) {
            const QDir root(package);
            QFile marker(root.filePath(QStringLiteral(".brp-active")));
            if (marker.open(QIODevice::ReadOnly)) {
                const auto active = QString::fromUtf8(marker.readLine(64)).trimmed();
                marker.close();
                if (QRegularExpression(QStringLiteral("^[a-f0-9]{32}$")).match(active).hasMatch()) {
                    const auto current = root.filePath(QStringLiteral(".brp-versions/%1/brp_update.exe").arg(active));
                    if (QFileInfo::exists(current) && QFileInfo(current).canonicalFilePath() !=
                        QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath()) {
                        QProcess child;
                        auto environment = QProcessEnvironment::systemEnvironment();
                        environment.insert(QStringLiteral("BRP_UPDATE_FORWARD"), QStringLiteral("1"));
                        child.setProcessEnvironment(environment);
                        child.setProcessChannelMode(QProcess::ForwardedChannels);
                        auto arguments = app.arguments().mid(1);
                        if (!parser.isSet(QStringLiteral("package")))
                            arguments << QStringLiteral("--package") << package;
                        child.start(current, arguments);
                        if (!child.waitForStarted() || !child.waitForFinished(-1) || child.exitStatus() != QProcess::NormalExit)
                            throw std::runtime_error("The selected version's updater could not finish.");
                        return child.exitCode();
                    }
                }
            }
        }
        if (command == QStringLiteral("status")) {
            QTextStream(stdout) << brpUpdateStatus(package) << '\n';
            return 0;
        }
        if (command == QStringLiteral("repair")) {
            const auto resume = parser.value(QStringLiteral("resume"));
            if (!resume.isEmpty() && resume != QStringLiteral("brp_tu.exe") && resume != QStringLiteral("brp_debug.exe"))
                throw std::runtime_error("Unknown edition to resume.");
            for (int attempt = 0;; ++attempt) {
                try {
                    repairBrpLaunchers(package);
                    break;
                } catch (const std::runtime_error& error) {
                    if (resume.isEmpty() || attempt == 39 ||
                        !QString::fromUtf8(error.what()).startsWith(QStringLiteral("BRP is running")))
                        throw;
                    QThread::msleep(50);
                }
            }
            if (!resume.isEmpty() && !QProcess::startDetached(QDir(package).filePath(resume), {}, package))
                throw std::runtime_error("The recovered edition could not start.");
            return 0;
        }
        if (command == QStringLiteral("rollback") || command == QStringLiteral("stable")) {
            restoreBrpVersion(package, command == QStringLiteral("stable"));
            return 0;
        }
        auto manifest = parser.value(QStringLiteral("manifest"));
        auto pin = parser.value(QStringLiteral("pin"));
        auto channel = parser.value(QStringLiteral("channel"));
        const auto feeds = parser.value(QStringLiteral("feeds"));
        const bool feedCommand = command == QStringLiteral("apply") || command == QStringLiteral("check") ||
                                 command == QStringLiteral("notify");
        bool api = false;
        if (feedCommand && !feeds.isEmpty()) {
            if (!manifest.isEmpty() || !pin.isEmpty())
                throw std::runtime_error("Use the local publisher policy or a manually provided manifest and pin.");
            if (channel.isEmpty()) channel = QStringLiteral("stable");
            const auto policy = QJsonDocument::fromJson(readReleaseFile(feeds, 64 * 1024)).object().value(channel).toObject();
            manifest = policy.value(QStringLiteral("manifest")).toString();
            const auto releaseApi = policy.value(QStringLiteral("releaseApi")).toString();
            if (!releaseApi.isEmpty()) {
                if (!manifest.isEmpty()) throw std::runtime_error("Choose one feed endpoint.");
                manifest = releaseApi;
                api = true;
            }
            pin = policy.value(QStringLiteral("pin")).toString();
        }
        if (!QRegularExpression(QStringLiteral("^[a-fA-F0-9]{64}$")).match(pin).hasMatch())
            throw std::runtime_error("Expected a trusted SHA-256 certificate pin.");
        if (feedCommand) {
            if (channel != QStringLiteral("stable") && channel != QStringLiteral("experimental"))
                throw std::runtime_error("Select the Stable or Experimental channel explicitly.");
            const auto url = manifest.startsWith(QStringLiteral("https://")) || manifest.startsWith(QStringLiteral("http://"))
                ? QUrl(manifest) : QUrl::fromLocalFile(QFileInfo(manifest).absoluteFilePath());
            if (manifest.isEmpty() || !url.isValid())
                throw std::runtime_error("Missing release manifest.");
            const auto key = QByteArray::fromHex(pin.toLatin1());
            std::unique_ptr<void, decltype(&CloseHandle)> application(nullptr, CloseHandle);
            if (command == QStringLiteral("notify")) {
                bool ok = false;
                const auto pid = parser.value(QStringLiteral("after-pid")).toUInt(&ok);
                if (!ok || !pid || channel != QStringLiteral("stable")) return 0;
                application.reset(OpenProcess(SYNCHRONIZE, FALSE, pid));
                if (!application) return 0;
            }
            const auto resolved = resolveBrpManifest(url, api, channel);
            if (command == QStringLiteral("apply")) {
                applyBrpUpdate(package, resolved, key, channel);
                return 0;
            }
            const auto offer = queryBrpUpdate(package, resolved, key, channel);
            if (!offer) {
                if (command == QStringLiteral("check")) QTextStream(stdout) << "No newer release.\n";
                return 0;
            }
            if (command == QStringLiteral("check")) {
                QTextStream(stdout) << offer->channel << ' ' << offer->flavor << ' ' << offer->version
                                    << ' ' << offer->sequence << '\n';
                return 0;
            }
            const auto text = QStringLiteral("Доступна версия БРП Stable %1. Установить её после закрытия БРП?")
                .arg(offer->version);
            if (MessageBoxW(nullptr, reinterpret_cast<LPCWSTR>(text.utf16()), L"БРП · обновление",
                            MB_YESNO | MB_DEFBUTTON2 | MB_ICONINFORMATION) != IDYES ||
                WaitForSingleObject(application.get(), INFINITE) != WAIT_OBJECT_0)
                return 0;
            for (int attempt = 0;; ++attempt) {
                try {
                    applyBrpUpdate(package, resolved, key, channel, offer->sequence);
                    break;
                } catch (const std::runtime_error& error) {
                    if (attempt < 39 && QString::fromUtf8(error.what()).startsWith(QStringLiteral("BRP is running"))) {
                        QThread::msleep(50);
                        continue;
                    }
                    const auto errorText = QString::fromUtf8(error.what());
                    MessageBoxW(nullptr, reinterpret_cast<LPCWSTR>(errorText.utf16()), L"БРП · обновление", MB_OK | MB_ICONERROR);
                    return 1;
                }
            }
            return 0;
        }
        if (command != QStringLiteral("verify")) throw std::runtime_error("Unknown update command.");
        bool validSequence = false;
        const auto previous = parser.value(QStringLiteral("since")).toLongLong(&validSequence);
        if (!validSequence || previous < 0) throw std::runtime_error("Invalid previous sequence.");
        const auto release = verifyReleaseManifest(readReleaseFile(manifest, 64 * 1024),
            readReleaseFile(manifest + QStringLiteral(".p7s"), 256 * 1024), QByteArray::fromHex(pin.toLatin1()),
            channel, parser.value(QStringLiteral("flavor")), previous, 1);
        verifyReleaseArchive(QFileInfo(manifest).absoluteDir().filePath(release.archive), release);
        QTextStream(stdout) << "Verified " << release.channel << ' ' << release.flavor
                            << ' ' << release.version << ' ' << release.sequence << '\n';
        return 0;
    } catch (const std::exception& error) {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
}
