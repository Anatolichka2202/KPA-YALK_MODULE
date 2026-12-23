#include "brp_tu_window.h"
#include "coverage_presentation.h"
#include "ui/profile_storage.h"
#include "ui/test_page.h"
#include "ui/tu_flow_widget.h"
#include "ui/history_plot.h"
#include "ui/address_set_model.h"
#include "hardware/isd_router.h"
#include "hardware/akip1160.h"

#include <QApplication>
#include <QAction>
#include <QCheckBox>
#include <QSpinBox>
#include <QWheelEvent>
#include <QComboBox>
#include <QAbstractItemView>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QDialog>
#include <QScreen>
#include <QScrollArea>
#include <QDialogButtonBox>
#include <QTreeWidget>
#include <QDir>
#include <QListWidget>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include "app/tu_report_writer.h"
#include <QHostAddress>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QInputDialog>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QTableWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QVariant>
#include <set>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <iostream>
#include <utility>
#include <stdexcept>

#ifdef Q_OS_LINUX
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void testCoveragePresentation()
{
    using brp::ui::coverageMessage;
    require(coverageMessage(true, true, true) == QStringLiteral("Все адреса присутствуют"),
        "successful coverage message changed");
    require(coverageMessage(true, true, false) == QStringLiteral("Не подтверждено наличие всех адресов"),
        "missing address data was mislabeled as stale");
    require(coverageMessage(false, true, true) == QStringLiteral("Не подтверждена свежесть потока M16"),
        "stale stream reason lost");
    require(coverageMessage(true, false, true) == QStringLiteral("Не выполнен критерий окна M16"),
        "incomplete window was mislabeled as stale");
    require(coverageMessage(false, false, false) ==
        QStringLiteral("Не подтверждена свежесть потока M16; Не выполнен критерий окна M16; Не подтверждено наличие всех адресов"),
        "combined coverage reasons were lost");
    require(coverageMessage(true, true, true, true) == QStringLiteral("Данные приняты в обоих окнах")
        && coverageMessage(false, true, false, true) ==
        QStringLiteral("Не подтверждена свежесть потока M16; Нет данных в одном из окон"),
        "per-address coverage presentation lost a reason");
}

void testPreparationPresentation()
{
    using brp::ui::PreparationPhase;
    using brp::ui::preparationMessage;
    const auto name = QStringLiteral("Прибор A");
    const auto dependency = QStringLiteral("Прибор B недоступен");
    const auto blocked = preparationMessage(name, PreparationPhase::Prerequisite, false, 0, 0, dependency);
    require(blocked.contains(QStringLiteral("не начата")) && blocked.contains(dependency)
        && !blocked.contains(QStringLiteral("0/0")), "prerequisite error misreported as execution failure");
    const auto config = preparationMessage(name, PreparationPhase::Configuration, false, 0, 0,
        QStringLiteral("неверный профиль"));
    require(config.contains(QStringLiteral("конфигурации")), "configuration error lost");
    const auto failed = preparationMessage(name, PreparationPhase::Execution, false, 2, 5, QStringLiteral("timeout"));
    require(failed.contains(QStringLiteral("2/5")) && failed.contains(QStringLiteral("timeout")),
        "actual execution failure lost progress");
    const auto ok = preparationMessage(name, PreparationPhase::Execution, true, 5, 5, {});
    require(ok.contains(QStringLiteral("подтверждена")) && ok.contains(QStringLiteral("5/5")),
        "confirmed preparation lost progress");
}

void testIdentityMismatchPresentation()
{
    using brp::ui::identityMismatchMessage;
    const auto model = QStringLiteral("MODEL-A");
    const auto serial = QStringLiteral("100");
    require(identityMismatchMessage(QStringLiteral("Vendor,MODEL-A,200,v1"), model, serial)
        .contains(QStringLiteral("другим SN: MODEL-A · SN 200")),
        "replacement candidate diagnostic lost actual identity");
    require(identityMismatchMessage(QStringLiteral("Vendor,MODEL-B,100,v1"), model, serial)
        .contains(QStringLiteral("Другая модель")), "model mismatch mislabeled as serial mismatch");
    require(identityMismatchMessage(QStringLiteral("Vendor,MODEL-A"), model, serial)
        .contains(QStringLiteral("Неполный идентификатор")), "incomplete identity misclassified");
    require(identityMismatchMessage(QStringLiteral("Vendor,model-a,100,v1"), model, serial)
        .contains(QStringLiteral("назначение не подтверждено")), "identity presentation assigned a role");
}

void testProfileStorage()
{
    using namespace brp::ui;
    const QTemporaryDir directory;
    require(directory.isValid(), "profile storage fixture missing");
    const auto path = directory.filePath(QStringLiteral("profile.yaml"));
    const QByteArray original("# comment\r\nschema: 1\r\ninstrument:\r\n  connection: PORT1 # keep\r\n  name: unchanged\r\n");
    {
        QFile file(path);
        require(file.open(QIODevice::WriteOnly) && file.write(original) == original.size(),
                "cannot create profile fixture");
    }
    const auto digest = QCryptographicHash::hash(original, QCryptographicHash::Sha256).toHex();
    auto updated = readProfileRevision(path, digest);
    require(replaceProfileScalar(updated, 3, 14, QStringLiteral("PORT1"), QStringLiteral("PORT2"))
        && updated == QByteArray(original).replace("PORT1", "PORT2"),
        "profile edit changed comments, CRLF or unrelated settings");
    auto invalid = updated;
    require(!replaceProfileScalar(invalid, 3, 14, QStringLiteral("PORT1"), QStringLiteral("PORT3"))
        && invalid == updated, "profile edit accepted a stale source position");
    require(!replaceProfileScalar(invalid, 3, 14, QStringLiteral("PORT2"), QStringLiteral("x\nother: value"))
        && invalid == updated, "profile edit accepted an invalid scalar");
    const auto newDigest = saveProfileRevision(path, digest, updated);
    require(newDigest != digest && readProfileRevision(path, newDigest) == updated
        && saveProfileRevision(path, newDigest, updated) == newDigest, "atomic profile save failed");
    bool rejected = false;
    try { saveProfileRevision(path, digest, original); }
    catch (const std::exception&) { rejected = true; }
    require(rejected && readProfileRevision(path, newDigest) == updated,
            "stale profile overwrote newer data");
    QByteArray serial = "serial: \"100\" # keep\r\n";
    require(replaceProfileScalar(serial, 0, 8, QStringLiteral("100"), QStringLiteral("300"))
        && serial == QByteArray("serial: 300 # keep\r\n"),
        "confirmed serial replacement damaged the existing YAML line");
}

void saveHmiScreenshot(QWidget& window, const QString& name);

void testReadinessPresentation()
{
    TuFlowWidget flow;
    flow.show();
    const QString a = QStringLiteral("Прибор A");
    const QString b = QStringLiteral("Прибор B");
    const QString c = QStringLiteral("Прибор C");
    auto* detail = flow.findChild<QLabel*>("tuReadyDetail");
    auto* state = flow.findChild<QLabel*>("tuReadyState");
    auto* progress = flow.findChild<QProgressBar*>("tuReadyProgress");
    auto* progressDetail = flow.findChild<QLabel*>("tuReadyProgressDetail");
    QPushButton* start = nullptr;
    for (auto* button : flow.findChildren<QPushButton*>())
        if (button->property("tuStartAction").toBool()) start = button;
    require(detail && state && start && progress && progressDetail, "readiness widgets missing");

    flow.beginStandCheck(QStringLiteral("TEST"), {a, b, c, a});
    flow.setCurrentPreparationOperation(QStringLiteral("Проверка прибора A"));
    require(progressDetail->text().contains(QStringLiteral("Выполняется: Проверка прибора A")),
        "current preparation operation was not visible");
    require(progress->maximum() == 3 && progress->value() == 0,
        "readiness progress must count unique pending items");
    require(!start->isVisible() && detail->text().contains(a + QStringLiteral(" · ожидание")),
        "unknown equipment incorrectly presented as ready");
    flow.setEquipmentStatus(a, true, QStringLiteral("идентификатор A"));
    require(progress->value() == 1, "confirmed result did not advance progress");
    flow.setEquipmentStatus(a, true, QStringLiteral("идентификатор A"));
    require(progress->value() == 1, "duplicate result advanced progress twice");
    flow.setEquipmentStatus(b, false, QStringLiteral("не совпал идентификатор"));
    require(!progressDetail->text().contains(QStringLiteral("Выполняется:")),
        "stale in-progress operation remained visible after failure");
    require(progress->value() == 1 && progressDetail->text().contains(QStringLiteral("Получено результатов: 2")),
        "failed result counted as confirmed");
    require(state->text() == QStringLiteral("СТЕНД НЕ ГОТОВ") && !start->isVisible()
        && detail->text().contains(a + QStringLiteral(" · готово"))
        && detail->text().contains(b + QStringLiteral(" · ошибка"))
        && detail->text().contains(c + QStringLiteral(" · не проверено"))
        && detail->text().contains(QStringLiteral("не совпал идентификатор")),
        "one error obscured other device states");
    flow.setEquipmentStatus(b, true);
    flow.setCurrentPreparationOperation(QStringLiteral("Повторная проверка прибора C"));
    require(progressDetail->text().contains(QStringLiteral("Повторная проверка прибора C")),
        "corrected result did not restore current operation");
    require(progress->value() == 2, "corrected result did not advance confirmed progress");
    require(!start->isVisible() && state->text() == QStringLiteral("ОБНАРУЖЕНИЕ ОБОРУДОВАНИЯ…"),
        "corrected error left stale terminal status");
    flow.setEquipmentStatus(c, true);
    require(!progressDetail->text().contains(QStringLiteral("Выполняется:")),
        "completed preparation continued to display an active operation");
    require(progress->value() == progress->maximum(), "all confirmed results did not complete progress");
    require(start->isVisible() && state->text() == QStringLiteral("СТЕНД ГОТОВ"),
        "confirmed equipment not presented as ready");
    flow.beginStandCheck(QStringLiteral("TEST"), {a, b, c});
    require(progress->value() == 0 && !progressDetail->text().contains(QStringLiteral("Выполняется:")),
        "repeat retained previous progress or active operation");
    require(!start->isVisible() && !detail->text().contains(QStringLiteral("идентификатор A"))
        && !detail->text().contains(QStringLiteral(" · готово")),
        "previous equipment result leaked into repeat");

    const QStringList equipment{QStringLiteral("Подключение"), QStringLiteral("ИСД"),
        QStringLiteral("Вольтметр"), QStringLiteral("Генератор питания"), QStringLiteral("Генератор тестового напряжения"),
        QStringLiteral("Е20-10"), QStringLiteral("Конфигурация")};
    flow.resize(1100, 700);
    flow.beginStandCheck(QStringLiteral("TEST"), equipment);
    for (const auto& code : equipment) {
        const auto found = code == QStringLiteral("Генератор питания")
            ? QStringLiteral("Генератор питания найден COM9")
            : code == QStringLiteral("Генератор тестового напряжения")
                ? QStringLiteral("Генератор тестового напряжения найден COM14") : QString{};
        flow.setEquipmentStatus(code, true, found);
    }
    require(detail->text() == QStringLiteral(
        "АЦП найден\nВольтметр найден\nГенератор питания найден COM9\n"
        "Генератор тестового напряжения найден COM14\nНастройки загружены"),
        "successful BRP readiness must contain exactly five operator-facing lines");
    require(start->isVisible() && !progressDetail->isVisible(),
        "successful BRP readiness retained redundant progress text");
    saveHmiScreenshot(flow, QStringLiteral("00_ready_fixture"));
}

void testIndependentAkipReadiness()
{
    TuFlowWidget flow;
    flow.show();
    const auto main = QStringLiteral("Генератор питания");
    const auto active = QStringLiteral("Генератор тестового напряжения");
    auto* detail = flow.findChild<QLabel*>("tuReadyDetail");
    auto* state = flow.findChild<QLabel*>("tuReadyState");
    require(detail && state, "AKIP readiness widgets missing");
    flow.beginStandCheck(QStringLiteral("TEST"), {main, active});
    auto* isdProgress = flow.findChild<QProgressBar*>("tuIsdResetProgress");
    require(isdProgress && !isdProgress->isVisible(),
        "ISD reset progress must be initially hidden");
    flow.setCurrentPreparationOperation(QStringLiteral("Сброс ИСД: 48/240"));
    require(isdProgress->isVisible() && isdProgress->maximum() == 240
        && isdProgress->value() == 48,
        "ISD reset bar must follow actual acknowledged commands");
    flow.setCurrentPreparationOperation(QStringLiteral("Сброс ИСД завершён"));
    require(!isdProgress->isVisible(), "completed ISD reset bar must disappear");
    flow.setEquipmentStatus(main, true, QStringLiteral("Основной источник подтверждён"));
    require(detail->text().contains(main + QStringLiteral(" · готово"))
        && detail->text().contains(active + QStringLiteral(" · ожидание")),
        "unchecked active supply was incorrectly marked ready");
    flow.setEquipmentStatus(active, false, QStringLiteral("Активный источник не подтверждён"));
    require(detail->text().contains(main + QStringLiteral(" · готово"))
        && detail->text().contains(active + QStringLiteral(" · ошибка"))
        && state->text() == QStringLiteral("СТЕНД НЕ ГОТОВ"),
        "active failure obscured ready main supply");
    flow.setEquipmentStatus(active, true, QStringLiteral("Активный источник подтверждён"));
    require(state->text() == QStringLiteral("СТЕНД ГОТОВ"),
        "successful repeat did not restore readiness");
    flow.beginStandCheck(QStringLiteral("TEST"), {main, active});
    require(detail->text().contains(main + QStringLiteral(" · ожидание"))
        && detail->text().contains(active + QStringLiteral(" · ожидание")),
        "AKIP readiness leaked into the next check");
}

