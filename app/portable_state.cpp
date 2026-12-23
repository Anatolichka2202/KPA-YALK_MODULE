#include "address_set_model.h"
#include "frame_checks.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTemporaryDir>
#include <stdexcept>
#include <yaml-cpp/yaml.h>

#if BRP_ENABLE_MANUAL_TESTS
#include <QSqlDatabase>
#include <QSqlQuery>
#endif

namespace {
QByteArray read(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error(path.toStdString());
    const auto data = file.readAll();
    if (file.error() != QFileDevice::NoError)
        throw std::runtime_error(path.toStdString());
    return data;
}

void save(const QString& path, const QByteArray& data)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        throw std::runtime_error(path.toStdString());
}

void migrateAddressSets(const QString& source, const QString& destination)
{
    const auto data = read(source);
    AddressSetModel model;
    QString error;
    if (!model.restore(data, &error))
        throw std::runtime_error((source + QStringLiteral(": ") + error).toStdString());
    const auto schema = QJsonDocument::fromJson(data).object().value(QStringLiteral("schema")).toInt();
    save(destination, schema == 1 ? model.serialize() : data);
}

#if BRP_ENABLE_MANUAL_TESTS
int databaseSchema(QSqlQuery& query)
{
    if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next()) return -1;
    const auto version = query.value(0).toInt();
    query.finish();
    const bool intact = query.exec(QStringLiteral("PRAGMA quick_check")) && query.next() &&
        query.value(0).toString() == QStringLiteral("ok") && !query.next();
    query.finish();
    if (!intact) return -1;
    const bool expected = query.exec(QStringLiteral(
        "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN ('parameters','addresses')"))
        && query.next() && query.value(0).toInt() == 2;
    query.finish();
    return expected ? version : -1;
}

void migrateDatabase(const QString& source, const QString& destination)
{
    QTemporaryDir scratch(QFileInfo(destination).absolutePath() + QStringLiteral("/.db-migration-XXXXXX"));
    if (!scratch.isValid()) throw std::runtime_error("Cannot stage SQLite");
    const auto snapshot = scratch.filePath(QStringLiteral("parameters.db"));
    save(snapshot, read(source));
    for (const auto& suffix : {QStringLiteral("-wal"), QStringLiteral("-journal")}) {
        if (QFile::exists(source + suffix))
            save(snapshot + suffix, read(source + suffix));
    }
    const auto name = QStringLiteral("brp-update");
    bool ok = false;
    {
        auto database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        database.setDatabaseName(snapshot);
        if (database.open()) {
            QSqlQuery query(database);
            const auto version = databaseSchema(query);
            ok = version == 0 || version == 1;
            ok = ok && (version == 1 || query.exec(QStringLiteral("PRAGMA user_version = 1")));
            query.finish();
            // Объединяем WAL с копией БД до публикации одного файла.
            ok = ok && query.exec(QStringLiteral("PRAGMA journal_mode = DELETE")) && query.next()
                && query.value(0).toString() == QStringLiteral("delete");
        }
    }
    QSqlDatabase::removeDatabase(name);
    if (!ok) throw std::runtime_error(destination.toStdString());
    save(destination, read(snapshot));
}

bool checkEngineeringFiles(const QDir& root)
{
    AddressSetModel monitor;
    if (!monitor.restore(read(root.filePath(QStringLiteral("e2010_monitor.json"))))) return false;
    const auto wiring = YAML::Load(read(root.filePath(QStringLiteral("yagr_wiring.yaml"))).toStdString());
    const auto routes = wiring["routes"];
    if (!routes.IsSequence() || !routes.size()) return false;
    for (const auto& route : routes) {
        for (const auto* field : {"cable", "signal", "yagr_x1", "isd_input", "isd_internal"})
            if (!route[field].IsScalar()) return false;
        const auto relay = route["relay"];
        if (!relay.IsSequence() || !relay.size()) return false;
        for (const auto& number : relay) {
            const auto channel = number.as<unsigned>();
            if (channel < 1 || channel > 48) return false;
        }
    }
    const auto connection = QStringLiteral("brp-check-release-db");
    bool valid = false;
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(root.filePath(QStringLiteral("parameters.db")));
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            QSqlQuery query(db);
            valid = databaseSchema(query) == 1;
        }
    }
    QSqlDatabase::removeDatabase(connection);
    return valid;
}
#endif

