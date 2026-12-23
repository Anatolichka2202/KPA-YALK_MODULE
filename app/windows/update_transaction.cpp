#include "update_transaction.h"
#include "release_manifest.h"

#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <stdexcept>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
const auto baseline = QStringLiteral("runtime");
const auto none = QStringLiteral("-");
const auto tu = QStringLiteral("brp_tu.exe");
const auto engineering = QStringLiteral("brp_debug.exe");
const auto versionDir = QStringLiteral(".brp-versions");
const auto launcherDir = QStringLiteral(".brp-launchers");
const auto launcherJournal = QStringLiteral(".brp-launcher-txn");
const auto launcherBackup = QStringLiteral(".brp-launcher-backup");

[[noreturn]] void fail(const QString& message)
{
    throw std::runtime_error(message.toStdString());
}

void requireDirectory(const QString& path)
{
    const auto native = QDir::toNativeSeparators(path);
    const DWORD flags = GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
    if (flags == INVALID_FILE_ATTRIBUTES || !(flags & FILE_ATTRIBUTE_DIRECTORY) ||
        (flags & FILE_ATTRIBUTE_REPARSE_POINT))
        fail(QStringLiteral("Invalid package directory: ") + path);
}

void createDirectory(const QString& path)
{
    if (!QDir().mkpath(path)) fail(QStringLiteral("Cannot create: ") + path);
    requireDirectory(path);
}

void moveDirectory(const QString& from, const QString& to)
{
    requireDirectory(from);
    const auto original = QDir::toNativeSeparators(from);
    const auto destination = QDir::toNativeSeparators(to);
    DWORD error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (MoveFileExW(reinterpret_cast<LPCWSTR>(original.utf16()),
                        reinterpret_cast<LPCWSTR>(destination.utf16()), MOVEFILE_WRITE_THROUGH))
            return;
        error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) break;
        QThread::msleep(100);
    }
    fail(QStringLiteral("Cannot move release folder (Windows %1): %2 -> %3").arg(error).arg(from, to));
}

void save(const QString& path, const QByteArray& data)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        fail(QStringLiteral("Cannot write: ") + path);
}

void copy(const QString& from, const QString& to)
{
    save(to, readReleaseFile(from, 32 * 1024 * 1024));
}

QJsonObject readJson(const QString& path)
{
    const auto parsed = QJsonDocument::fromJson(readReleaseFile(path, 64 * 1024));
    if (!parsed.isObject()) fail(QStringLiteral("Invalid JSON: ") + path);
    return parsed.object();
}

class PackageLock {
public:
    explicit PackageLock(const QString& storage)
    {
        const auto name = QDir::toNativeSeparators(QDir(storage).filePath(QStringLiteral(".brp-lock")));
        handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ | GENERIC_WRITE,
                             0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            fail(QStringLiteral("BRP is running or the package lock is inaccessible."));
    }
    ~PackageLock() { CloseHandle(handle); }
    PackageLock(const PackageLock&) = delete;
    PackageLock& operator=(const PackageLock&) = delete;

private:
    HANDLE handle;
};

bool validId(const QString& id)
{
    return id == baseline || QRegularExpression(QStringLiteral("^[a-f0-9]{32}$")).match(id).hasMatch();
}

struct State {
    QString active = baseline;
    QString previous = none;
    QString stable = baseline;
    qint64 stableSequence = 0;
    qint64 experimentalSequence = 0;
};

class Package {
public:
    explicit Package(const QString& root) : program(QDir(root).absolutePath())
    {
        requireDirectory(program.absolutePath());
        const auto installation = program.filePath(QStringLiteral(".brp-installed"));
        installed = QFile::exists(installation);
        const auto path = installed ? QString::fromUtf8(readReleaseFile(installation, 32 * 1024))
                                    : program.absolutePath();
        if (!QDir::isAbsolutePath(path)) fail(QStringLiteral("Invalid installed data location."));
        storage = QDir(path);
        requireDirectory(storage.absolutePath());
        const auto build = readJson(program.filePath(QStringLiteral(".brp/build.json")));
        flavor = build.value(QStringLiteral("flavor")).toString();
        if (flavor != QStringLiteral("Full") && flavor != QStringLiteral("TU-only"))
            fail(QStringLiteral("Unsupported BRP installation layout."));
        baselineRevision = build.value(QStringLiteral("revision")).toString();
    }

