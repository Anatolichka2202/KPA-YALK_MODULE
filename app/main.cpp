#include "brp_tu_window.h"

#include <QApplication>
#include <QScreen>
#include <string_view>

#ifdef Q_OS_WIN
#include "windows/runtime_session.h"
#include <QMessageBox>
#endif

int migratePortableState(const QString& data, const QString& profile, const QString& destination);
int checkReleaseData(const QString& data);

int main(int argc, char* argv[])
{
    if ((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--migrate-portable-state") {
        QCoreApplication app(argc, argv);
        const auto args = app.arguments();
        return migratePortableState(args.at(2), args.at(3), args.value(4));
    }
    if (argc == 3 && std::string_view(argv[1]) == "--check-release-data") {
        QCoreApplication app(argc, argv);
        return checkReleaseData(app.arguments().at(2));
    }
    QApplication app(argc, argv);
#ifdef Q_OS_WIN
    BrpRuntimeSession session;
    if (!session.ready()) {
        QMessageBox::critical(nullptr, QStringLiteral("БРП"),
            QStringLiteral("Папка поставки используется другим приложением или обновлятором."));
        return 1;
    }
#endif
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