void testTelemetryProfilePresentation()
{
    // Use the same shipped profile as the application, not a duplicate address list.
    QFile file(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data/brp_addresses.json")));
    require(file.open(QIODevice::ReadOnly), "telemetry profile fixture missing");
    AddressSetModel model;
    require(model.restore(file.readAll()), "telemetry profile fixture invalid");
    const auto& specs = model.at(model.activeIndex()).specs;
    require(!specs.empty(), "telemetry profile must not be empty");

    BrpTuWindow physical(false); // No equipment interaction is started.
    const auto labels = physical.findChildren<QLabel*>(QStringLiteral("brpTelemetryChannel"));
    const auto* chart = static_cast<brp::ui::HistoryPlot*>(physical.findChild<QWidget*>("brpTelemetryHistogram"));
    require(chart != nullptr, "operator histogram missing");
    require(chart->bars().size() == 10 && labels.size() == 8
        && chart->bars().size() + labels.size() == static_cast<qsizetype>(specs.size()),
        "passive monitoring lost an address");
    std::set<std::string> seen;
    for (const auto& bar : chart->bars()) {
        require(!bar.valid && seen.insert(bar.address.toStdString()).second,
                "histogram fabricated a reading or repeated an address");
    }
    for (const auto* label : labels) {
        const auto address = label->property("telemetryAddress").toString().toStdString();
        require(seen.insert(address).second && label->property("telemetryDiscrete").toBool()
            && !label->property("telemetryAvailable").toBool(), "invalid discrete indicator before acquisition");
    }
    for (const auto& spec : specs)
        require(seen.count(spec.address) == 1, "profile address is missing from presentation");

    // Exercise presentation only, with generic test inputs (no hardware profile expansion).
    TestPage page;
    page.setTelemetryProfile({{QStringLiteral("sample-a"), QStringLiteral("A"), false},
                              {QStringLiteral("sample-b"), QStringLiteral("B"), true}});
    tu::ScenarioRunResult run;
    run.objectSerial = "DEMO";
    run.scenarioTitle = "Имитация · испытание по ТУ";
    run.steps = {{"rs485", "Интерфейс", "3.2.1.12.1", tu::RunVerdict::Ok},
                 {"pos", "ПОС1–ПОС4", "3.2.1.6.3"},
                 {"bb", "ББ СУ · ББ ПР", "3.2.1.7.3"},
                 {"eptm", "Ептм", "3.2.1.7.3", tu::RunVerdict::NotRun, {}, {}, {}, false, false, "ЯГР-4"},
                 {"pna", "ПНА", "3.2.1.6.7–3.2.1.6.8"},
                 {"command", "Команда 1", "3.2.1.8.1–3.2.1.8.2"},
                 {"contacts", "Uск1–Uск4", "3.2.1.10.1"}};
    page.beginRun(run);
    page.show();
    page.setStage(0, QStringLiteral("First"), QStringLiteral("Graph"));
    const auto cells = page.findChildren<QLabel*>(QStringLiteral("brpTelemetryChannel"));
    auto* histogram = static_cast<brp::ui::HistoryPlot*>(page.findChild<QWidget*>("brpTelemetryHistogram"));
    require(histogram && histogram->isVisible() && histogram->bars().size() == 1
        && !histogram->bars().front().valid, "operator histogram omitted missing analog channel");
    require(cells.size() == 1 && cells.front()->isVisible(), "redundant analog label or missing discrete indicator");
    const auto* bit = cells.front();
    require(bit->accessibleName().contains(QStringLiteral("нет данных")), "unavailable state not exposed");
    QVector<TelemetryChannelReading> values(2);
    values[0].minimum = values[0].maximum = 0;
    page.setTelemetrySnapshot(QStringLiteral("test"), values);
    require(histogram->bars().front().valid && histogram->bars().front().value == 0
        && !bit->property("telemetryAvailable").toBool(), "real zero and unavailable readings were conflated");
    values[0].minimum = values[0].maximum = 341;
    values[0].maximum = 400;
    values[0].mean = 370;
    values[0].current = 341;
    values[0].interrupted = true;
    values[1].minimum = 0;
    values[1].maximum = 1;
    page.setTelemetrySnapshot(QStringLiteral("новый снимок"), values);
    require(histogram->bars().front().valid && histogram->bars().front().value == 341
        && histogram->bars().front().statistics->maximum == 400
        && histogram->bars().front().statistics->mean == 370
        && histogram->bars().front().interrupted
        && bit->accessibleName().endsWith(QStringLiteral("0 и 1")),
        "quality layer replaced a usable code or collapsed the mixed bit");
    page.setStage(1, QStringLiteral("Second"), QStringLiteral("sample-a"), QStringLiteral("В"));
    require(histogram->isVisible() && histogram->bars().front().valid && bit->isVisible(),
            "telemetry disappeared on stage change");
    page.clearTelemetrySnapshot();
    require(histogram->bars().size() == 1 && !histogram->bars().front().valid
        && !bit->property("telemetryAvailable").toBool(), "HMI retained stale values");
    page.setTelemetrySnapshot(QStringLiteral("malformed fixture"), values.mid(0, 1));
    require(!histogram->bars().front().valid && !bit->property("telemetryAvailable").toBool(),
            "partial snapshot assigned a mismatched reading");

    // Снимок компоновки с полным набором адресов и синтетическими отсчётами.
    QVector<TelemetryChannelDefinition> channels;
    QVector<TelemetryChannelReading> readings;
    QString active;
    for (const auto& bar : chart->bars()) {
        const int i = channels.size();
        if (i == 2) active = bar.address;
        channels.append({bar.address, bar.name, false});
        const unsigned readingCodes[] = {380, 520, 841, 101, 600, 310, 725, 160, 240, 85};
        const unsigned code = readingCodes[i];
        readings.append({code - 65, code + 25, {}, double(code - 20), i == 2, code});
    }
    for (int i = 0; i < labels.size(); ++i) {
        const auto* item = labels[i];
        channels.append({item->property("telemetryAddress").toString(),
                         item->accessibleName().section(QStringLiteral(" · "), 0, 0), true});
        if (i == 0) readings.append(TelemetryChannelReading{});
        else if (i == 1) readings.append({0, 1});
        else readings.append({unsigned(i % 2), unsigned(i % 2)});
    }
    TestPage layout;
    layout.setTelemetryProfile(channels);
    layout.beginRun(run);
    layout.show();
    layout.setStage(1, QStringLiteral("ПОС3 · измерение 3,3 В"), active, QStringLiteral("В"),
                    QStringLiteral("ЯГР мин., В"), QStringLiteral("ЯГР макс., В"), false, std::pair{0.0, 3.3});
    layout.setTelemetrySnapshot(QStringLiteral("M16 · приём данных"), readings);
    const auto gap = std::numeric_limits<double>::quiet_NaN();
    layout.setSeries({2.25, 2.30, 2.20, gap, gap, 2.22, 2.30, 2.27},
                     {2.32, 2.37, 2.28, gap, gap, 2.30, 2.38, 2.34},
                     {false, false, false, true, true, false, false, false},
                     {0.0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7});
    layout.setVoltage({}, QStringLiteral("3,298 В"), QStringLiteral("0,012 В"), {}, QStringLiteral("0,0495 В"));
    tu::hardware::PowerState power;
    power.outputEnabled = true;
    power.measuredVoltageV = 27.0;
    power.measuredCurrentA = 0.4;
    auto stimulus = power;
    stimulus.measuredVoltageV = 3.3;
    stimulus.measuredCurrentA = 0.002;
    layout.appendPowerSample(power, stimulus);
    layout.setProgress(QStringLiteral("Измерительная точка готова"), true);
    for (const auto& screen : {QSize(1600, 900), QSize(1366, 768)}) {
        const auto scale = layout.devicePixelRatioF();
        const QSize logical(qRound(screen.width() / scale), qRound(screen.height() / scale));
        layout.resize(logical);
        QApplication::processEvents();
        if (layout.size() != logical)
            throw std::runtime_error(QStringLiteral("operator viewport %1x%2, expected %3x%4")
                .arg(layout.width()).arg(layout.height()).arg(logical.width()).arg(logical.height()).toStdString());
        auto* bars = layout.findChild<QWidget*>("brpTelemetryHistogram");
        require(bars && bars->width() >= 700 && bars->isVisible(), "analog plot was clipped");
        for (auto* toggle : layout.findChildren<QLabel*>("brpTelemetryChannel")) {
            const QRect rect(toggle->mapTo(&layout, QPoint{}), toggle->size());
            require(toggle->isVisible() && layout.rect().contains(rect), "discrete signal is outside viewport");
        }
        const auto* viewport = layout.findChild<QScrollArea*>("brpStageViewport")->viewport();
        const auto* instruments = layout.findChild<QWidget*>("brpInstrumentPanel");
        const auto* measure = layout.findChild<QPushButton*>("brpMeasureAction");
        const QRect instrumentRect(instruments->mapTo(&layout, QPoint{}), instruments->size());
        require(instruments->isVisible() && layout.rect().contains(instrumentRect)
            && !viewport->isAncestorOf(instruments), "instrument footer scrolled out of view");
        const QRect actionRect(measure->mapTo(&layout, QPoint{}), measure->size());
        require(layout.rect().contains(actionRect) && !viewport->isAncestorOf(measure),
                "primary action clipped by compact viewport");
        saveHmiScreenshot(layout, QStringLiteral("hmi_%1_%2").arg(screen.width()).arg(scale * 100, 0, 'f', 0));
    }
    const auto* instruments = layout.findChild<QWidget*>("brpInstrumentPanel");
    const auto instrumentPosition = instruments->mapTo(&layout, QPoint{});
    const auto scale = layout.devicePixelRatioF();
    const auto suffix = QString::number(scale * 100, 'f', 0);
    layout.setStage(4, QStringLiteral("ПНА · контроль состояния"), channels[10].address, QStringLiteral("бит"));
    layout.setDiscreteExpectation(0, 0.0);
    readings[10] = {0, 0};
    layout.setTelemetrySnapshot(QStringLiteral("M16 · приём данных"), readings);
    layout.setLiveTrend({}, {{12.0, 3.298}, {12.7, 2.3}, {13.3, 0.01}, {14.1, 0.005}}, 15.0);
    QApplication::processEvents();
    require(instruments->isVisible() && instruments->mapTo(&layout, QPoint{}) == instrumentPosition
        && layout.findChild<QLabel*>("brpV7Latest")->text() == QStringLiteral("3,298 В")
        && !layout.findChild<QWidget*>("tuStageHistory")->isVisible()
        && layout.findChild<QWidget*>("brpLiveTrend")->isVisible()
        && layout.findChild<QLabel*>("brpExpectedDiscrete")->text().contains(QStringLiteral("Ожидается 0"))
        && layout.findChild<QLabel*>("brpActualDiscrete")->property("telemetryAvailable").toBool(),
        "instruments moved or last V7 reading was cleared on the discrete stage");
    layout.setLiveMeterReading(0.005);
    saveHmiScreenshot(layout, QStringLiteral("hmi_discrete_1366_") + suffix);
}

void saveHmiScreenshot(QWidget& window, const QString& name)
{
    const auto directory = qEnvironmentVariable("BRP_HMI_SCREENSHOT_DIR");
    if (directory.isEmpty()) return;
    require(QDir().mkpath(directory), "cannot create HMI screenshot directory");
    QCoreApplication::processEvents();
    require(window.grab().save(QDir(directory).filePath(name + QStringLiteral(".png"))),
            "cannot save HMI screenshot");
}

bool telemetryVisibleAndLive(QWidget& window)
{
    const auto labels = window.findChildren<QLabel*>(QStringLiteral("brpTelemetryChannel"));
    const auto* histogram = static_cast<brp::ui::HistoryPlot*>(window.findChild<QWidget*>("brpTelemetryHistogram"));
    if (!histogram || !histogram->isVisible() || labels.isEmpty()) return false;
    return std::all_of(labels.cbegin(), labels.cend(), [&](const QLabel* label) {
        if (!label->property("telemetryAvailable").toBool()) return false;
        if (label->property("telemetryDiscrete").toBool()) return label->isVisible();
        const auto address = label->property("telemetryAddress").toString();
        return std::any_of(histogram->bars().cbegin(), histogram->bars().cend(),
            [&](const auto& bar) { return bar.address == address && bar.valid; });
    });
}

void testInstrumentPanel()
{
    TestPage page;
    tu::ScenarioRunResult run;
    run.steps = {{"common", "Common", "A"}, {"point", "Point", "B"}};
    page.beginRun(run);
    page.show();
    page.setStage(0, QStringLiteral("Common"), QStringLiteral("M16"));
    auto* panel = page.findChild<QWidget*>("brpInstrumentPanel");
    auto* main = page.findChild<QLabel*>("brpMainVoltage");
    auto* current = page.findChild<QLabel*>("brpMainCurrent");
    auto* output = page.findChild<QLabel*>("brpMainOutput");
    auto* stimulus = page.findChild<QLabel*>("brpStimulusVoltage");
    auto* meter = page.findChild<QLabel*>("brpV7Latest");
    require(panel && panel->isVisible() && main && current && output && stimulus && meter
        && panel->findChildren<QPushButton*>().isEmpty(), "instrument panel missing or writable");
    require(main->text() == QStringLiteral("—") && current->text() == QStringLiteral("Ток: —")
        && stimulus->text() == QStringLiteral("—") && meter->text() == QStringLiteral("—"),
        "instrument panel invented initial readings");
    tu::hardware::PowerState state;
    state.measuredVoltageV = 27.008;
    state.measuredCurrentA = 0.384;
    state.outputEnabled = true;
    page.appendPowerSample(state, std::nullopt);
    require(main->text() == QStringLiteral("27.008 В") && current->text() == QStringLiteral("Ток: 0.384 А")
        && output->text() == QStringLiteral("Выход включён") && stimulus->text() == QStringLiteral("—"),
        "instrument sample mapping incorrect");
    page.setStage(1, QStringLiteral("Point"), QStringLiteral("M16"), QStringLiteral("В"));
    require(panel->isVisible() && main->text() == QStringLiteral("27.008 В"), "panel lost on stage transition");
    page.setVoltage(QStringLiteral("0.000 В"), {}, {});
    require(meter->text() == QStringLiteral("0.000 В"), "real meter zero hidden");
    page.setVoltage(QStringLiteral("0.000 В"), QStringLiteral("0.012 В"), QStringLiteral("0.012 В"));
    require(meter->text() == QStringLiteral("0.012 В"), "meter latest reading not shown");
    page.appendPowerSample(std::nullopt, tu::hardware::PowerState{}, QStringLiteral("test error"));
    require(main->text() == QStringLiteral("—") && current->text() == QStringLiteral("Ток: —")
        && output->text() == QStringLiteral("Ошибка чтения") && stimulus->text() == QStringLiteral("0.000 В"),
        "power error or real zero lost");
    page.beginRun(run);
    require(main->text() == QStringLiteral("—") && stimulus->text() == QStringLiteral("—")
        && meter->text() == QStringLiteral("—"), "instrument reading leaked into a new run");
}

void testPreviousVoltageRemainsVisible()
{
    TestPage page;
    tu::ScenarioRunResult run;
    run.steps = {{"zero", "ББ СУ · 0 В", "3.2.1.7.3"}, {"mid", "ББ СУ · 20 В", "3.2.1.7.3"}};
    page.beginRun(run);
    page.resize(1100, 700);
    page.show();
    page.setStage(0, QStringLiteral("ББ СУ · 0 В"), QStringLiteral("M16"), QStringLiteral("В"));
    page.setVoltage(QStringLiteral("-0.030 В"), {}, {});
    auto* meter = page.findChild<QLabel*>("brpV7Latest");
    auto* previous = page.findChild<QLabel*>("brpPreviousVoltage");
    require(meter && previous && meter->text() == QStringLiteral("-0.030 В"), "V7 reading not visible");
    QVector<double> raw(512, 0.1);
    raw[255] = 0.6;
    QVector<double> averages(32, 0.1);
    averages[15] += (0.6 - 0.1) / 16;
    page.setVoltageSeries(raw, averages, 0.1, 0.12, 0.15);
    auto* plot = page.findChild<QWidget*>("tuStageHistory");
    require(plot && plot->isVisible(), "completed voltage graph is missing");
    const auto rendered = plot->grab().toImage();
    int redPixels = 0;
    // Учитываем точки внутри поля графика. Красный элемент легенды находится ниже.
    for (int y = 33; y < rendered.height() - 70; ++y)
        for (int x = 53; x < rendered.width() - 14; ++x)
            if (rendered.pixelColor(x, y) == QColor("#ef5a5a")) ++redPixels;
    require(redPixels > 0, "a raw outlier was not highlighted on the voltage graph");
    page.setVoltage(QStringLiteral("-0.030 В"), QStringLiteral("0.024 В"), QStringLiteral("0.430 В"));
    page.setStage(1, QStringLiteral("ББ СУ · 20 В"), QStringLiteral("M16"), QStringLiteral("В"), {}, {}, true);
    require(previous->isVisible() && previous->text().contains(QStringLiteral("ББ СУ · 0 В"))
            && meter->text() == QStringLiteral("0.024 В"), "previous readings were erased upon stage advance");
    page.startVoltagePlot();
    require(!previous->isVisible() && meter->text() == QStringLiteral("0.024 В")
        && meter->toolTip().contains(QStringLiteral("Последнее")), "last V7 value vanished or looked current");
    page.setLiveTrend({{5.0, 0.0}, {5.4, 1.0}, {5.8, 3.3}, {6.2, 3.3}, {6.6, 3.3},
                      {7.0, 3.3}, {7.4, 3.3}, {7.8, 2.1}, {8.2, 0.15}, {8.6, 0.0}},
                      {{5.2, 0.1}, {5.8, 3.28}, {6.7, 3.298}, {7.5, 3.28}, {8.1, 0.2}}, 10.0);
    require(page.findChild<QWidget*>("brpLiveTrend")->isVisible() && !plot->isVisible(),
            "live M16 and V7 trend missing before the next measurement");
    saveHmiScreenshot(page, QStringLiteral("hmi_live_voltage_fall"));
}

void testStageSections()
{
    TestPage page;
    tu::ScenarioRunResult run;
    run.steps = {{"common", "M16", "3.2.1.6–3.2.1.13"},
        {"bb_su", "ББ СУ", "3.2.1.7.3"}, {"eptm", "Ептм", "3.2.1.7.3"},
        {"pos1", "ПОС1", "3.2.1.6.3"}, {"yasm", "ЛПИ", "3.2.1.12.1"}};
    run.steps[1].equipmentGroup = run.steps[3].equipmentGroup = "ЯГР‑3";
    run.steps[2].equipmentGroup = "ЯГР‑4";
    run.steps[4].equipmentGroup = "ЯСМ";
    page.beginRun(run);
    const auto* bbSu = page.findChild<QWidget*>("tuRequirement_bb_su");
    const auto* eptm = page.findChild<QWidget*>("tuRequirement_eptm");
    const auto* pos = page.findChild<QWidget*>("tuRequirement_pos1");
    const auto* yasm = page.findChild<QWidget*>("tuRequirement_yasm");
    const auto* description = page.findChild<QLabel*>("tuRequirementDescription_bb_su");
    require(description && description->text() == QStringLiteral("ББ СУ"),
        "requirement description missing");
    page.setStage(1, QStringLiteral("ББ СУ"), QStringLiteral("M16"));
    require(page.findChild<QLabel*>("brpCurrentRequirement")->text().contains(QStringLiteral("3.2.1.7.3")),
        "active requirement not displayed");
    require(bbSu && eptm && pos && yasm && bbSu->parentWidget() == pos->parentWidget()
        && bbSu->parentWidget() != eptm->parentWidget() && eptm->parentWidget() != yasm->parentWidget(),
        "steps from different cells were merged or YAGR-3 was split");
    run.steps[1].verdict = tu::RunVerdict::Ok;
    page.setStageResult(1, run.steps[1]);
    require(page.findChild<QLabel*>("tuRequirementStatus_bb_su")->text() == QStringLiteral("НОРМА")
        && page.findChild<QLabel*>("tuRequirementStatus_eptm")->text() == QStringLiteral("ОЖИДАЕТ"),
        "YAGR-3 result changed the corresponding YAGR-4 row");
}

template <typename Predicate>
bool waitUntil(Predicate condition, int timeout = 8000)
{
    QElapsedTimer clock;
    clock.start();
    while (!condition() && clock.elapsed() < timeout) {
        QCoreApplication::processEvents();
        QThread::msleep(10);
    }
    return condition();
}

#ifdef Q_OS_LINUX
void testAkipOutputStatusWithoutCurrentTelemetry()
{
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    require(master >= 0, "cannot create AKIP PTY");
    struct FdGuard { int fd; ~FdGuard() { close(fd); } } guard{master};
    require(grantpt(master) == 0 && unlockpt(master) == 0, "cannot unlock AKIP PTY");
    const char* slave = ptsname(master);
    require(slave != nullptr, "cannot resolve AKIP PTY");

    tu::hardware::AkipConfig config;
    config.portName = slave;
    config.timeoutMilliseconds = 300;
    auto verification = QtConcurrent::run([config] {
        tu::hardware::Akip1160 supply(config, true);
        bool currentReadFailed = false;
        try {
            supply.readOutput();
        } catch (const std::exception&) {
            // Последовательность SCPI ниже проверяет, что отказ произошёл именно на чтении тока.
            currentReadFailed = true;
        }
        const bool confirmedOn = supply.outputEnabled();
        const bool confirmedOff = !supply.outputEnabled();
        return currentReadFailed && confirmedOn && confirmedOff;
    });

    // Отклоняем только измерение тока. Состояние выхода доступно независимо.
    QByteArray pending;
    QList<QByteArray> commands;
    bool on = true;
    require(waitUntil([&] {
        char buffer[128];
        const auto count = read(master, buffer, sizeof(buffer));
        if (count > 0) pending.append(buffer, static_cast<qsizetype>(count));
        for (auto newline = pending.indexOf('\n'); newline >= 0; newline = pending.indexOf('\n')) {
            const auto command = pending.left(newline).trimmed();
            pending.remove(0, newline + 1);
            commands.append(command);
            QByteArray reply = "ERROR\n";
            if (command == "MEAS:VOLT?") reply = "27.000\n";
            if (command == "OUTP?") reply = std::exchange(on, false) ? "ON\n" : "OFF\n";
            require(write(master, reply.constData(), static_cast<std::size_t>(reply.size())) == reply.size(),
                    "could not send an AKIP PTY reply");
        }
        return verification.isFinished();
    }, 3000), "AKIP PTY verification timed out");
    require(verification.result(), "a diagnostic current error interfered with AKIP ON/OFF confirmation");
    require(commands == QList<QByteArray>{"MEAS:VOLT?", "MEAS:CURR?", "OUTP?", "OUTP?"},
            "AKIP output confirmation queried voltage or current diagnostics");
}
void testAkipProtectionAndVoltageWithoutWorkingCurrentSetpoint()
{
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    require(master >= 0, "cannot create AKIP PTY");
    struct FdGuard { int fd; ~FdGuard() { close(fd); } } guard{master};
    require(grantpt(master) == 0 && unlockpt(master) == 0, "cannot unlock AKIP PTY");
    const char* slave = ptsname(master);
    require(slave != nullptr, "cannot resolve AKIP PTY");

    tu::hardware::AkipConfig config;
    config.portName = slave;
    config.timeoutMilliseconds = 300;
    config.overvoltageLimitV = 42.0;
    auto verification = QtConcurrent::run([config] {
        tu::hardware::Akip1160 supply(config, true);
        supply.configureProtectionOff(42.0, 0.500);
        supply.setVoltage(1.0);
        supply.setOutput(true);
        return supply.outputEnabled();
    });

    QByteArray pending;
    QList<QByteArray> commands;
    bool outputOn = false;
    require(waitUntil([&] {
        char buffer[128];
        const auto count = read(master, buffer, sizeof(buffer));
        if (count > 0) pending.append(buffer, static_cast<qsizetype>(count));
        for (auto newline = pending.indexOf('\n'); newline >= 0; newline = pending.indexOf('\n')) {
            const auto command = pending.left(newline).trimmed();
            pending.remove(0, newline + 1);
            commands.append(command);
            QByteArray reply;
            if (command == "*IDN?") reply = "Vendor,AKIP-1160/6,TEST,FV:1.0\n";
            else if (command == "OUTP?") reply = outputOn ? "ON\n" : "OFF\n";
            else if (command == "VOLT:LIM?") reply = "42.000\n";
            else if (command == "CURR:LIM?") reply = "0.500\n";
            else if (command == "VOLT?") reply = "1.000\n";
            else if (command == "OUTP ON") outputOn = true;
            if (!reply.isEmpty())
                require(write(master, reply.constData(), static_cast<std::size_t>(reply.size())) == reply.size(),
                        "cannot send AKIP PTY reply");
        }
        return verification.isFinished();
    }, 5000), "AKIP protection/voltage sequence timed out");
    require(verification.result(), "AKIP did not enable after OVP/OCP and voltage confirmation");
    require(std::none_of(commands.begin(), commands.end(), [](const QByteArray& command) {
        return command == "CURR?" || (command.startsWith("CURR ") && !command.startsWith("CURR:LIM "));
    }), "working-current CURR command must not be issued");
    const auto ovpWrite = commands.indexOf("VOLT:LIM 42.000");
    const auto ocpWrite = commands.indexOf("CURR:LIM 0.500");
    const auto ovpRead = commands.indexOf("VOLT:LIM?");
    const auto ocpRead = commands.indexOf("CURR:LIM?");
    require(ovpWrite >= 0 && ocpWrite >= 0 && ovpRead > ovpWrite && ocpRead > ocpWrite,
            "stand preparation must write OVP/OCP before readback verification");
}
#endif

void testIsdPreparation()
{
    using tu::hardware::IsdPreparedState;
    IsdPreparedState cached;
    const IsdPreparedState::Baseline baseline{48, 96, 96, 30};
    require(!cached.matches("192.168.0.101", baseline), "unprepared ISD was reused");
    cached.confirm("192.168.0.101", baseline);
    require(cached.matches("192.168.0.101", baseline)
        && cached.matches("192.168.0.101", baseline), "new scenario lost the prepared ISD baseline");
    require(!cached.matches("192.168.0.102", baseline)
        && !cached.matches("192.168.0.101", {64, 96, 96, 30}), "ISD cache ignored a host or baseline change");
    cached.invalidate();
    require(!cached.matches("192.168.0.101", baseline), "invalidated ISD baseline was reused");

    tu::hardware::AkipConfig supply;
    supply.expectedSerial = "10001";
    require(tu::hardware::matchesAkipIdentity("Vendor,AKIP-1160/6,10001,FV:V5.1", supply)
        && !tu::hardware::matchesAkipIdentity("Vendor,AKIP-1160/6,10002,FV:V5.1", supply)
        && !tu::hardware::matchesAkipIdentity("Vendor,AKIP-1160/5,10001,FV:V5.1", supply),
        "equipment discovery confused two supplies or models");
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost, 0), "loopback ISD could not start");
    QStringList paths;
    bool reject = false;
    bool timeoutFirst = false;
    bool rejectRecoverable = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto* socket = server.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
            if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) return;
            const auto request = socket->readAll();
            const auto fields = request.left(request.indexOf("\r\n")).split(' ');
            if (fields.size() < 2) return;
            paths.append(QString::fromLatin1(fields[1]));
            if (std::exchange(timeoutFirst, false)) return;
            const QByteArray body = rejectRecoverable && paths.back() == "/type=3num=2val=0"
                ? "Komanda ne vypolnena! Modul ne otvechaet 5!"
                : reject && paths.size() == 2 ? "FAIL" : "OK";
            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                          + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });

    // Первичная проверка ИСД устанавливает только TCP-соединение.
    // Прошивка может не обслуживать GET /, поэтому HTTP-запросы здесь не нужны.
    {
        tu::hardware::IsdRouter isd({"127.0.0.1", server.serverPort(), 500});
        require(isd.probe().find("TCP-") != std::string::npos,
                "non-mutating ISD connectivity probe did not report TCP status");
        QCoreApplication::processEvents();
        require(paths.isEmpty(), "ISD probe incorrectly issued an HTTP request to /");
    }

    const auto run = [port = server.serverPort()] {
        try {
            tu::hardware::IsdRouter isd({"127.0.0.1", port, 500});
            return isd.prepareYagr(1, 2, 2, 30);
        } catch (const std::exception&) {
            return 0u;
        }
    };
    auto success = QtConcurrent::run(run);
    require(waitUntil([&] { return success.isFinished(); }), "ISD preparation timed out");
    require(success.result() == 5, "ISD did not acknowledge every OFF");
    const QStringList expected{"/type=3num=1val=0", "/type=3num=2val=0",
        "/type=2num=1val=0", "/type=1num=1val=0work=0", "/type=1num=2val=0work=0"};
    require(paths == expected, "ISD used the wrong baseline commands");

    paths.clear();
    timeoutFirst = true;
    auto repeatOff = QtConcurrent::run(run);
    require(waitUntil([&] { return repeatOff.isFinished(); }) && repeatOff.result() == 5
        && paths.size() == 6 && paths[0] == expected[0] && paths.sliced(1) == expected,
        "ISD did not safely repeat an OFF with lost acknowledgement");

    paths.clear();
    timeoutFirst = true;
    auto singleOn = QtConcurrent::run([port = server.serverPort()] {
        tu::hardware::IsdRouter isd({"127.0.0.1", port, 250});
        try {
            isd.setSwitch(2, 1, true);
            return false;
        } catch (const std::exception&) {
            return true;
        }
    });
    require(waitUntil([&] { return singleOn.isFinished(); }) && singleOn.result()
        && paths == QStringList{"/type=2num=1val=1"}, "ISD repeated an ON with lost acknowledgement");

    std::atomic_bool cancelPulse{false};
    const auto pulse = [port = server.serverPort(), &cancelPulse] {
        tu::hardware::IsdRouter isd({"127.0.0.1", port, 250});
        try {
            return isd.pulseSwitch(2, 1, 5000, cancelPulse);
        } catch (const std::exception&) {
            return false;
        }
    };
    paths.clear();
    auto cancelled = QtConcurrent::run(pulse);
    require(waitUntil([&] { return paths.size() == 1; }), "pulse never sent ON");
    cancelPulse.store(true);
    require(waitUntil([&] { return cancelled.isFinished(); }, 1500) && cancelled.result()
        && paths == QStringList{"/type=2num=1val=1", "/type=2num=1val=0"},
        "cancelled pulse did not confirm an immediate OFF");

    paths.clear();
    cancelPulse.store(false);
    timeoutFirst = true;
    auto lostOn = QtConcurrent::run(pulse);
    require(waitUntil([&] { return lostOn.isFinished(); }) && !lostOn.result()
        && paths == QStringList{"/type=2num=1val=1", "/type=2num=1val=0"},
        "pulse with unknown ON state was not dismantled with OFF");

    paths.clear();
    auto fullContactRange = QtConcurrent::run([port = server.serverPort()] {
        tu::hardware::IsdRouter isd({"127.0.0.1", port, 500});
        return isd.prepareYagr(64, 1, 1, 20);
    });
    require(waitUntil([&] { return fullContactRange.isFinished(); }), "full ISD baseline timed out");
    require(fullContactRange.result() == 66
        && paths.at(41) == "/type=2num=41val=0"
        && paths.at(46) == "/type=2num=46val=0"
        && paths.at(64) == "/type=2num=64val=0"
        && paths.back() == "/type=1num=1val=0work=0", "ISD omitted the YAGR-4 relays");

    paths.clear();
    reject = true;
    auto failure = QtConcurrent::run(run);
    require(waitUntil([&] { return failure.isFinished(); }), "rejected preparation timed out");
    require(failure.result() == 0 && paths.size() == 2, "ISD continued after a rejected OFF");

    // A recoverable firmware NACK retries only the current address. Preserve
    // the acknowledged prefix even when the worker/router instance is replaced.
    paths.clear();
    reject = false;
    rejectRecoverable = true;
    const auto prepareWithProgress = [port = server.serverPort()](tu::hardware::IsdPreparationProgress progress) {
        tu::hardware::IsdRouter isd({"127.0.0.1", port, 500});
        try {
            isd.prepareYagr(1, 2, 2, 30, &progress);
        } catch (const std::exception&) {}
        return progress;
    };
    auto interrupted = QtConcurrent::run(prepareWithProgress, tu::hardware::IsdPreparationProgress{});
    require(waitUntil([&] { return interrupted.isFinished(); }), "recoverable ISD failure timed out");
    const auto saved = interrupted.result();
    require(saved.retryable && saved.acknowledged == 1 && saved.total == 5
        && paths == QStringList{expected[0], expected[1], expected[1], expected[1]},
        "recoverable NACK replayed acknowledged OFFs or lost the cursor");
    rejectRecoverable = false;
    paths.clear();
    auto resumed = QtConcurrent::run(prepareWithProgress, saved);
    require(waitUntil([&] { return resumed.isFinished(); }), "ISD resume timed out");
    const auto done = resumed.result();
    require(!done.retryable && done.acknowledged == 5 && done.total == 5
        && paths == expected.sliced(1), "ISD resume did not continue from the failed OFF");
}