void preserve(const QDir& target, const QString& name, const QByteArray& contents)
{
    const auto archive = QStringLiteral(".brp-preserved");
    if (!target.mkpath(archive)) throw std::runtime_error("Cannot retain previous BRP settings");
    save(target.filePath(archive + QStringLiteral("/") + name), contents);
}
}

int migratePortableState(const QString& data, const QString& profile, const QString& destination)
{
    try {
        const QDir source(data);
        const QDir templates(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data")));
        const QDir target(destination.isEmpty() ? templates.absolutePath() : destination);
        if (!source.exists() || !target.exists() || source.canonicalPath() == target.canonicalPath())
            throw std::runtime_error("Migration requires a separate staged runtime");

        if (!destination.isEmpty() && templates.canonicalPath() != target.canonicalPath()) {
            for (const auto& name : templates.entryList(QDir::Files | QDir::NoSymLinks))
                save(target.filePath(name), read(templates.filePath(name)));
        }
        const auto receipt = target.filePath(QStringLiteral(".brp-data-v1"));
        if (QFile::exists(receipt) && !QFile::remove(receipt))
            throw std::runtime_error("Cannot clear prior migration result");
        const auto standName = QStringLiteral("stand_brp.yaml");
        const auto inner = read(source.filePath(standName));
        const auto yaml = read(profile);
        const auto stand = YAML::Load(yaml.toStdString());
        if (!stand.IsMap() || stand["schema"].as<int>() != 1)
            throw std::runtime_error("Unsupported stand profile schema");
        const QDir preserved(source.filePath(QStringLiteral(".brp-preserved")));
        for (const auto& name : {QStringLiteral("stand_brp.previous-runtime.yaml"), QStringLiteral("frame_checks.yaml"),
                                 QStringLiteral("yagr_wiring.yaml")}) {
            if (preserved.exists(name)) preserve(target, name, read(preserved.filePath(name)));
        }
        if (inner != yaml)
            preserve(target, QStringLiteral("stand_brp.previous-runtime.yaml"), inner);
        save(target.filePath(standName), yaml);
        for (const auto& name : {QStringLiteral("frame_checks.yaml"), QStringLiteral("yagr_wiring.yaml")}) {
            if (source.exists(name) && (!target.exists(name) || read(source.filePath(name)) != read(target.filePath(name))))
                preserve(target, name, read(source.filePath(name)));
        }
        const auto addresses = QStringLiteral("brp_addresses.json");
        migrateAddressSets(source.filePath(addresses), target.filePath(addresses));
#if BRP_ENABLE_MANUAL_TESTS
        const auto monitor = QStringLiteral("e2010_monitor.json");
        if (source.exists(monitor))
            migrateAddressSets(source.filePath(monitor), target.filePath(monitor));
        const auto database = QStringLiteral("parameters.db");
        if (source.exists(database))
            migrateDatabase(source.filePath(database), target.filePath(database));
        else
            migrateDatabase(templates.filePath(database), target.filePath(database));
#endif
        save(receipt, QByteArrayLiteral("1\n"));
        return 0;
    } catch (const std::exception& error) {
        qCritical() << "BRP state migration failed:" << error.what();
        return 1;
    }
}

int checkReleaseData(const QString& data)
{
    try {
        const QDir root(data);
        if (read(root.filePath(QStringLiteral(".brp-data-v1"))).trimmed() != "1") return 1;
        const auto yaml = YAML::Load(read(root.filePath(QStringLiteral("stand_brp.yaml"))).toStdString());
        if (!yaml.IsMap() || yaml["schema"].as<int>() != 1)
            return 1;
        AddressSetModel profiles;
        if (!profiles.restore(read(root.filePath(QStringLiteral("brp_addresses.json")))))
            return 1;
        if (miltech::brp::loadFrameChecks(read(root.filePath(QStringLiteral("frame_checks.yaml"))).toStdString()).empty())
            return 1;
#if BRP_ENABLE_MANUAL_TESTS
        if (!checkEngineeringFiles(root))
            return 1;
#endif
        return 0;
    } catch (const std::exception&) {
        return 1;
    }
}
