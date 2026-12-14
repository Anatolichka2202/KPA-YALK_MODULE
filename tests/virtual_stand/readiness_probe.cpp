#include "brp_tu_window.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QFile>
#include <QDir>
#include <iostream>
#include <cstdlib>

static QPushButton* action(QWidget& root, const char* property)
{
    for (auto* button : root.findChildren<QPushButton*>())
        if (button->property(property).toBool()) return button;
    return nullptr;
}

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    QApplication::setOrganizationName("BRP-isolated-CI");
    const auto arguments = app.arguments();
    if (arguments.size() < 2) return 2;
    const QString scenario = arguments[1];
    QApplication::setApplicationName("BRP-readiness-" + scenario);
    const bool explicitExpectation = arguments.size() >= 3;
    const bool ready = explicitExpectation && arguments[2] == "ready";
    const bool badConfig = scenario == "missing-profile" || scenario == "invalid-profile";
    const bool isdPresent = scenario == "isd-only";
    BrpTuWindow window(false);
    window.resize(1440, 900);
    window.show();
    app.processEvents();
    auto* serial = window.findChild<QLineEdit*>("tuManualSerial");
    auto* detail = window.findChild<QLabel*>("tuReadyDetail");
    auto* state = window.findChild<QLabel*>("tuReadyState");
    auto* start = action(window, "tuStartAction");
    auto* check = action(window, "tuStandAction");
    if (!serial || !detail || !state || !start || !check) return 3;
    serial->setText(QStringLiteral("CI-READINESS"));
    if (!check->isEnabled()) return 4;
    check->click();
    QElapsedTimer timer;
    timer.start();
    bool complete = false;
    while (timer.elapsed() < 45000) {
        app.processEvents();
        const auto text = detail->text();
        if (explicitExpectation) {
            complete = state->text() == (ready ? QStringLiteral("СТЕНД ГОТОВ")
                                               : QStringLiteral("СТЕНД НЕ ГОТОВ"));
            for (int i = 3; i < arguments.size(); ++i)
                complete = complete && text.contains(arguments[i]);
            if (complete) break;
        } else if (state->text() == QStringLiteral("СТЕНД НЕ ГОТОВ")) {
            if (badConfig)
                complete = text.contains(QStringLiteral("Конфигурация · ошибка"));
            else
                complete = text.contains(QStringLiteral("Е20-10 · ошибка"))
                    && text.contains(QStringLiteral("Вольтметр · ошибка"))
                    && text.contains(isdPresent ? QStringLiteral("ИСД · готово") : QStringLiteral("ИСД · ошибка"))
                    && text.contains(QStringLiteral("Генератор питания · не проверено"))
                    && text.contains(isdPresent ? QStringLiteral("Генератор тестового напряжения · ошибка") : QStringLiteral("Генератор тестового напряжения · не проверено"));
            if (complete) break;
        }
        QThread::msleep(20);
    }
    const auto evidence = state->text() + QLatin1Char('\n') + detail->text();
    const auto report = QDir::current().filePath(scenario + ".txt");
    QFile output(report);
    if (output.open(QIODevice::WriteOnly)) output.write(evidence.toUtf8());
    window.grab().save(QDir::current().filePath(scenario + ".png"));
    std::cout << evidence.toUtf8().constData() << std::endl;
    if (!QThreadPool::globalInstance()->waitForDone(5000)) {
        std::cerr << "Readiness worker did not finish" << std::endl;
        std::_Exit(6);
    }
    app.processEvents();
    if (!complete || start->isVisible() != ready) return 5;
    return 0;
}
