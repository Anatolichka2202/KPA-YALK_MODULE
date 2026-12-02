#include "brp_tu_window.h"

#include <QApplication>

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
    window.resize(1440, 900);
    window.show();
    return app.exec();
}