    QString marker() const { return program.filePath(QStringLiteral(".brp-active")); }
    QString versions() const { return program.filePath(versionDir); }
    QString executableFolder(const QString& id) const
    {
        if (id == baseline) return program.filePath(baseline);
        return QDir(versions()).filePath(id);
    }
    QString dataFolder(const QString& id) const
    {
        if (!installed) return QDir(executableFolder(id)).filePath(QStringLiteral("data"));
        if (id == baseline) return storage.filePath(QStringLiteral("data"));
        return storage.filePath(versionDir + '/' + id + QStringLiteral("/data"));
    }
    QString activeProfile(const QString& id) const
    {
        const auto exterior = program.filePath(QStringLiteral("data/stand_brp.yaml"));
        if (!installed && id == baseline && QFile::exists(exterior)) return exterior;
        return QDir(dataFolder(id)).filePath(QStringLiteral("stand_brp.yaml"));
    }
    QString revisionOf(const QString& id) const
    {
        return id == baseline ? baselineRevision
            : readJson(QDir(executableFolder(id)).filePath(QStringLiteral(".brp-manifest.json")))
                .value(QStringLiteral("revision")).toString();
    }
    QStringList editions() const
    {
        return flavor == QStringLiteral("Full") ? QStringList{tu, engineering} : QStringList{tu};
    }
    State readState() const
    {
        if (!QFile::exists(marker())) return {};
        const auto fields = QString::fromUtf8(readReleaseFile(marker(), 1024)).trimmed().split('\n');
        bool validStable = false;
        bool validExperimental = false;
        if (fields.size() != 5 || !validId(fields[0]) || (fields[1] != none && !validId(fields[1])) ||
            !validId(fields[2]))
            fail(QStringLiteral("Invalid update state. Legacy single-edition state requires a new Full or TU-only package."));
        const auto s = fields[3].toLongLong(&validStable);
        const auto e = fields[4].toLongLong(&validExperimental);
        if (!validStable || !validExperimental || s < 0 || e < 0)
            fail(QStringLiteral("Invalid release sequence in the installation."));
        return {fields[0], fields[1], fields[2], s, e};
    }
    void writeState(const State& state) const
    {
        const QStringList fields{state.active, state.previous, state.stable, QString::number(state.stableSequence),
                                 QString::number(state.experimentalSequence)};
        save(marker(), fields.join('\n').toUtf8() + '\n');
    }
    void requireVersion(const QString& id) const
    {
        if (id != baseline) {
            requireDirectory(versions());
            if (installed) requireDirectory(storage.filePath(versionDir));
        }
        requireDirectory(executableFolder(id));
        requireDirectory(dataFolder(id));
        for (const auto& exe : editions()) {
            if (!QFileInfo(QDir(executableFolder(id)).filePath(exe)).isFile())
                fail(QStringLiteral("Incomplete runtime: ") + id);
        }
        if (!QFileInfo(activeProfile(id)).isFile()) fail(QStringLiteral("Missing stand profile: ") + id);
    }

    QDir program;
    QDir storage;
    QString flavor;
    QString baselineRevision;
    bool installed = false;
};

QByteArray run(const QString& executable, const QStringList& args, const QString& cwd, int timeout)
{
    QProcess process;
    process.setWorkingDirectory(cwd);
    process.start(executable, args);
    if (!process.waitForStarted() || !process.waitForFinished(timeout)) {
        process.kill();
        process.waitForFinished();
        fail(QStringLiteral("Process did not finish: ") + executable);
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        fail(QStringLiteral("Cannot complete: ") + executable + QStringLiteral(" ") +
            QString::fromLocal8Bit(process.readAllStandardError()));
    return process.readAllStandardOutput();
}

void fetch(const QUrl& url, const QString& destination, qint64 limit, bool allowExternalRedirect)
{
    QSaveFile file(destination);
    if (!file.open(QIODevice::WriteOnly)) fail(QStringLiteral("Cannot stage the download."));
    qint64 total = 0;
    const auto write = [&](const QByteArray& data) {
        if (data.size() > limit - total || file.write(data) != data.size()) return false;
        total += data.size();
        return true;
    };
    if (url.isLocalFile()) {
        QFile source(url.toLocalFile());
        if (!source.open(QIODevice::ReadOnly) || source.size() > limit)
            fail(QStringLiteral("Cannot open local release asset: ") + url.toLocalFile());
        while (!source.atEnd()) {
            if (!write(source.read(256 * 1024)) || source.error() != QFileDevice::NoError)
                fail(QStringLiteral("Cannot copy release asset."));
        }
    } else {
        if (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("http"))
            fail(QStringLiteral("Unsupported release transport."));
        QNetworkAccessManager network;
        QNetworkRequest request(url);
        request.setTransferTimeout(15000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, allowExternalRedirect
            ? QNetworkRequest::NoLessSafeRedirectPolicy : QNetworkRequest::SameOriginRedirectPolicy);
        auto* reply = network.get(request);
        reply->setReadBufferSize(256 * 1024);
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        bool written = true;
        QObject::connect(&timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
        QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] {
            written = written && write(reply->readAll());
            if (!written) reply->abort();
        });
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        timeout.start(120000);
        if (!reply->isFinished()) loop.exec();
        if (!written || reply->error() != QNetworkReply::NoError || !write(reply->readAll()))
            fail(QStringLiteral("Release download failed: ") + reply->errorString());
    }
    if (total == 0 || !file.commit()) fail(QStringLiteral("Cannot complete release download."));
}

