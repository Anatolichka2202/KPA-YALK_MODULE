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
#include <QResizeEvent>
#include <QPushButton>
#include <QShortcut>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>
#include <limits>
#include <cmath>

using namespace brp::ui;

namespace {

class DiscreteIndicator final : public QLabel
{
public:
    DiscreteIndicator(const TelemetryChannelDefinition& channel, QWidget* parent)
        : QLabel(parent), name_(channel.name), address_(channel.address)
    {
        setObjectName(QStringLiteral("brpTelemetryChannel"));
        setProperty("telemetryAddress", address_);
        setProperty("telemetryDiscrete", true);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setMinimumHeight(std::max(28, fontMetrics().height() + 10));
        setReading({});
    }

    void setActive(bool active)
    {
        if (active_ == active) return;
        active_ = active;
        update();
    }

    void setReading(const TelemetryChannelReading& reading)
    {
        const bool available = reading.minimum.has_value() && reading.maximum.has_value();
        const int next = !available ? -1 : *reading.minimum != *reading.maximum ? 2 : int(*reading.maximum);
        setProperty("telemetryAvailable", available);
        setProperty("telemetryMinimum", available ? QVariant(*reading.minimum) : QVariant());
        setProperty("telemetryMaximum", available ? QVariant(*reading.maximum) : QVariant());
        const auto value = next < 0 ? QStringLiteral("нет данных")
            : next == 2 ? QStringLiteral("0 и 1") : QString::number(next);
        auto detail = QStringLiteral("%1 · %2").arg(name_, value);
        if (reading.interrupted && available) detail += QStringLiteral(" · есть пропуски");
        if (reading.presenceWindows) detail += QStringLiteral(" · %1/2 окон").arg(*reading.presenceWindows);
        setAccessibleName(detail);
        setToolTip(detail + QLatin1Char('\n') + address_);
        state_ = next;
        interrupted_ = reading.interrupted;
        update();
    }

    void setExpected(int value) { expected_ = value; update(); }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const auto accent = QColor("#a0c9bb");
        const auto gap = QColor("#d2b595");
        painter.setPen(active_ ? accent : QColor("#384852"));
        painter.setBrush(active_ ? QColor("#293e43") : QColor("#22313a"));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 5, 5);

        const double trackWidth = std::min(width() * .46, double(fontMetrics().horizontalAdvance(QStringLiteral("0  1")) + 34));
        const double trackHeight = std::min(height() - 6, fontMetrics().height() + 4);
        const QRectF track(width() - trackWidth - 6, (height() - trackHeight) * .5, trackWidth, trackHeight);
        const QRectF label(8, 0, std::max(0.0, track.left() - 12), height());
        painter.setPen(QColor("#eaf4fb"));
        painter.drawText(label, Qt::AlignVCenter,
            painter.fontMetrics().elidedText(name_, Qt::ElideRight, int(label.width())));
        painter.setPen(interrupted_ ? gap : QColor("#384852"));
        painter.setBrush(QColor("#172129"));
        painter.drawRoundedRect(track, trackHeight / 2, trackHeight / 2);
        // Положение бегунка обозначает устойчивый бит. Для смеси и пропуска
        // оставляем отдельные обозначения, без видимости выбранного бита.
        if (state_ == 0 || state_ == 1) {
            const double half = track.width() * .5;
            QRectF selected(track.left() + state_ * half, track.top(), half, track.height());
            selected.adjust(2, 2, -2, -2);
            painter.setPen(Qt::NoPen);
            const auto stateColor = expected_ >= 0 && !interrupted_
                ? QColor(state_ == expected_ ? "#347557" : "#944c52")
                : QColor(state_ == 1 ? "#79a598" : "#526571");
            painter.setBrush(stateColor);
            painter.drawRoundedRect(selected, selected.height() / 2, selected.height() / 2);
            for (int bit = 0; bit <= 1; ++bit) {
                painter.setPen(bit != state_ ? QColor("#92a5b0")
                    : expected_ < 0 && bit == 1 ? QColor("#172129") : QColor("#eaf4fb"));
                painter.drawText(QRectF(track.left() + bit * half, track.top(), half, track.height()),
                    Qt::AlignCenter, QString::number(bit));
            }
        } else {
            painter.setPen(state_ == 2 || interrupted_ ? gap : QColor("#92a5b0"));
            painter.drawText(track, Qt::AlignCenter, state_ == 2 ? QStringLiteral("0↔1") : QStringLiteral("—"));
        }
    }