void testManualIsdConfiguration()
{
    // Тест проверяет только интерфейс и карту маршрутов.
    // Тест не открывает сетевых соединений и не управляет реле и питанием.
    BrpTuWindow real(false);
    real.show();
    for (const auto* name : {"brpVoltageMethod", "brpTestScope", "brpEditTestScope"}) {
        auto* control = real.findChild<QWidget*>(name);
        require(control && !control->isHidden(), "engineering build must retain test and evaluation controls");
    }
    auto* formalPort = real.findChild<QWidget*>("brpRs485Port");
    require(formalPort && formalPort->isHidden(), "formal route must not offer a COM-port selection");
    auto* manual = real.findChild<QPushButton*>("brpManualOpen");
    require(manual, "manual engineering mode is missing");
    manual->click();
    auto* host = real.findChild<QLineEdit*>("brpIsdHost");
    auto* routes = real.findChild<QComboBox*>("brpIsdRoute");
    auto* probe = real.findChild<QPushButton*>("brpIsdProbe");
    auto* off = real.findChild<QPushButton*>("brpIsdRouteOff");
    auto* pulse = real.findChild<QPushButton*>("brpIsdRoutePulse");
    auto* arm = real.findChild<QCheckBox*>("brpIsdArm");
    auto* log = real.findChild<QPlainTextEdit*>("brpLog");
    auto* bbPr = real.findChild<QPushButton*>("brpIssueBbPr");
    require(host && host->text() == QStringLiteral("192.168.0.101"),
            "ISD host was not initialized from the stand profile");
    auto* holdStart = real.findChild<QPushButton*>("brpManualHoldStart");
    auto* holdStop = real.findChild<QPushButton*>("brpManualHoldStop");
    auto* target = real.findChild<QComboBox*>("brpManualHoldTarget");
    auto* meterLocation = real.findChild<QComboBox*>("brpManualHoldMeterLocation");
    require(routes && routes->count() >= 8 && probe && off && pulse && arm && holdStart && holdStop && target
            && meterLocation && meterLocation->findData(QStringLiteral("yagr_input")) >= 0,
            "manual route map or controlled hold is missing");
    int bbSu = -1;
    for (int index = 0; index < routes->count(); ++index)
        if (routes->itemText(index).startsWith(QStringLiteral("ББ СУ"))) bbSu = index;
    require(bbSu >= 0, "X5 route not available for controlled hold");
    routes->setCurrentIndex(bbSu);
    require(target->count() == 3 && !off->isEnabled() && !pulse->isEnabled(),
            "X5 must not be controlled as an uncontrolled direct relay pulse");
    require(probe->isEnabled() && !holdStart->isEnabled() && !holdStop->isEnabled(),
            "manual hold must not energize without preparation, live M16 and operator arm");
    auto* wiring = real.findChild<QPushButton*>("brpYagrWiring");
    auto* dry = real.findChild<QComboBox*>("brpDryContactChannel");
    auto* dryTest = real.findChild<QPushButton*>("brpDryContactTest");
    require(wiring && dry && dry->count() == 6 && dryTest && !dryTest->isEnabled()
            && dry->findText(QStringLiteral("Контроль стирания")) >= 0
            && dry->findText(QStringLiteral("Исправность")) >= 0,
             "manual dry-contact routes must include both service channels and require a live stream");
    wiring->click();
    const auto tables = real.findChildren<QTableWidget*>();
    require(std::any_of(tables.cbegin(), tables.cend(), [](const auto* table) {
        return table->rowCount() == 18 && table->columnCount() == 6
            && table->item(5, 3)->text().contains(QStringLiteral("X5/13,18"))
            && table->item(6, 5)->text().contains(QStringLiteral("num=41"))
            && table->item(8, 5)->text().contains(QStringLiteral("num=25"));
    }), "wiring table does not expose the documented cable and relay routes");
    for (int index = 0; index < routes->count(); ++index)
        if (routes->itemText(index).startsWith(QStringLiteral("Ептм"))) routes->setCurrentIndex(index);
    require(target->findData(2.0) >= 0, "ETM manual 2 V point is missing");
    routes->setCurrentIndex(bbSu);
    require(target->findData(2.0) < 0, "ETM-only 2 V point leaked into YAGR-3");
    arm->setChecked(true);
    routes->setCurrentIndex(1);
    require(!arm->isChecked() && !pulse->isEnabled(),
            "operator confirmation persisted after changing the physical ISD route");
    arm->setChecked(true);
    meterLocation->setCurrentIndex(meterLocation->findData(QStringLiteral("yagr_input")));
    require(!arm->isChecked() && !holdStart->isEnabled(),
            "changing V7 connection retained the previous operator confirmation");
    require(bbPr && log, "BB PR manual action is not available");
    const int selectedRoute = routes->currentIndex();
    bbPr->click();
    require(log->toPlainText().contains(QStringLiteral("выход bb_pr_signal не задан"), Qt::CaseInsensitive),
            "BB PR action silently treated the analog contact pair as pulse source");
    require(routes->currentIndex() == selectedRoute,
            "unavailable BB PR output selected an unrelated ISD route");
}

QString readText(const QString& path);

