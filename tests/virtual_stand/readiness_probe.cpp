#include "brp_tu_window.h"
#include "hardware/v7_meter.h"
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
#include <memory>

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
    const bool powerCrash = explicitExpectation && arguments[2] == "power-crash";
    const bool powerV7 = explicitExpectation && arguments[2] == "power-v7-recover";
    const QString runtime = explicitExpectation && arguments[2].startsWith("runtime-")
        ? arguments[2].mid(8) : QString{};
    const bool power = explicitExpectation && (arguments[2] == "power" || powerCrash || powerV7);
    const bool closeDuringCheck = explicitExpectation && arguments[2] == "close";
    const bool recheck = explicitExpectation && arguments[2].startsWith("recheck");
    const bool ready = explicitExpectation && (arguments[2] == "ready" || power || recheck || !runtime.isEmpty());
    const bool badConfig = scenario == "missing-profile" || scenario == "invalid-profile";
    const bool isdPresent = scenario == "isd-only";
    auto owner = std::make_unique<BrpTuWindow>(false);
    auto& window = *owner;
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
    if (closeDuringCheck) {
        window.grab().save(QDir::current().filePath(scenario + ".png"));
        if (!window.close()) return 7;
        owner.reset();
        QFile closed(QDir::current().filePath("window-closed"));
        if (!closed.open(QIODevice::WriteOnly)) return 8;
        closed.close();
        if (!QThreadPool::globalInstance()->waitForDone(40000)) std::_Exit(6);
        app.processEvents();
        QFile report(QDir::current().filePath(scenario + ".txt"));
        if (!report.open(QIODevice::WriteOnly)) return 8;
        report.write("Window destroyed while readiness worker was active\n");
        return 0;
    }
    bool complete = false;
    bool repeated = false;
    while (timer.elapsed() < 45000) {
        app.processEvents();
        const auto text = detail->text();
        if (recheck && !repeated && state->text() == QStringLiteral("СТЕНД НЕ ГОТОВ")) {
            const auto component = arguments[2] == "recheck-hub"
                ? QStringLiteral("Вольтметр · ошибка") : QStringLiteral("ИСД · ошибка");
            if (!text.contains(component) || start->isVisible()) return 11;
            if (!window.grab().save(QDir::current().filePath("before-recheck.png"))) return 8;
            QFile signal(QDir::current().filePath("recheck-requested"));
            if (!signal.open(QIODevice::WriteOnly)) return 8;
            signal.close();
            const auto response = QDir::current().filePath("recheck-restored");
            while (!QFile::exists(response) && timer.elapsed() < 15000) {
                app.processEvents();
                QThread::msleep(20);
            }
            if (!QFile::exists(response)) return 11;
            QPushButton* retry = nullptr;
            for (auto* button : window.findChildren<QPushButton*>()) {
                if (button->text() == QStringLiteral("Повторить проверку") && button->isVisible()) {
                    retry = button;
                    break;
                }
            }
            if (!retry || !retry->isEnabled()) return 11;
            repeated = true;
            retry->click();
        } else if (explicitExpectation) {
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
        if ((!recheck || repeated) && (state->text() == QStringLiteral("СТЕНД ГОТОВ")
            || state->text() == QStringLiteral("СТЕНД НЕ ГОТОВ"))) break;
        QThread::msleep(20);
    }
    const auto evidence = state->text() + QLatin1Char('\n') + detail->text();
    const auto report = QDir::current().filePath(scenario + ".txt");
    QFile output(report);
    if (output.open(QIODevice::WriteOnly)) {
        output.write(evidence.toUtf8());
        output.close();
    }
    window.grab().save(QDir::current().filePath(scenario + ".png"));
    std::cout << evidence.toUtf8().constData() << std::endl;
    if (!QThreadPool::globalInstance()->waitForDone(5000)) {
        std::cerr << "Readiness worker did not finish" << std::endl;
        std::_Exit(6);
    }
    app.processEvents();
    if (!complete || start->isVisible() != ready) return 5;
    if (!runtime.isEmpty()) {
        auto* result = window.findChild<QLabel*>("brpCompletionVerdict");
        auto* cause = window.findChild<QLabel*>("brpCompletionCause");
        auto* retry = window.findChild<QPushButton*>("brpRetryStage");
        auto* stop = action(window, "tuStopAction");
        auto* point = action(window, "brpPointAction");
        if (!result || !cause || !retry || !stop || !point) return 13;
        start->click();
        timer.restart();
        bool stopped = false;
        bool retried = false;
        const bool requiresRetry = runtime == "v7-offline" || runtime == "isd-ack-lost";
        while (timer.elapsed() < 145000) {
            app.processEvents();
            if (runtime == "close" ? !window.isVisible() : result->isVisible()) break;
            if (!stopped && QFile::exists("runtime-stimulus-on")) {
                if (runtime == "stop") { stop->click(); stopped = true; }
                if (runtime == "close") { window.close(); stopped = true; }
                if (runtime == "crash") std::_Exit(42);
            }
            if (retry->isVisible() && retry->isEnabled() && requiresRetry && !retried) {
                window.grab().save("runtime-pause.png");
                QFile restored("runtime-v7-restored");
                if (!restored.open(QIODevice::WriteOnly)) return 8;
                restored.close();
                retry->click();
                retried = true;
            }
            if (point->isVisible() && point->isEnabled()) point->click();
            QThread::msleep(20);
        }
        QFile final("runtime-result.txt");
        if (!final.open(QIODevice::WriteOnly)) return 8;
        final.write((result->text() + '\n' + cause->text()).toUtf8());
        if (window.isVisible()) window.grab().save("runtime-result.png");
        if (runtime == "close") return stopped && !window.isVisible() ? 0 : 14;
        return result->isVisible() && (!requiresRetry || retried) ? 0 : 14;
    }
    if (power) {
        start->click();
        timer.restart();
        while (!window.property("virtualStandPowerVerified").toBool() && timer.elapsed() < 15000) {
            app.processEvents();
            QThread::msleep(20);
        }
        if (!window.property("virtualStandPowerVerified").toBool()) return 9;
        if (!window.grab().save(QDir::current().filePath("power-verified.png"))) return 8;
        if (powerCrash) std::_Exit(42);
        bool meterRecovered = true;
        if (powerV7) {
            try {
                tu::hardware::V7Config config{{{"USB[0-9]*::0x164E::0x0DAD::?*INSTR"}, 500},
                                               "MEAS:VOLT:DC?"};
                const auto volts = tu::hardware::readV7Voltage(config);
                meterRecovered = volts == 0.0;
                std::cout << "В7 после восстановления: " << volts << " В" << std::endl;
            } catch (const std::exception& error) {
                std::cerr << error.what() << std::endl;
                meterRecovered = false;
            }
        }
        auto* stop = action(window, "tuStopAction");
        if (!stop || !stop->isEnabled()) return 10;
        stop->click();
        if (!QThreadPool::globalInstance()->waitForDone(10000)) std::_Exit(6);
        app.processEvents();
        if (!meterRecovered) return 12;
    }
    return 0;
}