QUrl detachedSignatureUrl(QUrl manifest)
{
    manifest.setPath(manifest.path() + QStringLiteral(".p7s"));
    return manifest;
}

void checkChannelHost(const QUrl& origin, const QString& channel)
{
    const auto host = origin.host().toLower();
    if (channel == QStringLiteral("stable") &&
        (host == QStringLiteral("github.com") || host.endsWith(QStringLiteral(".github.com")) ||
         host == QStringLiteral("githubusercontent.com") || host.endsWith(QStringLiteral(".githubusercontent.com"))))
        fail(QStringLiteral("Stable cannot use the GitHub Experimental service."));
}

void unpack(const QString& zip, const QString& target)
{
    const auto tar = QDir(qEnvironmentVariable("SystemRoot")).filePath(QStringLiteral("System32/tar.exe"));
    const auto names = run(tar, {QStringLiteral("-tf"), zip}, target, 30000).trimmed().split('\n');
    const auto details = run(tar, {QStringLiteral("-tvf"), zip}, target, 30000).trimmed().split('\n');
    if (names.isEmpty() || names.size() != details.size() || names.size() > 2048)
        fail(QStringLiteral("Unexpected ZIP directory."));
    QSet<QByteArray> unique;
    const QRegularExpression valid(QStringLiteral("^BRP(?:/[a-zA-Z0-9_.+-]+)*/?$"));
    const QRegularExpression device(QStringLiteral("^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\\.|$)"),
                                    QRegularExpression::CaseInsensitiveOption);
    for (qsizetype i = 0; i < names.size(); ++i) {
        auto entry = names[i];
        if (entry.endsWith('\r')) entry.chop(1);
        const auto parts = entry.split('/');
        const auto mode = details[i].left(1);
        const auto folded = entry.endsWith('/') ? entry.chopped(1).toLower() : entry.toLower();
        if (!valid.match(QString::fromLatin1(entry)).hasMatch() || parts.contains(".") ||
            parts.contains("..") || (mode != "-" && mode != "d") || unique.contains(folded))
            fail(QStringLiteral("Invalid ZIP entry."));
        for (const auto& part : parts) {
            if (part.endsWith('.') || device.match(QString::fromLatin1(part)).hasMatch())
                fail(QStringLiteral("Invalid Windows path in the ZIP."));
        }
        unique.insert(folded);
    }
    run(tar, {QStringLiteral("-xf"), zip}, target, 90000);
}

void backupBaseLaunchers(const Package& package)
{
    const QDir backup(package.program.filePath(launcherDir));
    createDirectory(backup.absolutePath());
    for (const auto& exe : package.editions()) {
        if (!backup.exists(exe)) copy(package.program.filePath(exe), backup.filePath(exe));
    }
}

void refreshLaunchers(const Package& package, const QString& id)
{
    const QDir source(id == baseline ? package.program.filePath(launcherDir)
                                    : QDir(package.executableFolder(id)).filePath(launcherDir));
    requireDirectory(source.absolutePath());
    for (const auto& exe : package.editions())
        copy(source.filePath(exe), package.program.filePath(exe));
}