void testWindow()
{
    const QTemporaryDir diagnostics;
    require(diagnostics.isValid(), "diagnostics directory could not be created");
    const auto previousReports = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", diagnostics.path().toLocal8Bit());
    BrpTuWindow window(true);
    window.resize(QSize(1366, 768) / window.devicePixelRatioF());
    window.show();
    auto* mode = window.findChild<QComboBox*>("brpInterfaceMode");
    auto* list = window.findChild<QComboBox*>("brpCheckList");
    auto* start = window.findChild<QPushButton*>("brpInterfaceStart");
    auto* stop = window.findChild<QPushButton*>("brpInterfaceStop");
    auto* capture = window.findChild<QPushButton*>("brpCapture");
    auto* log = window.findChild<QPlainTextEdit*>("brpLog");
    auto* status = window.findChild<QLabel*>("brpInterfaceStatus");
    auto* manual = window.findChild<QPushButton*>("brpManualOpen");
    auto* voltageMethod = window.findChild<QComboBox*>("brpVoltageMethod");
    require(voltageMethod && voltageMethod->currentData().toBool() && voltageMethod->count() == 2,
            "average16 is not the default or the instantaneous method is missing");
    voltageMethod->setCurrentIndex(1);
    require(mode && list && start && stop && capture && log && status && manual, "BRP controls are missing");
    manual->click();
    auto* bbPr = window.findChild<QPushButton*>("brpIssueBbPr");
    require(bbPr, "BB PR signal action missing");
    require(!window.findChild<QPushButton*>("brpLaunchPurumk")
        && !window.findChild<QPushButton*>("brpOpenYasmFixture"),
        "obsolete external application controls remain in DEV");
    bbPr->click();
    require(log->toPlainText().contains(QStringLiteral("ИМИТАЦИЯ запроса выдачи")),
            "BB PR simulator incorrectly claimed physical output");
    require(!capture->isEnabled(), "measurement was available before interface validation");
    // Ручной счётчик продолжает отображение по истечении пяти секунд.
    mode->setCurrentIndex(0);
    auto* counterPlot = window.findChild<QWidget*>("brpCounterPlot");
    require(counterPlot && counterPlot->isVisible(), "dedicated RS485 waveform is hidden");
    start->click();
    require(waitUntil([&] {
        return status->text().contains(QStringLiteral("ДВА ПЕРИОДА ПОДТВЕРЖДЕНЫ"));
    }, 12000), "live counter did not show two received cycles");
    require(log->toPlainText().contains(QStringLiteral("Передача счётчика прекращена, приём M16 продолжается")),
            "manual counter did not report transmission stop");
    require(stop->isEnabled() && !start->isEnabled(),
            "M16 reception stopped when the counter transmission ended");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000),
            "live RS485 counter did not release stream on operator stop");
    mode->setCurrentIndex(1);
    require(window.findChild<QLineEdit*>("brpYasmCodes"), "independent manual input is missing");
    start->click();
    require(waitUntil([&] {
        return log->toPlainText().contains(QStringLiteral("ЯСМ: полученная последовательность совпала с эталоном"));
    }),
            "YASM mode did not validate the external pattern");
    list->setCurrentIndex(2); // Строка 3, ББ СУ.
    require(capture->isEnabled(), "analog measurement did not become available");
    capture->click();
    require(waitUntil([&] { return log->toPlainText().contains(QStringLiteral("Точка в допуске")); }),
            "simulated voltage did not pass the comparison");
    auto* voltagePlot = window.findChild<QWidget*>("brpManualVoltagePlot");
    require(voltagePlot && voltagePlot->isVisible(), "engineering capture did not show the voltage plot");
    const QDir records(diagnostics.filePath(QStringLiteral("diagnostics")));
    const auto files = records.entryList({QStringLiteral("*.csv")}, QDir::Files);
    require(files.size() == 1, "engineering capture did not save its diagnostic CSV");
    const auto csv = readText(records.filePath(files.first()));
    require(csv.contains(QStringLiteral("# source=simulation"))
        && csv.contains(QStringLiteral("# evaluation_method=instantaneous"))
        && csv.contains(QStringLiteral("# average_window_count=32"))
        && csv.contains(QStringLiteral("# max_error_raw_v=0"))
        && csv.contains(QStringLiteral("# max_error_avg16_v="))
        && csv.contains(QStringLiteral("\n511,"))
        && !csv.contains(QStringLiteral("\n512,")), "diagnostic CSV lost the capture or both errors");
    list->setCurrentIndex(6); // Строка 10, сухие контакты.
    require(capture->isEnabled(), "discrete measurement did not become available");
    capture->click();
    require(waitUntil([&] { return log->toPlainText().contains(QStringLiteral("Совпало")); }),
            "simulated contact state did not match");

    stop->click();
    require(!start->isEnabled(), "start was enabled while Orbita decoder was still stopping");
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "async stop did not release stream");
    mode->setCurrentIndex(2);
    start->click();
    require(waitUntil([&] {
        const auto text = status->text();
        return text.contains(QStringLiteral("M08A10T01 = "))
            && !text.contains(QStringLiteral("нет отсчёта"));
    }), "M8 monitor did not display decoded channels");
    require(!capture->isEnabled(), "M16 acceptance was enabled from the M8 monitor");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "M8 stop did not release stream");
    mode->setCurrentIndex(3);
    auto* graphToggle = window.findChild<QCheckBox*>("brpMonitorGraphToggle");
    auto* comToggle = window.findChild<QCheckBox*>("brpMonitorCounterToCom");
    require(graphToggle && graphToggle->isChecked(), "M16 bar graph must be on by default");
    require(comToggle && !comToggle->isChecked(), "COM stimulus cannot be enabled silently");
    require(!comToggle->isVisible(), "passive M16 must not expose COM stimulus");
    start->click();
    require(waitUntil([&] {
        return status->text().contains(QStringLiteral("M16P1A10B60C11T01 = 512"));
    }), "passive M16 monitor did not show the decoded BRP address");
    auto* frameCapture = window.findChild<QPushButton*>("brpCapture");
    require(frameCapture && frameCapture->isVisible() && frameCapture->isEnabled(),
            "manual M16 monitor requires the interface test before capturing a parameter");
    require(!status->text().contains(QStringLiteral("Счётчик RS-485 · M16P2:"))
        && status->text().contains(QStringLiteral("Ептм ·")),
        "passive M16 must retain the Orbita profile without counter stimulus");
    auto* manualTime = window.findChild<QLabel*>("brpManualBoardTime");
    require(manualTime && waitUntil([&] { return manualTime->text() == QStringLiteral("Бортовое время · 0 с"); }),
            "received zero MTV was not displayed as a valid mark");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "M16 stop did not release stream");
    comToggle->setChecked(false);
    auto* view = window.findChild<QComboBox*>("brpMonitorPlotView");
    auto* trendChannel = window.findChild<QComboBox*>("brpMonitorTrendChannel");
    auto* barsPlot = window.findChild<QWidget*>("brpMonitorPlot");
    auto* trendPlot = window.findChild<QWidget*>("brpMonitorTrend");
    require(view && trendChannel && trendPlot && barsPlot && view->count() == 2,
            "monitor must provide both live bars and a separate time trend");
    view->setCurrentIndex(0);
    start->click();
    require(waitUntil([&] { return trendChannel->count() >= 3; }),
            "trend channels did not include Eptm");
    const int eptm = trendChannel->findText(QStringLiteral("Ептм"), Qt::MatchContains);
    require(eptm >= 0, "Eptm missing from monitor trend selector");
    require(waitUntil([&] { return status->text().contains(QStringLiteral("Ептм ·"))
        && !status->text().contains(QStringLiteral("нет отсчёта")); }), "M16 columns did not receive data");
    auto* noise = window.findChild<QPushButton*>("brpBatteryNoise");
    require(noise && noise->isEnabled(), "passive M16 did not enable noise capture");
    bool noiseVerified = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto* inputs = dialog->findChild<QComboBox*>("brpBatteryNoiseChannel");
        auto* background = dialog->findChild<QPushButton*>("brpBatteryNoiseBackground");
        auto* supplied = dialog->findChild<QPushButton*>("brpBatteryNoiseSupplied");
        auto* result = dialog->findChild<QPlainTextEdit*>("brpBatteryNoiseResults");
        if (inputs && background && supplied && result && inputs->count() == 10 && !supplied->isEnabled()) {
            inputs->setCurrentIndex(inputs->findText(QStringLiteral("ББ СУ"), Qt::MatchContains));
            if (supplied->isEnabled()) {
                background->click();
                noiseVerified = waitUntil([&] { return result->toPlainText().contains(QStringLiteral("СКО")); });
            }
        }
        dialog->reject();
    });
    noise->click();
    require(noiseVerified, "battery wizard did not distinguish safe input and capture background noise");
    const QPointF slot(52 + (eptm + 0.5) * (barsPlot->width() - 66) / trendChannel->count(), 64);
    QMouseEvent click(QEvent::MouseButtonPress, slot, barsPlot->mapToGlobal(slot.toPoint()),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(barsPlot, &click);
    require(barsPlot->isVisible() && trendPlot->isVisible() && trendChannel->currentIndex() == eptm,
            "clicking Eptm did not reveal its trend below the live bars");
    require(waitUntil([&] { return trendPlot->property("brpTrendRawPoints").toInt() >= 150; }, 12000),
            "Eptm trend did not preserve intra-group samples");
    auto* trendWindow = window.findChild<QComboBox*>("brpMonitorTrendWindow");
    require(trendWindow && trendWindow->currentData().toDouble() == 1.0, "unexpected initial trend window");
    const auto wheelAt = trendPlot->rect().center();
    QWheelEvent zoom(wheelAt, trendPlot->mapToGlobal(wheelAt), {}, {0, 120}, Qt::NoButton,
                     Qt::ControlModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(trendPlot, &zoom);
    require(zoom.isAccepted() && trendWindow->currentData().toDouble() == 0.25,
            "Ctrl+wheel did not shorten the trend window");
    trendWindow->setCurrentIndex(1);
    require(waitUntil([&] {
        const auto text = status->text();
        return text.contains(QStringLiteral(" · сред. ")) && text.contains(QStringLiteral(" · полуразмах "))
            && text.contains(QStringLiteral(" · мин. ")) && text.contains(QStringLiteral(" · макс. "));
    }), "Eptm monitor statistics did not reach the selected channel");
    auto* opacity = window.findChild<QSpinBox*>("brpMonitorOverlayOpacity");
    require(opacity && opacity->value() == 45, "missing monitor overlay opacity");
    opacity->setValue(0);
    require(barsPlot->isVisible() && trendPlot->isVisible(), "opacity hid the live values or trend");
    opacity->setValue(45);
    view->setCurrentIndex(0);
    require(barsPlot->isVisible() && !trendPlot->isVisible(), "closing the trend hid the live bars");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "trend monitor stop did not release stream");
    window.findChild<QPushButton*>("brpBrowseDb")->click();
    auto* addressTable = window.findChild<QTableWidget*>("brpAddressTable");
    require(addressTable && addressTable->rowCount() > 0
        && addressTable->editTriggers() == QAbstractItemView::NoEditTriggers,
        "read-only address catalog did not load");
    int row = 0;
    while (row < addressTable->rowCount()
        && addressTable->item(row, 1)->text() != QStringLiteral("M16P1A10B60C11T01")) ++row;
    require(row < addressTable->rowCount(), "named BRP parameter is missing");
    addressTable->selectRow(row);
    window.findChild<QPushButton*>("brpApplyMonitorParameters")->click();
    require(window.findChild<QLineEdit*>("brpM8Addresses")->text() == QStringLiteral("M16P1A10B60C11T01"),
        "selected parameter did not replace the monitor address list");
    start->click();
    require(waitUntil([&] {
        return status->text().contains(QStringLiteral("ББ СУ · M16P1A10B60C11T01 = 512"));
    }), "monitor did not display the selected parameter by name");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "address monitor stop did not finish");

    QTimer::singleShot(0, &window, [] {
        auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
        if (dialog) {
            dialog->setTextValue(QStringLiteral("Второй профиль"));
            dialog->accept();
        }
    });
    window.findChild<QAction*>("brpAddMonitorProfile")->trigger();
    auto* profiles = window.findChild<QComboBox*>("brpMonitorProfiles");
    require(profiles && profiles->count() == 2, "second monitor profile was not created");
    require(window.findChild<QPushButton*>("brpSaveManualLog"), "manual journal export is missing");
    if (qEnvironmentVariableIsSet("BRP_HMI_SCREENSHOT_DIR")) {
        saveHmiScreenshot(window, QStringLiteral("manual_workstation"));
        profiles->showPopup();
        saveHmiScreenshot(*profiles->view()->window(), QStringLiteral("manual_profiles_popup"));
        profiles->hidePopup();
    }
    window.findChild<QLineEdit*>("brpM8Addresses")->setText(QStringLiteral("M16P1A10B60C21T01"));
    window.findChild<QCheckBox*>("brpMonitorGraphToggle")->setChecked(true);
    start->click();
    require(waitUntil([&] {
        const auto text = status->text();
        return text.contains(QStringLiteral("ББ СУ · M16P1A10B60C11T01 = 512"))
            && text.contains(QStringLiteral("M16P1A10B60C21T01 = 512"));
    }), "combined monitor did not show channels from both profiles");
    require(window.findChild<QWidget*>("brpMonitorPlot")->isVisible(), "combined monitor graph is hidden");
    stop->click();
    require(waitUntil([&] { return start->isEnabled(); }, 20000), "combined monitor stop did not finish");
    auto* e2010 = window.findChild<QAction*>("brpE2010Profile");
    require(e2010, "E20-10 profile action is missing");
    e2010->trigger();
    const auto addresses = window.findChild<QLineEdit*>("brpM8Addresses")->text().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    require(addresses.size() == 20 && addresses.at(6) == QStringLiteral("M16P1A10B60C31T01"),
            "E20-10 profile lost its channel order");
    require(addresses.endsWith(QStringLiteral("M16P1A30B40C21T05")),
            "E20-10 profile did not include the complete contact word");
    if (previousReports.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previousReports);
}

QString readText(const QString& path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "protocol file could not be opened");
    return QString::fromUtf8(file.readAll());
}

QPushButton* action(BrpTuWindow& window, const char* property)
{
    for (auto* button : window.findChildren<QPushButton*>()) {
        if (button->property(property).toBool()) return button;
    }
    throw std::runtime_error(property);
}

void testProtocolPresentation()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "protocol fixture directory could not be created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());

    tu::ScenarioRunResult run;
    run.runId = "report-format-fixture";
    run.objectSerial = "DEMO";
    run.scenarioTitle = "Имитация · формат протокола";
    run.startedAt = std::chrono::system_clock::now();
    run.steps = {{"point1", "Канал А · точка 1", "TEST.1"},
                 {"point2", "Канал А · точка 2", "TEST.1"},
                 {"absent", "МЕТОДИКА_НЕ_НАЧАТА", "TEST.2"},
                 {"absent_same_group", "НЕ_НАЧАТЫЙ_КАНАЛ · точка 1", "TEST.1"}};
    auto& first = run.steps[0];
    first.verdict = tu::RunVerdict::Ok;
    tu::MeasurementResult measurement;
    measurement.parameterKey = "internal_key";
    measurement.title = "Измерено";
    measurement.measured = 1.25;
    measurement.unit = "В";
    measurement.verdict = tu::RunVerdict::Ok;
    first.measurements.push_back(measurement);
    tu::StepRunResult attempt{"attempt_1", "Попытка 1", "TEST.1"};
    attempt.verdict = tu::RunVerdict::Fail;
    first.children.push_back(attempt);
    attempt.nodeId = "attempt_2";
    attempt.title = "Попытка 2";
    attempt.verdict = tu::RunVerdict::Ok;
    attempt.measurements = first.measurements;
    first.children.push_back(attempt);
    run.configuration["test_provenance"] = "fixture";

    tu::MeasurementResult analogMeasurement;
    analogMeasurement.measured = 0.54;
    analogMeasurement.verdict = tu::RunVerdict::Ok;
    analogMeasurement.attributes = {{"nominal_target_v", "40.000"}, {"v7_reference_v", "39.97"},
        {"v7_before_v", "39.95"}, {"v7_after_v", "39.99"}, {"yagr_min_v", "39.200"},
        {"yagr_max_v", "39.700"}, {"scale_span_v", "40"}, {"tolerance_band", "working_only"}};
    first.measurements.push_back(analogMeasurement);
    const QDir output(reports.path());
    const auto txtPath = output.filePath(QStringLiteral("TU_report-format-fixture.txt"));
    const auto jsonPath = output.filePath(QStringLiteral("TU_report-format-fixture.json"));
#if BRP_ENABLE_MANUAL_TESTS
    const QDir records(output.filePath(QStringLiteral("diagnostics")));
    require(output.mkpath(QStringLiteral("diagnostics")), "cannot create diagnostics fixture");
    const auto saveDiagnostic = [&](const QString& name, const QByteArray& contents) {
        QFile file(records.filePath(name));
        require(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size(),
            "cannot save diagnostic fixture");
        return file.fileName();
    };
    const auto firstCsv = QStringLiteral("report-format-fixture_point1_a.csv");
    const auto secondCsv = QStringLiteral("report-format-fixture_point1_b_acquisition.csv");
    first.children.front().measurements.push_back(measurement);
    first.children.front().measurements.front().attributes["diagnostic_csv"] =
        saveDiagnostic(firstCsv, "# failed\r\n1,2\r\n").toStdString();
#endif
    writeTuProgress(run);
    auto txt = readText(txtPath);
    require(txt.contains(QStringLiteral("TEST.1"))
        && txt.contains(QStringLiteral("1,250 В"))
        && txt.count(QStringLiteral("УСТАНОВКА ГЕНЕРАТОРА:")) == 1
        && txt.contains(QStringLiteral("ВОЛЬТМЕТР: 39,97 В"))
        && txt.contains(QStringLiteral("Расхождение: 1,350000 %"))
        && txt.contains(QStringLiteral("Предел ТУ 1 % превышен"))
        && !txt.contains(QStringLiteral("ПРОЙДЕНО · 1,5 %"))
        && !txt.contains(QStringLiteral("39,95"))
        && txt.contains(QStringLiteral("ВЫПОЛНЯЕТСЯ"))
        && !txt.contains(QStringLiteral("TEST.2"))
        && !txt.contains(QStringLiteral("МЕТОДИКА_НЕ_НАЧАТА"))
        && !txt.contains(QStringLiteral("НЕ_НАЧАТЫЙ_КАНАЛ"))
        && !txt.contains(QStringLiteral("точка 2"))
        && !txt.contains(QStringLiteral("Попытка 1"))
        && !txt.contains(QStringLiteral("internal_key"))
        && !txt.contains(QStringLiteral("test_provenance")),
        "live TXT exposes unstarted steps, internal fields or superseded attempts");

    // Реальная незавершённая попытка не должна превращаться в ожидание
    // или в НОРМА даже при наличии других ещё не начатых точек.
    run.steps[1].verdict = tu::RunVerdict::Incomplete;
    run.steps[1].message = "Недостаточно данных";
    run.verdict = tu::RunVerdict::Incomplete;
    run.finishedAt = std::chrono::system_clock::now();
#if BRP_ENABLE_MANUAL_TESTS
    first.children.back().measurements.front().attributes["diagnostic_csv"] =
        saveDiagnostic(secondCsv, "# replay\n3,4\n").toStdString();
    const auto foreignCsv = saveDiagnostic(QStringLiteral("another-run_diagnostic.csv"), "# foreign\n");
#endif
    require(writeTuReport(run, QStringLiteral("Испытатель")) == txtPath,
        "report action did not return the TXT path");
    txt = readText(txtPath);
    require(txt.contains(QStringLiteral("Недостаточно данных"))
        && txt.contains(QStringLiteral("РЕЗУЛЬТАТ ПРОВЕРКИ    НЕ ЗАВЕРШЕНО"))
        && !txt.contains(QStringLiteral("TEST.2"))
        && !txt.contains(QStringLiteral("НЕ_НАЧАТЫЙ_КАНАЛ")),
        "TXT hid a recorded incomplete attempt or showed an absent method");

    const auto document = QJsonDocument::fromJson(readText(jsonPath).toUtf8());
    const auto data = document.object();
    const auto steps = data.value(QStringLiteral("steps")).toArray();
