#include "tu_flow_widget.h"

#include "app/tu_report_writer.h"
#include "model/run_types.h"

#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QJsonArray>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QSplitter>
#include <QComboBox>
#include <QSerialPortInfo>
#include <QDesktopServices>
#include <QFile>
#include <QFontDatabase>
#include <QFrame>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <exception>

namespace {
QFrame* panel(QWidget* parent)
{
    auto* p = new QFrame(parent);
    p->setProperty("panel", true);
    return p;
}

QLabel* title(const QString& text, int point, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    QFont f = l->font();
    f.setPointSize(point);
    f.setBold(true);
    l->setFont(f);
    return l;
}

QLabel* muted(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setProperty("muted", true);
    l->setWordWrap(true);
    return l;
}

QString verdictText(tu::RunVerdict verdict)
{
    using tu::RunVerdict;
    switch (verdict) {
    case RunVerdict::Ok: return QStringLiteral("НОРМА");
    case RunVerdict::Fail: return QStringLiteral("НЕ НОРМА");
    case RunVerdict::Incomplete: return QStringLiteral("НЕПОЛНАЯ");
    case RunVerdict::Error: return QStringLiteral("ОШИБКА СТЕНДА");
    case RunVerdict::Aborted: return QStringLiteral("ОСТАНОВЛЕНО");
    case RunVerdict::NotRun: return QStringLiteral("НЕ ВЫПОЛНЕНО");
    }
    return QStringLiteral("НЕ ВЫПОЛНЕНО");
}

#if BRP_ENABLE_MANUAL_TESTS
QString savedVerdict(const QJsonObject& object)
{
    const auto value = object.value(QStringLiteral("verdict")).toString();
    using tu::RunVerdict;
    for (const auto verdict : {RunVerdict::Ok, RunVerdict::Fail, RunVerdict::Incomplete,
                               RunVerdict::Error, RunVerdict::Aborted, RunVerdict::NotRun})
        if (value == QLatin1String(tu::toString(verdict))) return verdictText(verdict);
    return QStringLiteral("Неизвестный результат");
}

void appendSavedStep(QStringList& lines, const QJsonObject& step, const QString& indent = {})
{
    auto heading = QStringLiteral("%1%2 · %3")
        .arg(indent, step.value(QStringLiteral("title")).toString(), savedVerdict(step));
    if (step.value(QStringLiteral("forcedOk")).toBool()) heading += QStringLiteral(" · принудительный ОК");
    lines.append(heading);
    const auto message = step.value(QStringLiteral("message")).toString();
    if (!message.isEmpty()) lines.append(indent + message);
    const auto attempts = step.value(QStringLiteral("attempts")).toArray();
    if (!attempts.isEmpty()) {
        for (const auto value : attempts)
            appendSavedStep(lines, value.toObject(), indent + QStringLiteral("    "));
        return;
    }
    for (const auto value : step.value(QStringLiteral("measurements")).toArray()) {
        const auto measurement = value.toObject();
        const auto measured = measurement.value(QStringLiteral("measured"));
        lines.append(QStringLiteral("%1    %2 · %3 %4 · %5")
            .arg(indent, measurement.value(QStringLiteral("title")).toString(),
                 measured.isDouble() ? QString::number(measured.toDouble()) : QStringLiteral("—"),
                 measurement.value(QStringLiteral("unit")).toString(), savedVerdict(measurement)));
    }
}

QString savedRunText(const QJsonObject& run)
{
    const auto started = QDateTime::fromMSecsSinceEpoch(run.value(QStringLiteral("started_ms")).toInteger());
    QStringList lines{QStringLiteral("БРП · № %1").arg(run.value(QStringLiteral("serial")).toString()),
                      started.toString(QStringLiteral("dd.MM.yyyy HH:mm:ss"))};
    if (run.value(QStringLiteral("simulation")).toBool()) lines.append(QStringLiteral("Имитация"));
    lines.append(run.value(QStringLiteral("finished_ms")).isDouble()
        ? savedVerdict(run) : QStringLiteral("Прогон не завершён · сохранённые результаты"));
    for (const auto step : run.value(QStringLiteral("steps")).toArray()) {
        lines.append(QString());
        appendSavedStep(lines, step.toObject());
    }
    const auto events = run.value(QStringLiteral("events")).toArray();
    if (!events.isEmpty()) lines.append(QStringLiteral("\nЖурнал прогона"));
    for (const auto event : events) {
        const auto entry = event.toObject();
        if (entry.value(QStringLiteral("stage")).toString() == QStringLiteral("FINISH")) continue;
        const auto timestamp = QDateTime::fromMSecsSinceEpoch(entry.value(QStringLiteral("at_ms")).toInteger());
        lines.append(QStringLiteral("%1 · %2").arg(timestamp.toString(QStringLiteral("HH:mm:ss")),
            entry.value(QStringLiteral("message")).toString()));
    }
    return lines.join(QLatin1Char('\n'));
}

void showRunHistory(QWidget* parent)
{
    auto* dialog = new QDialog(parent);
    dialog->setObjectName(QStringLiteral("brpRunHistoryDialog"));
    dialog->setProperty("brpDarkPanel", true);
    dialog->setAttribute(Qt::WA_StyledBackground);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("История проверок БРП"));
    dialog->resize(960, 640);
    auto* layout = new QVBoxLayout(dialog);
    auto* split = new QSplitter(dialog);
    auto* runs = new QListWidget(split);
    runs->setObjectName(QStringLiteral("brpHistoryRuns"));
    runs->setAccessibleName(QStringLiteral("Сохранённые прогоны"));
    auto* detail = new QPlainTextEdit(split);
    detail->setReadOnly(true);
    detail->setObjectName(QStringLiteral("brpHistoryDetail"));
    detail->setAccessibleName(QStringLiteral("Результаты выбранного прогона"));
    split->addWidget(runs);
    split->addWidget(detail);
    split->setStretchFactor(1, 1);
    layout->addWidget(split, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    buttons->button(QDialogButtonBox::Close)->setText(QStringLiteral("Закрыть"));
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
    layout->addWidget(buttons);
    QObject::connect(runs, &QListWidget::currentItemChanged, dialog, [detail](QListWidgetItem* item) {
        if (!item) return;
        try {
            detail->setPlainText(savedRunText(readTuCheckpoint(item->data(Qt::UserRole).toString())));
        } catch (const std::exception& error) {
            detail->setPlainText(QString::fromUtf8(error.what()));
        }
    });
    try {
        for (const auto& file : listTuCheckpoints()) {
            auto* item = new QListWidgetItem(file.lastModified().toString(QStringLiteral("dd.MM.yyyy HH:mm:ss")), runs);
            item->setToolTip(file.completeBaseName());
            item->setData(Qt::UserRole, file.absoluteFilePath());
        }
        if (runs->count()) runs->setCurrentRow(0);
        else detail->setPlainText(QStringLiteral("Сохранённых прогонов пока нет."));
    } catch (const std::exception& error) {
        detail->setPlainText(QString::fromUtf8(error.what()));
    }
    dialog->setWindowModality(Qt::WindowModal);
    dialog->show();
}
#endif

QColor verdictColor(tu::RunVerdict verdict)
{
    using tu::RunVerdict;
    if (verdict == RunVerdict::Ok) return QColor(QStringLiteral("#158a48"));
    if (verdict == RunVerdict::Fail) return QColor(QStringLiteral("#c53939"));
    return QColor(QStringLiteral("#9a6a12"));
}

}