void recoverLauncherTransaction(const Package& package)
{
    const auto journal = package.program.filePath(launcherJournal);
    if (!QFile::exists(journal)) return;
    const auto target = QString::fromUtf8(readReleaseFile(journal, 64)).trimmed();
    if (!validId(target)) fail(QStringLiteral("Invalid launcher recovery journal."));
    const QDir backup(package.program.filePath(launcherBackup));
    requireDirectory(backup.absolutePath());
    if (package.readState().active != target) {
        for (const auto& exe : package.editions()) {
            const auto old = readReleaseFile(backup.filePath(exe), 32 * 1024 * 1024);
            const auto current = package.program.filePath(exe);
            if (!QFile::exists(current) || readReleaseFile(current, 32 * 1024 * 1024) != old)
                save(current, old);
        }
    }
    if (!QFile::remove(journal)) fail(QStringLiteral("Cannot retire launcher recovery journal."));
    for (const auto& exe : package.editions()) QFile::remove(backup.filePath(exe));
    package.program.rmdir(launcherBackup);
}

void activate(const Package& package, const State& state)
{
    const QDir backup(package.program.filePath(launcherBackup));
    createDirectory(backup.absolutePath());
    for (const auto& exe : package.editions()) copy(package.program.filePath(exe), backup.filePath(exe));
    const auto journal = package.program.filePath(launcherJournal);
    save(journal, state.active.toUtf8());
    try {
        refreshLaunchers(package, state.active);
        package.writeState(state);
    } catch (...) {
        recoverLauncherTransaction(package);
        throw;
    }
    // Activation is durable already. A later startup can retire a locked journal.
    try { recoverLauncherTransaction(package); }
    catch (const std::exception& error) { QTextStream(stderr) << error.what() << '\n'; }
}

void ensureUnlinkedTree(const QString& root)
{
    requireDirectory(root);
    QDirIterator contents(root, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                          QDirIterator::Subdirectories);
    while (contents.hasNext()) {
        const auto native = QDir::toNativeSeparators(contents.next());
        if (GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16())) & FILE_ATTRIBUTE_REPARSE_POINT)
            fail(QStringLiteral("An update staging directory contains a link."));
    }
}

void cleanInterruptedWork(const QDir& root, const QString& prefix)
{
    const QRegularExpression expected(QStringLiteral("^") + QRegularExpression::escape(prefix)
                                      + QStringLiteral("[a-zA-Z0-9]{6}$"));
    for (const auto& item : root.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!expected.match(item).hasMatch()) continue;
        try {
            const auto path = root.filePath(item);
            ensureUnlinkedTree(path);
            if (!QDir(path).removeRecursively()) fail(QStringLiteral("Cannot remove abandoned staging data."));
        } catch (const std::exception& error) {
            QTextStream(stderr) << "Retained staging folder: " << error.what() << '\n';
        }
    }
}

void retireInactive(const Package& package, const State& state)
{
    const QDir versions(package.versions());
    if (!versions.exists()) return;
    requireDirectory(versions.absolutePath());
    for (const auto& id : versions.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!validId(id) || id == baseline || id == state.active || id == state.previous || id == state.stable)
            continue;
        const auto program = versions.filePath(id);
        try {
            ensureUnlinkedTree(program);
            const auto data = package.dataFolder(id);
            if (QDir(data).exists()) {
                requireDirectory(data);
                const QDir recovery(package.storage.filePath(QStringLiteral(".brp-recovery")));
                createDirectory(recovery.absolutePath());
                const auto snapshot = recovery.filePath(id);
                if (QFileInfo::exists(snapshot) || !QDir().rename(data, snapshot))
                    fail(QStringLiteral("Cannot archive retired user data."));
            }
            if (!QDir(program).removeRecursively())
                fail(QStringLiteral("Cannot clean a retired runtime."));
        } catch (const std::exception& error) {
            QTextStream(stderr) << "Retained inactive version: " << error.what() << '\n';
        }
    }
}
}

QUrl resolveBrpManifest(const QUrl& endpoint, bool api, const QString& channel)
{
    checkChannelHost(endpoint, channel);
    if (!api) return endpoint;
    QTemporaryDir work;
    if (!work.isValid()) fail(QStringLiteral("Cannot stage release discovery."));
    const auto metadata = work.filePath(QStringLiteral("release.json"));
    const bool experimental = channel == QStringLiteral("experimental");
    fetch(endpoint, metadata, 1024 * 1024, experimental);
    const auto json = QJsonDocument::fromJson(readReleaseFile(metadata, 1024 * 1024));
    const auto release = json.object();
    if (!json.isObject() || release.value(QStringLiteral("draft")).toBool() ||
        release.value(QStringLiteral("prerelease")).toBool() != experimental)
        fail(QStringLiteral("The repository returned a release for another channel."));
    QUrl result;
    for (const auto& value : release.value(QStringLiteral("assets")).toArray()) {
        const auto asset = value.toObject();
        if (asset.value(QStringLiteral("name")).toString() != QStringLiteral("manifest.json")) continue;
        if (!result.isEmpty()) fail(QStringLiteral("More than one release manifest was advertised."));
        result = QUrl(asset.value(QStringLiteral("browser_download_url")).toString());
    }
    if (!result.isValid() || (result.scheme() != QStringLiteral("https") && result.scheme() != QStringLiteral("http")) ||
        (!experimental && (result.scheme() != endpoint.scheme() || result.authority() != endpoint.authority())))
        fail(QStringLiteral("The configured repository did not advertise a compatible manifest."));
    return result;
}

