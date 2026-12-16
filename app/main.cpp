#include "brp_tu_window.h"

#include <QApplication>
#include <QScreen>

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("БРП · проверка по ТУ"));
    QApplication::setOrganizationName(QStringLiteral("MilTechStation"));
#if BRP_ENABLE_MANUAL_TESTS
    BrpTuWindow window(app.arguments().contains(QStringLiteral("--simulate")));
#else
    BrpTuWindow window(false);
#endif
    // Доступная область Qt уже учитывает системный масштаб и панель задач.
    const auto available = window.screen()->availableGeometry().size();
    window.resize(QSize(1440, 900).boundedTo(available - QSize(16, 48)));
    window.show();
    return app.exec();
}