#if BRP_ENABLE_MANUAL_TESTS
    const auto archive = data.value(QStringLiteral("diagnostics")).toString();
    const auto packed = QJsonDocument::fromJson(readText(output.filePath(archive)).toUtf8())
        .object().value(QStringLiteral("csv")).toObject();
    const auto attempts = steps.first().toObject().value(QStringLiteral("attempts")).toArray();
    const auto locator = [&](qsizetype index) {
        return attempts.at(index).toObject().value(QStringLiteral("measurements")).toArray().first()
            .toObject().value(QStringLiteral("attributes")).toObject().value(QStringLiteral("diagnostic_csv")).toString();
    };
    require(packed.size() == 2 && packed.value(firstCsv).toString() == QStringLiteral("# failed\r\n1,2\r\n")
        && packed.value(secondCsv).toString() == QStringLiteral("# replay\n3,4\n")
        && locator(0) == archive + QLatin1Char('#') + firstCsv && locator(1) == archive + QLatin1Char('#') + secondCsv
        && !records.exists(firstCsv) && !records.exists(secondCsv) && QFileInfo::exists(foreignCsv),
        "diagnostics did not preserve attempts, raw contents or the unrelated CSV");
#endif
    require(!document.isNull() && steps.size() == 4
        && steps.at(0).toObject().value(QStringLiteral("attempts")).toArray().size() == 2
        && data.value(QStringLiteral("operator")).toString() == QStringLiteral("Испытатель")
        && data.value(QStringLiteral("provenance")).toObject()
            .value(QStringLiteral("test_provenance")).toString() == QStringLiteral("fixture"),
        "machine-readable result lost attempts, operator or provenance");
    require(output.entryList({QStringLiteral("TU_*.html"), QStringLiteral("TU_*.csv")}, QDir::Files).isEmpty(),
        "obsolete report exports were created");
    require(output.entryList({QStringLiteral("TU_*.json")}, QDir::Files).size() == 1
        && !output.exists(QStringLiteral("runs")), "new report created a separate history directory");
#if BRP_ENABLE_MANUAL_TESTS
    const auto history = listTuCheckpoints();
    require(history.size() == 1 && history.first().absoluteFilePath() == jsonPath,
        "history does not use the canonical result");
    require(output.mkpath(QStringLiteral("runs")), "legacy history fixture could not be created");
    const auto legacyPath = output.filePath(QStringLiteral("runs/BRP_LEGACY.json"));
    require(QFile::copy(jsonPath, legacyPath), "legacy history fixture could not be copied");
    auto legacy = readTuCheckpoint(legacyPath);
    legacy.insert(QStringLiteral("run_id"), QStringLiteral("BRP_LEGACY"));
    {
        QFile file(legacyPath);
        const auto bytes = QJsonDocument(legacy).toJson();
        require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(),
            "legacy history fixture could not be updated");
    }
    require(listTuCheckpoints().size() == 2, "legacy history not included");
    const auto canonicalLegacy = output.filePath(QStringLiteral("TU_BRP_LEGACY.json"));
    require(QFile::copy(legacyPath, canonicalLegacy), "duplicate fixture could not be copied");
    const auto merged = listTuCheckpoints();
    require(merged.size() == 2 && QFileInfo::exists(legacyPath)
        && std::any_of(merged.cbegin(), merged.cend(), [&](const QFileInfo& file) {
            return file.absoluteFilePath() == canonicalLegacy;
        }), "legacy duplicate hidden incorrectly or deleted");
#endif
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

#if BRP_ENABLE_MANUAL_TESTS
void testScenarioAndReport()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "report directory could not be created");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    BrpTuWindow window(true);
    window.resize(1440, 900);
    window.show();
    auto* mode = window.findChild<QComboBox*>("brpInterfaceMode");
    auto* serial = window.findChild<QLineEdit*>("tuManualSerial");
    auto* name = window.findChild<QLineEdit*>("tuCompletionOperator");
    auto* yasmCodes = window.findChild<QLineEdit*>("brpYasmCodes");
    auto* manual = window.findChild<QPushButton*>("brpManualOpen");
    auto* back = window.findChild<QPushButton*>("brpManualBack");
    auto* scenarioPort = window.findChild<QComboBox*>("brpRs485Port");
    auto* manualPort = window.findChild<QComboBox*>("brpManualRs485Port");
    auto* readiness = window.findChild<QLabel*>("tuReadyState");
    auto* stop = action(window, "tuStopAction");
    auto* check = action(window, "tuStandAction");
    auto* start = action(window, "tuStartAction");
    auto* buildReport = action(window, "tuReportAction");
    auto* measure = action(window, "brpPointAction");
    auto* skip = window.findChild<QPushButton*>("skipStage");
    auto* revealSkip = window.findChild<QPushButton*>("tuSkipRevealHotspot");
    auto* rows = window.findChild<QTableWidget*>("tuReportTable");
    auto* graph = window.findChild<QWidget*>("tuStageHistory");
    auto* engineeringMethod = window.findChild<QComboBox*>("brpVoltageMethod");
    require(mode && serial && name && yasmCodes && manual && back && readiness
        && skip && revealSkip && rows && graph && engineeringMethod && scenarioPort && manualPort,
        "TU screens are incomplete");
    engineeringMethod->setCurrentIndex(1);
    scenarioPort->setEditText(QStringLiteral("COM12"));
    manual->click();
    require(manualPort->currentText() == QStringLiteral("COM12"),
            "automatic RS-485 selection was lost on the manual page");
    manualPort->setEditText(QStringLiteral("COM14"));
    back->click();
    require(scenarioPort->currentText() == QStringLiteral("COM14"),
            "manual RS-485 selection was lost on the automatic page");

    const auto selectInterface = [&](int index) {
        require(manual->isVisible(), "manual controls are missing on the selection screen");
        manual->click();
        require(mode->isVisible() && back->isVisible(), "manual page did not open");
        mode->setCurrentIndex(index);
        back->click();
    };
    auto* completionBack = window.findChild<QPushButton*>("brpCompletionBack");
    require(completionBack, "completion has no back action");
    const auto newCheck = [&] { completionBack->click(); };
    const auto stageResult = [&](int index) { return rows->item(index, 1)->text(); };
    const auto readLatestTranscript = [&]() {
        const auto latest = listTuCheckpoints().first();
        const auto path = latest.dir().filePath(latest.completeBaseName() + QStringLiteral(".txt"));
        require(QFileInfo::exists(path), "live TXT is missing");
        return path;
    };

    require(!check->isEnabled(), "stand check started without a serial number");
    serial->setText(QStringLiteral("BRP-01"));
    selectInterface(1);
    check->click();
    require(start->isVisible() && readiness->text() == QStringLiteral("СТЕНД ГОТОВ"), "stand readiness screen is wrong");
    start->click();
    require(stop->isVisible() && graph->isVisible() && !manual->isVisible() && !measure->isVisible(),
        "runtime did not show the interface graph and lock unattended measurements");
    saveHmiScreenshot(window, QStringLiteral("01_common_simulation"));
    require(waitUntil([&] { return measure->isVisible(); }), "scenario did not reach operator confirmation");
    require(waitUntil([&] { return telemetryVisibleAndLive(window); }),
            "live telemetry profile disappeared after interface stages");
    saveHmiScreenshot(window, QStringLiteral("02_analog_wait_simulation"));
    const auto liveText = readText(readLatestTranscript());
    require(liveText.contains(QStringLiteral("ВЫПОЛНЯЕТСЯ"))
        && liveText.contains(QStringLiteral("M16"))
        && liveText.contains(QStringLiteral("ЯСМ: полученная последовательность совпала с эталоном. Групп M16: "))
        && !liveText.contains(QStringLiteral("ЖУРНАЛ ПРОГОНА"))
        && !liveText.contains(QStringLiteral("Сброс ИСД")),
        "live TXT did not separate completed checks from engineering events");
    auto* bbPrRuntime = window.findChild<QPushButton*>("brpIssueBbPrRuntime");
    require(bbPrRuntime && bbPrRuntime->isVisible() && bbPrRuntime->isEnabled(),
            "BB PR output action missing from main TU runner");
    bbPrRuntime->click();
    require(window.findChild<QPlainTextEdit*>("brpLog")->toPlainText().contains(
                QStringLiteral("ИМИТАЦИЯ запроса выдачи")),
            "BB PR runtime action failed to record simulated request");
    auto* interfaceStage = window.findChild<QLabel*>("tuRequirementStatus_yasm");
    auto* isdStage = window.findChild<QLabel*>("tuRequirementStatus_isd_off");
    auto* coverage = window.findChild<QLabel*>("tuRequirementStatus_m16_coverage");
    require(interfaceStage && !isdStage && coverage && interfaceStage->text() == QStringLiteral("НОРМА")
        && coverage->text() == QStringLiteral("НОРМА"),
        "interface, ISD preparation or M16 coverage stage is wrong");
    require(static_cast<brp::ui::HistoryPlot*>(window.findChild<QWidget*>("brpTelemetryHistogram"))->activeBar() == QStringLiteral("M16P1A10B20T01"),
        "active POS stage is missing its address");
    require(window.findChild<QWidget*>("brpInstrumentPanel")->isVisible()
        && window.findChild<QWidget*>("brpMainInstrument")->isVisible()
        && window.findChild<QWidget*>("brpStimulusInstrument")->isVisible()
        && window.findChild<QWidget*>("brpV7Instrument")->isVisible(),
        "runtime lost the instrument panel");

    measure->click();
    require(!measure->isVisible() && skip->isEnabled(),
            "measurement must not be restarted while Ctrl+Shift+Q remains available");
    require(waitUntil([&] { return measure->isVisible(); }), "scenario did not advance after first V7 comparison");
    saveHmiScreenshot(window, QStringLiteral("03_analog_result_simulation"));
    const auto firstVoltageTxt = readText(readLatestTranscript());
    const auto firstVoltageJson = readText(listTuCheckpoints().first().absoluteFilePath());
    require(firstVoltageTxt.contains(QStringLiteral("УСТАНОВКА ГЕНЕРАТОРА:"))
        && firstVoltageTxt.contains(QStringLiteral("ВОЛЬТМЕТР:"))
        && firstVoltageTxt.contains(QStringLiteral("Расхождение:"))
        && !firstVoltageTxt.contains(QStringLiteral("Макс. расхождение"))
        && !firstVoltageTxt.contains(QStringLiteral("В7 до/после"))
        && !firstVoltageTxt.contains(QStringLiteral("Выборка:"))
        && firstVoltageJson.contains(QStringLiteral("max_error_raw_v"))
        && firstVoltageJson.contains(QStringLiteral("max_error_avg16_v"))
        && firstVoltageJson.contains(QStringLiteral("average_window_count"))
        && firstVoltageJson.contains(QStringLiteral("average16")),
        "operator TXT or machine-readable measurement diagnostics are missing");
    // Имитатор по умолчанию выдаёт 0 В для точки +3,3 В.
    // Ожидаем статус «НЕПОЛНАЯ» без принудительного ОК.
    measure->click();
    require(waitUntil([&] { return measure->isVisible(); }),
            "scenario did not reach the second POS zero-voltage point");
    revealSkip->click();
    require(skip->isVisible(), "skip action did not reveal");
    skip->click();
    measure->click(); // Нулевая точка ПОС2. Проверяем запись принудительного ОК в журнал.
    // По две точки для четырёх ПОС и по три точки для трёх входов 0–40 В.
    for (int point = 3; point < 17; ++point) {
        require(waitUntil([&] { return measure->isVisible(); }, 12000),
                "scenario did not reach the next multi-point measurement");
        measure->click();
    }
    // Для каждого дискретного входа проверяются состояния 0 и 1.
    // При отсутствии подтверждённого маршрута оператор готовит состояние.
    auto* continueStage = window.findChild<QPushButton*>("brpContinueStage");
    auto* retryStage = window.findChild<QPushButton*>("brpRetryStage");
    require(continueStage && retryStage, "operator retry/continue controls missing");
    bool retriedFailure = false;
    for (int signalPoint = 0; signalPoint < 16; ++signalPoint) {
        require(waitUntil([&] { return measure->isVisible(); }, 12000),
                "scenario did not offer a discrete input state confirmation");
        measure->click();
        require(waitUntil([&] {
            return continueStage->isVisible() || measure->isVisible() || completionBack->isVisible();
        }, 12000), "discrete input check did not settle");
        if (continueStage->isVisible() && !retriedFailure) {
            saveHmiScreenshot(window, QStringLiteral("05_discrete_result_simulation"));
            retryStage->click();
            require(waitUntil([&] { return measure->isVisible(); }, 12000),
                    "retry did not restart only the failed discrete point");
            measure->click();
            require(waitUntil([&] {
                return continueStage->isVisible() || measure->isVisible() || completionBack->isVisible();
            }, 12000), "retried point did not reach a verdict");
            retriedFailure = true;
        }
        if (continueStage->isVisible()) continueStage->click();
    }
    require(retriedFailure, "no failed point was offered for retry");
    require(waitUntil([&] { return completionBack->isVisible(); }, 12000),
            "scenario did not finish after discrete checks");

    require(!name->isVisible() && !buildReport->isVisible(), "failed suite prompted for an official report");
    const auto completeTxt = readLatestTranscript();
    bool reportHasForcedOk = false;
    for (int index = 0; index < rows->rowCount(); ++index)
        if (rows->item(index, 1)
            && rows->item(index, 1)->text().contains(QStringLiteral("ПРИНУД"))) {
            reportHasForcedOk = true;
            break;
        }
    if (rows->rowCount() != 35 || stageResult(1) != QStringLiteral("НОРМА")
        || !reportHasForcedOk) {
        QStringList verdicts;
        for (int row = 0; row < rows->rowCount(); ++row) {
            const auto* item = rows->item(row, 1);
            verdicts.append(QStringLiteral("%1:%2").arg(row).arg(item ? item->text() : QStringLiteral("<null>")));
        }
        throw std::runtime_error(QStringLiteral("report summary: rows=%1, forced=%2, statuses=[%3]")
            .arg(rows->rowCount()).arg(reportHasForcedOk)
            .arg(verdicts.join(QStringLiteral(", "))).toStdString());
    }
    const auto checkpoint = readText(QDir(reports.path()).filePath(
        QFileInfo(completeTxt).completeBaseName() + QStringLiteral(".json")));
    require(checkpoint.contains(QStringLiteral("\"forcedOk\": true"))
        && checkpoint.contains(QStringLiteral("\"accepted_samples\""))
        && checkpoint.contains(QStringLiteral("\"attempt_1\"")) == false
        && checkpoint.contains(QStringLiteral(".attempt_1"))
        && checkpoint.contains(QStringLiteral(".attempt_2"))
        && checkpoint.contains(QStringLiteral("OPERATOR_RETRY"))
        && checkpoint.contains(QStringLiteral("OPERATOR_CONTINUE"))
        && checkpoint.contains(QStringLiteral("\"finished_ms\":")),
        "durable checkpoint lost a forced verdict or attempt history");
    const auto powerOn = checkpoint.indexOf(QStringLiteral("POWER_ON"));
    const auto powerOff = checkpoint.indexOf(QStringLiteral("POWER_OFF"));
    require(powerOn >= 0 && powerOff > powerOn, "completed run lost its power lifecycle");
    const auto txt = readText(completeTxt);
    require(txt.contains(QStringLiteral("РЕЗУЛЬТАТЫ ПРОВЕРКИ БРП №BRP-01"))
        && txt.contains(QStringLiteral("Имитация")) && txt.contains(QStringLiteral("ПРИНУДИТЕЛЬНЫЙ ОК"))
        && txt.contains(QStringLiteral("Ептм"))
        && !txt.contains(QStringLiteral("ЖУРНАЛ ПРОГОНА"))
        && !txt.contains(QStringLiteral("build_revision = "))
        && QDir(reports.path()).entryList({QStringLiteral("TU_*.html"), QStringLiteral("TU_*.csv")},
                                          QDir::Files).isEmpty(),
        "failed run lost measurements in TXT or generated an official report");

    newCheck();
    selectInterface(2); // Оставляем диагностику M8 выбранной и запускаем ТУ M16.
    check->click();
    require(start->isVisible() && readiness->text() == QStringLiteral("СТЕНД ГОТОВ"),
            "manual M8 selection blocked formal M16 acceptance");
    start->click();
    auto* runTime = window.findChild<QLabel*>("brpRunBoardTime");
    // Останавливаем именно интерфейсный этап. Ожидание первого МТВ
    // могло позволить имитатору уже подтвердить два периода счётчика.
    require(runTime && runTime->text().contains(QStringLiteral("ожидание маркера M16")),
            "formal route with M8 selected did not start a M16 session");
    stop->click();
    require(waitUntil([&] { return completionBack->isVisible(); }, 20000),
            "aborted run did not finish background Orbita teardown");
    const auto cancelledTxt = readLatestTranscript();
    const auto abortedCheckpoint = readText(QDir(reports.path()).filePath(
        QFileInfo(cancelledTxt).completeBaseName() + QStringLiteral(".json")));
    require(abortedCheckpoint.contains(QStringLiteral("POWER_OFF")), "operator stop lost its power cleanup");
    require(cancelledTxt != completeTxt && !name->isVisible() && !buildReport->isVisible()
        && stageResult(0) == QStringLiteral("ОСТАНОВЛЕНО") && stageResult(1) == QStringLiteral("НЕ ВЫПОЛНЕНО"),
        "cancelled run left a stale result");
}

