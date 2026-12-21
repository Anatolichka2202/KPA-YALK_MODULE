#pragma once

#include <QHash>
#include <QStringList>
#include <QWidget>
#include <QVector>

#include "model/run_types.h"

class QLabel;
class QComboBox;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTableWidget;

#if BRP_ENABLE_MANUAL_TESTS
struct EngineeringTestChoice {
    QString address;
    QString name;
    int group = 0;
};
#endif

class TuFlowWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit TuFlowWidget(QWidget* parent = nullptr);

    void setScenarioAvailable(bool available, const QString& detail = {});
    void beginStandCheck(const QString& serial, const QStringList& requiredEquipment);
    void setEquipmentStatus(const QString& code, bool ready, const QString& detail = {});
    void setCurrentPreparationOperation(const QString& operation);
    void completeRun(const tu::ScenarioRunResult& result, const QString& saveError = {});
    void resetToSelection();
    void setRs485Selection(bool visible, const QString& defaultPort = {});
    void setRs485Port(const QString& port);
    QString rs485Port() const;
    bool voltageAverageEnabled() const;
    bool powerLimitsSelected() const;
    bool yasmCounterSelected() const;
    int testScope() const; // 0: весь БРП, 3/4: ячейка, -1: выбранные проверки.
    QStringList selectedTestAddresses() const;
#if BRP_ENABLE_MANUAL_TESTS
    void setEngineeringTestChoices(const QVector<EngineeringTestChoice>& choices);
#endif

signals:
    void manualRequested();
    void rs485PortChanged(const QString& port);
    void readinessRequested(const QString& serial);
    void startRequested(const QString& serial);

private:
    QString selectedSerial() const;
    void updateSelectionAvailability();
    void updateReadiness();
    void showReady();
    void showNotReady(const QString& detail);
    void showOperatorEntry();
    void showReport();
    void populateReportRows(const tu::ScenarioRunResult& result);

    QStackedWidget* pages_ = nullptr;
    QWidget* selectionPage_ = nullptr;
    QWidget* readinessPage_ = nullptr;
    QWidget* operatorPage_ = nullptr;
    QWidget* reportPage_ = nullptr;
    QComboBox* rs485_ = nullptr;
    QComboBox* runMode_ = nullptr;
#if BRP_ENABLE_MANUAL_TESTS
    QComboBox* voltageMethod_ = nullptr;
    QComboBox* testScope_ = nullptr;
    QPushButton* editTestScope_ = nullptr;
    QVector<EngineeringTestChoice> engineeringChoices_;
    QStringList selectedAddresses_;
    void editEngineeringTestSelection();
#endif
    QLabel* rs485Label_ = nullptr;
    QLineEdit* manualSerial_ = nullptr;
    QPushButton* check_ = nullptr;
    QLabel* scenarioState_ = nullptr;
    QLabel* serialTitle_ = nullptr;
    QLabel* readinessState_ = nullptr;
    QProgressBar* readinessProgress_ = nullptr;
    QProgressBar* isdResetProgress_ = nullptr;
    QLabel* readinessProgressDetail_ = nullptr;
    QLabel* failureDetail_ = nullptr;
    QPushButton* start_ = nullptr;
    QPushButton* retry_ = nullptr;
    QPushButton* back_ = nullptr;
    QLineEdit* completionOperator_ = nullptr;
    QWidget* operatorControls_ = nullptr;
    QPushButton* completionBack_ = nullptr;
    QComboBox* reportConditions_ = nullptr;
    QPushButton* buildReport_ = nullptr;
    QLabel* reportError_ = nullptr;
    QLabel* completionVerdict_ = nullptr;
    QLabel* completionCause_ = nullptr;
    QPushButton* completionOpenTxt_ = nullptr;
    QLabel* completionErrorValues_ = nullptr;
    QLabel* reportSerial_ = nullptr;
    QLabel* reportOperator_ = nullptr;
    QLabel* reportDate_ = nullptr;
    QLabel* reportVerdict_ = nullptr;
    QLabel* reportPaths_ = nullptr;
    QTableWidget* reportTable_ = nullptr;
    QPushButton* openReport_ = nullptr;

    QString activeSerial_;
    QString activeOperator_;
    QString finalVerdict_;
    QString finalReportPaths_;
    QString reportPath_;
    tu::ScenarioRunResult result_;
    QStringList requiredEquipment_;
    QHash<QString, int> equipmentState_; // -1 checking/unknown, 0 failed, 1 ready
    QHash<QString, QString> equipmentDetail_;
    QString currentPreparationOperation_;
    bool scenarioAvailable_ = true;
    bool isReady_ = false;
    bool isNotReady_ = false;
};