std::optional<ReleaseManifest> queryBrpUpdate(const QString& path, const QUrl& origin, const QByteArray& pin,
                                             const QString& channel)
{
    const Package package(path);
    const auto state = package.readState();
    checkChannelHost(origin, channel);
    const bool experimental = channel == QStringLiteral("experimental");
    QTemporaryDir work;
    if (!work.isValid()) fail(QStringLiteral("Cannot stage the update check."));
    const auto file = work.filePath(QStringLiteral("manifest.json"));
    fetch(origin, file, 64 * 1024, experimental);
    fetch(detachedSignatureUrl(origin), file + QStringLiteral(".p7s"), 256 * 1024, experimental);
    const auto data = QDir(package.dataFolder(state.active)).filePath(QStringLiteral(".brp-data-v1"));
    const auto release = verifyReleaseManifest(readReleaseFile(file, 64 * 1024),
        readReleaseFile(file + QStringLiteral(".p7s"), 256 * 1024), pin, channel, package.flavor, 0,
        QFile::exists(data) ? 1 : 0);
    if (experimental && (state.stableSequence < 1 || release.baseStableRevision != package.revisionOf(state.stable)))
        fail(QStringLiteral("Install a verified matching Stable release before Experimental."));
    if (release.sequence <= (experimental ? state.experimentalSequence : state.stableSequence)) return std::nullopt;
    return release;
}

