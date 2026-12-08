#pragma once

#include <QString>
#include <QStringList>

namespace brp::ui {

// Только представление уже вычисленных признаков; не вычисляет вердикт.
inline QString coverageMessage(bool fresh, bool windowHealthy, bool hasData, bool individual = false)
{
    QStringList reasons;
    if (!fresh) reasons.append(QStringLiteral("Не подтверждена свежесть потока M16"));
    if (!windowHealthy) reasons.append(QStringLiteral("Не выполнен критерий окна M16"));
    if (!hasData) reasons.append(individual
        ? QStringLiteral("Нет данных в одном из окон")
        : QStringLiteral("Не подтверждено наличие всех адресов"));
    if (reasons.isEmpty()) return individual
        ? QStringLiteral("Данные приняты в обоих окнах")
        : QStringLiteral("Все адреса присутствуют");
    return reasons.join(QStringLiteral("; "));
}

// Presentation of an already observed preparation result, not a readiness decision.
enum class PreparationPhase { Configuration, Prerequisite, Execution };

inline QString preparationMessage(const QString& name, PreparationPhase phase,
    bool confirmed, unsigned acknowledged, unsigned total, const QString& error)
{
    if (confirmed)
        return QStringLiteral("%1: подготовка подтверждена (%2/%3).").arg(name).arg(acknowledged).arg(total);
    if (phase == PreparationPhase::Configuration)
        return QStringLiteral("%1: ошибка конфигурации; подготовка не начата. %2").arg(name, error);
    if (phase == PreparationPhase::Prerequisite)
        return QStringLiteral("%1: подготовка не начата; не выполнено предварительное условие. %2").arg(name, error);
    return QStringLiteral("%1: подготовка не подтверждена (%2/%3). %4")
        .arg(name).arg(acknowledged).arg(total).arg(error);
}

} // namespace brp::ui