private:
    QString name_, address_;
    int state_ = -1;
    int expected_ = -1;
    bool active_ = false, interrupted_ = false;
};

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
QFrame[tuRowActive="true"] { background:#293e43; border:1px solid #a0c9bb; border-radius:6px; }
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
QLineEdit,QComboBox,QSpinBox { background:#0e1e2c; color:#eaf4fb; border:1px solid #264257; border-radius:6px; padding:8px; min-height:20px; }
QComboBox { padding-right:30px; combobox-popup:0; }
QComboBox QFrame { background:#102333; border:1px solid #264257; }
QComboBox QAbstractItemView { background:#102333; color:#eaf4fb; border:1px solid #264257;
    selection-background-color:#245379; selection-color:#ffffff; alternate-background-color:#0e1e2c; }
QComboBox:disabled { color:#8ea6b7; background:#142432; }
QMenu { background:#102333; color:#eaf4fb; border:1px solid #264257; padding:4px; }
QMenu::item { padding:5px 10px; }
QMenu::item:selected { background:#245379; }
QMenu::item:disabled { color:#8ea6b7; }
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
        header->setFixedHeight(48);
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
#endif
        headerLayout->addWidget(runtimeBack);
        headerLayout->addWidget(runTitle);
        headerLayout->addWidget(runSubtitle, 1);
        if (bbPrSignal) headerLayout->addWidget(bbPrSignal);
        if (skipHotspot) headerLayout->addWidget(skipHotspot);
        if (skipButton) headerLayout->addWidget(skipButton);
        headerLayout->addWidget(stopButton);
        layout->addWidget(header);

        runtimeContextStrip = new QFrame(runtimePageWidget);
        runtimeContextStrip->setMinimumHeight(56);
        runtimeContextStrip->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        runtimeContextStrip->setProperty("panel", true);
        auto* contextLayout = new QHBoxLayout(runtimeContextStrip);
        contextLayout->setContentsMargins(16, 8, 16, 8);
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
        boardTime->hide();
        contextColumn->addWidget(boardTime);
        contextLayout->addLayout(contextColumn, 1);
        auto* progressColumn = new QVBoxLayout;
        progressColumn->setSpacing(2);
        progressCaption = caption({}, runtimeContextStrip);
        progressCaption->setObjectName(QStringLiteral("tuRuntimeProgressCaption"));
        progressCaption->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        progressColumn->addWidget(progressCaption);
        progressText = muted(QStringLiteral("—"), runtimeContextStrip);
        progressText->setObjectName(QStringLiteral("tuRuntimeProgress"));
        progressText->setWordWrap(false);
        progressText->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        progressText->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        progressColumn->addWidget(progressText);
        contextLayout->addLayout(progressColumn, 1);

        auto* body = new QHBoxLayout;
        body->setSpacing(0);

        sidebarStack = new QStackedWidget(runtimePageWidget);
        sidebarStack->setFixedWidth(224);

        tuSidebar = new QFrame(sidebarStack);
        tuSidebar->setProperty("flatPanel", true);
        auto* tuLayout = new QVBoxLayout(tuSidebar);
        tuLayout->setContentsMargins(12, 12, 12, 12);
        tuLayout->setSpacing(8);
        tuTitle = heading(QStringLiteral("ЭТАПЫ ПРОВЕРКИ"), 12, tuSidebar);
        tuTitle->setObjectName(QStringLiteral("tuRuntimeTitle"));
        tuTitle->setWordWrap(true);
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
        auto* stageViewport = new QScrollArea(runtimePageWidget);
        stageViewport->setObjectName(QStringLiteral("brpStageViewport"));
        stageViewport->verticalScrollBar()->setStyleSheet(QStringLiteral(
            "QScrollBar:vertical{background:#172129;width:8px;margin:0;}"
            "QScrollBar::handle:vertical{background:#384852;border-radius:4px;min-height:24px;}"
            "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"));
        stageViewport->setFrameShape(QFrame::NoFrame);
        stageViewport->setWidgetResizable(true);
        stageViewport->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        stageViewport->setWidget(stageStack);
        stageColumn->addWidget(stageViewport, 1);
        stageColumn->addWidget(buildInstrumentPanel(runtimePageWidget));
        auto* stageActions = new QWidget(runtimePageWidget);
        stageActions->setObjectName(QStringLiteral("brpStageActions"));
        auto* actions = new QHBoxLayout(stageActions);
        actions->setContentsMargins(12, 4, 12, 8);
        actions->setSpacing(8);
        actions->addStretch();
        confirm = new QPushButton(QStringLiteral("Точка готова · измерить"), stageActions);
        confirm->setObjectName(QStringLiteral("brpMeasureAction"));
        confirm->setProperty("brpPointAction", true);
        retry = new QPushButton(QStringLiteral("Повторить пункт"), stageActions);
        retry->setObjectName(QStringLiteral("brpRetryStage"));
        proceed = new QPushButton(QStringLiteral("Продолжить с НЕ НОРМА"), stageActions);
        proceed->setObjectName(QStringLiteral("brpContinueStage"));
        retry->hide();
        proceed->hide();
        actions->addWidget(retry);
        actions->addWidget(proceed);
        actions->addWidget(confirm);
        stageActions->setMinimumHeight(confirm->sizeHint().height() + 12);
        stageColumn->addWidget(stageActions);
        QObject::connect(retry, &QPushButton::clicked, q, &TestPage::retryStageRequested);
        QObject::connect(proceed, &QPushButton::clicked, q, &TestPage::continueStageRequested);
        QObject::connect(confirm, &QPushButton::clicked, q, &TestPage::pointReady);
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
#if BRP_ENABLE_MANUAL_TESTS
        QObject::connect(skipHotspot, &QPushButton::clicked, q, [this] {
            if (skipButton->isEnabled()) skipButton->setVisible(!skipButton->isVisible());
        });
        QObject::connect(skipButton, &QPushButton::clicked, q, &TestPage::skipCurrentStepRequested);
        auto* skipShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+Q")), runtimePageWidget);
        QObject::connect(skipShortcut, &QShortcut::activated, q, [this] {
            if (skipButton->isEnabled()) emit q->skipCurrentStepRequested();
        });
#endif
    }

    void buildStagePages()
    {
        auto* stagePage = new QWidget(stageStack);
        auto* stagePageLayout = new QVBoxLayout(stagePage);
        stagePageLayout->setContentsMargins(12, 8, 12, 8);
        stagePageLayout->setSpacing(6);
        previousVoltage = muted({}, stagePage);
        previousVoltage->setObjectName(QStringLiteral("brpPreviousVoltage"));
        auto previousPolicy = previousVoltage->sizePolicy();
        previousPolicy.setRetainSizeWhenHidden(true);
        previousVoltage->setSizePolicy(previousPolicy);
        previousVoltage->hide();
        stagePageLayout->addWidget(previousVoltage);
        plot = new HistoryPlot(stagePage);
        plot->setObjectName(QStringLiteral("tuStageHistory"));
        telemetryPanel = new QWidget(stagePage);
        telemetryPanel->setObjectName(QStringLiteral("brpTelemetryPanel"));
        auto* telemetryLayout = new QVBoxLayout(telemetryPanel);
        telemetryLayout->setContentsMargins(0, 0, 0, 0);
        telemetryLayout->setSpacing(4);
        commonOverview = new QLabel(runtimeContextStrip);
        commonOverview->setObjectName(QStringLiteral("brpCommonOverview"));
        commonOverview->setTextFormat(Qt::PlainText);
        commonOverview->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        commonOverview->hide();
        telemetryHistogram = new HistoryPlot(telemetryPanel);
        telemetryHistogram->setObjectName(QStringLiteral("brpTelemetryHistogram"));
        telemetryHistogram->setOperatorStyle(true);
        telemetryHistogram->setSectionHeading();
        telemetryHistogram->configure(QStringLiteral("Аналоговые каналы"), QStringLiteral("код"), {});
        telemetryHistogram->setFixedHeight(145);
        telemetryHistogram->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        telemetryLayout->addWidget(telemetryHistogram, 1);
        auto* discretePanel = makePanel(telemetryPanel);
        auto* discreteLayout = new QVBoxLayout(discretePanel);
        discreteLayout->setContentsMargins(8, 6, 8, 8);
        discreteLayout->setSpacing(4);
        auto* discreteTitle = heading(QStringLiteral("Дискретные каналы"), 12, discretePanel);
        discreteLayout->addWidget(discreteTitle);
        telemetryGrid = new QGridLayout;
        telemetryGrid->setContentsMargins(0, 0, 0, 0);
        telemetryGrid->setHorizontalSpacing(8);
        telemetryGrid->setVerticalSpacing(3);
        for (int column = 0; column < 4; ++column) telemetryGrid->setColumnStretch(column, 1);
        discreteLayout->addLayout(telemetryGrid);
        telemetryLayout->addWidget(discretePanel);
        telemetryPanel->hide();
        stagePageLayout->insertWidget(0, telemetryPanel, 1);
        discreteStatus = makePanel(stagePage);
        auto* discreteStatusLayout = new QHBoxLayout(discreteStatus);
        discreteStatusLayout->setContentsMargins(10, 4, 10, 4);
        expectedDiscrete = heading({}, 10, discreteStatus);
        expectedDiscrete->setObjectName(QStringLiteral("brpExpectedDiscrete"));
        discreteV7 = muted(QStringLiteral("В7 · —"), discreteStatus);
        discreteV7->setObjectName(QStringLiteral("brpDiscreteV7"));
        actualDiscrete = new DiscreteIndicator({{}, QStringLiteral("Фактическое состояние M16"), true}, discreteStatus);
        actualDiscrete->setObjectName(QStringLiteral("brpActualDiscrete"));
        discreteStatusLayout->addWidget(expectedDiscrete, 1);
        discreteStatusLayout->addWidget(discreteV7);
        discreteStatusLayout->addWidget(actualDiscrete, 1);
        stagePageLayout->addWidget(discreteStatus);
        discreteStatus->hide();
        yasmCounters = makePanel(stagePage);
        auto* countersLayout = new QHBoxLayout(yasmCounters);
        rs485Counter = heading({}, 11, yasmCounters);
        manchesterCounter = heading({}, 11, yasmCounters);
        rs485Counter->setObjectName(QStringLiteral("brpRs485Counter"));
        manchesterCounter->setObjectName(QStringLiteral("brpManchesterCounter"));
        countersLayout->addWidget(rs485Counter, 1);
        countersLayout->addWidget(manchesterCounter, 1);
        stagePageLayout->addWidget(yasmCounters);
        yasmCounters->hide();
        stagePageLayout->addWidget(plot, 1);
        livePlot = new HistoryPlot(stagePage);
        livePlot->setObjectName(QStringLiteral("brpLiveTrend"));
        livePlot->setOperatorStyle(true);
        stagePageLayout->addWidget(livePlot, 1);
        livePlot->hide();
        showMeasurement = new QPushButton(QStringLiteral("Последний замер"), stagePage);
        showMeasurement->setObjectName(QStringLiteral("brpShowVoltageResult"));
        showMeasurement->setCheckable(true);
        stagePageLayout->addWidget(showMeasurement, 0, Qt::AlignRight);
        showMeasurement->hide();
        QObject::connect(showMeasurement, &QPushButton::toggled, q, [this](bool show) {
            if (liveMode && liveAvailable) {
                livePlot->setVisible(!show);
                plot->setVisible(show);
            }
        });

        powerLimitPanel = makePanel(stagePage);
        auto* powerStatus = new QVBoxLayout(powerLimitPanel);
        powerStatus->setContentsMargins(14, 12, 14, 12);
        powerStatus->setSpacing(6);
        powerStatus->addStretch();
        powerStatus->addWidget(caption(QStringLiteral("ПИТАНИЕ БРП"), powerLimitPanel));
        powerLimitPhase = heading({}, 17, powerLimitPanel);
        powerLimitPhase->setObjectName(QStringLiteral("brpPowerLimitPhase"));
        powerStatus->addWidget(powerLimitPhase);
        powerLimitDetail = muted({}, powerLimitPanel);
        powerLimitDetail->setObjectName(QStringLiteral("brpPowerLimitDetail"));
        powerStatus->addWidget(powerLimitDetail);
        powerStatus->addStretch();
        powerLimitPanel->hide();
        stagePageLayout->addWidget(powerLimitPanel, 1);

        plot->setOperatorStyle(true);
        auto trendPolicy = plot->sizePolicy();
        trendPolicy.setRetainSizeWhenHidden(true);
        plot->setSizePolicy(trendPolicy);

        stageStack->addWidget(stagePage);
    }

    QWidget* buildInstrumentPanel(QWidget* parent)
    {
        auto* instrumentPanel = new QWidget(parent);
        instrumentPanel->setObjectName(QStringLiteral("brpInstrumentPanel"));
        auto* instruments = new QHBoxLayout(instrumentPanel);
        instruments->setContentsMargins(12, 0, 12, 0);
        instruments->setSpacing(8);
        const auto instrument = [&](const QString& title, const QString& id, QLabel*& value) {
            auto* frame = new QFrame(instrumentPanel);
            frame->setObjectName(id);
            frame->setProperty("instrument", true);
            auto* layout = new QVBoxLayout(frame);
            layout->setContentsMargins(10, 6, 10, 6);
            layout->setSpacing(2);
            auto* titleLabel = caption(title, frame);
            titleLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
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
        auto* mainStatus = new QHBoxLayout;
        mainStatus->addWidget(mainCurrentValue, 1);
        mainStatus->addWidget(mainOutput);
        main->addLayout(mainStatus);

        auto* stimulus = instrument(QStringLiteral("Тестовое напряжение · АКИП"),
                                    QStringLiteral("brpStimulusInstrument"), stimulusVoltageValue);
        stimulusVoltageValue->setObjectName(QStringLiteral("brpStimulusVoltage"));
        auto* stimulusFrame = stimulusVoltageValue->parentWidget();
        stimulusFrame->setToolTip(QStringLiteral("Источник тестового напряжения"));
        stimulusCurrentValue = muted(QStringLiteral("Ток: —"), stimulusFrame);
        stimulusCurrentValue->setObjectName(QStringLiteral("brpStimulusCurrent"));
        stimulusOutput = muted(QStringLiteral("Нет данных"), stimulusFrame);
        stimulusOutput->setObjectName(QStringLiteral("brpStimulusOutput"));
        auto* stimulusStatus = new QHBoxLayout;
        stimulusStatus->addWidget(stimulusCurrentValue, 1);
        stimulusStatus->addWidget(stimulusOutput);
        stimulus->addLayout(stimulusStatus);

        auto* meter = instrument(QStringLiteral("Вольтметр В7"), QStringLiteral("brpV7Instrument"), meterValue);
        meterValue->setObjectName(QStringLiteral("brpV7Latest"));
        auto* meterFrame = meterValue->parentWidget();
        maximumError = muted({}, meterFrame);
        maximumError->setObjectName(QStringLiteral("brpVoltageError"));
        voltageTolerance = muted({}, meterFrame);
        voltageTolerance->setObjectName(QStringLiteral("brpVoltageTolerance"));
        auto* meterStatus = new QHBoxLayout;
        meterStatus->addWidget(maximumError, 1);
        meterStatus->addWidget(voltageTolerance);
        meter->addLayout(meterStatus);
        for (auto* detail : {mainCurrentValue, mainOutput, stimulusCurrentValue, stimulusOutput,
                             maximumError, voltageTolerance}) {
            detail->setWordWrap(false);
            detail->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        }
        // Длинное пояснение В7 переносится внутри карточки и не увеличивает
        // минимальную ширину всего окна.
        maximumError->setWordWrap(true);
        maximumError->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        return instrumentPanel;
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
        row.status->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Preferred);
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
    QFrame* powerLimitPanel = nullptr;
    QLabel *powerLimitPhase = nullptr, *powerLimitDetail = nullptr;
    std::optional<std::pair<double, double>> voltageRange;
    QLabel* commonOverview = nullptr;
    QWidget* telemetryPanel = nullptr;
    QGridLayout* telemetryGrid = nullptr;
    HistoryPlot* telemetryHistogram = nullptr;
    QVector<TelemetryChannelDefinition> telemetryProfile;
    QVector<DiscreteIndicator*> telemetryLabels;
    QString activeTelemetryAddress;
    std::optional<QVector<TelemetryChannelReading>> displayedTelemetry;
    QString voltagePlotTitle, displayedVoltageTitle;
    QLabel *runTitle = nullptr, *runSubtitle = nullptr, *contextCaption = nullptr, *context = nullptr,
           *progressCaption = nullptr, *progressText = nullptr, *tuTitle = nullptr, *tuSerial = nullptr,
           *maximumError = nullptr, *voltageTolerance = nullptr;
    QVBoxLayout* tuRequirementLayout = nullptr;
    QVector<TuRequirementRow> tuRows;
    QVector<int> tuRowForStep;
    QStringList tuRequirementForStep;
    QVector<TuStepState> tuStepResults;
    QWidget* yasmCounters = nullptr;
    QLabel* rs485Counter = nullptr;
    QLabel* manchesterCounter = nullptr;
    HistoryPlot* plot = nullptr;
    HistoryPlot* livePlot = nullptr;
    QPushButton* showMeasurement = nullptr;
    QWidget* discreteStatus = nullptr;
    QLabel* expectedDiscrete = nullptr;
    QLabel* discreteV7 = nullptr;
    DiscreteIndicator* actualDiscrete = nullptr;
    bool liveMode = false, liveAnalog = false, liveAvailable = false;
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

void TestPage::setYasmCountersVisible(bool visible)
{
    impl_->yasmCounters->setVisible(visible);
}

void TestPage::setYasmCounterValue(bool manchester, unsigned value)
{
    auto* label = manchester ? impl_->manchesterCounter : impl_->rs485Counter;
    const auto name = manchester ? QStringLiteral("Манчестер") : QStringLiteral("RS-485");
    label->setText(QStringLiteral("%1 · %2").arg(name).arg(value));
}

void TestPage::beginRun(const tu::ScenarioRunResult& result)
{
    impl_->rs485Counter->setText(QStringLiteral("RS-485 · —"));
    impl_->manchesterCounter->setText(QStringLiteral("Манчестер · —"));
    impl_->yasmCounters->hide();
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
    impl_->activeTelemetryAddress.clear();
    impl_->telemetryHistogram->setActiveBar({});
    for (auto* indicator : impl_->telemetryLabels) if (indicator) indicator->setActive(false);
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
        const auto title = QString::fromStdString(step.title);
        const auto name = step.nodeId == "power_low" ? QStringLiteral("Нижняя граница · 24 В")
            : step.nodeId == "power_high" ? QStringLiteral("Верхняя граница · 35 В")
            : title.section(QStringLiteral(" · "), 0, 0);
        const auto rowKey = step.nodeId == "power_low" || step.nodeId == "power_high"
            ? QString::fromStdString(step.nodeId) : requirement;
        const auto existing = sectionRows.constFind(rowKey);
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
        sectionRows.insert(rowKey, index);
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
    impl_->meterValue->setText(QStringLiteral("—"));
    setVoltage({}, {}, {});
    impl_->hasCompletedVoltage = false;
    impl_->liveAvailable = impl_->liveMode = false;
    impl_->livePlot->clear();
    impl_->livePlot->hide();
    impl_->showMeasurement->hide();
}

void TestPage::setStage(int index, const QString& title, const QString& graphTitle,
                        const QString& unit, const QString& first, const QString& second,
                        bool keepPreviousVoltage, std::optional<std::pair<double, double>> voltageRange)
{
    const int previous = impl_->activeStage;
    impl_->activeStage = index;
    impl_->progressCaption->setText(QStringLiteral("%1 / %2").arg(index + 1).arg(impl_->tuRowForStep.size()));
    const auto requirement = impl_->tuRequirementForStep.value(index);
    impl_->contextCaption->setText(requirement.isEmpty()
        ? QStringLiteral("ТЕКУЩИЙ ЭТАП · ПОДГОТОВКА СТЕНДА")
        : QStringLiteral("ТЕКУЩИЙ ЭТАП · ТУ %1").arg(requirement));
    if (previous >= 0) impl_->refreshTuRow(impl_->tuRowForStep.at(previous));
    impl_->refreshTuRow(impl_->tuRowForStep.at(index));
    impl_->context->setTextFormat(Qt::PlainText);
    impl_->context->setStyleSheet(QStringLiteral("color:#a0c9bb;"));
    impl_->context->setText(title);
    const bool voltage = unit == QStringLiteral("В");
    const bool discrete = unit == QStringLiteral("бит");
    auto previousPolicy = impl_->previousVoltage->sizePolicy();
    previousPolicy.setRetainSizeWhenHidden(voltage);
    impl_->previousVoltage->setSizePolicy(previousPolicy);
    impl_->powerLimitPanel->hide();
    impl_->activeTelemetryAddress = voltage || discrete ? graphTitle : QString{};
    impl_->telemetryHistogram->setActiveBar(impl_->activeTelemetryAddress);
    for (auto* indicator : impl_->telemetryLabels)
        if (indicator)
            indicator->setActive(indicator->property("telemetryAddress").toString() == impl_->activeTelemetryAddress);
    auto plotPolicy = impl_->plot->sizePolicy();
    plotPolicy.setRetainSizeWhenHidden(false);
    impl_->plot->setSizePolicy(plotPolicy);
    impl_->plot->setVisible(!discrete && !graphTitle.isEmpty());
    impl_->liveMode = voltage || discrete;
    impl_->liveAnalog = voltage;
    impl_->liveAvailable = false;
    impl_->livePlot->setVisible(discrete);
    impl_->discreteStatus->setVisible(discrete);
    impl_->showMeasurement->setChecked(false);
    impl_->showMeasurement->hide();
    if (impl_->liveMode)
        impl_->livePlot->configure(discrete ? QStringLiteral("Напряжение В7 · последние 15 с") : title,
                                   QStringLiteral("В"), {});
    impl_->telemetryPanel->setVisible(!impl_->telemetryProfile.isEmpty());
    impl_->voltageRange = voltageRange;
    if (voltage) {
        impl_->voltagePlotTitle = title;
        impl_->plot->setToolTip(graphTitle);
    }
    keepPreviousVoltage = voltage && (keepPreviousVoltage || impl_->hasCompletedVoltage);
    impl_->previousVoltage->setVisible(keepPreviousVoltage);
    if (keepPreviousVoltage) {
        impl_->previousVoltage->setText(QStringLiteral("Предыдущий замер · %1").arg(impl_->displayedVoltageTitle));
    } else if (voltage) {
        startVoltagePlot();
    } else if (!graphTitle.isEmpty()) {
        impl_->plot->configure(graphTitle, unit, first, second);
        if (unit == QStringLiteral("бит")) impl_->plot->setFixedRange(-0.1, 1.1);
        else impl_->plot->setFixedRange(0.0, 0.0);
        if (!(previous >= 0 && previous < 3 && index < 3 && previous != index)) impl_->plot->clear();
    }
    if (!voltage) {
        impl_->hasCompletedVoltage = false;
        setVoltage({}, {}, {});
    }
}

void TestPage::setLiveTrend(const QVector<QPointF>& m16, const QVector<QPointF>& v7, double elapsed)
{
    if (!impl_->liveMode) return;
    impl_->livePlot->setTimedSeries({impl_->liveAnalog ? QStringLiteral("M16") : QString{}, m16,
        elapsed, 15.0, v7, QStringLiteral("В7")});
    impl_->liveAvailable = !m16.isEmpty() || !v7.isEmpty();
    const bool showResult = impl_->liveAnalog && impl_->hasCompletedVoltage;
    impl_->showMeasurement->setVisible(impl_->liveAvailable && showResult);
    const bool live = !impl_->liveAnalog || (impl_->liveAvailable && !impl_->showMeasurement->isChecked());
    impl_->livePlot->setVisible(live);
    impl_->plot->setVisible(impl_->liveAnalog && !live);
}

void TestPage::setDiscreteExpectation(int expected, std::optional<double> voltage)
{
    impl_->expectedDiscrete->setText(voltage
        ? QStringLiteral("Ожидается %1 · уставка %2 В").arg(expected).arg(*voltage, 0, 'f', 2)
        : QStringLiteral("Ожидается %1").arg(expected));
    impl_->discreteV7->setText(QStringLiteral("В7 · —"));
    impl_->actualDiscrete->setExpected(expected);
    TelemetryChannelReading actual;
    if (impl_->displayedTelemetry) {
        const auto& profile = impl_->telemetryProfile;
        const auto channel = std::find_if(profile.cbegin(), profile.cend(), [&](const auto& item) {
            return item.address == impl_->activeTelemetryAddress;
        });
        if (channel != profile.cend()) actual = impl_->displayedTelemetry->at(channel - profile.cbegin());
    }
    impl_->actualDiscrete->setReading(actual);
}

void TestPage::setLiveMeterReading(double value)
{
    if (impl_->liveMode && !impl_->liveAnalog) {
        const auto volts = QStringLiteral("%1 В").arg(value, 0, 'f', 3);
        impl_->meterValue->setText(volts);
        impl_->discreteV7->setText(QStringLiteral("В7 · %1").arg(volts));
    }
}

void TestPage::startVoltagePlot()
{
    impl_->hasCompletedVoltage = false;
    impl_->showMeasurement->setChecked(false);
    impl_->previousVoltage->hide();
    impl_->displayedVoltageTitle = impl_->voltagePlotTitle;
    impl_->plot->configure(impl_->voltagePlotTitle, QStringLiteral("В"),
        QStringLiteral("M16 мин."), QStringLiteral("M16 макс."));
    const auto range = impl_->voltageRange.value_or(std::pair{0.0, 0.0});
    impl_->plot->setFixedRange(range.first, range.second);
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
    const auto text = detail.startsWith(QStringLiteral("Захват M16:"))
        || detail.startsWith(QStringLiteral("Группы M16:"))
        || detail.startsWith(QStringLiteral("DEV: накопление"))
            ? QStringLiteral("Идёт измерение") : detail;
    impl_->progressText->setText(text);
    impl_->progressText->setToolTip(detail);
    impl_->confirm->setVisible(pointCanStart);
    if (impl_->pointReadyForOperator != pointCanStart) {
        impl_->pointReadyForOperator = pointCanStart;
        if (impl_->activeStage >= 0)
            impl_->refreshTuRow(impl_->tuRowForStep.at(impl_->activeStage));
    }
    if (impl_->skipButton) {
        impl_->skipButton->setEnabled(canForceOk);
        impl_->skipHotspot->setEnabled(canForceOk);
        if (!canForceOk) impl_->skipButton->hide();
    }
}

void TestPage::setPowerLimitStatus(const QString& phase, const QString& detail)
{
    impl_->powerLimitPhase->setText(phase);
    impl_->powerLimitDetail->setText(detail);
    impl_->powerLimitPanel->show();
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

void TestPage::setSeries(const QVector<double>& first, const QVector<double>& second,
                         const QVector<bool>& interruptions, const QVector<double>& groupSeconds)
{
    impl_->plot->setSeries(first, second, interruptions, groupSeconds);
}

void TestPage::setVoltageSeries(const QVector<double>& raw, const QVector<double>& averages,
                                double before, double after, std::optional<double> tolerance)
{
    impl_->hasCompletedVoltage = !raw.isEmpty();
    impl_->plot->setVoltageSeries({raw, averages, before, after, tolerance});
}

void TestPage::keepVoltageTrend(const QVector<double>& minimum, const QVector<double>& maximum,
                                   const QVector<bool>& interruptions, const QVector<double>& groupSeconds)
{
    impl_->hasCompletedVoltage = true;
    setSeries(minimum, maximum, interruptions, groupSeconds);
}

void TestPage::setTelemetryProfile(const QVector<TelemetryChannelDefinition>& channels)
{
    for (auto* label : std::as_const(impl_->telemetryLabels)) delete label;
    impl_->telemetryLabels.clear();
    impl_->telemetryProfile = channels;
    impl_->displayedTelemetry.reset();
    int discrete = 0;
    for (const auto& channel : channels) {
        DiscreteIndicator* indicator = nullptr;
        if (channel.discrete) {
            indicator = new DiscreteIndicator(channel, impl_->telemetryPanel);
            indicator->setActive(channel.address == impl_->activeTelemetryAddress);
            impl_->telemetryGrid->addWidget(indicator, discrete / 4, discrete % 4);
            ++discrete;
        }
        impl_->telemetryLabels.append(indicator);
    }
    clearTelemetrySnapshot();
}

void TestPage::setTelemetrySnapshot(const QString& summary, const QVector<TelemetryChannelReading>& readings)
{
    if (impl_->commonOverview->text() != summary) {
        impl_->commonOverview->setText(summary);
        impl_->contextCaption->setToolTip(summary);
        impl_->telemetryHistogram->setAccessibleDescription(summary);
    }
    // Presentation cache only: status text and readings are independent.
    // An identical snapshot must not rebuild the widgets or histogram.
    const auto normalized = readings.size() == impl_->telemetryProfile.size()
        ? readings : QVector<TelemetryChannelReading>(impl_->telemetryProfile.size());
    const auto equalReading = [](const auto& lhs, const auto& rhs) {
        return lhs.minimum == rhs.minimum && lhs.maximum == rhs.maximum
            && lhs.presenceWindows == rhs.presenceWindows && lhs.mean == rhs.mean
            && lhs.interrupted == rhs.interrupted && lhs.current == rhs.current;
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
        if (auto* indicator = impl_->telemetryLabels.at(i)) {
            indicator->setReading(reading);
            if (!impl_->liveAnalog && impl_->liveMode && channel.address == impl_->activeTelemetryAddress)
                impl_->actualDiscrete->setReading(reading);
        } else {
            HistoryPlot::BarValue bar{channel.name, available ? double(reading.current.value_or(*reading.maximum)) : 0.0,
                                      available, false, channel.address, {}};
            if (available && reading.mean)
                bar.statistics = HistoryPlot::BarStatistics{*reading.mean, double(*reading.minimum), double(*reading.maximum)};
            bar.interrupted = reading.interrupted;
            bars.append(std::move(bar));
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

namespace {
void presentPower(const std::optional<tu::hardware::PowerState>& state, const QString& error,
                        QLabel* voltage, QLabel* current, QLabel* output)
{
    const bool received = state.has_value() && error.isEmpty();
    const bool hasVoltage = received && std::isfinite(state->measuredVoltageV);
    const bool hasCurrent = received && std::isfinite(state->measuredCurrentA);
    voltage->setText(hasVoltage ? QStringLiteral("%1 В").arg(state->measuredVoltageV, 0, 'f', 3) : QStringLiteral("—"));
    current->setText(hasCurrent ? QStringLiteral("Ток: %1 А").arg(state->measuredCurrentA, 0, 'f', 3) : QStringLiteral("Ток: —"));
    output->setText(received
        ? (state->outputEnabled ? QStringLiteral("Выход включён") : QStringLiteral("Выход выключен"))
        : error.isEmpty() ? QStringLiteral("Нет данных") : QStringLiteral("Ошибка чтения"));
    output->setToolTip(error);

}
} // namespace

void TestPage::setMainPowerSample(const tu::hardware::PowerState& state)
{
    presentPower(state, {}, impl_->mainVoltageValue, impl_->mainCurrentValue, impl_->mainOutput);
}

void TestPage::appendPowerSample(const std::optional<tu::hardware::PowerState>& main,
                                 const std::optional<tu::hardware::PowerState>& stimulus,
                                 const QString& mainError, const QString& stimulusError)
{
    presentPower(main, mainError, impl_->mainVoltageValue, impl_->mainCurrentValue, impl_->mainOutput);
    presentPower(stimulus, stimulusError, impl_->stimulusVoltageValue, impl_->stimulusCurrentValue, impl_->stimulusOutput);
}

void TestPage::setVoltage(const QString& before, const QString& after, const QString& error,
                          const QString& source, const QString& tolerance)
{
    const auto value = !after.isEmpty() ? after : before;
    const bool previous = value.isEmpty() && impl_->meterValue->text() != QStringLiteral("—");
    if (!value.isEmpty()) impl_->meterValue->setText(value);
    impl_->maximumError->setText(previous ? QStringLiteral("Последний замер")
        : QStringLiteral("Погрешность %1").arg(error.isEmpty() ? QStringLiteral("—") : error));
    impl_->voltageTolerance->setText(previous ? QString()
        : QStringLiteral("Допуск %1").arg(tolerance.isEmpty() ? QStringLiteral("—") : tolerance));
    impl_->meterValue->setToolTip(!source.isEmpty() ? source
        : previous ? QStringLiteral("Последнее полученное показание В7")
        : value.isEmpty() ? QStringLiteral("Нет измерений В7") : QStringLiteral("Показание В7"));
}

void TestPage::appendRunEvent(const tu::RunEvent& event)
{
    impl_->journal->appendRunEvent(event);
}

void TestPage::finishRun(const tu::ScenarioRunResult& result, const QString& saveError)
{
    impl_->journal->finishRun();
    impl_->stopButton->setEnabled(false);
    impl_->runtimeBack->setEnabled(true);
    setProgress({}, false);
    impl_->tuFlow->completeRun(result, saveError);
    showFlow();
}

void TestPage::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    const int sidebarWidth = std::clamp(event->size().width() * 155 / 1000, 156, 250);
    const int titleWidth = impl_->tuTitle->fontMetrics().horizontalAdvance(impl_->tuTitle->text()) + 26;
    impl_->sidebarStack->setFixedWidth(std::max(sidebarWidth, titleWidth));
    impl_->plot->setMinimumHeight(event->size().height() < 660 ? 106 : 120);
    impl_->livePlot->setMinimumHeight(event->size().height() < 800 ? 108 : 120);
    impl_->telemetryHistogram->setFixedHeight(std::clamp(event->size().height() * 21 / 100, 130, 220));
}