void applyBrpUpdate(const QString& path, const QUrl& origin, const QByteArray& pin, const QString& channel,
                    qint64 approvedSequence)
{
    const Package package(path);
    const PackageLock lock(package.storage.absolutePath());
    recoverLauncherTransaction(package);
    auto state = package.readState();
    package.requireVersion(state.active);
    package.requireVersion(state.stable);
    cleanInterruptedWork(package.program, QStringLiteral(".brp-work-"));
    if (package.installed) cleanInterruptedWork(package.storage, QStringLiteral(".brp-data-"));
    const auto recovery = QDir(package.dataFolder(state.active)).filePath(QStringLiteral(".brp-data-v1"));
    const int dataSchema = QFile::exists(recovery) ? 1 : 0;
    const auto previousSequence = channel == QStringLiteral("stable") ? state.stableSequence : state.experimentalSequence;
    const bool experimental = channel == QStringLiteral("experimental");
    checkChannelHost(origin, channel);
    QTemporaryDir work(package.program.filePath(QStringLiteral(".brp-work-XXXXXX")));
    if (!work.isValid()) fail(QStringLiteral("Cannot stage BRP update."));
    const auto manifestPath = work.filePath(QStringLiteral("manifest.json"));
    fetch(origin, manifestPath, 64 * 1024, experimental);
    fetch(detachedSignatureUrl(origin), manifestPath + QStringLiteral(".p7s"), 256 * 1024, experimental);
    const auto manifest = readReleaseFile(manifestPath, 64 * 1024);
    const auto signature = readReleaseFile(manifestPath + QStringLiteral(".p7s"), 256 * 1024);
    const auto release = verifyReleaseManifest(manifest, signature, pin, channel, package.flavor,
                                               previousSequence, dataSchema);
    if (approvedSequence && approvedSequence != release.sequence)
        fail(QStringLiteral("The advertised release changed. Confirm the new offer first."));
    if (channel == QStringLiteral("experimental") &&
        (state.stableSequence < 1 || release.baseStableRevision != package.revisionOf(state.stable)))
        fail(QStringLiteral("Install a verified matching Stable release before Experimental."));
    const QStorageInfo programVolume(package.program.absolutePath());
    if (programVolume.bytesAvailable() >= 0 && programVolume.bytesAvailable() < release.size)
        fail(QStringLiteral("Not enough free space for the update ZIP."));
    const auto archive = work.filePath(release.archive);
    fetch(origin.resolved(QUrl(release.archive)), archive, release.size, experimental);
    verifyReleaseArchive(archive, release);
    unpack(archive, work.path());
    const QDir payload(work.filePath(QStringLiteral("BRP")));
    const auto build = readJson(payload.filePath(QStringLiteral(".brp/build.json")));
    if (build.value(QStringLiteral("flavor")).toString() != release.flavor ||
        build.value(QStringLiteral("revision")).toString() != release.revision ||
        build.value(QStringLiteral("version")).toString() != release.version)
        fail(QStringLiteral("The payload differs from signed release metadata."));
    const QDir candidate(payload.filePath(baseline));
    requireDirectory(candidate.absolutePath());
    const QDir stagedLaunchers(candidate.filePath(launcherDir));
    createDirectory(stagedLaunchers.absolutePath());
    for (const auto& exe : package.editions())
        copy(payload.filePath(exe), stagedLaunchers.filePath(exe));

    const QTemporaryDir stagedData(package.installed ? package.storage.filePath(QStringLiteral(".brp-data-XXXXXX"))
                                                    : work.filePath(QStringLiteral("portable-data-XXXXXX")));
    if (!stagedData.isValid()) fail(QStringLiteral("Cannot reserve migration storage."));
    const auto result = package.installed ? stagedData.filePath(QStringLiteral("data"))
                                         : candidate.filePath(QStringLiteral("data"));
    createDirectory(result);
    const auto migrationExe = candidate.filePath(package.flavor == QStringLiteral("Full") ? engineering : tu);
    run(migrationExe, {QStringLiteral("--migrate-portable-state"), package.dataFolder(state.active),
        package.activeProfile(state.active), result}, candidate.absolutePath(), 45000);
    if (readReleaseFile(QDir(result).filePath(QStringLiteral(".brp-data-v1")), 16).trimmed() != "1")
        fail(QStringLiteral("Release migration did not complete."));
    for (const auto& edition : package.editions())
        run(candidate.filePath(edition), {QStringLiteral("--check-release-data"), result}, candidate.absolutePath(), 15000);

    backupBaseLaunchers(package);
    save(candidate.filePath(QStringLiteral(".brp-manifest.json")), manifest);
    save(candidate.filePath(QStringLiteral(".brp-manifest.json.p7s")), signature);
    const auto id = QUuid::createUuid().toString(QUuid::Id128);
    createDirectory(package.versions());
    const auto dataVersion = package.storage.filePath(versionDir + '/' + id);
    const auto programVersion = package.executableFolder(id);
    state.previous = state.active;
    state.active = id;
    if (channel == QStringLiteral("stable")) {
        state.stable = id;
        state.stableSequence = release.sequence;
    } else {
        state.experimentalSequence = release.sequence;
    }
    bool dataMoved = false;
    bool programMoved = false;
    try {
        if (package.installed) {
            createDirectory(package.storage.filePath(versionDir));
            moveDirectory(stagedData.path(), dataVersion);
            dataMoved = true;
        }
        moveDirectory(candidate.absolutePath(), programVersion);
        programMoved = true;
        package.requireVersion(id);
        activate(package, state);
    } catch (...) {
        if (programMoved) QDir().rename(programVersion, candidate.absolutePath());
        if (dataMoved) QDir().rename(dataVersion, stagedData.path());
        throw;
    }
    QTextStream(stdout) << "Activated " << channel << ' ' << release.sequence << " (" << id << ")\n";
    retireInactive(package, state);
}

void restoreBrpVersion(const QString& path, bool stable)
{
    const Package package(path);
    const PackageLock lock(package.storage.absolutePath());
    recoverLauncherTransaction(package);
    auto state = package.readState();
    const auto target = stable ? state.stable : state.previous;
    if (target == none || target == state.active) fail(QStringLiteral("No alternate release to restore."));
    package.requireVersion(target);
    state.previous = state.active;
    state.active = target;
    activate(package, state);
    QTextStream(stdout) << "Restored " << target << '\n';
    retireInactive(package, state);
}

void repairBrpLaunchers(const QString& path)
{
    const Package package(path);
    const PackageLock lock(package.storage.absolutePath());
    recoverLauncherTransaction(package);
    retireInactive(package, package.readState());
}

QString brpUpdateStatus(const QString& path)
{
    const Package package(path);
    const auto state = package.readState();
    return QStringLiteral("active=%1\nprevious=%2\nstable=%3\nstable-sequence=%4\nexperimental-sequence=%5")
        .arg(state.active, state.previous, state.stable)
        .arg(state.stableSequence)
        .arg(state.experimentalSequence);
}
