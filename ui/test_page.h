#pragma once

#include "model/run_types.h"
#include "hardware/akip1160.h"

#include <QVector>
#include <QWidget>

#include <memory>
#include <optional>

class TuFlowWidget;

// Адреса для отображения берутся из проверенного активного профиля.
struct TelemetryChannelDefinition {
    QString address;
    QString name;
    bool discrete = false;
};
struct TelemetryChannelReading {
    std::optional<unsigned> minimum;
    std::optional<unsigned> maximum;
    std::optional<int> presenceWindows;
    std::optional<double> mean;
    bool interrupted = false;
    std::optional<unsigned> current;
};

class TestPage final : public QWidget
{
    Q_OBJECT

public:
    explicit TestPage(QWidget* parent = nullptr);
    ~TestPage() override;

    TuFlowWidget* flow() const;
    QWidget* manualPage() const;
    void showFlow();
    void setYasmCountersVisible(bool visible);
    void setYasmCounterValue(bool manchester, unsigned value);
    void beginRun(const tu::ScenarioRunResult& result);
    void setStage(int index, const QString& title, const QString& graphTitle,
                  const QString& unit = {}, const QString& first = {}, const QString& second = {},
                  bool keepPreviousVoltage = false,
                  std::optional<std::pair<double, double>> voltageRange = std::nullopt);
    void startVoltagePlot();
    void setLiveTrend(const QVector<QPointF>& m16, const QVector<QPointF>& v7, double elapsed);
    void setLiveMeterReading(double value);
    void setDiscreteExpectation(int expected, std::optional<double> voltage);
    void setStageResult(int index, const tu::StepRunResult& result);
    void setProgress(const QString& detail, bool pointCanStart, bool canForceOk = false);
    void setPowerLimitStatus(const QString& phase, const QString& detail);
    void setPointActionText(const QString& text);
    void setRetryAvailable(bool available, bool allowContinue = true);
    void setBbPrSignalAvailable(bool available);
    void setSeries(const QVector<double>& first, const QVector<double>& second = {},
                   const QVector<bool>& interruptions = {}, const QVector<double>& groupSeconds = {});
    void setVoltageSeries(const QVector<double>& raw, const QVector<double>& averages,
                          double before, double after, std::optional<double> tolerance);
    void keepVoltageTrend(const QVector<double>& minimum, const QVector<double>& maximum,
                          const QVector<bool>& interruptions, const QVector<double>& groupSeconds);
    void setBoardTime(const QString& text);
    void setTelemetryProfile(const QVector<TelemetryChannelDefinition>& channels);
    void setTelemetrySnapshot(const QString& summary, const QVector<TelemetryChannelReading>& readings);
    void clearTelemetrySnapshot();
    void setVoltage(const QString& before, const QString& after, const QString& error, const QString& source = {}, const QString& tolerance = {});
    void setMainPowerSample(const tu::hardware::PowerState& state);
    void appendPowerSample(const std::optional<tu::hardware::PowerState>& main,
                          const std::optional<tu::hardware::PowerState>& stimulus,
                          const QString& mainError = {}, const QString& stimulusError = {});
    void appendRunEvent(const tu::RunEvent& event);
    void finishRun(const tu::ScenarioRunResult& result, const QString& saveError = {});

signals:
    void stopRequested();
    void skipCurrentStepRequested(); // Ctrl+Shift+Q задаёт итоговый вердикт после измерения.
    void retryStageRequested();
    void continueStageRequested();
    void bbPrSignalRequested();
    void pointReady();

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
