#pragma once

#include <QFutureWatcher>
#include <QWidget>

#include <memory>

#include "tu/hardware/mb2620_controller.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;

class Mb2620Panel final : public QWidget {
public:
    explicit Mb2620Panel(QWidget* parent = nullptr);
    ~Mb2620Panel() override;

private:
    struct OperationResult {
        enum class Kind { Enumerate, Open, Close, Send };
        Kind kind = Kind::Enumerate;
        bool success = false;
        QString error;
        QString description;
        QString firmware;
        QVector<tu::hardware::Mb2620DeviceInfo> devices;
        tu::hardware::Mb2620TraceRecord trace;
    };
    void enumerate();
    void toggleConnection();
    void sendOnce();
    void loadProfile();
    void saveProfile();
    void setBusy(bool busy);
    void onOperationFinished();

    std::shared_ptr<tu::hardware::Mb2620Controller> controller_;
    QFutureWatcher<OperationResult> watcher_;
    QComboBox* deviceList_ = nullptr;
    QPushButton* discoverButton_ = nullptr;
    QPushButton* connectButton_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* firmware_ = nullptr;
    QSpinBox* rtAddress_ = nullptr;
    QSpinBox* subaddress_ = nullptr;
    QComboBox* channel_ = nullptr;
    QLineEdit* profileName_ = nullptr;
    QPushButton* loadProfileButton_ = nullptr;
    QPushButton* saveProfileButton_ = nullptr;
    QLineEdit* dataWords_ = nullptr;
    QPushButton* sendButton_ = nullptr;
    QPlainTextEdit* trace_ = nullptr;
    bool connected_ = false;
    bool busy_ = false;
};
