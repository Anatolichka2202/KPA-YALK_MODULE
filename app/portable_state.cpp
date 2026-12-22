#include "address_set_model.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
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
void migrateDatabase(const QString& source, const QString& destination)
{
    save(destination, read(source));
    for (const auto& suffix : {QStringLiteral("-wal"), QStringLiteral("-journal")}) {
        if (QFile::exists(source + suffix))
            save(destination + suffix, read(source + suffix));
    }
    const auto name = QStringLiteral("brp-update");
    bool ok = false;
    {
        auto database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        database.setDatabaseName(destination);
        if (database.open()) {
            QSqlQuery query(database);
            ok = query.exec(QStringLiteral("PRAGMA user_version")) && query.next();
            const int version = ok ? query.value(0).toInt() : -1;
            query.finish();
            ok = (version == 0 || version == 1) &&
                query.exec(QStringLiteral("PRAGMA quick_check")) && query.next() &&
                query.value(0).toString() == QStringLiteral("ok") && !query.next();
            query.finish();
            ok = ok && (version == 1 || query.exec(QStringLiteral("PRAGMA user_version = 1")));
        }
    }
    QSqlDatabase::removeDatabase(name);
    if (!ok) throw std::runtime_error(destination.toStdString());
}
#endif
}

int migratePortableState(const QString& data, const QString& profile)
{
    try {
        const QDir source(data);
        const QDir target(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data")));
        if (!source.exists() || !target.exists() || source.canonicalPath() == target.canonicalPath())
            throw std::runtime_error("Migration requires a separate staged runtime");

        const auto yaml = read(profile);
        const auto stand = YAML::Load(yaml.toStdString());
        if (!stand.IsMap() || stand["schema"].as<int>() != 1)
            throw std::runtime_error("Unsupported stand profile schema");
        save(target.filePath(QStringLiteral("stand_brp.yaml")), yaml);
        const auto addresses = QStringLiteral("brp_addresses.json");
        migrateAddressSets(source.filePath(addresses), target.filePath(addresses));
#if BRP_ENABLE_MANUAL_TESTS
        const auto monitor = QStringLiteral("e2010_monitor.json");
        if (source.exists(monitor))
            migrateAddressSets(source.filePath(monitor), target.filePath(monitor));
        const auto database = QStringLiteral("parameters.db");
        migrateDatabase(source.filePath(database), target.filePath(database));
#endif
        save(target.filePath(QStringLiteral(".brp-data-v1")), QByteArrayLiteral("1\n"));
        return 0;
    } catch (const std::exception& error) {
        qCritical() << "BRP state migration failed:" << error.what();
        return 1;
    }
}
