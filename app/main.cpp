#include "brp_tu_window.h"

#include <QApplication>
#include <QScreen>
#include <string_view>

int migratePortableState(const QString& data, const QString& profile, const QString& destination);

int main(int argc, char* argv[])
{
    if ((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--migrate-portable-state") {
        QCoreApplication app(argc, argv);
        const auto args = app.arguments();
        return migratePortableState(args.at(2), args.at(3), args.value(4));
    }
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