void testYasmSimulation()
{
    // Пункт 3.2.1.12.1 нового ТУ. Здесь проверяем программную цепочку приёма
    // и отчёт на синтетических кодах. Физический обмен имитатор не оценивает.
    for (const bool matches : {true, false}) {
        const QTemporaryDir reports;
        require(reports.isValid(), "YASM report directory could not be created");
        qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());

        BrpTuWindow window(true);
        window.resize(1440, 900);
        window.show();
        auto* serial = window.findChild<QLineEdit*>("tuManualSerial");
        auto* manual = window.findChild<QPushButton*>("brpManualOpen");
        auto* back = window.findChild<QPushButton*>("brpManualBack");
        auto* mode = window.findChild<QComboBox*>("brpInterfaceMode");
        auto* yasmCodes = window.findChild<QLineEdit*>("brpYasmCodes");
        auto* completion = window.findChild<QPushButton*>("brpCompletionBack");
        require(serial && manual && back && mode && yasmCodes && completion,
                "engineering YASM controls are missing");

        serial->setText(matches ? QStringLiteral("YASM-SIM-MATCH") : QStringLiteral("YASM-SIM-MISMATCH"));
        manual->click();
        mode->setCurrentIndex(1);
        // Для отрицательного случая задаём допустимый шаблон, отсутствующий в имитации.
        if (!matches) yasmCodes->setText(QStringLiteral("3FF 3FE 3FF 3FE"));
        back->click();
        action(window, "tuStandAction")->click();
        auto* start = action(window, "tuStartAction");
        require(start->isVisible() && start->isEnabled(), "YASM simulator could not start");
        start->click();
        if (matches) {
            require(waitUntil([&] { return action(window, "brpPointAction")->isVisible(); }),
                    "matching synthetic YASM sequence did not let the scenario progress");
            saveHmiScreenshot(window, QStringLiteral("yasm_sim_match"));
            action(window, "tuStopAction")->click();
        }
        require(waitUntil([&] { return completion->isVisible(); }), "YASM scenario did not finish");

        const auto files = listTuCheckpoints();
        require(files.size() == 1, "YASM run did not save its JSON report");
        const auto report = readTuCheckpoint(files.first().absoluteFilePath());
        const auto steps = report.value(QStringLiteral("steps")).toArray();
        require(!steps.isEmpty() && report.value(QStringLiteral("simulation")).toBool(),
                "YASM result did not identify itself as simulation");
        const auto step = steps.first().toObject();
        const auto detail = step.value(QStringLiteral("message")).toString();
        const auto verdict = matches ? QStringLiteral("OK") : QStringLiteral("FAIL");
        const auto expectedDetail = matches
            ? QStringLiteral("ЯСМ: полученная последовательность совпала с эталоном.")
            : QStringLiteral("ЯСМ: за 5 с эталон не найден.");
        bool validGroupCount = false;
        const auto groups = detail.section(QStringLiteral("Групп M16: "), 1).section(QLatin1Char('.'), 0, 0)
            .toUInt(&validGroupCount);
        require(step.value(QStringLiteral("id")).toString() == QStringLiteral("yasm")
                && step.value(QStringLiteral("requirement")).toString() == QStringLiteral("3.2.1.12.1")
                && step.value(QStringLiteral("verdict")).toString() == verdict
                && detail.contains(expectedDetail) && validGroupCount && groups > 0,
                "YASM result or TU requirement was not preserved in JSON");
        const auto transcript = files.first().dir().filePath(files.first().completeBaseName() + QStringLiteral(".txt"));
        const auto text = readText(transcript);
        require(text.contains(QStringLiteral("Имитация")) && text.contains(detail),
                "YASM result or simulation marker was not preserved in TXT");

        if (!matches) {
            require(steps.size() >= 3
                    && steps.at(1).toObject().value(QStringLiteral("verdict")).toString() == QStringLiteral("NOT_RUN")
                    && steps.at(2).toObject().value(QStringLiteral("verdict")).toString() == QStringLiteral("NOT_RUN")
                    && !action(window, "tuReportAction")->isVisible(),
                    "YASM mismatch allowed further stages or an official report");
            saveHmiScreenshot(window, QStringLiteral("yasm_sim_mismatch"));
            completion->click();
            manual->click();
            mode->setCurrentIndex(3);
            auto* receive = window.findChild<QPushButton*>("brpInterfaceStart");
            auto* receiveStatus = window.findChild<QLabel*>("brpInterfaceStatus");
            require(receive && receiveStatus && receive->isEnabled(), "receiver stayed locked after the YASM mismatch");
            receive->click();
            require(waitUntil([&] { return receiveStatus->text().contains(QStringLiteral("M16P1A10B60C11T01 = 512")); }),
                    "manual telemetry did not resume after the YASM mismatch");
            back->click();
        }
        std::cout << "YASM 3.2.1.12.1, simulation: " << verdict.toStdString()
                  << ", M16 groups: " << groups << ", JSON and TXT verified\n";
    }
    for (const int interfaceIndex : {1, 0}) {
        const QTemporaryDir reports;
        require(reports.isValid(), "YASM skip report directory could not be created");
        qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
        const auto configPath = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data/stand_brp.yaml"));
        QFile config(configPath);
        require(config.open(QIODevice::ReadOnly), "YASM skip profile missing");
        const auto originalConfig = config.readAll();
        config.close();
        struct RestoreProfile {
            QString path;
            QByteArray contents;
            ~RestoreProfile() {
                QFile file(path);
                if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) file.write(contents);
            }
        } restore{configPath, originalConfig};
        require(config.open(QIODevice::WriteOnly | QIODevice::Truncate), "YASM skip profile cannot be written");
        auto skipConfig = originalConfig;
        if (skipConfig.contains("skip_yasm: false"))
            skipConfig.replace("skip_yasm: false", "skip_yasm: true");
        else
            skipConfig += "\nscenario:\n  skip_yasm: true\n";
        require(config.write(skipConfig) == skipConfig.size(), "YASM skip profile write failed");
        config.close();
        BrpTuWindow window(true);
        window.show();
        auto* serial = window.findChild<QLineEdit*>("tuManualSerial");
        auto* manual = window.findChild<QPushButton*>("brpManualOpen");
        auto* back = window.findChild<QPushButton*>("brpManualBack");
        auto* mode = window.findChild<QComboBox*>("brpInterfaceMode");
        require(serial && manual && back && mode, "YASM skip controls are missing");
        serial->setText(QStringLiteral("YASM-SKIP"));
        manual->click();
        mode->setCurrentIndex(interfaceIndex);
        back->click();
        action(window, "tuStandAction")->click();
        action(window, "tuStartAction")->click();
        require(waitUntil([&] { return action(window, "brpPointAction")->isVisible(); }),
                "YASM skip did not reach measurement stage");
        action(window, "tuStopAction")->click();
        require(waitUntil([&] { return window.findChild<QPushButton*>("brpCompletionBack")->isVisible(); }),
                "YASM skip did not finish");
        const auto files = listTuCheckpoints();
        require(files.size() == 1, "YASM skip report missing");
        const auto report = readTuCheckpoint(files.first().absoluteFilePath());
        QJsonObject step;
        for (const auto& value : report.value(QStringLiteral("steps")).toArray()) {
            if (value.toObject().value(QStringLiteral("id")).toString() == QStringLiteral("yasm"))
                step = value.toObject();
        }
        require(step.value(QStringLiteral("id")).toString() == QStringLiteral("yasm")
                && step.value(QStringLiteral("verdict")).toString() == QStringLiteral("INCOMPLETE")
                && step.value(QStringLiteral("operatorSkipped")).toBool(),
                "YASM skip was not recorded as incomplete");
    }
}

void testYasmCounterScope()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "YASM counter report directory could not be created");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    bool injected = false;
    BrpTuWindow window([](const std::string&, double) -> std::optional<BrpTuWindow::SimulatedVoltagePoint> {
        return std::nullopt;
    }, [&](int stage) { return stage == 1 && !std::exchange(injected, true); });
    window.show();
    auto* mode = window.findChild<QComboBox*>("brpRunMode");
    auto* serial = window.findChild<QLineEdit*>("tuManualSerial");
    require(mode && serial && mode->findData(2) >= 0, "standalone YASM route is missing");
    mode->setCurrentIndex(mode->findData(2));
    serial->setText(QStringLiteral("YASM-COUNTER-SIM"));
    action(window, "tuStandAction")->click();
    auto* detail = window.findChild<QLabel*>("tuReadyDetail");
    require(detail && detail->text().contains(QStringLiteral("М2620")), "wizard did not include М2620");
    action(window, "tuStartAction")->click();
    auto* operatorEntry = window.findChild<QLineEdit*>("tuCompletionOperator");
    require(operatorEntry && waitUntil([&] { return operatorEntry->isVisible(); }, 20000),
            "standalone YASM did not reach the successful completion screen");
    const auto files = QDir(reports.path()).entryInfoList({QStringLiteral("TU_*.json")}, QDir::Files);
    require(files.size() == 1, "standalone YASM did not save a report");
    const auto report = QJsonDocument::fromJson(readText(files.first().absoluteFilePath()).toUtf8()).object();
    const auto steps = report.value(QStringLiteral("steps")).toArray();
    require(steps.size() == 2 && steps.at(0).toObject().value(QStringLiteral("id")) == QStringLiteral("rs485")
        && steps.at(1).toObject().value(QStringLiteral("id")) == QStringLiteral("yasm")
        && steps.at(0).toObject().value(QStringLiteral("verdict")) == QStringLiteral("OK")
        && steps.at(1).toObject().value(QStringLiteral("verdict")) == QStringLiteral("OK"),
        "standalone YASM report must contain the two counter results");
    const auto rs485 = steps.at(0).toObject().value(QStringLiteral("attempts")).toArray();
    const auto manchester = steps.at(1).toObject().value(QStringLiteral("attempts")).toArray();
    require(injected && rs485.size() == 1 && manchester.size() == 2
        && manchester.first().toObject().value(QStringLiteral("verdict")) == QStringLiteral("ERROR")
        && manchester.last().toObject().value(QStringLiteral("verdict")) == QStringLiteral("OK"),
        "Manchester recovery must preserve RS-485 and repeat only the interrupted counter check");
    qunsetenv("TU_REPORT_DIR");
}

#endif

void testBaremetalCounter()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "baremetal report fixture was not created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    {
        BrpTuWindow window(BrpTuWindow::SimulatedCounterSource::Baremetal);
        window.show();
        window.findChild<QLineEdit*>("tuManualSerial")->setText(QStringLiteral("RX-ONLY"));
        action(window, "tuStandAction")->click();
        action(window, "tuStartAction")->click();
        auto* point = action(window, "brpPointAction");
        require(waitUntil([&] { return point->isVisible(); }), "passive counter did not finish the sequence gate");
        auto* overview = window.findChild<QLabel*>("brpCommonOverview");
        require(overview && overview->text().contains(QStringLiteral("M16 ·"))
            && !overview->text().contains(QStringLiteral("бод")),
            "passive counter HMI must show sequence status without a baud verdict");
        window.close();
        const QDir output(reports.path());
        const auto files = output.entryList({QStringLiteral("TU_*.json")}, QDir::Files);
        require(files.size() == 1, "passive counter did not save a single JSON");
        const auto protocol = readText(output.filePath(files.first()));
        const auto document = QJsonDocument::fromJson(protocol.toUtf8());
        const auto steps = document.object().value("steps").toArray();
        const auto counter = steps.at(0).toObject();
        require(counter.value("id").toString() == QStringLiteral("rs485")
            && counter.value("verdict").toString() == QStringLiteral("OK")
            && counter.value("measurements").toArray().size() == 1,
            "passive counter must record a successful sequence-only stage");
        require(protocol.contains(QStringLiteral("rs485_counter_source"))
            && protocol.contains(QStringLiteral("baremetal"))
            && !protocol.contains(QStringLiteral("speed_status"))
            && protocol.contains(QStringLiteral("два периода подтверждены"))
            && !protocol.contains(QStringLiteral("передаются два периода")),
            "passive counter report lost sequence, invented a baud result or logged a burst");
    }
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

#if !BRP_ENABLE_MANUAL_TESTS
void testOperatorFullYasm()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "full TU report directory could not be created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    BrpTuWindow simulation(true);
    simulation.resize(1366, 768);
    simulation.show();
    simulation.findChild<QLineEdit*>("tuManualSerial")->setText(QStringLiteral("OPERATOR-FULL-TU"));
    action(simulation, "tuStandAction")->click();
    const auto* readiness = simulation.findChild<QLabel*>("tuReadyDetail");
    require(readiness && readiness->text().contains(QStringLiteral("М2620")),
            "operator readiness did not include the mandatory Manchester controller");
    action(simulation, "tuStartAction")->click();
    auto* measure = action(simulation, "brpPointAction");
    auto* proceed = simulation.findChild<QPushButton*>("brpContinueStage");
    auto* complete = simulation.findChild<QPushButton*>("brpCompletionBack");
    auto* operatorEntry = simulation.findChild<QLineEdit*>("tuCompletionOperator");
    QElapsedTimer elapsed;
    elapsed.start();
    while (!complete->isVisible() && !operatorEntry->isVisible()) {
        require(elapsed.elapsed() < 85000, "full operator TU did not finish");
        QApplication::processEvents();
        if (measure->isVisible() && measure->isEnabled()) measure->click();
        else if (proceed->isVisible() && proceed->isEnabled()) proceed->click();
        QThread::msleep(20);
    }

    const auto files = QDir(reports.path()).entryInfoList({QStringLiteral("TU_*.json")}, QDir::Files);
    require(files.size() == 1, "full operator route did not save one report");
    const auto report = QJsonDocument::fromJson(readText(files.front().absoluteFilePath()).toUtf8()).object();
    const auto steps = report.value(QStringLiteral("steps")).toArray();
    require(steps.size() > 30 && steps.first().toObject().value("id") == QStringLiteral("rs485")
        && steps.last().toObject().value("id") == QStringLiteral("yasm")
        && steps.first().toObject().value("verdict") == QStringLiteral("OK")
        && steps.last().toObject().value("verdict") == QStringLiteral("OK"),
        "full TU did not perform both YASM counters");
    require(std::none_of(steps.cbegin(), steps.cend(), [](const auto& step) {
        return step.toObject().value("verdict") == QStringLiteral("NOT_RUN");
    }), "full TU left scheduled checks unexecuted");
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

void testOperatorBuild()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "operator report fixture was not created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    BrpTuWindow stand(false);
    stand.resize(QSize(1366, 768) / stand.devicePixelRatioF());
    stand.show();
    const auto* selection = stand.findChild<QWidget*>("brpSelectionSurface");
    require(selection && stand.grab().toImage().pixelColor(4, 4).lightness() < 80,
            "operator start screen used a light background from the system palette");
    saveHmiScreenshot(stand, QStringLiteral("00_alpha_operator_start"));
    auto* rs485Port = stand.findChild<QComboBox*>("brpRs485Port");
    require(rs485Port && rs485Port->isHidden(), "TU must not offer a runtime RS-485 port selection");
    require(!stand.findChild<QComboBox*>("brpTestScope") && !stand.findChild<QComboBox*>("brpVoltageMethod")
        && !stand.findChild<QPushButton*>("brpEditTestScope") && !stand.findChild<QComboBox*>("brpRunMode")
        && !stand.findChild<QComboBox*>("brpOperatorRunMode")
        && !stand.findChild<QPushButton*>("tuSkipRevealHotspot") && !stand.findChild<QPushButton*>("skipStage"),
            "engineering scope or evaluation method leaked into production");
    require(!stand.findChild<QWidget*>("tuReportPage") && !stand.findChild<QTableWidget*>("tuReportTable"),
            "separate reporting tool leaked into operator build");
    rs485Port->setCurrentIndex(-1);
    for (const auto* name : {"brpManualOpen", "brpHistoryOpen", "brpYagrWiring", "brpIssueBbPrRuntime",
                             "brpLaunchPurumk", "brpOpenYasmFixture"})
        require(!stand.findChild<QPushButton*>(name), "engineering controls leaked into production");
    auto* serial = stand.findChild<QLineEdit*>("tuManualSerial");
    serial->setText(QStringLiteral("BRP-01"));
#if !BRP_COUNTER_BAREMETAL
    action(stand, "tuStandAction")->click();
    require(stand.findChild<QLabel*>("tuReadyDetail")->text().contains(QStringLiteral("COM-порт RS-485")),
            "missing port did not block stand readiness");
