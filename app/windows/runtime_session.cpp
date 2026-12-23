#include "runtime_session.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <string>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
bool inheritedLock(const QString& path)
{
    bool ok = false;
    const auto value = qEnvironmentVariable("BRP_LOCK_HANDLE").toULongLong(&ok);
    if (!ok || !value) return false;
    std::wstring result(32768, L'\0');
    const auto length = GetFinalPathNameByHandleW(reinterpret_cast<HANDLE>(quintptr(value)),
        result.data(), static_cast<DWORD>(result.size()), FILE_NAME_NORMALIZED);
    if (!length || length >= result.size()) return false;
    auto name = QString::fromWCharArray(result.data(), length);
    if (name.startsWith(QStringLiteral("\\\\?\\UNC\\")))
        name = QStringLiteral("\\\\") + name.mid(8);
    else if (name.startsWith(QStringLiteral("\\\\?\\")))
        name = name.mid(4);
    const auto directory = QFileInfo(path).dir().canonicalPath();
    const auto expected = QDir(directory).filePath(QStringLiteral(".brp-lock"));
    return !directory.isEmpty() &&
        QString::compare(QDir::fromNativeSeparators(name), expected, Qt::CaseInsensitive) == 0;
}
}

BrpRuntimeSession::BrpRuntimeSession()
{
    const QDir executable(QCoreApplication::applicationDirPath());
    QDir package(executable);
    if (!package.cdUp()) return;
    const bool versioned = package.dirName() == QStringLiteral(".brp-versions");
    if (versioned && !package.cdUp()) return;
    if (!package.exists(QStringLiteral(".brp/build.json"))) return;
    if (!versioned && executable.dirName() != QStringLiteral("runtime")) return;
    if (package.exists(QStringLiteral(".brp-launcher-txn"))) {
        ready_ = false;
        return;
    }
    QFile marker(package.filePath(QStringLiteral(".brp-active")));
    auto active = QStringLiteral("runtime");
    if (marker.exists()) {
        if (!marker.open(QIODevice::ReadOnly)) { ready_ = false; return; }
        active = QString::fromUtf8(marker.readLine(64)).trimmed();
        marker.close();
    }
    if (active != executable.dirName()) { ready_ = false; return; }

    QFile installation(package.filePath(QStringLiteral(".brp-installed")));
    const bool installed = installation.exists();
    QDir storage = package;
    if (installed) {
        if (!installation.open(QIODevice::ReadOnly)) { ready_ = false; return; }
        const auto location = QString::fromUtf8(installation.read(32768));
        if (!QDir::isAbsolutePath(location) || !QDir(location).exists()) { ready_ = false; return; }
        storage = QDir(location);
        const auto data = versioned
            ? storage.filePath(QStringLiteral(".brp-versions/") + executable.dirName())
            : storage.absolutePath();
        qputenv("BRP_DATA_ROOT", QDir::toNativeSeparators(data).toLocal8Bit());
        qputenv("TU_REPORT_DIR", QDir::toNativeSeparators(storage.filePath(QStringLiteral("reports"))).toLocal8Bit());
    } else if (qEnvironmentVariableIsEmpty("TU_REPORT_DIR") && !QDir(QStringLiteral("C:/Orbita")).exists()) {
        qputenv("TU_REPORT_DIR", QDir::toNativeSeparators(package.filePath(QStringLiteral("runtime/reports"))).toLocal8Bit());
    }
    const auto lock = storage.filePath(QStringLiteral(".brp-lock"));
    if (inheritedLock(lock)) return;
    const auto native = QDir::toNativeSeparators(lock);
    directLock_ = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ready_ = directLock_ != INVALID_HANDLE_VALUE;
}

BrpRuntimeSession::~BrpRuntimeSession()
{
    if (directLock_ && directLock_ != INVALID_HANDLE_VALUE)
        CloseHandle(directLock_);
}