TuFlowWidget::TuFlowWidget(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("tuFlowWidget"));
    setStyleSheet(QStringLiteral(
        "#tuFlowWidget{background:#08131d;color:#eaf4fb;font-family:'Segoe UI';font-size:13px;}"
        "#brpSelectionSurface,#brpReadinessSurface,QDialog[brpDarkPanel='true']{background:#08131d;}"
        "QDialog[brpDarkPanel='true'] QScrollBar:vertical{background:#0a1722;width:9px;border:0;margin:0;}"
        "QDialog[brpDarkPanel='true'] QScrollBar::handle:vertical{background:#35546a;min-height:24px;border-radius:4px;}"
        "QDialog[brpDarkPanel='true'] QScrollBar::add-line:vertical,"
        "QDialog[brpDarkPanel='true'] QScrollBar::sub-line:vertical{height:0;}"
        "QDialog[brpDarkPanel='true'] QScrollBar::add-page:vertical,"
        "QDialog[brpDarkPanel='true'] QScrollBar::sub-page:vertical{background:transparent;}"
        "QListWidget#brpHistoryRuns,QPlainTextEdit#brpHistoryDetail{background:#102333;color:#eaf4fb;"
        "border:1px solid #264257;border-radius:6px;selection-background-color:#27485a;selection-color:#eaf4fb;}"
        "QFrame[panel='true']{background:#102333;border:1px solid #264257;border-radius:8px;}"
        "QLabel{color:#eaf4fb;}"
        "QLabel[muted='true']{color:#8ea6b7;}"
        "QPushButton{background:#132a3d;color:#eaf4fb;border:1px solid #264257;border-radius:7px;padding:9px 14px;}"
        "QPushButton:hover{border-color:#58a5ff;background:#17334a;}"
        "QPushButton#primary{background:#2e7de9;border-color:#58a5ff;font-weight:700;}"
        "QPushButton:disabled{color:#61788a;background:#0e1e2c;border-color:#1a3346;}"
        "QLineEdit{background:#0e1e2c;color:#eaf4fb;border:1px solid #264257;border-radius:6px;padding:8px;min-height:22px;}"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    pages_ = new QStackedWidget(this);
    root->addWidget(pages_);

    auto topBar = [](const QString& crumb, QWidget* parent) {
        auto* bar = new QHBoxLayout;
        bar->setContentsMargins(0, 0, 0, 0);
        bar->setSpacing(18);
        auto* heading = new QLabel(QStringLiteral("ПРОВЕРКА ПО ТУ"), parent);
        QFont headingFont = heading->font();
        headingFont.setBold(true);
        heading->setFont(headingFont);
        auto* context = muted(crumb, parent);
        auto* clock = muted(QDateTime::currentDateTime().toString(QStringLiteral("dd.MM.yyyy HH:mm:ss")), parent);
        bar->addWidget(heading);
        bar->addWidget(context);
        bar->addStretch();
        bar->addWidget(clock);
        return bar;
    };

    // Оператор указывает только серийный номер; в этой поставке нет production registry.
    auto* selectionViewport = new QScrollArea(pages_);
    selectionPage_ = selectionViewport;
    selectionViewport->setFrameShape(QFrame::NoFrame);
    selectionViewport->setWidgetResizable(true);
    auto* selectionContent = new QWidget;
    selectionContent->setObjectName(QStringLiteral("brpSelectionSurface"));
    selectionContent->setAttribute(Qt::WA_StyledBackground);
    auto* selection = new QVBoxLayout(selectionContent);
    selection->setContentsMargins(18, 14, 18, 18);
    selection->setSpacing(14);
    selection->addLayout(topBar(QStringLiteral("проверка изделия"), selectionContent));

    selection->addStretch(2);

    auto* serialCard = panel(selectionContent);
    serialCard->setObjectName(QStringLiteral("tuSerialEntry"));
    serialCard->setMaximumWidth(640);
    auto* serialLayout = new QVBoxLayout(serialCard);
    serialLayout->setContentsMargins(30, 28, 30, 28);
    serialLayout->setSpacing(14);
    serialLayout->addWidget(title(QStringLiteral("Проверка БРП по ТУ"), 24, serialCard));
    serialLayout->addWidget(muted(QStringLiteral("Перед испытанием программа проверит готовность стенда."), serialCard));
    serialLayout->addSpacing(6);
    auto* serialLabel = new QLabel(QStringLiteral("Заводской номер"), serialCard);
    serialLayout->addWidget(serialLabel);
    manualSerial_ = new QLineEdit(serialCard);
    manualSerial_->setObjectName(QStringLiteral("tuManualSerial"));
    manualSerial_->setPlaceholderText(QStringLiteral("Номер БРП"));
    manualSerial_->setClearButtonEnabled(true);
    serialLabel->setBuddy(manualSerial_);
    serialLayout->addWidget(manualSerial_);
    rs485_ = new QComboBox(serialCard);
    rs485_->setObjectName(QStringLiteral("brpRs485Port"));
    rs485_->setEditable(true);
    rs485Label_ = new QLabel(QStringLiteral("COM-порт RS-485"), serialCard);
    rs485Label_->setBuddy(rs485_);
    serialLayout->addWidget(rs485Label_);
    serialLayout->addWidget(rs485_);
#if BRP_ENABLE_MANUAL_TESTS
    auto* modeLabel = muted(QStringLiteral("Инженерная процедура"), serialCard);
    runMode_ = new QComboBox(serialCard);
    runMode_->setObjectName(QStringLiteral("brpRunMode"));
    runMode_->addItem(QStringLiteral("Штатная проверка по ТУ"), false);
    runMode_->addItem(QStringLiteral("Питание БРП · 24–35 В"), true);
    runMode_->addItem(QStringLiteral("ЯСМ · п. 3.2.1.12"), 2);
    modeLabel->setBuddy(runMode_);
    serialLayout->addWidget(modeLabel);
    serialLayout->addWidget(runMode_);
    connect(runMode_, &QComboBox::currentIndexChanged, this, [this] { updateSelectionAvailability(); });
    auto* methodLabel = new QLabel(QStringLiteral("Оценка в ручной диагностике"), serialCard);
    methodLabel->setObjectName(QStringLiteral("brpVoltageMethodLabel"));
    voltageMethod_ = new QComboBox(serialCard);
    voltageMethod_->setObjectName(QStringLiteral("brpVoltageMethod"));
    voltageMethod_->addItem(QStringLiteral("Среднее по 16 отсчётам"), true);
    voltageMethod_->addItem(QStringLiteral("Мгновенные отсчёты"), false);
    methodLabel->setBuddy(voltageMethod_);
    serialLayout->addWidget(methodLabel);
    serialLayout->addWidget(voltageMethod_);
    auto* scopeLabel = new QLabel(QStringLiteral("Объём инженерного прогона"), serialCard);
    scopeLabel->setObjectName(QStringLiteral("brpTestScopeLabel"));
    testScope_ = new QComboBox(serialCard);
    testScope_->setObjectName(QStringLiteral("brpTestScope"));
    testScope_->addItem(QStringLiteral("Весь БРП"), 0);
    testScope_->addItem(QStringLiteral("ЯГР-3 + общие проверки"), 3);
    testScope_->addItem(QStringLiteral("ЯГР-4 + общие проверки"), 4);
    scopeLabel->setBuddy(testScope_);
    serialLayout->addWidget(scopeLabel);
    auto* scopeRow = new QHBoxLayout;
    scopeRow->addWidget(testScope_, 1);
    editTestScope_ = new QPushButton(QStringLiteral("Выбрать проверки…"), serialCard);
    editTestScope_->setObjectName(QStringLiteral("brpEditTestScope"));
    editTestScope_->setEnabled(false);
    scopeRow->addWidget(editTestScope_);
    serialLayout->addLayout(scopeRow);
    connect(editTestScope_, &QPushButton::clicked, this, &TuFlowWidget::editEngineeringTestSelection);
    connect(testScope_, &QComboBox::currentIndexChanged, this, [this] { updateSelectionAvailability(); });
#else
    auto* modeLabel = new QLabel(QStringLiteral("Проверка"), serialCard);
    runMode_ = new QComboBox(serialCard);
    runMode_->setObjectName(QStringLiteral("brpOperatorRunMode"));
    runMode_->addItem(QStringLiteral("Весь БРП"), 0);
    runMode_->addItem(QStringLiteral("ЯСМ · п. 3.2.1.12"), 2);
    modeLabel->setBuddy(runMode_);
    serialLayout->addWidget(modeLabel);
    serialLayout->addWidget(runMode_);
#endif
    serialCard->setStyleSheet(QStringLiteral(
        "#tuSerialEntry QPushButton#primary:disabled{background:#0e1e2c;color:#8ea6b7;border-color:#264257;}"
        "#tuSerialEntry QLineEdit:focus{border-color:#58a5ff;}"));

    auto* footer = new QHBoxLayout;
#if BRP_ENABLE_MANUAL_TESTS
    auto* history = new QPushButton(QStringLiteral("История проверок"), serialCard);
    history->setObjectName(QStringLiteral("brpHistoryOpen"));
    history->setMinimumHeight(42);
    connect(history, &QPushButton::clicked, this, [this] { showRunHistory(this); });
    footer->addWidget(history);
#endif
#if BRP_ENABLE_MANUAL_TESTS
    auto* manual = new QPushButton(QStringLiteral("Ручное управление"), serialCard);
    manual->setObjectName(QStringLiteral("brpManualOpen"));
    connect(manual, &QPushButton::clicked, this, &TuFlowWidget::manualRequested);
    footer->addWidget(manual);
#endif
    footer->addStretch();
    scenarioState_ = muted(QString(), serialCard);
    scenarioState_->setObjectName(QStringLiteral("tuScenarioState"));
    serialLayout->addWidget(scenarioState_);
    scenarioState_->hide();
    check_ = new QPushButton(QStringLiteral("Обнаружить оборудование"), serialCard);
    check_->setObjectName(QStringLiteral("primary"));
    check_->setProperty("tuStandAction", true);
    check_->setMinimumWidth(190);
    check_->setMinimumHeight(42);
#if BRP_ENABLE_MANUAL_TESTS
    manual->setMinimumHeight(42);
#endif
    footer->addWidget(check_);
    serialLayout->addLayout(footer);
    auto* cardRow = new QHBoxLayout;
    cardRow->addStretch();
    cardRow->addWidget(serialCard, 4);
    cardRow->addStretch();
    selection->addLayout(cardRow);
    selection->addStretch(3);
    connect(manualSerial_, &QLineEdit::returnPressed, check_, &QPushButton::click);
    selectionViewport->setWidget(selectionContent);
    pages_->addWidget(selectionPage_);

    // Экран готовности: номер изделия, состояние стенда и запуск.
    readinessPage_ = new QWidget(pages_);
    readinessPage_->setObjectName(QStringLiteral("brpReadinessSurface"));
    readinessPage_->setAttribute(Qt::WA_StyledBackground);
    auto* readiness = new QVBoxLayout(readinessPage_);
    readiness->setContentsMargins(18, 14, 18, 30);
    readiness->setSpacing(14);
    readiness->addLayout(topBar(QStringLiteral("БРП"), readinessPage_));
    readiness->addStretch();

    auto* readyCard = panel(readinessPage_);
    readyCard->setMinimumHeight(320);
    readyCard->setMaximumWidth(760);
    auto* readyLayout = new QVBoxLayout(readyCard);
    readyLayout->setContentsMargins(30, 28, 30, 28);
    readyLayout->setSpacing(15);
    auto* serialRow = new QHBoxLayout;
    serialTitle_ = title(QStringLiteral("БРП"), 17, readyCard);
    serialTitle_->setObjectName(QStringLiteral("tuReadySerial"));
    serialRow->addWidget(serialTitle_);
    serialRow->addStretch();
    readyLayout->addLayout(serialRow);
    readinessState_ = title(QStringLiteral("ПРОВЕРКА СТЕНДА…"), 27, readyCard);
    readinessState_->setObjectName(QStringLiteral("tuReadyState"));
    readyLayout->addWidget(readinessState_);
    readinessProgressDetail_ = muted(QString(), readyCard);
    readinessProgressDetail_->setObjectName(QStringLiteral("tuReadyProgressDetail"));
    readinessProgressDetail_->setTextFormat(Qt::PlainText);
    readyLayout->addWidget(readinessProgressDetail_);
    readinessProgress_ = new QProgressBar(readyCard);
    readinessProgress_->setObjectName(QStringLiteral("tuReadyProgress"));
    readinessProgress_->setTextVisible(false);
    readinessProgress_->setFixedHeight(8);
    readinessProgress_->setRange(0, 1);
    readinessProgress_->setValue(0);
    readinessProgress_->setAccessibleName(QStringLiteral("Подтверждённая готовность"));
    readinessProgress_->setStyleSheet(QStringLiteral(
        "QProgressBar { background:#294053; border:0; border-radius:4px; }"
        "QProgressBar::chunk { background:#58a5ff; border-radius:4px; }"));
    readyLayout->addWidget(readinessProgress_);
    isdResetProgress_ = new QProgressBar(readyCard);
    isdResetProgress_->setObjectName(QStringLiteral("tuIsdResetProgress"));
    isdResetProgress_->setAccessibleName(QStringLiteral("Сброс ИСД, подтверждённые команды"));
    isdResetProgress_->setTextVisible(true);
    isdResetProgress_->setFixedHeight(19);
    isdResetProgress_->setRange(0, 1);
    isdResetProgress_->hide();
    readyLayout->addWidget(isdResetProgress_);
    failureDetail_ = muted(QString(), readyCard);
    failureDetail_->setObjectName(QStringLiteral("tuReadyDetail"));
    failureDetail_->setTextFormat(Qt::PlainText);
    failureDetail_->hide();
    readyLayout->addWidget(failureDetail_);
    auto* actions = new QHBoxLayout;
    back_ = new QPushButton(QStringLiteral("Выбрать другой SN"), readyCard);
    retry_ = new QPushButton(QStringLiteral("Повторить проверку"), readyCard);
    start_ = new QPushButton(QStringLiteral("НАЧАТЬ ПРОВЕРКУ"), readyCard);
    start_->setObjectName(QStringLiteral("primary"));
    start_->setProperty("tuStartAction", true);
    actions->addWidget(back_);
    actions->addStretch();
    actions->addWidget(retry_);
    actions->addWidget(start_);
    readyLayout->addLayout(actions);
    auto* readyRow = new QHBoxLayout;
    readyRow->addStretch();
    readyRow->addWidget(readyCard, 1);
    readyRow->addStretch();
    readiness->addLayout(readyRow);
    readiness->addStretch();
    pages_->addWidget(readinessPage_);

    // Экран оформления протокола появляется после завершения маршрута.
    operatorPage_ = new QWidget(pages_);
    auto* operatorOuter = new QVBoxLayout(operatorPage_);
    operatorOuter->setContentsMargins(18, 14, 18, 30);
    operatorOuter->setSpacing(14);
    operatorOuter->addLayout(topBar(QStringLiteral("БРП · завершено"), operatorPage_));
    operatorOuter->addStretch();
    auto* operatorCard = panel(operatorPage_);
    operatorPage_->setStyleSheet(QStringLiteral(
        "QWidget#brpCompletion{background:#172129;}"
        "QFrame[panel='true']{background:#1d2a33;border:1px solid #384852;}"
        "QPushButton#brpCompletionOpenTxt,QPushButton#brpConfirmOperator{"
        "background:#27485a;border:1px solid #789bad;font-weight:700;}"
        "QPushButton#brpCompletionOpenTxt:hover,QPushButton#brpConfirmOperator:hover{border-color:#a0c9bb;}"
        "QPushButton#brpCompletionOpenTxt:disabled,QPushButton#brpConfirmOperator:disabled{"
        "background:#22313a;color:#92a5b0;border-color:#384852;}"));
    operatorPage_->setObjectName(QStringLiteral("brpCompletion"));
    operatorCard->setMaximumWidth(720);
    auto* operatorLayout = new QVBoxLayout(operatorCard);
    operatorLayout->setContentsMargins(30, 28, 30, 28);
    operatorLayout->setSpacing(14);
    operatorLayout->addWidget(title(QStringLiteral("Проверка завершена"), 24, operatorCard));
    completionVerdict_ = title({}, 18, operatorCard);
    completionVerdict_->setObjectName(QStringLiteral("brpCompletionVerdict"));
    operatorLayout->addWidget(completionVerdict_);
    completionCause_ = muted({}, operatorCard);
    completionCause_->setObjectName(QStringLiteral("brpCompletionCause"));
    completionCause_->setTextFormat(Qt::PlainText);
    operatorLayout->addWidget(completionCause_);
    completionErrorValues_ = muted({}, operatorCard);
    completionErrorValues_->setObjectName(QStringLiteral("brpCompletionErrorValues"));
    completionErrorValues_->setTextFormat(Qt::RichText);
    completionErrorValues_->setStyleSheet(QStringLiteral(
        "padding:12px;background:#22313a;border:1px solid #384852;border-radius:6px;color:#eaf4fb;"));
    operatorLayout->addWidget(completionErrorValues_);
    operatorControls_ = new QWidget(operatorCard);
    auto* controls = new QVBoxLayout(operatorControls_);
    controls->setContentsMargins(0, 0, 0, 0);
    controls->setSpacing(14);
    auto* operatorCaption = new QLabel(QStringLiteral("Фамилия и имя оператора"), operatorControls_);
    operatorCaption->setStyleSheet(QStringLiteral("color:#8ea6b7;font-weight:700;"));
    controls->addWidget(operatorCaption);
    completionOperator_ = new QLineEdit(operatorControls_);
    completionOperator_->setObjectName(QStringLiteral("tuCompletionOperator"));
    completionOperator_->setPlaceholderText(QStringLiteral("Введите фамилию и имя"));
    completionOperator_->hide();
    controls->addWidget(completionOperator_);
    controls->addWidget(muted(QStringLiteral("Условия испытаний"), operatorControls_));
    reportConditions_ = new QComboBox(operatorControls_);
    reportConditions_->setObjectName(QStringLiteral("brpReportConditions"));
    reportConditions_->setAccessibleName(QStringLiteral("Условия испытаний"));
    reportConditions_->addItems({QStringLiteral("Нормальные условия"),
        QStringLiteral("Климатические условия · −50 °C"), QStringLiteral("Климатические условия · +50 °C")});
    reportConditions_->setStyleSheet(QStringLiteral(
        "QComboBox{color:#eaf4fb;background:#0e1e2c;border:1px solid #384852;border-radius:6px;padding:7px;}"
        "QAbstractItemView{background:#102333;color:#eaf4fb;selection-background-color:#27485a;}"));
    controls->addWidget(reportConditions_);
#if BRP_ENABLE_MANUAL_TESTS
    buildReport_ = new QPushButton(QStringLiteral("СФОРМИРОВАТЬ ОТЧЁТ"), operatorControls_);
#else
    buildReport_ = new QPushButton(QStringLiteral("Сохранить протокол"), operatorControls_);
#endif
#if BRP_ENABLE_MANUAL_TESTS
    buildReport_->setObjectName(QStringLiteral("primary"));
    buildReport_->setProperty("tuReportAction", true);
#else
    buildReport_->setObjectName(QStringLiteral("brpConfirmOperator"));
#endif
    buildReport_->setMinimumHeight(44);
    buildReport_->setEnabled(false);
    controls->addWidget(buildReport_);
    operatorLayout->addWidget(operatorControls_);
    completionOpenTxt_ = new QPushButton(QStringLiteral("Посмотреть TXT-отчёт"), operatorCard);
    completionOpenTxt_->setObjectName(QStringLiteral("brpCompletionOpenTxt"));
    operatorLayout->addWidget(completionOpenTxt_);
    reportError_ = muted({}, operatorCard);
    reportError_->setObjectName(QStringLiteral("brpCompletionSaveError"));
    reportError_->setTextFormat(Qt::PlainText);
    reportError_->hide();
    operatorLayout->addWidget(reportError_);
    completionBack_ = new QPushButton(QStringLiteral("Новая проверка"), operatorCard);
    completionBack_->setObjectName(QStringLiteral("brpCompletionBack"));
    operatorLayout->addWidget(completionBack_, 0, Qt::AlignRight);
    connect(completionBack_, &QPushButton::clicked, this, &TuFlowWidget::resetToSelection);
    connect(completionOpenTxt_, &QPushButton::clicked, this, [this] {
        reportError_->hide();
        QFile file(reportPath_);
        if (!file.open(QIODevice::ReadOnly)) {
            reportError_->setText(QStringLiteral("Не удалось открыть TXT-отчёт."));
            reportError_->setToolTip(file.errorString());
            reportError_->show();
            return;
        }
        // Просмотр протокола остаётся частью окна завершения. Системное
        // приложение для TXT и ассоциация файлов не требуются.
        QDialog dialog(this);
        dialog.setObjectName(QStringLiteral("brpTxtPreview"));
        dialog.setWindowTitle(QStringLiteral("TXT-отчёт"));
        dialog.setStyleSheet(QStringLiteral(
            "QDialog#brpTxtPreview{background:#172129;}"
            "QPlainTextEdit{background:#10202b;color:#eaf4fb;border:1px solid #384852;"
            "border-radius:6px;padding:10px;selection-background-color:#35546a;}"));
        auto* layout = new QVBoxLayout(&dialog);
        auto* content = new QPlainTextEdit(&dialog);
        content->setReadOnly(true);
        content->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        content->setPlainText(QString::fromUtf8(file.readAll()));
        layout->addWidget(content);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        buttons->button(QDialogButtonBox::Close)->setText(QStringLiteral("Закрыть"));
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        dialog.resize(qMin(width() - 24, 850), qMin(height() - 24, 620));
        dialog.exec();
    });
    auto* operatorRow = new QHBoxLayout;
    operatorRow->addStretch();
    operatorRow->addWidget(operatorCard, 1);
    operatorRow->addStretch();
    operatorOuter->addLayout(operatorRow);
    operatorOuter->addStretch();
    pages_->addWidget(operatorPage_);

#if BRP_ENABLE_MANUAL_TESTS
    // Инженерное представление протокола.
    auto* reportViewport = new QScrollArea(pages_);
    reportPage_ = reportViewport;
    reportViewport->setFrameShape(QFrame::NoFrame);
    reportViewport->setWidgetResizable(true);
    // Прокрутка протокола изолирует его минимальный размер от остальных экранов.
    auto* reportBody = new QWidget;
    reportBody->setObjectName(QStringLiteral("tuReportPage"));
    reportBody->setStyleSheet(QStringLiteral(
        "#tuReportPage{background:#e9edf1;color:#17212a;}"
        "#tuReportCard{background:white;border:1px solid #c7d0d8;border-radius:2px;}"
        "#tuReportCard QLabel{color:#17212a;}"
        "#tuVerdictCard{background:#f2fff6;border:1px solid #96d9ad;border-radius:8px;}"
        "#tuReportTable{background:white;color:#17212a;border:1px solid #c5cbd0;gridline-color:#c5cbd0;}"
        "#tuReportTable::item{padding:8px;}"));
    auto* reportOuter = new QVBoxLayout(reportBody);
    reportOuter->setContentsMargins(28, 28, 28, 28);
    auto* reportCard = new QFrame(reportBody);
    reportCard->setObjectName(QStringLiteral("tuReportCard"));
    reportCard->setMinimumWidth(980);
    reportCard->setMaximumWidth(980);
    auto* reportLayout = new QVBoxLayout(reportCard);
    reportLayout->setContentsMargins(50, 42, 50, 42);
    reportLayout->setSpacing(12);
    auto* reportHeading = title(QStringLiteral("ОТЧЁТ"), 36, reportCard);
    reportHeading->setAlignment(Qt::AlignCenter);
    reportLayout->addWidget(reportHeading);
    reportDate_ = new QLabel(reportCard);
    reportDate_->setAlignment(Qt::AlignRight);
    reportDate_->setStyleSheet(QStringLiteral("color:#5c6974;"));
    reportLayout->addWidget(reportDate_);
    reportSerial_ = new QLabel(reportCard);
    reportSerial_->setAlignment(Qt::AlignRight);
    reportOperator_ = new QLabel(reportCard);
    reportOperator_->setAlignment(Qt::AlignRight);
    reportLayout->addWidget(reportSerial_);
    reportLayout->addWidget(reportOperator_);

    auto* verdictCard = new QFrame(reportCard);
    verdictCard->setObjectName(QStringLiteral("tuVerdictCard"));
    auto* verdictLayout = new QVBoxLayout(verdictCard);
    verdictLayout->setContentsMargins(28, 20, 28, 20);
    auto* verdictUnit = title(QStringLiteral("БРП"), 22, verdictCard);
    verdictUnit->setAlignment(Qt::AlignCenter);
    verdictLayout->addWidget(verdictUnit);
    reportVerdict_ = title(QStringLiteral("—"), 34, verdictCard);
    reportVerdict_->setAlignment(Qt::AlignCenter);
    verdictLayout->addWidget(reportVerdict_);
    reportLayout->addWidget(verdictCard);

    reportTable_ = new QTableWidget(0, 2, reportCard);
    reportTable_->setObjectName(QStringLiteral("tuReportTable"));
    reportTable_->horizontalHeader()->hide();
    reportTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    reportTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    reportTable_->setColumnWidth(1, 155);
    reportTable_->verticalHeader()->hide();
    reportTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    reportTable_->setSelectionMode(QAbstractItemView::NoSelection);
    reportTable_->setFocusPolicy(Qt::NoFocus);
    reportTable_->setMinimumHeight(300);
    reportLayout->addWidget(reportTable_, 1);

    reportPaths_ = new QLabel(reportCard);
    reportPaths_->setObjectName(QStringLiteral("tuReportPath"));
    reportPaths_->setTextFormat(Qt::PlainText);
    reportPaths_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    reportPaths_->setWordWrap(true);
    reportPaths_->setStyleSheet(QStringLiteral("color:#5c6974;"));
    reportLayout->addWidget(reportPaths_);
    auto* reportActions = new QHBoxLayout;
    openReport_ = new QPushButton(QStringLiteral("Открыть TXT"), reportCard);
    auto* newCheck = new QPushButton(QStringLiteral("Новая проверка"), reportCard);
    auto* reportHome = new QPushButton(QStringLiteral("Вернуться"), reportCard);
    openReport_->setStyleSheet(QStringLiteral("color:#17212a;background:#eef2f5;border:1px solid #b9c4cd;"));
    newCheck->setStyleSheet(QStringLiteral("color:#17212a;background:#eef2f5;border:1px solid #b9c4cd;"));
    reportHome->setStyleSheet(QStringLiteral("color:#17212a;background:#eef2f5;border:1px solid #b9c4cd;"));
    reportActions->addStretch();
    reportActions->addWidget(openReport_);
    reportActions->addWidget(newCheck);
    reportActions->addWidget(reportHome);
    reportActions->addStretch();
    reportLayout->addLayout(reportActions);
    reportOuter->addWidget(reportCard, 1, Qt::AlignHCenter);
    reportViewport->setWidget(reportBody);
    pages_->addWidget(reportPage_);

    connect(reportHome, &QPushButton::clicked, this, &TuFlowWidget::resetToSelection);
    connect(newCheck, &QPushButton::clicked, this, &TuFlowWidget::resetToSelection);
    connect(openReport_, &QPushButton::clicked, this, [this] {
        if (!reportPath_.isEmpty())
            QDesktopServices::openUrl(QUrl::fromLocalFile(reportPath_));
    });
#endif
    connect(manualSerial_, &QLineEdit::textChanged, this, [this](const QString&) {
        updateSelectionAvailability();
    });
    connect(rs485_, &QComboBox::currentTextChanged,
            this, &TuFlowWidget::rs485PortChanged);
    connect(check_, &QPushButton::clicked, this, [this] {
        if (!check_->isEnabled()) return;
        const QString serial = selectedSerial();
        if (!serial.isEmpty()) emit readinessRequested(serial);
    });
    connect(start_, &QPushButton::clicked, this, [this] {
        if (activeSerial_.isEmpty()) return;
        emit startRequested(activeSerial_);
    });
    connect(retry_, &QPushButton::clicked, this, [this] {
        if (activeSerial_.isEmpty()) return;
        equipmentState_.clear();
        equipmentDetail_.clear();
        currentPreparationOperation_.clear();
        isReady_ = false;
        isNotReady_ = false;
        readinessState_->setText(QStringLiteral("ПРОВЕРКА СТЕНДА…"));
        readinessState_->setStyleSheet(QStringLiteral("color:#58a5ff;"));
        failureDetail_->hide();
        retry_->hide();
        back_->hide();
        start_->hide();
        emit readinessRequested(activeSerial_);
    });
    connect(back_, &QPushButton::clicked, this, &TuFlowWidget::resetToSelection);
    connect(completionOperator_, &QLineEdit::textChanged, this, [this](const QString& value) {
        buildReport_->setEnabled(!value.trimmed().isEmpty());
    });
    connect(buildReport_, &QPushButton::clicked, this, [this] {
        activeOperator_ = completionOperator_->text().trimmed();
        if (activeOperator_.isEmpty()) return;
        result_.testConditions = reportConditions_->currentText().toStdString();
        try {
            reportPath_ = writeTuReport(result_, activeOperator_);
        } catch (const std::exception& error) {
            reportError_->setText(QString::fromUtf8(error.what()));
            reportError_->show();
            return;
        }
        completionOpenTxt_->setEnabled(true);
        finalReportPaths_ = QStringLiteral("Протокол ТУ: %1").arg(reportPath_);
        showReport();
    });

    resetToSelection();
}

void TuFlowWidget::setScenarioAvailable(bool available, const QString& detail)
{
    scenarioAvailable_ = available;
    manualSerial_->setEnabled(available);
    scenarioState_->setText(available ? QString()
                                      : detail.isEmpty() ? QStringLiteral("Проверка по ТУ недоступна") : detail);
    scenarioState_->setVisible(!available);
    scenarioState_->setStyleSheet(available ? QString()
                                            : QStringLiteral("color:#ef5a5a;font-weight:700;"));
    updateSelectionAvailability();
}

void TuFlowWidget::beginStandCheck(const QString& serial,
                                   const QStringList& requiredEquipment)
{
    activeSerial_ = serial.trimmed();
    activeOperator_.clear();
    if (activeSerial_.isEmpty()) return;

    requiredEquipment_.clear();
    QSet<QString> seen;
    for (const auto& code : requiredEquipment) {
        if (seen.contains(code))
            continue;
        seen.insert(code);
        requiredEquipment_ << code;
    }
    equipmentState_.clear();
    equipmentDetail_.clear();
    currentPreparationOperation_.clear();
    if (isdResetProgress_) isdResetProgress_->hide();
    isReady_ = false;
    isNotReady_ = false;
    for (const auto& code : requiredEquipment_) equipmentState_[code] = -1;

    serialTitle_->setText(QStringLiteral("БРП SN %1").arg(activeSerial_));
    readinessState_->setText(QStringLiteral("ОБНАРУЖЕНИЕ ОБОРУДОВАНИЯ…"));
    readinessState_->setStyleSheet(QStringLiteral("color:#58a5ff;"));
    failureDetail_->hide();
    start_->hide();
    retry_->hide();
    back_->hide();
    pages_->setCurrentWidget(readinessPage_);
    updateReadiness();
}

void TuFlowWidget::setEquipmentStatus(const QString& code, bool ready, const QString& detail)
{
    if (!equipmentState_.contains(code)) return;
    equipmentState_[code] = ready ? 1 : 0;
    equipmentDetail_[code] = detail;
    updateReadiness();
}

void TuFlowWidget::setCurrentPreparationOperation(const QString& operation)
{
    if (activeSerial_.isEmpty() || pages_->currentWidget() != readinessPage_
        || isReady_ || isNotReady_) return;
    currentPreparationOperation_ = operation.trimmed();
    const QRegularExpression progressPattern(QStringLiteral(R"(^Сброс ИСД: (\d+)/(\d+)$)"));
    const auto progressMatch = progressPattern.match(currentPreparationOperation_);
    if (progressMatch.hasMatch()) {
        const int done = progressMatch.captured(1).toInt();
        const int total = progressMatch.captured(2).toInt();
        if (total > 0 && done >= 0 && done <= total) {
            isdResetProgress_->setRange(0, total);
            isdResetProgress_->setValue(done);
            isdResetProgress_->show();
        }
    } else {
        isdResetProgress_->hide();
    }
    updateReadiness();
}

void TuFlowWidget::resetToSelection()
{
    activeSerial_.clear();
    activeOperator_.clear();
    finalVerdict_.clear();
    finalReportPaths_.clear();
    reportPath_.clear();
    requiredEquipment_.clear();
    currentPreparationOperation_.clear();
    equipmentState_.clear();
    equipmentDetail_.clear();
    result_ = {};
    completionOperator_->clear();
    completionOperator_->hide();
    if (reportTable_) reportTable_->setRowCount(0);
    pages_->setCurrentWidget(selectionPage_);
    updateSelectionAvailability();
}

QString TuFlowWidget::selectedSerial() const
{
    return manualSerial_->text().trimmed();
}

void TuFlowWidget::updateSelectionAvailability()
{
    check_->setEnabled(scenarioAvailable_ && !selectedSerial().isEmpty()
        && (powerLimitsSelected() || yasmCounterSelected() || testScope() != -1 || !selectedTestAddresses().isEmpty()));
}

void TuFlowWidget::updateReadiness()
{
    bool pending = false;
    bool failed = false;
    int confirmed = 0;
    int completed = 0;
    for (const auto& code : requiredEquipment_) {
        const int state = equipmentState_.value(code, -1);
        pending |= state < 0;
        failed |= state == 0;
        if (state >= 0) ++completed;
        if (state == 1) ++confirmed;
    }
    const int total = static_cast<int>(requiredEquipment_.size());
    // Count only results actually received; never estimate elapsed work.
    readinessProgress_->setRange(0, qMax(1, total));
    readinessProgress_->setValue(confirmed);
    QString progressText = QStringLiteral("Подтверждено %1 из %2 · Получено результатов: %3")
        .arg(confirmed).arg(total).arg(completed);
    if (pending && !failed && !currentPreparationOperation_.isEmpty())
        progressText += QStringLiteral("\nВыполняется: %1").arg(currentPreparationOperation_);
    readinessProgressDetail_->setText(progressText);
    readinessProgressDetail_->show();
    readinessProgress_->setAccessibleDescription(readinessProgressDetail_->text());

    // Always retain all observed statuses, even when another device failed.
    // Unknown is not a failure and is never presented as ready.
    QStringList status;
    for (const auto& code : requiredEquipment_) {
        const int state = equipmentState_.value(code, -1);
        const auto detail = equipmentDetail_.value(code).trimmed();
        QString line = QStringLiteral("%1 · %2").arg(code,
            state == 1 ? QStringLiteral("готово")
            : state == 0 ? QStringLiteral("ошибка")
            : failed ? QStringLiteral("не проверено") : QStringLiteral("ожидание"));
        if (!detail.isEmpty()) line += QStringLiteral("\n    ") + detail;
        status.append(line);
    }
    // The BRP operator needs only the five useful results after a successful
    // preparation. Keep every internal check and its diagnostics on failure.
    if (!pending && !failed
        && equipmentState_.contains(QStringLiteral("Е20-10"))
        && equipmentState_.contains(QStringLiteral("Вольтметр"))
        && equipmentState_.contains(QStringLiteral("Генератор питания"))
        && equipmentState_.contains(QStringLiteral("Генератор тестового напряжения"))
        && equipmentState_.contains(QStringLiteral("Конфигурация"))) {
        const auto main = equipmentDetail_.value(QStringLiteral("Генератор питания"));
        const auto active = equipmentDetail_.value(QStringLiteral("Генератор тестового напряжения"));
        const bool simulated = main.isEmpty() && active.isEmpty();
        status = QStringList{
            simulated ? QStringLiteral("АЦП — имитация") : QStringLiteral("АЦП найден"),
            simulated ? QStringLiteral("Вольтметр — имитация") : QStringLiteral("Вольтметр найден"),
            main.isEmpty() ? QStringLiteral("Генератор питания — имитация") : main,
            active.isEmpty() ? QStringLiteral("Генератор тестового напряжения — имитация") : active,
            simulated ? QStringLiteral("Настройки — имитация") : QStringLiteral("Настройки загружены")
        };
        if (equipmentState_.contains(QStringLiteral("М2620")))
            status.append(equipmentDetail_.value(QStringLiteral("М2620")));
        readinessProgressDetail_->hide();
    }
    const auto summary = status.join(QLatin1Char('\n'));
    if (failed) {
        showNotReady(summary);
        return;
    }
    failureDetail_->setText(summary);
    failureDetail_->setVisible(!status.isEmpty());
    if (!pending) {
        showReady();
    } else {
        // A previous error can be corrected while other checks remain pending.
        // Do not retain the old terminal banner or allow starting early.
        isReady_ = isNotReady_ = false;
        readinessState_->setText(QStringLiteral("ОБНАРУЖЕНИЕ ОБОРУДОВАНИЯ…"));
        readinessState_->setStyleSheet(QStringLiteral("color:#58a5ff;"));
        start_->hide();
        retry_->hide();
        back_->hide();
    }
}

void TuFlowWidget::showReady()
{
    if (isReady_) return;
    isReady_ = true;
    isNotReady_ = false;
    readinessState_->setText(QStringLiteral("СТЕНД ГОТОВ"));
    readinessState_->setStyleSheet(QStringLiteral("color:#35cf79;"));
    retry_->hide();
    back_->hide();
    start_->show();
}

void TuFlowWidget::showNotReady(const QString& detail)
{
    if (isNotReady_) {
        if (failureDetail_->text() == detail) return;
    }
    isNotReady_ = true;
    isReady_ = false;
    readinessState_->setText(QStringLiteral("СТЕНД НЕ ГОТОВ"));
    readinessState_->setStyleSheet(QStringLiteral("color:#ef5a5a;"));
    failureDetail_->setText(detail);
    failureDetail_->show();
    start_->hide();
    retry_->show();
    back_->show();
}

void TuFlowWidget::completeRun(const tu::ScenarioRunResult& result, const QString& saveError)
{
    result_ = result;
    const auto conditions = reportConditions_->findText(QString::fromStdString(result.testConditions));
    reportConditions_->setCurrentIndex(conditions < 0 ? 0 : conditions);
    completionCause_->setToolTip({});
    reportError_->setToolTip({});
    using tu::RunVerdict;
    const bool successful = result.verdict == RunVerdict::Ok;
    const bool workingOnly = successful && tu::usedWorkingTolerance(result);
    finalVerdict_ = workingOnly ? QStringLiteral("ПРОЙДЕНО · 1,5 %") : verdictText(result.verdict);
    completionVerdict_->setText(finalVerdict_);
    const auto color = workingOnly ? QStringLiteral("#ff9d42") : successful ? QStringLiteral("#65cf8b")
        : result.verdict == RunVerdict::Fail || result.verdict == RunVerdict::Error ? QStringLiteral("#ef7d7d")
        : QStringLiteral("#e4bc83");
    completionVerdict_->setStyleSheet(QStringLiteral("color:%1;").arg(color));

    const tu::StepRunResult* issue = nullptr;
    const tu::StepRunResult* voltageStep = nullptr;
    const tu::MeasurementResult* voltageFailure = nullptr;
    QString equipmentError;
    bool adcOverrun = false;
    qsizetype passed = 0;
    qsizetype warnings = 0;
    for (const auto& step : result.steps) {
        if (step.verdict == RunVerdict::Ok) {
            ++passed;
            if (tu::usedWorkingTolerance(step)) ++warnings;
            continue;
        }
        if (step.verdict == RunVerdict::NotRun) continue;
        if (!issue || (issue->verdict != result.verdict && step.verdict == result.verdict))
            issue = &step;
        if (voltageFailure) continue;
        for (const auto& value : step.measurements) {
            if (value.verdict == RunVerdict::Fail && value.unit == "В"
                && value.upperLimit > 0 && value.measured > value.upperLimit
                && value.attributes.count("evaluation_method")) {
                voltageFailure = &value;
                voltageStep = &step;
                break;
            }
        }
    }
    for (const auto& event : result.events) {
        adcOverrun |= event.stage == "ADC_OVERRUN";
        if ((event.nodeId == "akip" || event.stage == "ADC_STOP") && event.verdict == RunVerdict::Error)
            equipmentError = QString::fromStdString(event.message);
    }
    const bool repeatAfterOverrun = adcOverrun && equipmentError.isEmpty() && saveError.isEmpty()
        && result.verdict == RunVerdict::Error;
    completionBack_->setText(repeatAfterOverrun ? QStringLiteral("Повторить проверку с начала")
                                              : QStringLiteral("Новая проверка"));
    QStringList summary;
    const auto scenario = QString::fromStdString(result.scenarioId);
    if (scenario.endsWith(QStringLiteral(".yagr3"))) summary.append(QStringLiteral("Объём проверки — ЯГР-3"));
    if (scenario.endsWith(QStringLiteral(".yagr4"))) summary.append(QStringLiteral("Объём проверки — ЯГР-4"));
    if (scenario.endsWith(QStringLiteral(".selected"))) summary.append(QStringLiteral("Выборочный инженерный прогон"));
    if (scenario.endsWith(QStringLiteral(".yasm_counter"))) summary.append(QStringLiteral("Объём проверки — ЯСМ"));
    summary.append(QStringLiteral("Пройдено этапов %1 из %2.").arg(passed).arg(result.steps.size()));
    if (warnings) summary.append(QStringLiteral("Выше ориентира 1 %, в допуске 1,5 % — %1.").arg(warnings));
    QString voltageValues;
    if (result.verdict == RunVerdict::Fail && voltageFailure) {
        const auto channel = QString::fromStdString(voltageStep->title).section(QStringLiteral(" · "), 0, 0);
        const QLocale locale(QLocale::Russian);
        summary.append(QStringLiteral("%1 · погрешность выше допуска").arg(channel));
        const auto volts = [&](double value) { return locale.toString(value, 'f', 4) + QStringLiteral(" В"); };
        voltageValues = QStringLiteral(
            "<table width='100%' cellspacing='6'>"
            "<tr><td width='50%' style='color:#a7bac3'>Фактическая погрешность</td>"
            "<td style='color:#a7bac3'>Допустимая погрешность</td></tr>"
            "<tr><td style='color:#ef8c8c;font-size:19pt;font-weight:bold'>%1</td>"
            "<td style='font-size:19pt;font-weight:bold'>%2</td></tr></table>")
            .arg(volts(voltageFailure->measured), volts(voltageFailure->upperLimit));
        const auto target = voltageFailure->attributes.find("nominal_target_v");
        if (target != voltageFailure->attributes.end()) {
            bool valid = false;
            const auto nominal = QString::fromStdString(target->second).toDouble(&valid);
            if (valid) voltageValues += QStringLiteral("<span style='color:#a7bac3'>Измерительная точка: %1 В</span>")
                .arg(locale.toString(nominal, 'g', 6));
        }
    } else if (!successful) {
        const auto diagnostic = !equipmentError.isEmpty() ? equipmentError
            : issue ? QString::fromStdString(issue->message) : QString{};
        QString reason;
        if (issue && (issue->nodeId == "power_low" || issue->nodeId == "power_high") && !diagnostic.isEmpty())
            reason = diagnostic;
        else if (diagnostic.contains(QStringLiteral("Обрыв связи"), Qt::CaseInsensitive))
            reason = QStringLiteral("Зафиксирован обрыв связи по данным M16.");
        else if (adcOverrun && equipmentError.isEmpty())
            reason = QStringLiteral("Переполнение Е20-10. Отсчёты потеряны. Для нового результата повторите проверку с начала.");
        else if (diagnostic.contains(QStringLiteral("Потеря отсчётов"), Qt::CaseInsensitive)
                 || diagnostic.contains(QStringLiteral("Ошибка потока Орбита"), Qt::CaseInsensitive))
            reason = QStringLiteral("Прерван приём отсчётов Орбиты.");
        else if (diagnostic.contains(QStringLiteral("В7 не подтвердил")))
            reason = QStringLiteral("Вольтметр В7 не подтвердил заданное напряжение.");
        else if (diagnostic.contains(QStringLiteral("Уровень В7 изменился")))
            reason = QStringLiteral("Напряжение изменилось во время измерения.");
        else if (diagnostic.contains(QStringLiteral("Ошибка вольтметра"), Qt::CaseInsensitive)
                 || diagnostic.contains(QStringLiteral("В7 не ответил")))
            reason = QStringLiteral("Ошибка вольтметра В7. Проверьте подключение и связь с прибором.");
        else if (diagnostic.contains(QStringLiteral("не подтвержден"), Qt::CaseInsensitive)
                  && diagnostic.contains(QStringLiteral("OFF")))
            reason = QStringLiteral("Стенд не подтвердил отключение питания.");
        else if (result.verdict == RunVerdict::Aborted)
            reason = QStringLiteral("Проверка остановлена до завершения.");
        else if (result.verdict == RunVerdict::Incomplete)
            reason = QStringLiteral("Не удалось получить достаточные данные для оценки.");
        else if (!diagnostic.isEmpty())
            reason = diagnostic.simplified();
        else if (issue && result.verdict == RunVerdict::Fail)
            reason = QStringLiteral("Проверка сигнала не пройдена.");
        else
            reason = QStringLiteral("Стенд не смог завершить проверку.");
        if (issue) summary.append(QString::fromStdString(issue->title));
        summary.append(reason);
        completionCause_->setToolTip(diagnostic);
    }
    completionCause_->setText(summary.join(QLatin1Char('\n')));
    completionErrorValues_->setText(voltageValues);
    completionErrorValues_->setVisible(!voltageValues.isEmpty());
    reportError_->hide();
    reportPath_.clear();
    try {
        reportPath_ = tuReportPath(result);
    } catch (const std::exception& error) {
        reportError_->setToolTip(QString::fromUtf8(error.what()));
    }
    const bool saved = saveError.isEmpty() && !reportPath_.isEmpty() && QFile::exists(reportPath_);
    completionOpenTxt_->setEnabled(saved);
    if (!saved && !successful) {
        reportError_->setText(saveError.isEmpty() ? QStringLiteral("TXT-отчёт не сохранился.")
            : QStringLiteral("Не удалось сохранить итоговый протокол. %1").arg(saveError));
        reportError_->show();
    }
    populateReportRows(result);
    operatorControls_->setVisible(successful);
    completionBack_->setVisible(!successful);
    if (successful) showOperatorEntry();
    else pages_->setCurrentWidget(operatorPage_);
}

void TuFlowWidget::showOperatorEntry()
{
    if (finalVerdict_.isEmpty()) finalVerdict_ = QStringLiteral("РЕЗУЛЬТАТ ГОТОВ");
    completionOperator_->clear();
    reportError_->hide();
    completionOperator_->show();
    buildReport_->setEnabled(false);
    pages_->setCurrentWidget(operatorPage_);
    completionOperator_->setFocus();
}

void TuFlowWidget::showReport()
{
#if BRP_ENABLE_MANUAL_TESTS
    reportDate_->setText(QDateTime::currentDateTime().toString(QStringLiteral("dd.MM.yyyy HH:mm")));
    auto serial = result_.scenarioId.rfind("brp.m16.sim", 0) == 0
        ? QStringLiteral("БРП: SN %1 · имитация").arg(activeSerial_)
        : QStringLiteral("БРП: SN %1").arg(activeSerial_);
    if (result_.scenarioId.find(".yagr") != std::string::npos
        || result_.scenarioId.find(".selected") != std::string::npos
        || result_.scenarioId.find(".yasm_counter") != std::string::npos)
        serial += QStringLiteral(" · ") + QString::fromStdString(result_.scenarioTitle);
    reportSerial_->setText(serial);
    reportOperator_->setText(QStringLiteral("Оператор: %1").arg(activeOperator_));
    reportVerdict_->setText(finalVerdict_);
    auto* verdictCard = reportVerdict_->parentWidget();
    const bool workingOnly = tu::usedWorkingTolerance(result_);
    if (result_.verdict == tu::RunVerdict::Ok && !workingOnly) {
        reportVerdict_->setStyleSheet(QStringLiteral("color:#158a48;font-weight:800;"));
        verdictCard->setStyleSheet(QStringLiteral("background:#f2fff6;border:1px solid #96d9ad;border-radius:8px;"));
    } else if (result_.verdict == tu::RunVerdict::Fail) {
        reportVerdict_->setStyleSheet(QStringLiteral("color:#c53939;font-weight:800;"));
        verdictCard->setStyleSheet(QStringLiteral("background:#fff4f2;border:1px solid #e0a49b;border-radius:8px;"));
    } else {
        reportVerdict_->setStyleSheet(QStringLiteral("color:#9a6a12;font-weight:800;"));
        verdictCard->setStyleSheet(QStringLiteral("background:#fff9e8;border:1px solid #e3c77c;border-radius:8px;"));
    }
    reportPaths_->setText(finalReportPaths_);
    openReport_->setEnabled(!reportPath_.isEmpty() && QFile::exists(reportPath_));
    pages_->setCurrentWidget(reportPage_);
#else
    // The same completion page confirms the saved result, without launching
    // an external viewer or navigating to a separate reporting tool.
    completionCause_->setText(completionCause_->text() + QStringLiteral("\nОператор: %1\nИтоговый протокол сохранён.").arg(activeOperator_));
    completionCause_->setToolTip(reportPath_);
    operatorControls_->hide();
    completionBack_->show();
    pages_->setCurrentWidget(operatorPage_);
#endif
}

void TuFlowWidget::populateReportRows(const tu::ScenarioRunResult& result)
{
    if (!reportTable_) return;
    reportTable_->setRowCount(0);

    for (const auto& step : result.steps) {
        if (step.tuRequirement.empty()) continue;
        const auto verdict = step.verdict;
        const int row = reportTable_->rowCount();
        reportTable_->insertRow(row);
        auto* requirement = new QTableWidgetItem(step.tuRequirement.empty() ? QString::fromStdString(step.title) : QStringLiteral("ТУ %1 — %2")
            .arg(QString::fromStdString(step.tuRequirement), QString::fromStdString(step.title)));
        const bool workingOnly = verdict == tu::RunVerdict::Ok && tu::usedWorkingTolerance(step);
        auto* status = new QTableWidgetItem(step.forcedOk ? QStringLiteral("НОРМА · ПРИНУД.")
            : step.operatorSkipped ? QStringLiteral("ПРОПУЩЕНО") : workingOnly
                ? QStringLiteral("ПРОЙДЕНО · 1,5 %") : verdictText(verdict));
        requirement->setToolTip(QString::fromStdString(step.message).toHtmlEscaped());
        status->setTextAlignment(Qt::AlignCenter);
        status->setForeground(workingOnly ? QColor(QStringLiteral("#a84d00")) : verdictColor(verdict));
        QFont statusFont = status->font();
        statusFont.setBold(true);
        status->setFont(statusFont);
        reportTable_->setItem(row, 0, requirement);
        reportTable_->setItem(row, 1, status);
        reportTable_->setRowHeight(row, 42);
    }
}


void TuFlowWidget::setRs485Selection(bool visible, const QString& defaultPort)
{
    rs485_->setVisible(visible);
    rs485Label_->setVisible(visible);
    if (!visible) return;
    for (const auto& entry : QSerialPortInfo::availablePorts()) rs485_->addItem(entry.portName());
    rs485_->setCurrentIndex(rs485_->findText(defaultPort, Qt::MatchFixedString));
    rs485_->lineEdit()->setPlaceholderText(QStringLiteral("Выберите или введите COM-порт"));
}

void TuFlowWidget::setRs485Port(const QString& port)
{
    if (!rs485_) return;
    rs485_->setEditText(port.trimmed());
}

bool TuFlowWidget::voltageAverageEnabled() const
{
#if BRP_ENABLE_MANUAL_TESTS
    return !voltageMethod_ || voltageMethod_->currentData().toBool();
#else
    return true;
#endif
}

bool TuFlowWidget::powerLimitsSelected() const
{
    return runMode_ && runMode_->currentData().toInt() == 1;
}

bool TuFlowWidget::yasmCounterSelected() const
{
    return runMode_ && runMode_->currentData().toInt() == 2;
}

int TuFlowWidget::testScope() const
{
#if BRP_ENABLE_MANUAL_TESTS
    return testScope_->currentData().toInt();
#else
    return 0;
#endif
}

QStringList TuFlowWidget::selectedTestAddresses() const
{
#if BRP_ENABLE_MANUAL_TESTS
    return testScope() == -1 ? selectedAddresses_ : QStringList{};
#else
    return {};
#endif
}

#if BRP_ENABLE_MANUAL_TESTS
void TuFlowWidget::setEngineeringTestChoices(const QVector<EngineeringTestChoice>& choices)
{
    engineeringChoices_ = choices;
    selectedAddresses_.clear();
    const auto custom = testScope_->findData(-1);
    if (custom >= 0) testScope_->removeItem(custom);
    testScope_->setCurrentIndex(testScope_->findData(0));
    editTestScope_->setEnabled(!engineeringChoices_.isEmpty());
}

void TuFlowWidget::editEngineeringTestSelection()
{
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("brpTestSelectionDialog"));
    dialog.setProperty("brpDarkPanel", true);
    dialog.setAttribute(Qt::WA_StyledBackground);
    dialog.setWindowTitle(QStringLiteral("Выбор автоматических проверок"));
    dialog.resize(510, 560);
    auto* layout = new QVBoxLayout(&dialog);
    auto* note = muted(QStringLiteral("Общие проверки и подготовка стенда выполняются всегда. Выберите измерительные проверки."), &dialog);
    layout->addWidget(note);
    auto* tools = new QHBoxLayout;
    auto* all = new QPushButton(QStringLiteral("Все"), &dialog);
    auto* none = new QPushButton(QStringLiteral("Снять выбор"), &dialog);
    tools->addWidget(all);
    tools->addWidget(none);
    tools->addStretch();
    layout->addLayout(tools);
    auto* tree = new QTreeWidget(&dialog);
    tree->setObjectName(QStringLiteral("brpTestSelectionTree"));
    tree->setHeaderHidden(true);
    tree->setRootIsDecorated(true);
    tree->setSelectionMode(QAbstractItemView::NoSelection);
    tree->setStyleSheet(QStringLiteral("QTreeWidget{background:#102333;color:#eaf4fb;border:1px solid #264257;border-radius:6px;}"
        "QTreeWidget::item{min-height:26px;}"));
    layout->addWidget(tree, 1);
    QHash<int, QTreeWidgetItem*> groups;
    QVector<QTreeWidgetItem*> leaves;
    const auto scope = testScope();
    for (const auto& choice : engineeringChoices_) {
        if (!groups.contains(choice.group)) {
            const auto groupName = choice.group == 3 || choice.group == 4
                ? QStringLiteral("ЯГР-%1").arg(choice.group) : QStringLiteral("Другие проверки");
            auto* group = new QTreeWidgetItem(tree, {groupName});
            group->setFlags(group->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
            groups.insert(choice.group, group);
        }
        auto* item = new QTreeWidgetItem(groups.value(choice.group), {choice.name});
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setData(0, Qt::UserRole, choice.address);
        item->setToolTip(0, choice.address);
        item->setCheckState(0, (scope == 0 || scope == choice.group
            || (scope == -1 && selectedAddresses_.contains(choice.address))) ? Qt::Checked : Qt::Unchecked);
        leaves.append(item);
    }
    tree->expandAll();
    auto* count = muted({}, &dialog);
    layout->addWidget(count);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Применить"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    layout->addWidget(buttons);
    const auto refreshCount = [&] {
        int selected = 0;
        for (const auto* item : leaves) if (item->checkState(0) == Qt::Checked) ++selected;
        count->setText(QStringLiteral("Выбрано: %1 из %2").arg(selected).arg(leaves.size()));
        buttons->button(QDialogButtonBox::Ok)->setEnabled(selected > 0);
    };
    connect(tree, &QTreeWidget::itemChanged, &dialog, [&](QTreeWidgetItem*, int) { refreshCount(); });
    connect(all, &QPushButton::clicked, &dialog, [&] {
        for (auto* item : leaves) item->setCheckState(0, Qt::Checked);
    });
    connect(none, &QPushButton::clicked, &dialog, [&] {
        for (auto* item : leaves) item->setCheckState(0, Qt::Unchecked);
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    refreshCount();
    if (dialog.exec() != QDialog::Accepted) return;
    QStringList selected;
    for (const auto* item : leaves) if (item->checkState(0) == Qt::Checked)
        selected.append(item->data(0, Qt::UserRole).toString());
    if (selected.isEmpty()) return;
    selectedAddresses_ = selected;
    const auto label = QStringLiteral("Выбранные проверки (%1)").arg(selected.size());
    auto index = testScope_->findData(-1);
    if (index < 0) {
        testScope_->addItem(label, -1);
        index = testScope_->findData(-1);
    } else {
        testScope_->setItemText(index, label);
    }
    testScope_->setCurrentIndex(index);
    updateSelectionAvailability();
}
#endif

QString TuFlowWidget::rs485Port() const
{
    return rs485_->currentText().trimmed();
}
