#include "test_page.h"

#include <algorithm>
#include "history_plot.h"
#include "run_journal_overlay.h"
#include "tu_flow_widget.h"

#include <QFrame>
#include <QHash>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QVariant>
#include <QLabel>
#include <QPushButton>
#include <QShortcut>
#include <QScrollArea>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>
#include <limits>
#include <cmath>

using namespace brp::ui;

namespace {

QString appStyle()
{
    return QStringLiteral(R"QSS(
QWidget#operatorTestPage { background:#172129; color:#eaf4fb; font-family:"Segoe UI"; font-size:13px; }
QWidget { color:#eaf4fb; }
QFrame[panel="true"] { background:#1d2a33; border:1px solid #384852; border-radius:8px; }
QFrame[instrument="true"] { background:#22313a; border:1px solid #384852; border-radius:8px; }
QFrame[flatPanel="true"] { background:#0e1e2c; border:0; border-right:1px solid #1a3346; }
QFrame[tuStageHeader="true"] { background:#0a1721; border:0; border-bottom:1px solid #1a3346; border-radius:0; }
QFrame[tuRow="true"] { background:#0a1722; border:1px solid #1a3346; border-radius:6px; }
QFrame[tuRowActive="true"] { background:#102c46; border:1px solid #58a5ff; border-radius:6px; }
QLabel[muted="true"] { color:#8ea6b7; }
QLabel[caption="true"] { color:#8ea6b7; font-size:11px; font-weight:700; }
QLabel[tuId="true"] { color:#67d8eb; font-size:11px; font-weight:800; }
QLabel[tuTitle="true"] { color:#9cb1c0; font-size:11px; }
QPushButton { background:#132a3d; border:1px solid #264257; border-radius:7px; padding:8px 13px; color:#eaf4fb; }
QPushButton:hover { border-color:#58a5ff; background:#17334a; }
QPushButton#primary { background:#2e7de9; border-color:#58a5ff; font-weight:700; }
QPushButton#danger { background:#3a1d24; border-color:#7e3340; color:#ffd8dc; }
QPushButton#skipStage { background:#352b16; border-color:#8d6a1e; color:#ffe3a1; font-weight:700; }
QPushButton:disabled { color:#61788a; background:#0e1e2c; border-color:#1a3346; }
QLineEdit,QComboBox { background:#0e1e2c; border:1px solid #264257; border-radius:6px; padding:8px; min-height:20px; }
QTableWidget { background:#0e1e2c; alternate-background-color:#102333; border:1px solid #264257; gridline-color:#1a3346; selection-background-color:#123b58; selection-color:#eaf4fb; }
QHeaderView::section { background:#102333; color:#8ea6b7; border:0; border-bottom:1px solid #264257; padding:8px; font-weight:700; }
QStackedWidget { background:#172129; }
)QSS");
}

QFrame* makePanel(QWidget* parent = nullptr)
{
    auto* frame = new QFrame(parent);
    frame->setProperty("panel", true);
    return frame;
}

QLabel* caption(const QString& text, QWidget* parent = nullptr)
{
    auto* label = new QLabel(text, parent);
    label->setProperty("caption", true);
    return label;
}

QLabel* muted(const QString& text, QWidget* parent = nullptr)
{
    auto* label = new QLabel(text, parent);
    label->setProperty("muted", true);
    label->setWordWrap(true);
    return label;
}

QLabel* heading(const QString& text, int point, QWidget* parent = nullptr)
{
    auto* label = new QLabel(text, parent);
    QFont font = label->font();
    font.setPointSize(point);
    font.setBold(true);
    label->setFont(font);
    return label;
}


QString verdictText(tu::RunVerdict verdict)
{
    switch (verdict) {
    case tu::RunVerdict::Ok: return QStringLiteral("НОРМА");
    case tu::RunVerdict::Fail: return QStringLiteral("НЕ НОРМА");
    case tu::RunVerdict::Incomplete: return QStringLiteral("НЕПОЛНАЯ");
    case tu::RunVerdict::Error: return QStringLiteral("ОШИБКА СТЕНДА");
    case tu::RunVerdict::Aborted: return QStringLiteral("ОСТАНОВЛЕНО");
    case tu::RunVerdict::NotRun: return QStringLiteral("НЕ ВЫПОЛНЕНО");
    }
    return {};
}

QColor verdictColor(tu::RunVerdict verdict)
{
    switch (verdict) {
    case tu::RunVerdict::Ok: return palette::green;
    case tu::RunVerdict::Fail:
    case tu::RunVerdict::Error: return palette::red;
    case tu::RunVerdict::Aborted:
    case tu::RunVerdict::Incomplete: return palette::amber;
    case tu::RunVerdict::NotRun: return palette::dim;
    }
    return palette::dim;
}

} // namespace

struct TestPage::Impl {
    explicit Impl(TestPage* page) : q(page)
    {
        q->setObjectName(QStringLiteral("operatorTestPage"));
        q->setStyleSheet(appStyle());
        auto* root = new QVBoxLayout(q);
        root->setContentsMargins(0, 0, 0, 0);
        pages = new QStackedWidget(q);
        root->addWidget(pages);
        tuFlow = new TuFlowWidget(pages);
        pages->addWidget(tuFlow);
#if BRP_ENABLE_MANUAL_TESTS
        manualPage = new QWidget(pages);
        pages->addWidget(manualPage);
        QObject::connect(tuFlow, &TuFlowWidget::manualRequested, q, [this] {
            pages->setCurrentWidget(manualPage);
        });
#endif
        buildRuntime();
    }

    void buildRuntime()
    {
        runtimePageWidget = new QWidget(pages);
        auto* layout = new QVBoxLayout(runtimePageWidget);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);

        auto* header = new QFrame(runtimePageWidget);
        header->setFixedHeight(52);
        header->setProperty("panel", true);
        auto* headerLayout = new QHBoxLayout(header);
        headerLayout->setContentsMargins(16, 8, 16, 8);
        runtimeBack = new QPushButton(QStringLiteral("← Сессия"), header);
        runTitle = heading(QStringLiteral("БРП"), 14, header);
        runSubtitle = muted(QStringLiteral("Проверка по ТУ"), header);
        runSubtitle->setWordWrap(false);
        runSubtitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        stopButton = new QPushButton(QStringLiteral("Остановить"), header);
        stopButton->setObjectName(QStringLiteral("danger"));
        stopButton->setProperty("tuStopAction", true);
#if BRP_ENABLE_MANUAL_TESTS
        bbPrSignal = new QPushButton(QStringLiteral("ББ ПР · выдать сигнал"), header);
        bbPrSignal->setObjectName(QStringLiteral("brpIssueBbPrRuntime"));
        bbPrSignal->setEnabled(false);
#endif
        skipHotspot = new QPushButton(header);
        skipHotspot->setObjectName(QStringLiteral("tuSkipRevealHotspot"));
        skipHotspot->setFixedSize(24, 24);
        skipHotspot->setFlat(true);
        skipHotspot->setStyleSheet(QStringLiteral(
            "QPushButton{background:transparent;border:0;}"));
        skipButton = new QPushButton(QStringLiteral("Принудительный ОК"), header);
        skipButton->setObjectName(QStringLiteral("skipStage"));
        skipButton->setToolTip(QStringLiteral(
            "Ctrl+Shift+Q: установить итог ОК, не прерывая измерения"));
        skipButton->hide();
        headerLayout->addWidget(runtimeBack);
        headerLayout->addWidget(runTitle);
        headerLayout->addWidget(runSubtitle, 1);
        if (bbPrSignal) headerLayout->addWidget(bbPrSignal);
        headerLayout->addWidget(skipHotspot);
        headerLayout->addWidget(skipButton);
        headerLayout->addWidget(stopButton);
        layout->addWidget(header);

        runtimeContextStrip = new QFrame(runtimePageWidget);
        runtimeContextStrip->setMinimumHeight(78);
        runtimeContextStrip->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        runtimeContextStrip->setProperty("panel", true);
        auto* contextLayout = new QHBoxLayout(runtimeContextStrip);
        contextLayout->setContentsMargins(16, 10, 16, 10);
        auto* contextColumn = new QVBoxLayout;
        contextColumn->setSpacing(2);
        contextCaption = caption(QStringLiteral("ТЕКУЩИЙ ЭТАП"), runtimeContextStrip);
        contextCaption->setObjectName(QStringLiteral("brpCurrentRequirement"));
        contextColumn->addWidget(contextCaption);
        context = new QLabel(QStringLiteral("Ожидание запуска"), runtimeContextStrip);
        context->setObjectName(QStringLiteral("frozenProcedureContext"));
        context->setWordWrap(true);
        QFont contextFont = context->font();
        contextFont.setPointSize(13);
        contextFont.setBold(true);
        context->setFont(contextFont);
        contextColumn->addWidget(context);
        boardTime = muted({}, runtimeContextStrip);
        boardTime->setObjectName(QStringLiteral("brpRunBoardTime"));
        contextColumn->addWidget(boardTime);
        contextLayout->addLayout(contextColumn, 1);
        auto* progressColumn = new QVBoxLayout;
        progressColumn->setSpacing(2);
        progressCaption = caption(QStringLiteral("ХОД / ДАННЫЕ"), runtimeContextStrip);
        progressCaption->setObjectName(QStringLiteral("tuRuntimeProgressCaption"));
        progressCaption->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        progressColumn->addWidget(progressCaption);
        progressText = muted(QStringLiteral("—"), runtimeContextStrip);
        progressText->setObjectName(QStringLiteral("tuRuntimeProgress"));
        progressText->setWordWrap(true);
        progressText->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        progressColumn->addWidget(progressText);
        contextLayout->addLayout(progressColumn, 1);

        auto* body = new QHBoxLayout;
        body->setSpacing(0);

        sidebarStack = new QStackedWidget(runtimePageWidget);
        sidebarStack->setFixedWidth(270);

        tuSidebar = new QFrame(sidebarStack);
        tuSidebar->setProperty("flatPanel", true);
        auto* tuLayout = new QVBoxLayout(tuSidebar);
        tuLayout->setContentsMargins(12, 12, 12, 12);
        tuLayout->setSpacing(8);
        tuTitle = heading(QStringLiteral("ЭТАПЫ ПРОВЕРКИ"), 12, tuSidebar);
        tuTitle->setObjectName(QStringLiteral("tuRuntimeTitle"));
        tuLayout->addWidget(tuTitle);
        tuSerial = muted(QStringLiteral("БРП"), tuSidebar);
        tuSerial->setObjectName(QStringLiteral("tuRuntimeSerial"));
        tuLayout->addWidget(tuSerial);
        tuLayout->addSpacing(4);
        auto* stepScroll = new QScrollArea(tuSidebar);
        stepScroll->setObjectName(QStringLiteral("brpStepScroll"));
        stepScroll->setWidgetResizable(true);
        stepScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        stepScroll->setFrameShape(QFrame::NoFrame);
        stepScroll->setStyleSheet(QStringLiteral(R"QSS(
QScrollArea, QWidget#brpStepContent { background:#0e1e2c; border:0; }
QScrollBar:vertical { background:#0a1722; width:9px; border:0; margin:0; }
QScrollBar::handle:vertical { background:#35546a; min-height:24px; border-radius:4px; }
QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical { height:0; }
QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical { background:transparent; }
)QSS"));
        auto* stepContent = new QWidget(stepScroll);
        stepContent->setObjectName(QStringLiteral("brpStepContent"));
        tuRequirementLayout = new QVBoxLayout(stepContent);
        tuRequirementLayout->setContentsMargins(0, 0, 0, 0);
        tuRequirementLayout->setSpacing(5);
        tuRequirementLayout->setAlignment(Qt::AlignTop);
        stepScroll->setWidget(stepContent);
        tuLayout->addWidget(stepScroll, 1);
        sidebarStack->addWidget(tuSidebar);

        body->addWidget(sidebarStack);

        stageStack = new QStackedWidget(runtimePageWidget);
        buildStagePages();
        auto* stageColumn = new QVBoxLayout;
        stageColumn->setContentsMargins(0, 0, 0, 0);
        stageColumn->setSpacing(0);
        stageColumn->addWidget(runtimeContextStrip);
        stageColumn->addWidget(stageStack, 1);
        body->addLayout(stageColumn, 1);
        layout->addLayout(body, 1);


        pages->addWidget(runtimePageWidget);
        journal = new RunJournalOverlay(runtimePageWidget);
        layout->addWidget(journal);
        QObject::connect(runtimeBack, &QPushButton::clicked, q, [this] {
            if (!stopButton->isEnabled()) pages->setCurrentWidget(tuFlow);
        });
        if (bbPrSignal) QObject::connect(bbPrSignal, &QPushButton::clicked, q, &TestPage::bbPrSignalRequested);
        QObject::connect(stopButton, &QPushButton::clicked, q, &TestPage::stopRequested);
        QObject::connect(skipHotspot, &QPushButton::clicked, q, [this] {
            if (skipButton->isEnabled()) skipButton->setVisible(!skipButton->isVisible());
        });
        QObject::connect(skipButton, &QPushButton::clicked, q, &TestPage::skipCurrentStepRequested);
        auto* skipShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+Q")), runtimePageWidget);
        QObject::connect(skipShortcut, &QShortcut::activated, q, [this] {
            if (skipButton->isEnabled()) emit q->skipCurrentStepRequested();
        });
    }

    void buildStagePages()
    {
        auto* stagePage = new QWidget(stageStack);
        auto* stagePageLayout = new QVBoxLayout(stagePage);
        stagePageLayout->setContentsMargins(18, 14, 18, 14);
        stagePageLayout->setSpacing(10);
        stageHeading = heading({}, 18, stagePage);
        stageHeading->setObjectName(QStringLiteral("brpStageHeading"));
        stageHeading->setWordWrap(true);
        stagePageLayout->addWidget(stageHeading);
        previousVoltage = muted({}, stagePage);
        previousVoltage->setObjectName(QStringLiteral("brpPreviousVoltage"));
        previousVoltage->hide();
        stagePageLayout->addWidget(previousVoltage);
        plot = new HistoryPlot(stagePage);
        plot->setObjectName(QStringLiteral("tuStageHistory"));
        telemetryPanel = new QWidget(stagePage);
        telemetryPanel->setObjectName(QStringLiteral("brpTelemetryPanel"));
        auto* telemetryLayout = new QVBoxLayout(telemetryPanel);
        telemetryLayout->setContentsMargins(0, 0, 0, 0);
        telemetryLayout->setSpacing(4);
        commonOverview = new QLabel(telemetryPanel);
        commonOverview->setObjectName(QStringLiteral("brpCommonOverview"));
        commonOverview->setTextFormat(Qt::RichText);
        commonOverview->setWordWrap(true);
        commonOverview->setStyleSheet(QStringLiteral("QLabel#brpCommonOverview { background:#1d2a33; border:1px solid #384852; border-radius:6px; padding:4px; font-size:11px; }"));
        telemetryLayout->addWidget(commonOverview);
        telemetryHistogram = new HistoryPlot(telemetryPanel);
        telemetryHistogram->setObjectName(QStringLiteral("brpTelemetryHistogram"));
        telemetryHistogram->setOperatorStyle(true);
        telemetryHistogram->configure(QStringLiteral("Телеметрия Орбиты · максимум за группу"), QStringLiteral("код"), {});
        telemetryHistogram->setMinimumHeight(145);
        telemetryHistogram->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        telemetryLayout->addWidget(telemetryHistogram, 1);
        analogGrid = new QGridLayout;
        analogGrid->setContentsMargins(0, 0, 0, 0);
        analogGrid->setHorizontalSpacing(2);
        analogGrid->setVerticalSpacing(2);
        telemetryLayout->addLayout(analogGrid);
        telemetryGrid = new QGridLayout;
        telemetryGrid->setContentsMargins(0, 0, 0, 0);
        telemetryGrid->setHorizontalSpacing(8);
        telemetryGrid->setVerticalSpacing(3);
        telemetryLayout->addLayout(telemetryGrid);
        telemetryPanel->hide();
        stagePageLayout->insertWidget(1, telemetryPanel, 1);
        stagePageLayout->addWidget(plot, 1);
        plot->setOperatorStyle(true);

        auto* instrumentPanel = new QWidget(stagePage);
        instrumentPanel->setObjectName(QStringLiteral("brpInstrumentPanel"));
        auto* instruments = new QHBoxLayout(instrumentPanel);
        instruments->setContentsMargins(0, 0, 0, 0);
        instruments->setSpacing(8);
        const auto instrument = [&](const QString& title, const QString& id, QLabel*& value) {
            auto* frame = new QFrame(instrumentPanel);
            frame->setObjectName(id);
            frame->setProperty("instrument", true);
            auto* layout = new QVBoxLayout(frame);
            layout->setContentsMargins(10, 8, 10, 8);
            layout->setSpacing(4);
            auto* titleLabel = caption(title, frame);
            titleLabel->setWordWrap(true);
            layout->addWidget(titleLabel);
            value = heading(QStringLiteral("—"), 18, frame);
            layout->addWidget(value);
            instruments->addWidget(frame, 1);
            return layout;
        };
        auto* main = instrument(QStringLiteral("Питание БРП · АКИП"), QStringLiteral("brpMainInstrument"), mainVoltageValue);
        mainVoltageValue->setObjectName(QStringLiteral("brpMainVoltage"));
        mainCurrentValue = muted(QStringLiteral("Ток: —"), mainVoltageValue->parentWidget());
        mainCurrentValue->setObjectName(QStringLiteral("brpMainCurrent"));
        mainOutput = muted(QStringLiteral("Нет данных"), mainVoltageValue->parentWidget());
        mainOutput->setObjectName(QStringLiteral("brpMainOutput"));
        main->addWidget(mainCurrentValue);
        main->addWidget(mainOutput);

        auto* stimulus = instrument(QStringLiteral("Тестовое напряжение · АКИП"), QStringLiteral("brpStimulusInstrument"), stimulusVoltageValue);
        stimulusVoltageValue->setObjectName(QStringLiteral("brpStimulusVoltage"));
        stimulusVoltageValue->parentWidget()->setToolTip(QStringLiteral("Источник тестового напряжения"));
        stimulusCurrentValue = muted(QStringLiteral("Ток: —"), stimulusVoltageValue->parentWidget());
        stimulusCurrentValue->setObjectName(QStringLiteral("brpStimulusCurrent"));
        stimulusOutput = muted(QStringLiteral("Нет данных"), stimulusVoltageValue->parentWidget());
        stimulusOutput->setObjectName(QStringLiteral("brpStimulusOutput"));
        stimulus->addWidget(stimulusCurrentValue);
        stimulus->addWidget(stimulusOutput);

        auto* meter = instrument(QStringLiteral("Вольтметр В7"), QStringLiteral("brpV7Instrument"), meterValue);
        meterValue->setObjectName(QStringLiteral("brpV7Latest"));
        const auto meterLine = [&](const QString& title, const char* id, QLabel*& value) {
            auto* line = new QHBoxLayout;
            line->setContentsMargins(0, 0, 0, 0);
            line->addWidget(caption(title, meterValue->parentWidget()));
            value = new QLabel(QStringLiteral("—"), meterValue->parentWidget());
            value->setObjectName(QString::fromLatin1(id));
            value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            line->addWidget(value, 1);
            meter->addLayout(line);
        };
        meterLine(QStringLiteral("До"), "brpV7Before", referenceBefore);
        meterLine(QStringLiteral("После"), "brpV7After", referenceAfter);
        meterLine(QStringLiteral("Макс. Δ"), "brpVoltageError", maximumError);
        stagePageLayout->addWidget(instrumentPanel);
        
        confirm = new QPushButton(QStringLiteral("Точка готова · измерить"), stagePage);
        confirm->setObjectName(QStringLiteral("brpMeasureAction"));
        confirm->setProperty("brpPointAction", true);
        stagePageLayout->addWidget(confirm, 0, Qt::AlignRight);
        auto* retryActions = new QHBoxLayout;
        retry = new QPushButton(QStringLiteral("Повторить пункт"), stagePage);
        retry->setObjectName(QStringLiteral("brpRetryStage"));
        proceed = new QPushButton(QStringLiteral("Продолжить с НЕ НОРМА"), stagePage);
        proceed->setObjectName(QStringLiteral("brpContinueStage"));
        retry->hide();
        proceed->hide();
        retryActions->addStretch();
        retryActions->addWidget(retry);
        retryActions->addWidget(proceed);
        stagePageLayout->addLayout(retryActions);
        QObject::connect(retry, &QPushButton::clicked, q, &TestPage::retryStageRequested);
        QObject::connect(proceed, &QPushButton::clicked, q, &TestPage::continueStageRequested);
        QObject::connect(confirm, &QPushButton::clicked, q, &TestPage::pointReady);
        stageStack->addWidget(stagePage);
    }

    void addTuRequirement(QVBoxLayout* section, const QString& key, const QString& id, const QString& name)
    {
        TuRequirementRow row;
        row.frame = new QFrame(section->parentWidget());
        row.frame->setProperty("tuRow", true);
        row.frame->setMinimumHeight(31);
        auto* layout = new QVBoxLayout(row.frame);
        layout->setContentsMargins(9, 6, 9, 6);
        layout->setSpacing(1);
        auto* top = new QHBoxLayout;
        row.status = new QLabel(QStringLiteral("ОЖИДАЕТ"), row.frame);
        row.status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row.status->setStyleSheet(QStringLiteral("color:#61788a;font-size:10px;font-weight:700;"));
        auto* point = new QLabel(key == QStringLiteral("m16_coverage")
            ? QStringLiteral("Наличие адресов M16") : id, row.frame);
        if (key == QStringLiteral("m16_coverage")) point->setToolTip(id + QStringLiteral(" · только наличие данных"));
        point->setProperty("tuId", true);
        point->setWordWrap(true);
        point->setMinimumWidth(0);
        point->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        row.status->setWordWrap(true);
        row.status->setMinimumWidth(0);
        row.status->setMaximumWidth(100);
        top->addWidget(point, 1);
        top->addWidget(row.status);
        layout->addLayout(top);
        row.description = muted(name, row.frame);
        row.description->setObjectName(QStringLiteral("tuRequirementDescription_%1").arg(key));
        row.description->setProperty("tuTitle", true);
        row.description->setWordWrap(true);
        row.description->setMinimumWidth(0);
        row.description->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        row.names.append(name);
        layout->addWidget(row.description);
        row.frame->setToolTip(id);
        row.frame->setObjectName(QStringLiteral("tuRequirement_%1").arg(key));
        row.status->setObjectName(QStringLiteral("tuRequirementStatus_%1").arg(key));
        tuRows.push_back(row);
        auto* branch = new QHBoxLayout;
        branch->setContentsMargins(12, 0, 0, 0);
        branch->addWidget(row.frame);
        section->addLayout(branch);
    }


    void refreshTuRow(int index)
    {
        if (index < 0 || index >= tuRows.size()) return;
        auto& row = tuRows[index];
        const bool active = activeStage >= 0 && tuRowForStep.at(activeStage) == index;
        row.frame->setProperty("tuRowActive", active);
        row.frame->setProperty("tuRow", !active);
        row.frame->style()->unpolish(row.frame);
        row.frame->style()->polish(row.frame);

        QString text;
        QColor color = palette::dim;
        auto verdict = tu::RunVerdict::Ok;
        bool waiting = false, measured = false, forced = false, workingOnly = false;
        for (int step = 0; step < tuRowForStep.size(); ++step) {
            if (tuRowForStep.at(step) != index) continue;
            const auto& state = tuStepResults.at(step);
            waiting |= state.verdict == tu::RunVerdict::NotRun;
            measured |= state.verdict != tu::RunVerdict::NotRun;
            forced |= state.forcedOk;
            workingOnly |= state.workingOnly;
            if (state.verdict != tu::RunVerdict::NotRun)
                verdict = tu::combineVerdicts(verdict, state.verdict);
        }
        if (active) {
            text = pointReadyForOperator ? QStringLiteral("К ЗАМЕРУ") : QStringLiteral("ВЫПОЛНЯЕТСЯ");
            color = palette::blue2;
        } else if (!measured) {
            text = QStringLiteral("ОЖИДАЕТ");
        } else if (verdict != tu::RunVerdict::Ok) {
            text = verdictText(verdict);
            color = verdictColor(verdict);
        } else if (waiting) {
            text = QStringLiteral("ЧАСТИЧНО");
        } else if (forced) {
            text = QStringLiteral("ОК · ПРИНУД.");
            color = palette::amber;
        } else if (workingOnly) {
            text = QStringLiteral("ПРОЙДЕНО · 1,5 %");
            color = QColor(QStringLiteral("#ff9d42"));
        } else {
            text = verdictText(verdict);
            color = verdictColor(verdict);
        }
        row.status->setText(text);
        row.status->setStyleSheet(QStringLiteral("color:%1;font-size:10px;font-weight:700;")
                                      .arg(color.name()));
    }


    struct TuRequirementRow {
        QFrame* frame = nullptr;
        QLabel* status = nullptr;
        QLabel* description = nullptr;
        QStringList names;
    };
    struct TuStepState {
        tu::RunVerdict verdict = tu::RunVerdict::NotRun;
        bool forcedOk = false;
        bool workingOnly = false;
    };

    TestPage* q;
    QStackedWidget *pages = nullptr, *sidebarStack = nullptr, *stageStack = nullptr;
    TuFlowWidget* tuFlow = nullptr;
    QWidget *manualPage = nullptr, *runtimePageWidget = nullptr;
    QFrame *runtimeContextStrip = nullptr, *tuSidebar = nullptr;
    QPushButton *runtimeBack = nullptr, *stopButton = nullptr, *skipHotspot = nullptr,
                *skipButton = nullptr, *confirm = nullptr, *retry = nullptr, *proceed = nullptr,
                *bbPrSignal = nullptr;
    QLabel* boardTime = nullptr;
    QLabel* previousVoltage = nullptr;
    QLabel* commonOverview = nullptr;
    QWidget* telemetryPanel = nullptr;
    QGridLayout* telemetryGrid = nullptr;
    QGridLayout* analogGrid = nullptr;
    HistoryPlot* telemetryHistogram = nullptr;
    QVector<TelemetryChannelDefinition> telemetryProfile;
    QVector<QLabel*> telemetryLabels;
    std::optional<QVector<TelemetryChannelReading>> displayedTelemetry;
    QString voltagePlotTitle, displayedVoltageTitle;
    QLabel *runTitle = nullptr, *runSubtitle = nullptr, *contextCaption = nullptr, *context = nullptr,
           *progressCaption = nullptr, *progressText = nullptr, *tuTitle = nullptr, *tuSerial = nullptr,
           *stageHeading = nullptr, *referenceBefore = nullptr, *referenceAfter = nullptr, *maximumError = nullptr;
    QVBoxLayout* tuRequirementLayout = nullptr;
    QVector<TuRequirementRow> tuRows;
    QVector<int> tuRowForStep;
    QStringList tuRequirementForStep;
    QVector<TuStepState> tuStepResults;
    HistoryPlot* plot = nullptr;
    QLabel *mainVoltageValue = nullptr, *mainCurrentValue = nullptr, *mainOutput = nullptr;
    QLabel *stimulusVoltageValue = nullptr, *stimulusCurrentValue = nullptr, *stimulusOutput = nullptr;
    QLabel* meterValue = nullptr;
    bool hasCompletedVoltage = false;
    RunJournalOverlay* journal = nullptr;
    int activeStage = -1;
    bool pointReadyForOperator = false;
};

TestPage::TestPage(QWidget* parent) : QWidget(parent), impl_(std::make_unique<Impl>(this)) {}
TestPage::~TestPage() = default;

TuFlowWidget* TestPage::flow() const { return impl_->tuFlow; }
QWidget* TestPage::manualPage() const { return impl_->manualPage; }

void TestPage::showFlow()
{
    impl_->pages->setCurrentWidget(impl_->tuFlow);
}

void TestPage::beginRun(const tu::ScenarioRunResult& result)
{
    for (const auto& row : std::as_const(impl_->tuRows)) delete row.frame;
    impl_->tuRows.clear();
    while (auto* item = impl_->tuRequirementLayout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    impl_->tuRowForStep.clear();
    impl_->tuRequirementForStep.clear();
    impl_->tuStepResults.clear();
    impl_->activeStage = -1;
    impl_->pointReadyForOperator = false;
    clearTelemetrySnapshot();
    impl_->telemetryPanel->setVisible(!impl_->telemetryProfile.isEmpty());
    const auto serial = QString::fromStdString(result.objectSerial);
    impl_->runTitle->setText(QStringLiteral("БРП SN %1").arg(serial));
    impl_->runSubtitle->setText(QString::fromStdString(result.scenarioTitle));
    impl_->tuSerial->setText(QStringLiteral("БРП · %1").arg(serial));
    QHash<QString, QVBoxLayout*> sections;
    QHash<QString, QHash<QString, int>> rowsBySection;
    for (const auto& step : result.steps) {
        impl_->tuStepResults.push_back({step.verdict, step.forcedOk});
        impl_->tuRequirementForStep.append(QString::fromStdString(step.tuRequirement));
        if (step.tuRequirement.empty()) {
            impl_->tuRowForStep.push_back(-1);
            continue;
        }
        const auto requirement = QString::fromStdString(step.tuRequirement);
        const auto group = step.equipmentGroup.empty() ? QStringLiteral("Общие проверки")
                                                       : QString::fromStdString(step.equipmentGroup);
        auto& sectionRows = rowsBySection[group];
        const auto name = QString::fromStdString(step.title).section(QStringLiteral(" · "), 0, 0);
        const auto existing = sectionRows.constFind(requirement);
        if (existing != sectionRows.cend()) {
            impl_->tuRowForStep.push_back(existing.value());
            auto& row = impl_->tuRows[existing.value()];
            if (!row.names.contains(name)) {
                row.names.append(name);
                row.description->setText(row.names.join(QStringLiteral(" · ")));
            }
            continue;
        }
        const auto key = QString::fromStdString(step.nodeId);
        auto* section = sections.value(group);
        if (!section) {
            auto* container = new QWidget(impl_->tuSidebar);
            section = new QVBoxLayout(container);
            section->setContentsMargins(0, 0, 0, 0);
            section->setSpacing(5);
            auto* label = caption(group, container);
            label->setWordWrap(true);
            section->addWidget(label);
            impl_->tuRequirementLayout->addWidget(container);
            sections.insert(group, section);
        }
        const int index = impl_->tuRows.size();
        sectionRows.insert(requirement, index);
        impl_->tuRowForStep.push_back(index);
        impl_->addTuRequirement(section, key, requirement, name);
    }
    setRetryAvailable(false);
    impl_->runtimeBack->setEnabled(false);
    impl_->stopButton->setEnabled(true);
    impl_->pages->setCurrentWidget(impl_->runtimePageWidget);
    impl_->journal->beginRun();
#if !BRP_ENABLE_MANUAL_TESTS
    // The operator sees the active step and actual result. Full events remain
    // in the persisted run; the engineering console is not a runtime control.
    impl_->journal->hide();
#endif
    appendPowerSample(std::nullopt, std::nullopt);
    setVoltage({}, {}, {});
    impl_->hasCompletedVoltage = false;
}

void TestPage::setStage(int index, const QString& title, const QString& graphTitle,
                        const QString& unit, const QString& first, const QString& second,
                        bool keepPreviousVoltage)
{
    const int previous = impl_->activeStage;
    impl_->activeStage = index;
    const auto requirement = impl_->tuRequirementForStep.value(index);
    impl_->contextCaption->setText(requirement.isEmpty()
        ? QStringLiteral("ТЕКУЩИЙ ЭТАП · ПОДГОТОВКА СТЕНДА")
        : QStringLiteral("ТЕКУЩИЙ ЭТАП · ТУ %1").arg(requirement));
    if (previous >= 0) impl_->refreshTuRow(impl_->tuRowForStep.at(previous));
    impl_->refreshTuRow(impl_->tuRowForStep.at(index));
    impl_->context->setText(QStringLiteral(
        "<span style='color:#67d8eb;font-size:14px;font-weight:800'>ЭТАП</span>"
        "&nbsp;&nbsp;<span style='color:#eaf4fb;font-size:20px;font-weight:700'>%1</span>")
        .arg(title.toHtmlEscaped()));
    const bool voltage = unit == QStringLiteral("В");
    impl_->telemetryPanel->setVisible(!impl_->telemetryProfile.isEmpty());
    if (!graphTitle.isEmpty()) impl_->stageHeading->setText(graphTitle);
    if (voltage) impl_->voltagePlotTitle = QStringLiteral("%1 · %2").arg(title, graphTitle);
    keepPreviousVoltage = voltage && (keepPreviousVoltage || impl_->hasCompletedVoltage);
    impl_->previousVoltage->setVisible(keepPreviousVoltage);
    if (keepPreviousVoltage) {
        impl_->previousVoltage->setText(QStringLiteral("Предыдущий замер · %1").arg(impl_->displayedVoltageTitle));
    } else if (voltage) {
        startVoltagePlot();
    } else if (!graphTitle.isEmpty()) {
        impl_->plot->configure(graphTitle, unit, first, second);
        if (!(previous >= 0 && previous < 3 && index < 3 && previous != index)) impl_->plot->clear();
    }
    if (!voltage) {
        impl_->hasCompletedVoltage = false;
        setVoltage({}, {}, {});
    }
}

void TestPage::startVoltagePlot()
{
    impl_->hasCompletedVoltage = false;
    impl_->previousVoltage->hide();
    impl_->displayedVoltageTitle = impl_->voltagePlotTitle;
    impl_->plot->configure(impl_->voltagePlotTitle, QStringLiteral("В"),
        QStringLiteral("M16 мин."), QStringLiteral("M16 макс."));
    impl_->plot->clear();
    setVoltage({}, {}, {});
}

void TestPage::setStageResult(int index, const tu::StepRunResult& result)
{
    impl_->tuStepResults[index] = {result.verdict, result.forcedOk, tu::usedWorkingTolerance(result)};
    if (impl_->activeStage == index) impl_->activeStage = -1;
    impl_->refreshTuRow(impl_->tuRowForStep.at(index));
}

void TestPage::setProgress(const QString& detail, bool pointCanStart, bool canForceOk)
{
    impl_->progressText->setText(detail);
    impl_->confirm->setVisible(pointCanStart);
    if (impl_->pointReadyForOperator != pointCanStart) {
        impl_->pointReadyForOperator = pointCanStart;
        if (impl_->activeStage >= 0)
            impl_->refreshTuRow(impl_->tuRowForStep.at(impl_->activeStage));
    }
    impl_->skipButton->setEnabled(canForceOk);
    impl_->skipHotspot->setEnabled(canForceOk);
    if (!canForceOk) impl_->skipButton->hide();
}

void TestPage::setPointActionText(const QString& text)
{
    impl_->confirm->setText(text);
}

void TestPage::setRetryAvailable(bool available, bool allowContinue)
{
    impl_->retry->setText(allowContinue ? QStringLiteral("Повторить пункт")
        : impl_->activeStage == 1 ? QStringLiteral("Продолжить подготовку ИСД")
                                 : QStringLiteral("Проверить приборы и повторить"));
    impl_->retry->setVisible(available);
    impl_->proceed->setVisible(available && allowContinue);
}

void TestPage::setBbPrSignalAvailable(bool available)
{
    if (impl_->bbPrSignal) impl_->bbPrSignal->setEnabled(available);
}

void TestPage::setSeries(const QVector<double>& first, const QVector<double>& second)
{
    impl_->plot->setSeries(first, second);
}

void TestPage::setVoltageSeries(const QVector<double>& raw, const QVector<double>& averages,
                                double before, double after, std::optional<double> tolerance)
{
    impl_->hasCompletedVoltage = !raw.isEmpty();
    impl_->plot->setVoltageSeries({raw, averages, before, after, tolerance});
}

void TestPage::setTelemetryProfile(const QVector<TelemetryChannelDefinition>& channels)
{
    for (auto* label : std::as_const(impl_->telemetryLabels)) delete label;
    impl_->telemetryLabels.clear();
    impl_->telemetryProfile = channels;
    impl_->displayedTelemetry.reset();
    int analog = 0, discrete = 0;
    for (int i = 0; i < channels.size(); ++i) {
        const auto& channel = channels.at(i);
        auto* label = new QLabel(impl_->telemetryPanel);
        label->setObjectName(QStringLiteral("brpTelemetryChannel"));
        label->setTextFormat(Qt::PlainText);
        label->setToolTip(channel.address);
        label->setProperty("telemetryAddress", channel.address);
        label->setProperty("telemetryDiscrete", channel.discrete);
        label->setAlignment(Qt::AlignCenter);
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        if (channel.discrete) {
            label->setWordWrap(true);
            label->setMinimumHeight(34);
            impl_->telemetryGrid->addWidget(label, discrete / 4, discrete % 4);
            ++discrete;
        } else {
            label->setWordWrap(true);
            label->setStyleSheet(QStringLiteral("font-size:10px;color:#92a5b0;"));
            impl_->analogGrid->addWidget(label, analog / 5, analog % 5);
            ++analog;
        }
        impl_->telemetryLabels.append(label);
    }
    clearTelemetrySnapshot();
}

void TestPage::setTelemetrySnapshot(const QString& summary, const QVector<TelemetryChannelReading>& readings)
{
    if (impl_->commonOverview->text() != summary) impl_->commonOverview->setText(summary);
    // Presentation cache only: status text and readings are independent.
    // An identical snapshot must not rebuild the widgets or histogram.
    const auto normalized = readings.size() == impl_->telemetryProfile.size()
        ? readings : QVector<TelemetryChannelReading>(impl_->telemetryProfile.size());
    const auto equalReading = [](const auto& lhs, const auto& rhs) {
        return lhs.minimum == rhs.minimum && lhs.maximum == rhs.maximum
            && lhs.presenceWindows == rhs.presenceWindows;
    };
    if (impl_->displayedTelemetry && impl_->displayedTelemetry->size() == normalized.size()
        && std::equal(normalized.cbegin(), normalized.cend(),
                      impl_->displayedTelemetry->cbegin(), equalReading)) return;
    impl_->displayedTelemetry = normalized;
    QVector<HistoryPlot::BarValue> bars;
    for (int i = 0; i < impl_->telemetryProfile.size(); ++i) {
        const auto& channel = impl_->telemetryProfile.at(i);
        const auto& reading = normalized.at(i);
        const bool available = reading.minimum.has_value() && reading.maximum.has_value();
        auto* label = impl_->telemetryLabels.at(i);
        const auto value = !available ? QStringLiteral("—")
            : *reading.minimum == *reading.maximum ? QString::number(*reading.minimum)
            : QStringLiteral("%1–%2").arg(*reading.minimum).arg(*reading.maximum);
        auto display = QStringLiteral("%1 · %2").arg(channel.name, value);
        if (reading.presenceWindows)
            display += QStringLiteral(" · %1/2 окон").arg(*reading.presenceWindows);
        if (label->text() != display) {
            label->setText(display);
            label->setToolTip(display + QLatin1Char('\n') + channel.address);
        }
        label->setProperty("telemetryAvailable", available);
        label->setProperty("telemetryMinimum", available ? QVariant(*reading.minimum) : QVariant());
        label->setProperty("telemetryMaximum", available ? QVariant(*reading.maximum) : QVariant());
        if (!channel.discrete) {
            bars.append({channel.name, available ? double(*reading.maximum) : 0.0,
                         available, false, channel.address, {}});
            // The bar already shows the name and maximum. Keep the range or
            // coverage detail only when it adds information.
            label->setVisible(reading.presenceWindows.has_value()
                || (available && *reading.minimum != *reading.maximum));
        } else {
            // Mixed state is shown explicitly; never infer a stable bit from a range.
            const auto background = !available ? "#26353e" : *reading.minimum != *reading.maximum
                ? "#51483b" : *reading.maximum == 1 ? "#36564b" : "#2d3b44";
            const auto style = QStringLiteral("background:%1;color:#d4dfdf;border-radius:4px;padding:3px;font-size:11px;")
                .arg(QString::fromLatin1(background));
            if (label->styleSheet() != style) label->setStyleSheet(style);
        }
    }
    impl_->telemetryHistogram->setVisible(!bars.isEmpty());
    impl_->telemetryHistogram->setBars(std::move(bars));
}

void TestPage::clearTelemetrySnapshot()
{
    setTelemetrySnapshot(QStringLiteral("M16 · нет свежих данных"), {});
}

void TestPage::setBoardTime(const QString& text)
{
    if (impl_->boardTime->text() != text) impl_->boardTime->setText(text);
}

void TestPage::appendPowerSample(const std::optional<tu::hardware::PowerState>& main,
                                 const std::optional<tu::hardware::PowerState>& stimulus,
                                 const QString& mainError, const QString& stimulusError)
{
    const auto present = [](const std::optional<tu::hardware::PowerState>& state, const QString& error,
                            QLabel* voltage, QLabel* current, QLabel* output) {
        const bool received = state.has_value() && error.isEmpty();
        const bool hasVoltage = received && std::isfinite(state->measuredVoltageV);
        const bool hasCurrent = received && std::isfinite(state->measuredCurrentA);
        voltage->setText(hasVoltage ? QStringLiteral("%1 В").arg(state->measuredVoltageV, 0, 'f', 3) : QStringLiteral("—"));
        current->setText(hasCurrent ? QStringLiteral("Ток: %1 А").arg(state->measuredCurrentA, 0, 'f', 3) : QStringLiteral("Ток: —"));
        output->setText(received
            ? (state->outputEnabled ? QStringLiteral("Выход ON · последний замер") : QStringLiteral("Выход OFF · последний замер"))
            : error.isEmpty() ? QStringLiteral("Нет данных") : QStringLiteral("Ошибка чтения"));
        output->setToolTip(error);
    };
    present(main, mainError, impl_->mainVoltageValue, impl_->mainCurrentValue, impl_->mainOutput);
    present(stimulus, stimulusError, impl_->stimulusVoltageValue, impl_->stimulusCurrentValue, impl_->stimulusOutput);
}

void TestPage::setVoltage(const QString& before, const QString& after, const QString& error)
{
    impl_->referenceBefore->setText(before.isEmpty() ? QStringLiteral("—") : before);
    impl_->referenceAfter->setText(after.isEmpty() ? QStringLiteral("—") : after);
    impl_->maximumError->setText(error.isEmpty() ? QStringLiteral("—") : error);
    impl_->meterValue->setText(!after.isEmpty() ? after : !before.isEmpty() ? before : QStringLiteral("—"));
    impl_->meterValue->setToolTip(!after.isEmpty() ? QStringLiteral("Последнее показание после захвата")
        : !before.isEmpty() ? QStringLiteral("Последнее показание перед захватом") : QStringLiteral("Нет измерений В7"));
}

void TestPage::appendRunEvent(const tu::RunEvent& event)
{
    impl_->journal->appendRunEvent(event);
}

void TestPage::finishRun(const tu::ScenarioRunResult& result)
{
    impl_->journal->finishRun();
    impl_->stopButton->setEnabled(false);
    impl_->runtimeBack->setEnabled(true);
    setProgress({}, false);
    impl_->tuFlow->completeRun(result);
    showFlow();
}