#endif

    BrpTuWindow simulation(true);
    simulation.resize(QSize(1366, 768) / simulation.devicePixelRatioF());
    simulation.show();
    simulation.findChild<QLineEdit*>("tuManualSerial")->setText(QStringLiteral("BRP-02"));
    action(simulation, "tuStandAction")->click();
    action(simulation, "tuStartAction")->click();
    saveHmiScreenshot(simulation, QStringLiteral("01_common_simulation"));
    auto* measure = action(simulation, "brpPointAction");
    require(waitUntil([&] { return measure->isVisible(); }), "RS-485 scenario did not reach the first point");
    require(waitUntil([&] { return telemetryVisibleAndLive(simulation); }),
            "operator build lost the live telemetry profile at measurement stage");
    require(!simulation.findChild<QPlainTextEdit*>("runJournal")->isVisible(),
            "engineering journal obscured the operator work area");
    require(!simulation.findChild<QLabel*>("brpCurrentRequirement")->text().isEmpty(),
            "active requirement missing");
    saveHmiScreenshot(simulation, QStringLiteral("02_analog_wait_simulation"));
    measure->click();
    require(waitUntil([&] { return measure->isVisible(); }), "RS-485 scenario did not advance after V7");
    const QRect measureRect(measure->mapTo(&simulation, QPoint{}), measure->size());
    require(simulation.rect().contains(measureRect), "primary action clipped after the first measurement");
    saveHmiScreenshot(simulation, QStringLiteral("03_analog_result_simulation"));
    action(simulation, "tuStopAction")->click();
    require(waitUntil([&] {
        return simulation.findChild<QPushButton*>("brpCompletionBack")->isVisible();
    }, 20000), "report entry is missing after asynchronous stop");
    auto* stoppedTxt = simulation.findChild<QPushButton*>("brpCompletionOpenTxt");
    require(stoppedTxt && stoppedTxt->isVisible() && stoppedTxt->isEnabled(), "stopped run has no TXT preview");
    saveHmiScreenshot(simulation, QStringLiteral("05_stopped_simulation"));
    const QDir output(reports.path());
    const auto protocols = output.entryInfoList({QStringLiteral("TU_*.txt")}, QDir::Files);
    require(protocols.size() == 1, "operator build did not save its TXT");
    const auto protocol = readText(protocols.front().absoluteFilePath());
    const auto jsonFiles = output.entryInfoList({QStringLiteral("TU_*.json")}, QDir::Files);
    require(jsonFiles.size() == 1, "operator build did not save exactly one JSON");
    const auto json = readText(jsonFiles.front().absoluteFilePath());
    require(protocol.contains(QStringLiteral("Ептм"))
        && protocol.contains(QStringLiteral("ОСТАНОВЛЕНО"))
        && !protocol.contains(QStringLiteral("build_revision = "))
        && !protocol.contains(QStringLiteral("ЖУРНАЛ ПРОГОНА"))
        && json.contains(QStringLiteral("build_revision"))
        && json.contains(QStringLiteral("frame_checks_sha256"))
        && json.contains(QStringLiteral("DECODER_DIAGNOSTICS"))
        && output.entryList({QStringLiteral("TU_*.html"), QStringLiteral("TU_*.csv")}, QDir::Files).isEmpty()
        && !output.exists(QStringLiteral("runs")) && !output.exists(QStringLiteral("diagnostics")),
        "operator output did not separate TXT and JSON or created additional exports");

    // Test successful completion presentation using a synthetic result fixture,
    // not a physical run or a change to the scenario verdict.
    TuFlowWidget completion;
    completion.show();
    tu::ScenarioRunResult fixture;
    fixture.runId = "operator-completion-fixture";
    fixture.objectSerial = "TEST";
    fixture.scenarioId = "brp.m16.sim";
    fixture.verdict = tu::RunVerdict::Ok;
    fixture.startedAt = std::chrono::system_clock::now();
    fixture.finishedAt = fixture.startedAt;
    fixture.steps = {{"first", "Тестовый этап 1", "", tu::RunVerdict::Ok},
                     {"second", "Тестовый этап 2", "", tu::RunVerdict::Ok}};
    completion.completeRun(fixture);
    require(completion.findChild<QLabel*>("brpCompletionCause")->text().contains(QStringLiteral("2 из 2")),
            "completion fixture did not show the actual step count");
    auto* entry = completion.findChild<QLineEdit*>("tuCompletionOperator");
    auto* confirmOperator = completion.findChild<QPushButton*>("brpConfirmOperator");
    require(entry && confirmOperator && entry->isVisible() && !confirmOperator->isEnabled(),
        "operator identity confirmation missing");
    completion.resize(1000, 650);
    saveHmiScreenshot(completion, QStringLiteral("04_success_operator_entry"));
    entry->setText(QStringLiteral("Тестовый оператор"));
    auto* conditions = completion.findChild<QComboBox*>("brpReportConditions");
    require(conditions && conditions->count() == 3, "report conditions missing");
    conditions->setCurrentIndex(1);
    confirmOperator->click();
    require(readText(tuReportPath(fixture)).contains(QStringLiteral("Условия испытаний: Климатические условия · −50 °C")),
            "selected climate conditions were not saved in the TXT header");
    require(completion.findChild<QPushButton*>("brpCompletionBack")->isVisible()
        && !entry->isVisible() && !completion.findChild<QWidget*>("tuReportPage")
        && completion.findChild<QLabel*>("brpCompletionCause")->text().contains(QStringLiteral("Итоговый протокол сохранён")),
        "successful operator completion did not stay on the same page");
    require(readText(output.filePath(QStringLiteral("TU_operator-completion-fixture.txt"))).contains(QStringLiteral("Тестовый оператор")),
        "operator attribution was not saved");
    auto* preview = completion.findChild<QPushButton*>("brpCompletionOpenTxt");
    require(preview && preview->isVisible() && preview->isEnabled(), "completed run has no TXT preview");
    completion.resize(1000, 650);
    saveHmiScreenshot(completion, QStringLiteral("04_completion_simulation"));

    fixture.runId = "operator-failed-completion-fixture";
    fixture.verdict = fixture.steps.front().verdict = tu::RunVerdict::Fail;
    fixture.steps.front().title = "ПОС3 · 0 В";
    tu::MeasurementResult failure;
    failure.unit = "В";
    failure.verdict = tu::RunVerdict::Fail;
    failure.measured = 1.101;
    failure.upperLimit = 0.0495;
    failure.attributes = {{"nominal_target_v", "0"}, {"evaluation_method", "average16"},
                          {"yagr_min_v", "0.000"}, {"yagr_max_v", "1.101"}};
    fixture.steps.front().measurements = {failure};
    writeTuProgress(fixture);
    completion.completeRun(fixture);
    const auto errors = completion.findChild<QLabel*>("brpCompletionErrorValues")->text();
    require(!entry->isVisible() && preview->isEnabled()
        && errors.contains(QStringLiteral("1,1010 В")) && errors.contains(QStringLiteral("0,0495 В")),
        "failed run did not show actual vs allowed error and TXT without operator entry");
    saveHmiScreenshot(completion, QStringLiteral("06_failed_simulation"));
    bool displayedTxt = false;
    QTimer::singleShot(0, &completion, [&] {
        auto* dialog = completion.findChild<QDialog*>("brpTxtPreview");
        if (!dialog) return;
        displayedTxt = dialog->findChild<QPlainTextEdit*>()->toPlainText()
            .contains(QStringLiteral("Допустимая погрешность 0,0495 В"));
        saveHmiScreenshot(*dialog, QStringLiteral("06_txt_preview"));
        dialog->reject();
    });
    preview->click();
    require(displayedTxt, "TXT preview did not open the saved failed report");

    fixture.runId = "operator-stream-error-fixture";
    fixture.verdict = fixture.steps.front().verdict = tu::RunVerdict::Error;
    fixture.steps.front().message = "Ошибка потока Орбита: Virtual ADC stream disconnected";
    fixture.steps.front().measurements.clear();
    writeTuProgress(fixture);
    completion.completeRun(fixture);
    require(!entry->isVisible() && preview->isEnabled()
        && completion.findChild<QLabel*>("brpCompletionCause")->text().contains(
            QStringLiteral("Прерван приём отсчётов Орбиты"))
        && readText(tuReportPath(fixture)).contains(QStringLiteral("Ошибка потока Орбита")),
        "acquisition error lost its cause or TXT");
    saveHmiScreenshot(completion, QStringLiteral("07_adc_loss_simulation"));
    completion.completeRun(fixture, QStringLiteral("Каталог отчётов недоступен."));
    const auto* saveError = completion.findChild<QLabel*>("brpCompletionSaveError");
    require(!preview->isEnabled() && saveError && saveError->isVisible()
        && saveError->text().contains(QStringLiteral("Каталог отчётов недоступен")),
        "an earlier TXT could be shown as final after a save error");
    fixture.runId = "operator-overrun-fixture";
    fixture.steps.front().message = "E2010: ADC buffer overrun; completed_words=2048";
    fixture.events.push_back({fixture.startedAt, "adc", "ADC_OVERRUN", fixture.steps.front().message,
        tu::RunVerdict::Error});
    writeTuProgress(fixture);
    auto* repeat = completion.findChild<QPushButton*>("brpCompletionBack");
    auto* serialForRepeat = completion.findChild<QLineEdit*>("tuManualSerial");
    serialForRepeat->setText(QStringLiteral("BRP-REPEAT"));
    completion.completeRun(fixture);
    require(repeat->isVisible() && preview->isEnabled()
        && repeat->text() == QStringLiteral("Повторить проверку с начала"),
        "overrun did not allow a new run with the interrupted report available");
    saveHmiScreenshot(completion, QStringLiteral("08_alpha_overrun_repeat"));
    completion.completeRun(fixture, QStringLiteral("Не удалось сохранить протокол."));
    require(repeat->text() == QStringLiteral("Новая проверка"), "repeat advertised after a save error");
    completion.completeRun(fixture);
    repeat->click();
    require(serialForRepeat->isVisible() && serialForRepeat->text() == QStringLiteral("BRP-REPEAT")
        && readText(tuReportPath(fixture)).contains(QStringLiteral("ADC buffer overrun")),
        "overrun repeat did not return to selection or lost the interrupted report");
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}
#endif

#if BRP_ENABLE_MANUAL_TESTS
void startHistoryRun(BrpTuWindow& window, const QString& serial)
{
    window.show();
    window.findChild<QLineEdit*>("tuManualSerial")->setText(serial);
    action(window, "tuStandAction")->click();
    action(window, "tuStartAction")->click();
}

void testEngineeringSelection()
{
    // Test the selector with neutral fixture entries, independently of equipment.
    TuFlowWidget flow;
    flow.setEngineeringTestChoices({{QStringLiteral("a"), QStringLiteral("Test A"), 3},
                                    {QStringLiteral("b"), QStringLiteral("Test B"), 3},
                                    {QStringLiteral("c"), QStringLiteral("Test C"), 4}});
    flow.show();
    auto* scope = flow.findChild<QComboBox*>("brpTestScope");
    auto* edit = flow.findChild<QPushButton*>("brpEditTestScope");
    require(scope && edit && edit->isEnabled() && flow.testScope() == 0, "selection not initialized");
    bool inspected = false;
    QTimer::singleShot(0, &flow, [&] {
        auto* dialog = flow.findChild<QDialog*>("brpTestSelectionDialog");
        if (!dialog) return;
        auto* tree = dialog->findChild<QTreeWidget*>("brpTestSelectionTree");
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        if (!tree || !buttons || tree->topLevelItemCount() != 2) { dialog->reject(); return; }
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            for (int j = 0; j < tree->topLevelItem(i)->childCount(); ++j)
                tree->topLevelItem(i)->child(j)->setCheckState(0, Qt::Unchecked);
        const bool emptyRejected = !buttons->button(QDialogButtonBox::Ok)->isEnabled();
        tree->topLevelItem(0)->child(1)->setCheckState(0, Qt::Checked);
        tree->topLevelItem(1)->child(0)->setCheckState(0, Qt::Checked);
        inspected = emptyRejected && buttons->button(QDialogButtonBox::Ok)->isEnabled();
        dialog->accept();
    });
    edit->click();
    require(inspected && flow.testScope() == -1
        && flow.selectedTestAddresses() == QStringList({QStringLiteral("b"), QStringLiteral("c")}),
        "custom selection lost identity or accepted an empty scope");
    QTimer::singleShot(0, &flow, [&] {
        if (auto* dialog = flow.findChild<QDialog*>("brpTestSelectionDialog")) dialog->reject();
    });
    edit->click();
    require(flow.selectedTestAddresses().size() == 2, "cancel changed selection");
    scope->setCurrentIndex(scope->findData(0));
    require(flow.testScope() == 0 && flow.selectedTestAddresses().isEmpty(), "full scope retained custom filter");
    scope->setCurrentIndex(scope->findData(3));
    require(flow.testScope() == 3 && flow.selectedTestAddresses().isEmpty(), "group scope retained custom filter");
}

void testSelectedScenarioComposition()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "selected scenario fixture directory missing");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    BrpTuWindow window(true);
    window.show();
    auto* edit = window.findChild<QPushButton*>("brpEditTestScope");
    require(edit && edit->isEnabled(), "validated profile did not populate selector");
    QStringList names;
    QStringList addresses;
    bool darkDialog = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = window.findChild<QDialog*>("brpTestSelectionDialog");
        if (!dialog) return;
        auto* tree = dialog->findChild<QTreeWidget*>("brpTestSelectionTree");
        if (!tree) { dialog->reject(); return; }
        darkDialog = dialog->grab().toImage().pixelColor(4, 4).lightness() < 80;
        saveHmiScreenshot(*dialog, QStringLiteral("00_alpha_engineering_checks"));
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto* group = tree->topLevelItem(i);
            for (int j = 0; j < group->childCount(); ++j) {
                auto* item = group->child(j);
                const bool selected = item->text(0) == QStringLiteral("ПОС3")
                    || item->text(0) == QStringLiteral("Uск2");
                item->setCheckState(0, selected ? Qt::Checked : Qt::Unchecked);
                if (selected) {
                    names.append(item->text(0));
                    addresses.append(item->data(0, Qt::UserRole).toString());
                }
            }
        }
        dialog->accept();
    });
    edit->click();
    require(darkDialog, "engineering selection used a light dialog background");
    require(names.size() == 2 && addresses.size() == 2, "selector omitted existing checks");
    startHistoryRun(window, QStringLiteral("BRP-SELECTED-SIM"));
    const auto files = listTuCheckpoints();
    require(files.size() == 1, "selected scenario checkpoint missing");
    const auto run = readTuCheckpoint(files.first().absoluteFilePath());
    require(run.value("scenario").toString() == QStringLiteral("brp.m16.sim.selected"),
        "selected scenario misidentified");
    require(run.value("provenance").toObject().value("engineering_test_selection").toString()
        == addresses.join(QLatin1Char(';')), "selected scenario provenance missing");
    const auto steps = run.value("steps").toArray();
    require(steps.size() == 7, "selected scope must retain common steps and selected measurement points");
    for (int i = 3; i < 7; ++i) {
        const auto title = steps.at(i).toObject().value("title").toString();
        require(title.startsWith(i < 5 ? names.at(0) : names.at(1)),
            "unselected measurement leaked into selected scenario");
    }
    action(window, "tuStopAction")->click();
    require(waitUntil([&] {
        return window.findChild<QPushButton*>("brpCompletionBack")->isVisible();
    }, 20000), "selected simulated scenario did not stop");
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

