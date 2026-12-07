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
        ? QStringLiteral("Нет данных или только заполнение в одном из окон")
        : QStringLiteral("Не подтверждено наличие всех адресов"));
    if (reasons.isEmpty()) return individual
        ? QStringLiteral("Данные приняты в обоих окнах")
        : QStringLiteral("Все адреса присутствуют");
    return reasons.join(QStringLiteral("; "));
}

} // namespace brp::ui
