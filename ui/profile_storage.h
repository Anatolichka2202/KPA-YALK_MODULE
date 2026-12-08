#pragma once

#include <QByteArray>
#include <QByteArrayList>
#include <QCryptographicHash>
#include <QFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>
#include <stdexcept>

namespace brp::ui {

// File storage only: the caller supplies an already validated change.
inline QByteArray readProfileRevision(const QString& path, const QByteArray& expectedDigest)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Не удалось прочитать конфигурацию стенда.");
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError)
        throw std::runtime_error("Ошибка чтения конфигурации стенда.");
    if (QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != expectedDigest)
        throw std::runtime_error("Конфигурация изменилась во время обнаружения. Повторите проверку.");
    return bytes;
}

// Edit a single simple scalar at the parser's source position. Keep all other
// lines, comments, whitespace and line endings byte-for-byte unchanged.
inline bool replaceProfileScalar(QByteArray& bytes, int line, int column,
                                 const QString& oldValue, const QString& newValue)
{
    const QRegularExpression simple(QStringLiteral("^[A-Za-z0-9_./:-]+$"));
    if (!simple.match(newValue).hasMatch()) return false;
    auto lines = bytes.split('\n');
    if (line < 0 || line >= lines.size() || column < 0) return false;
    const auto source = QString::fromUtf8(lines.at(line));
    if (column > source.size()) return false;
    const auto old = QRegularExpression::escape(oldValue);
    const QRegularExpression pattern(QStringLiteral("^(?:\"%1\"|'%1'|%1)([ \\t]*(?:#[^\\r\\n]*)?\\r?)$").arg(old));
    const auto match = pattern.match(source.mid(column));
    if (!match.hasMatch()) return false;
    lines[line] = (source.left(column) + newValue + match.captured(1)).toUtf8();
    bytes = lines.join('\n');
    return true;
}

inline QByteArray saveProfileRevision(const QString& path, const QByteArray& expectedDigest,
                                      const QByteArray& bytes)
{
    const auto current = readProfileRevision(path, expectedDigest);
    if (current == bytes) return expectedDigest;
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        throw std::runtime_error("Не удалось записать конфигурацию стенда.");
    // Refuse to overwrite changes detected while the temporary file was written.
    readProfileRevision(path, expectedDigest);
    if (!file.commit())
        throw std::runtime_error("Не удалось сохранить конфигурацию стенда.");
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

} // namespace brp::ui