void testPosVoltageSweep()
{
    using Point = BrpTuWindow::SimulatedVoltagePoint;
    const QTemporaryDir reports;
    require(reports.isValid(), "POS fixture directory was not created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());

    bool failCentre = true;
    bool firstUpperPoint = true;
    BrpTuWindow::SimulatedVoltageSource sweep = [&](const std::string&, double target) -> std::optional<Point> {
        // Проверяем оба конца шкалы 0–3,3 В с независимыми показаниями В7.
        // 13 младших разрядов — примерно 42 мВ, между 33 и 49,5 мВ.
        if (target == 3.3) return Point{std::exchange(firstUpperPoint, false) ? 1010u : 1023u, 3.3, 3.299};
        if (std::exchange(failCentre, false)) return Point{40, 0.0, 0.001};
        return Point{0, 0.0, 0.001};
    };
    BrpTuWindow window(std::move(sweep));
    auto* scope = window.findChild<QComboBox*>("brpTestScope");
    require(scope && scope->findData(3) >= 0, "engineering scope selector missing");
    scope->setCurrentIndex(scope->findData(3));
    startHistoryRun(window, QStringLiteral("BRP-POS-SWEEP"));
    auto* measure = action(window, "brpPointAction");
    auto* retry = window.findChild<QPushButton*>("brpRetryStage");
    auto* stop = action(window, "tuStopAction");
    const auto saved = [&] {
        const auto files = listTuCheckpoints();
        require(files.size() == 1, "POS run did not produce exactly one checkpoint");
        const auto run = readTuCheckpoint(files.first().absoluteFilePath());
        require(run.value("serial").toString() == "BRP-POS-SWEEP", "POS checkpoint belongs to a different run");
        require(run.value("scenario").toString() == "brp.m16.sim.yagr3" && run.value("simulation").toBool(),
                "partial simulated scenario is not identified correctly");
        const auto provenance = run.value("provenance").toObject();
        QFile config(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data/frame_checks.yaml")));
        require(config.open(QIODevice::ReadOnly), "frame checks data is missing");
        const auto expected = QCryptographicHash::hash(config.readAll(), QCryptographicHash::Sha256).toHex();
        require(provenance.value("frame_checks_sha256").toString() == QString::fromLatin1(expected)
                && provenance.value("brp_addresses_sha256").toString().size() == 64
                && provenance.value("executable_sha256").toString().size() == 64
                && !provenance.value("build_revision").toString().isEmpty(),
                "run checkpoint did not record the build and runtime configuration");
        return run.value("steps").toArray();
    };
    const auto waitForPoint = [&] {
        if (!waitUntil([&] { return measure->isVisible(); }, 12000)) {
            const auto* cause = window.findChild<QLabel*>("brpCompletionCause");
            throw std::runtime_error(QStringLiteral("POS point did not become available: %1")
                .arg(cause ? cause->text() : QString{}).toStdString());
        }
    };
    waitForPoint();
    measure->click(); // ПОС1, нулевая точка с заведомо неверным кодом.
    require(retry && waitUntil([&] { return retry->isVisible(); }), "out-of-tolerance POS point was not rejected");
    require(saved().at(3).toObject().value("verdict").toString() == "FAIL", "failed POS point was not persisted");
    retry->click();
    // Повторяем первую точку после отказа, затем проверяем остальные семь.
    for (int i = 0; i < 8; ++i) {
        waitForPoint();
        measure->click();
    }
    waitForPoint(); // Следующий этап после 8 точек ПОС.
    const auto steps = saved();
    require(steps.size() == 17, "YAGR-3 scope must contain three common steps and 14 voltage points only");
    require(!steps.at(16).toObject().value("title").toString().contains(QStringLiteral("Ептм")),
            "YAGR-4 leaked into YAGR-3 scope");
    const std::array<QString, 4> addresses{
        "M16P1A10B20T01", "M16P1A10B30T01", "M16P1A10B40T01", "M16P1A10B50T01"};
    const std::array<QString, 2> codes{"0", "1023"};
    for (int i = 0; i < 8; ++i) {
        const auto step = steps.at(3 + i).toObject();
        require(step.value("verdict").toString() == "OK", "confirmed POS point did not pass");
        const auto measurements = step.value("measurements").toArray();
        require(measurements.size() == 1, "POS point did not persist a single measurement");
        const auto measurement = measurements.first().toObject();
        require(measurement.value("key").toString() == addresses[i / 2], "POS result used the wrong channel address");
        const auto attributes = measurement.value("attributes").toObject();
        const auto expectedCode = i == 1 ? QStringLiteral("1010") : codes[i % 2];
        require(attributes.value("code_min").toString() == expectedCode
            && attributes.value("code_max").toString() == expectedCode
            && attributes.value("samples").toString() == QStringLiteral("512")
            && attributes.value("average_window_count").toString() == QStringLiteral("32")
            && attributes.value("evaluation_method").toString() == QStringLiteral("average16")
            && !attributes.value("max_error_raw_v").toString().isEmpty()
            && !attributes.value("max_error_avg16_v").toString().isEmpty()
            && attributes.value("v7_before_v").toString() != attributes.value("v7_after_v").toString(),
            "POS result lost its sample size, error metrics or V7 readings");
        if (i == 1) {
            require(attributes.value("tolerance_band").toString() == "working_only"
                && attributes.value("working_limit_v").toString().toDouble() == 0.0495
                && attributes.value("tu_limit_v").toString().toDouble() == 0.033
                && step.value("message").toString().contains(QStringLiteral("ПРОЙДЕНО · 1,5 %")),
                "POS result between the TU and working limits lost its qualification");
        }
    }
    const auto attempts = steps.at(3).toObject().value("attempts").toArray();
    require(attempts.size() == 2 && attempts.first().toObject().value("verdict").toString() == "FAIL"
        && attempts.last().toObject().value("verdict").toString() == "OK", "successful POS retry lost the failed attempt");
    stop->click();
    require(waitUntil([&] { return window.findChild<QPushButton*>("brpCompletionBack")->isVisible(); }, 20000),
            "completed sweep did not stop");

    unsigned meterAttempts = 0;
    BrpTuWindow::SimulatedVoltageSource fault = [&](const std::string&, double target) -> std::optional<Point> {
        if (++meterAttempts == 2) return Point{0, 0.0, 0.001};
        return Point{target == 0 ? 0u : 1023u, target, std::nullopt};
    };
    BrpTuWindow failure(std::move(fault));
    startHistoryRun(failure, QStringLiteral("BRP-V7-FAIL"));
    auto* faultMeasure = action(failure, "brpPointAction");
    auto* faultRetry = failure.findChild<QPushButton*>("brpRetryStage");
    auto* faultContinue = failure.findChild<QPushButton*>("brpContinueStage");
    require(faultRetry && faultContinue, "equipment recovery controls are missing");
    require(waitUntil([&] { return faultMeasure->isVisible(); }, 20000), "V7 fault fixture never reached capture");
    faultMeasure->click();
    require(waitUntil([&] { return faultRetry->isVisible(); }, 20000)
        && !faultContinue->isVisible() && !faultMeasure->isVisible(),
        "V7 fault did not pause with only the recovery action available");
    faultRetry->click();
    require(waitUntil([&] { return faultMeasure->isVisible(); }), "V7 recovery did not reinstate the point");
    require(static_cast<brp::ui::HistoryPlot*>(failure.findChild<QWidget*>("brpTelemetryHistogram"))->activeBar() == QStringLiteral("M16P1A10B20T01"),
        "V7 recovery changed the selected channel");
    faultMeasure->click();
    require(waitUntil([&] { return faultMeasure->isVisible(); }), "recovered V7 point did not complete");
    faultMeasure->click();
    require(waitUntil([&] { return faultRetry->isVisible(); }, 20000), "second V7 error did not pause");
    action(failure, "tuStopAction")->click();
    require(waitUntil([&] { return failure.findChild<QPushButton*>("brpCompletionBack")->isVisible(); }, 20000),
            "operator could not end the paused scenario");
    require(failure.findChild<QLabel*>("brpCompletionCause")->text().contains(QStringLiteral("Ошибка вольтметра")),
            "operator completion screen hid the concrete equipment failure");
    QJsonObject faultRun;
    for (const auto& file : listTuCheckpoints()) {
        const auto run = readTuCheckpoint(file.filePath());
        if (run.value("serial").toString() == "BRP-V7-FAIL") faultRun = run;
    }
    const auto faultSteps = faultRun.value("steps").toArray();
    const auto recovered = faultSteps.at(3).toObject();
    const auto recoveryAttempts = recovered.value("attempts").toArray();
    require(faultRun.value("verdict").toString() == "ERROR"
        && recovered.value("verdict").toString() == "OK" && recoveryAttempts.size() == 2
        && recoveryAttempts[0].toObject().value("verdict").toString() == "ERROR"
        && recoveryAttempts[1].toObject().value("verdict").toString() == "OK"
        && faultSteps.at(2).toObject().value("attempts").toArray().size() == 1
        && faultSteps.at(4).toObject().value("verdict").toString() == "ERROR"
        && faultSteps.at(5).toObject().value("verdict").toString() == "NOT_RUN",
        "V7 recovery lost the fault or changed an earlier or later stage");
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

void testHistoryAfterCrash()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "history fixture directory was not created");
    const auto previous = qgetenv("TU_REPORT_DIR");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("-platform"), QStringLiteral("offscreen"), QStringLiteral("--checkpoint-child")});
    require(child.waitForStarted(), "simulator child did not start");
    require(waitUntil([&] {
        const auto files = listTuCheckpoints();
        if (files.size() != 1) return false;
        const auto saved = readTuCheckpoint(files.first().filePath());
        const auto steps = saved.value(QStringLiteral("steps")).toArray();
        return !steps.isEmpty() && steps.first().toObject().value(QStringLiteral("verdict")).toString() == "OK";
    }, 20000), "child did not save a completed attempt before export");
    child.kill();
    require(child.waitForFinished() && child.exitStatus() == QProcess::CrashExit,
            "checkpoint fixture did not terminate abruptly");
    const auto pending = readPendingPowerOff();
    require(pending && pending->supply.portName == "COM90" && pending->supply.expectedSerial == "TEST-AKIP"
            && !pending->route,
            "unfinished power action did not survive application crash");
    {
        QLockFile lock(brpPowerLockPath());
        lock.setStaleLockTime(0);
        require(lock.tryLock(), "crashed process permanently locked stand recovery");
        auto activeSupply = pending->supply;
        activeSupply.portName = "COM91";
        activeSupply.expectedSerial = "TEST-STIMULUS";
        rememberPendingPowerOff(activeSupply, PendingIsdRoute{QStringLiteral("127.0.0.1"), 17, 13, 7, 5});
        require(readPendingPowerOffs().size() == 2, "main OFF obligation overwritten by stimulus");
        const auto analogPending = readPendingPowerOff();
        require(analogPending && analogPending->supply.expectedSerial == "TEST-STIMULUS"
                && analogPending->route && analogPending->route->host == QStringLiteral("127.0.0.1")
                && analogPending->route->signalRelay == 17 && analogPending->route->returnRelay == 13
                && analogPending->route->sourceBusRelay == 7 && analogPending->route->targetBusRelay == 5,
                "analog recovery guard lost the ISD route");
        clearPendingPowerOff(activeSupply);
        require(readPendingPowerOff() && readPendingPowerOff()->supply.expectedSerial == "TEST-AKIP",
                "stimulus OFF erased main obligation");
        clearPendingPowerOff(pending->supply);
        require(!readPendingPowerOff(), "confirmed power recovery did not clear the guard");
    }
    const auto savedFile = listTuCheckpoints().first().filePath();
    const auto savedBytes = readText(savedFile);
    require(readTuCheckpoint(savedFile).value(QStringLiteral("finished_ms")).isNull(),
            "killed process produced a terminal verdict");
    require(QDir(reports.path()).entryList({QStringLiteral("TU_*.html")}, QDir::Files).isEmpty(),
            "child unexpectedly exported a report");

    BrpTuWindow restarted(true);
    restarted.show();
    auto* open = restarted.findChild<QPushButton*>("brpHistoryOpen");
    require(open && open->isVisible(), "history is inaccessible after restart");
    open->click();
    auto* history = restarted.findChild<QListWidget*>("brpHistoryRuns");
    auto* detail = restarted.findChild<QPlainTextEdit*>("brpHistoryDetail");
    require(history && detail && history->count() == 1 && detail->toPlainText().contains("BRP-CRASH")
        && detail->toPlainText().contains(QStringLiteral("Прогон не завершён"))
        && detail->toPlainText().contains(QStringLiteral("Попытка 1")),
        "history did not display the interrupted run and its saved attempt");
    require(history->window()->grab().toImage().pixelColor(4, 4).lightness() < 80
        && detail->viewport()->grab().toImage().pixelColor(0, 0).lightness() < 85,
        "history used a light dialog or editor background");
    saveHmiScreenshot(*history->window(), QStringLiteral("00_alpha_engineering_history"));
    history->window()->close();

    startHistoryRun(restarted, QStringLiteral("BRP-NEW"));
    const auto files = listTuCheckpoints();
    require(files.size() == 2 && readText(savedFile) == savedBytes,
            "a new run overwrote the interrupted run");
    action(restarted, "tuStopAction")->click();
    require(waitUntil([&] {
        return restarted.findChild<QPushButton*>("brpCompletionBack")->isVisible();
    }, 20000), "restarted run did not exit");
    if (previous.isNull()) qunsetenv("TU_REPORT_DIR");
    else qputenv("TU_REPORT_DIR", previous);
}

void testSupplyLimits()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "power limits report directory could not be created");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());

    BrpTuWindow simulation(true);
    simulation.resize(QSize(1366, 768) / simulation.devicePixelRatioF());
    simulation.show();
    simulation.findChild<QLineEdit*>("tuManualSerial")->setText(QStringLiteral("BRP-POWER-SIM"));
    auto* mode = simulation.findChild<QComboBox*>("brpRunMode");
    require(mode && !mode->currentData().toBool(), "default TU mode was replaced");
    mode->setCurrentIndex(mode->findData(true));
    action(simulation, "tuStandAction")->click();
    action(simulation, "tuStartAction")->click();
    auto* title = simulation.findChild<QLabel*>("frozenProcedureContext");
    auto* phase = simulation.findChild<QLabel*>("brpPowerLimitPhase");
    auto* progress = simulation.findChild<QLabel*>("brpPowerLimitDetail");
    auto* volts = simulation.findChild<QLabel*>("brpMainVoltage");

    require(waitUntil([&] { return title->text().contains(QStringLiteral("Нижняя граница"))
        && volts->text() == QStringLiteral("24.000 В")
        && progress->text().contains(QStringLiteral("M16 поступает")); }, 24000),
        "lower voltage hold did not display verified voltage and fresh M16");
    saveHmiScreenshot(simulation, QStringLiteral("08_power_24v"));
    require(waitUntil([&] { return phase->text().contains(QStringLiteral("Штатные 27 В"))
        && volts->text() == QStringLiteral("27.000 В")
        && progress->text().contains(QStringLiteral("M16 поступает")); }, 35000),
        "nominal intermission did not show fresh M16");
    saveHmiScreenshot(simulation, QStringLiteral("09_power_recovery"));
    require(waitUntil([&] { return title->text().contains(QStringLiteral("Верхняя граница"))
        && volts->text() == QStringLiteral("35.000 В")
        && progress->text().contains(QStringLiteral("M16 поступает")); }, 15000),
        "upper voltage hold did not display verified voltage and fresh M16");
    saveHmiScreenshot(simulation, QStringLiteral("10_power_35v"));
    require(waitUntil([&] { return simulation.findChild<QLineEdit*>("tuCompletionOperator")->isVisible(); }, 42000),
        "power limits did not complete successfully after returning to nominal");
    const auto files = QDir(reports.path()).entryList({QStringLiteral("TU_*.txt")}, QDir::Files);
    require(files.size() == 1, "power limits TXT missing");
    const auto txt = readText(QDir(reports.path()).filePath(files.front()));
    require(txt.contains(QStringLiteral("Нижняя граница питания · 24 В"))
        && txt.contains(QStringLiteral("Верхняя граница питания · 35 В"))
        && txt.count(QStringLiteral("Выдержка 30.0 с.")) == 2
        && txt.count(QStringLiteral("После возврата на 27 В получены свежие кадры M16.")) == 2,
        "power limits report lost hold or fresh frame evidence");
    saveHmiScreenshot(simulation, QStringLiteral("11_power_complete"));
}
#endif

void testAdcPointRecovery()
{
    const QTemporaryDir reports;
    require(reports.isValid(), "ADC recovery report directory unavailable");
    qputenv("TU_REPORT_DIR", reports.path().toLocal8Bit());
    bool injected = false;
    BrpTuWindow window([](const std::string&, double target) -> std::optional<BrpTuWindow::SimulatedVoltagePoint> {
        // В имитации задаём согласованные код М16 и показания В7 для обеих точек ПОС1.
        return BrpTuWindow::SimulatedVoltagePoint{target == 0 ? 0u : 1023u, target, target};
    }, [&](int stage) {
        return stage == 4 && !std::exchange(injected, true);
    });
    window.resize(QSize(1366, 768) / window.devicePixelRatioF());
    window.show();
    window.findChild<QLineEdit*>("tuManualSerial")->setText(QStringLiteral("BRP-ADC-REPEAT"));
    action(window, "tuStandAction")->click();
    action(window, "tuStartAction")->click();
    auto* point = action(window, "brpPointAction");
    auto ready = [&] { return point->isVisible() && point->isEnabled(); };
    require(waitUntil(ready, 22000), "first point unavailable");
    point->click();
    require(waitUntil(ready, 16000), "second point unavailable");
    const auto* title = window.findChild<QLabel*>("frozenProcedureContext");
    require(title, "missing current point title");
    const auto interruptedPoint = title->text();
    point->click();
    require(waitUntil([&] { return injected && !ready(); }, 12000), "interrupted point was not blocked");
    saveHmiScreenshot(window, QStringLiteral("adc_recovery_wait"));
    require(waitUntil(ready, 24000) && title->text() == interruptedPoint,
            "fresh M16 did not return to the interrupted point");
    saveHmiScreenshot(window, QStringLiteral("adc_recovery_same_point"));
    point->click();
    require(waitUntil([&] { return ready() && title->text() != interruptedPoint; }, 15000),
            "successful point retry did not advance normally");
    action(window, "tuStopAction")->click();
    require(waitUntil([&] { return window.findChild<QPushButton*>("brpCompletionBack")->isVisible(); }, 20000),
            "could not finish recovered run");
    const auto files = QDir(reports.path()).entryInfoList({QStringLiteral("TU_*.json")}, QDir::Files);
    require(files.size() == 1, "recovery created a second run");
    const auto report = QJsonDocument::fromJson(readText(files.front().absoluteFilePath()).toUtf8()).object();
    const auto steps = report.value(QStringLiteral("steps")).toArray();
    require(steps.size() > 4, "missing steps in recovered report");
    const auto before = steps.at(3).toObject().value(QStringLiteral("attempts")).toArray();
    const auto repeated = steps.at(4).toObject().value(QStringLiteral("attempts")).toArray();
    require(before.size() == 1 && before.first().toObject().value(QStringLiteral("verdict")) == QStringLiteral("OK")
        && repeated.size() == 2 && repeated.first().toObject().value(QStringLiteral("verdict")) == QStringLiteral("ERROR")
        && repeated.last().toObject().value(QStringLiteral("verdict")) == QStringLiteral("OK"),
        "recovery must keep previous result and both outcomes of the interrupted point");
    QStringList phases;
    for (const auto& entry : report.value(QStringLiteral("events")).toArray()) {
        const auto stage = entry.toObject().value(QStringLiteral("stage")).toString();
        if (stage == QStringLiteral("ADC_POINT_OVERRUN") || stage == QStringLiteral("ADC_REOPEN")
            || stage == QStringLiteral("ADC_POINT_RETRY")) phases.append(stage);
    }
    require(phases == QStringList{"ADC_POINT_OVERRUN", "ADC_REOPEN", "ADC_POINT_RETRY"},
            "overrun recovery lifecycle was not preserved in the report");
    const auto proofDirectory = qEnvironmentVariable("BRP_HMI_SCREENSHOT_DIR");
    if (!proofDirectory.isEmpty())
        QFile::copy(files.front().absoluteFilePath(), QDir(proofDirectory).filePath(BRP_ENABLE_MANUAL_TESTS
            ? QStringLiteral("adc_recovery_debug.json") : QStringLiteral("adc_recovery_tu.json")));
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication application(argc, argv);
    try {
        if (application.arguments().contains(QStringLiteral("--adc-recovery"))) {
            testAdcPointRecovery();
            return 0;
        }
#if BRP_ENABLE_MANUAL_TESTS
        if (application.arguments().contains(QStringLiteral("--yasm-counter"))) {
            testYasmCounterScope();
            return 0;
        }
        if (application.arguments().contains(QStringLiteral("--manual-hmi"))) {
            testWindow();
            return 0;
        }
        if (application.arguments().contains(QStringLiteral("--power-limits"))) {
            testSupplyLimits();
            return 0;
        }
        if (application.arguments().contains(QStringLiteral("--yasm-simulation"))) {
            testYasmSimulation();
            testYasmCounterScope();
            return 0;
        }
        if (application.arguments().contains(QStringLiteral("--checkpoint-child"))) {
            QLockFile lock(brpPowerLockPath());
            lock.setStaleLockTime(0);
            require(lock.tryLock(), "checkpoint child could not lock simulated power");
            tu::hardware::AkipConfig previous;
            previous.portName = "COM90";
            previous.expectedSerial = "TEST-AKIP";
            rememberPendingPowerOff(previous);
            BrpTuWindow simulation(true);
            startHistoryRun(simulation, QStringLiteral("BRP-CRASH"));
            return application.exec();
        }
        testHistoryAfterCrash();
        testEngineeringSelection();
        testSelectedScenarioComposition();
        testPosVoltageSweep();
#endif
        testProtocolPresentation();
        testCoveragePresentation();
        testPreparationPresentation();
        testIdentityMismatchPresentation();
        testProfileStorage();
        testReadinessPresentation();
        testIndependentAkipReadiness();
        testTelemetryProfilePresentation();
        testInstrumentPanel();
        testPreviousVoltageRemainsVisible();
        testStageSections();
#ifdef Q_OS_LINUX
        testAkipOutputStatusWithoutCurrentTelemetry();
        testAkipProtectionAndVoltageWithoutWorkingCurrentSetpoint();
#endif
        testIsdPreparation();
        testBaremetalCounter();
#if BRP_ENABLE_MANUAL_TESTS
        testManualIsdConfiguration();
        testWindow();
        testScenarioAndReport();
#else
        testOperatorBuild();
        testOperatorFullYasm();
#endif
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
