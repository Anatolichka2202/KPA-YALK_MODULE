#include "mb2620_panel.h"

#include <QComboBox>
#include <QDateTime>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QStringList>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <utility>

namespace {

QString formatWords(const QVector<quint16>& words)
{
    QStringList values;
    values.reserve(words.size());
    for (const auto word : words)
        values.push_back(QStringLiteral("%1").arg(word, 4, 16, QLatin1Char('0')).toUpper());
    return values.join(QLatin1Char(' '));
}

bool parseWords(const QString& text, QVector<quint16>* words, QString* error)
{
    if (!words) return false;
    words->clear();
    const auto tokens = text.split(QRegularExpression(QStringLiteral("[\\s,;]+")),
                                   Qt::SkipEmptyParts);
    if (tokens.isEmpty()) {
        if (error) *error = QStringLiteral("Введите хотя бы одно 16-битное слово в HEX.");
        return false;
    }
    if (tokens.size() > 32) {
        if (error) *error = QStringLiteral("В одном сообщении допускается не более 32 слов.");
        return false;
    }
    for (const auto& token : tokens) {
        auto valueText = token.trimmed();
        if (valueText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
            valueText.remove(0, 2);
        bool ok = false;
        const auto value = valueText.toUInt(&ok, 16);
        if (!ok || value > 0xFFFFu) {
            if (error) *error = QStringLiteral("Некорректное HEX-слово: %1").arg(token);
            return false;
        }
        words->push_back(static_cast<quint16>(value));
    }
    if (error) error->clear();
    return true;
}

} // namespace

Mb2620Panel::Mb2620Panel(QWidget* parent)
    : QWidget(parent), controller_(std::make_shared<tu::hardware::Mb2620Controller>())
{
    setObjectName(QStringLiteral("brpMb2620Panel"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(7);

    auto* heading = new QLabel(QStringLiteral("MB26.20 · контроллер шины 1553B (КШ)"), this);
    QFont headingFont = heading->font();
    headingFont.setBold(true);
    heading->setFont(headingFont);
    root->addWidget(heading);

    auto* deviceRow = new QHBoxLayout;
    deviceList_ = new QComboBox(this);
    deviceList_->setObjectName(QStringLiteral("brpMb2620DeviceList"));
    deviceList_->setMinimumContentsLength(18);
    discoverButton_ = new QPushButton(QStringLiteral("Найти"), this);
    discoverButton_->setObjectName(QStringLiteral("brpMb2620Discover"));
    connectButton_ = new QPushButton(QStringLiteral("Подключить"), this);
    connectButton_->setObjectName(QStringLiteral("brpMb2620Connect"));
    deviceRow->addWidget(deviceList_, 1);
    deviceRow->addWidget(discoverButton_);
    deviceRow->addWidget(connectButton_);
    root->addLayout(deviceRow);

    status_ = new QLabel(QStringLiteral("Устройство не подключено. RTL2 5.6 / FTDI D2XX требуется на Windows x64."), this);
    status_->setWordWrap(true);
    status_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status_->setObjectName(QStringLiteral("brpMb2620Status"));
    root->addWidget(status_);

    firmware_ = new QLabel(QStringLiteral("Микропрограмма: не считана"), this);
    firmware_->setObjectName(QStringLiteral("brpMb2620Firmware"));
    root->addWidget(firmware_);

    auto* requestBox = new QGroupBox(QStringLiteral("Однократная команда КШ → ОУ"), this);
    auto* form = new QFormLayout(requestBox);
    rtAddress_ = new QSpinBox(requestBox);
    rtAddress_->setRange(0, 30);
    rtAddress_->setValue(1);
    rtAddress_->setObjectName(QStringLiteral("brpMb2620RtAddress"));
    subaddress_ = new QSpinBox(requestBox);
    subaddress_->setRange(1, 30);
    subaddress_->setValue(1);
    subaddress_->setObjectName(QStringLiteral("brpMb2620Subaddress"));
    channel_ = new QComboBox(requestBox);
    channel_->addItems({QStringLiteral("Канал A"), QStringLiteral("Канал B")});
    channel_->setObjectName(QStringLiteral("brpMb2620Channel"));
    gapUs_ = new QSpinBox(requestBox);
    gapUs_->setRange(200, 65535);
    gapUs_->setValue(200);
    gapUs_->setSuffix(QStringLiteral(" мкс"));
    gapUs_->setObjectName(QStringLiteral("brpMb2620MessageGap"));
    dataWords_ = new QLineEdit(requestBox);
    dataWords_->setObjectName(QStringLiteral("brpMb2620DataWords"));
    dataWords_->setPlaceholderText(QStringLiteral("HEX: 0001 1234 ABCD"));
    dataWords_->setToolTip(QStringLiteral("От 1 до 32 слов по 16 бит; разделители — пробел, запятая или точка с запятой."));
    form->addRow(QStringLiteral("Адрес ОУ (RT)"), rtAddress_);
    form->addRow(QStringLiteral("Подадрес (SA)"), subaddress_);
    form->addRow(QStringLiteral("Канал"), channel_);
    form->addRow(QStringLiteral("Интервал"), gapUs_);
    form->addRow(QStringLiteral("Слова данных"), dataWords_);
    sendButton_ = new QPushButton(QStringLiteral("Передать одно сообщение"), requestBox);
    sendButton_->setObjectName(QStringLiteral("brpMb2620SendOnce"));
    sendButton_->setProperty("accent", true);
    form->addRow(sendButton_);
    root->addWidget(requestBox);

    auto* notice = new QLabel(QStringLiteral(
        "Автоповтор отключён. Адрес ОУ, подадрес и формат DATA пока задаются вручную; "
        "передача не запускается автоматически при подключении."), this);
    notice->setWordWrap(true);
    notice->setProperty("muted", true);
    root->addWidget(notice);

    trace_ = new QPlainTextEdit(this);
    trace_->setObjectName(QStringLiteral("brpMb2620Trace"));
    trace_->setReadOnly(true);
    trace_->setMaximumBlockCount(200);
    trace_->setMinimumHeight(130);
    trace_->setPlaceholderText(QStringLiteral("Здесь появится трасса команд и результатов MB26.20."));
    root->addWidget(trace_);

    QObject::connect(discoverButton_, &QPushButton::clicked, this, [this] { enumerate(); });
    QObject::connect(connectButton_, &QPushButton::clicked, this, [this] { toggleConnection(); });
    QObject::connect(sendButton_, &QPushButton::clicked, this, [this] { sendOnce(); });
    QObject::connect(&watcher_, &QFutureWatcher<OperationResult>::finished,
                     this, [this] { onOperationFinished(); });
    setBusy(false);
}

Mb2620Panel::~Mb2620Panel()
{
    if (watcher_.isRunning())
        watcher_.waitForFinished();
    if (controller_)
        controller_->close();
}

void Mb2620Panel::setBusy(bool busy)
{
    busy_ = busy;
    discoverButton_->setEnabled(!busy && !connected_);
    deviceList_->setEnabled(!busy && !connected_);
    connectButton_->setEnabled(!busy);
    connectButton_->setText(connected_ ? QStringLiteral("Отключить") : QStringLiteral("Подключить"));
    sendButton_->setEnabled(!busy && connected_);
    rtAddress_->setEnabled(!busy && connected_);
    subaddress_->setEnabled(!busy && connected_);
    channel_->setEnabled(!busy && connected_);
    gapUs_->setEnabled(!busy && connected_);
    dataWords_->setEnabled(!busy && connected_);
}

void Mb2620Panel::enumerate()
{
    if (busy_ || connected_) return;
    setBusy(true);
    status_->setText(QStringLiteral("Поиск MB26.20 через RTL2…"));
    const auto controller = controller_;
    watcher_.setFuture(QtConcurrent::run([controller] {
        OperationResult result;
        result.kind = OperationResult::Kind::Enumerate;
        result.success = controller->enumerateDevices(&result.devices, &result.error);
        return result;
    }));
}

void Mb2620Panel::toggleConnection()
{
    if (busy_) return;
    if (connected_) {
        setBusy(true);
        status_->setText(QStringLiteral("Отключение MB26.20…"));
        const auto controller = controller_;
        watcher_.setFuture(QtConcurrent::run([controller] {
            OperationResult result;
            result.kind = OperationResult::Kind::Close;
            controller->close();
            result.success = true;
            return result;
        }));
        return;
    }

    if (deviceList_->currentIndex() < 0) {
        status_->setText(QStringLiteral("Сначала найдите и выберите MB26.20."));
        return;
    }
    const int index = deviceList_->currentData(Qt::UserRole).toInt();
    setBusy(true);
    status_->setText(QStringLiteral("Открытие MB26.20 и конфигурирование КШ…"));
    const auto controller = controller_;
    watcher_.setFuture(QtConcurrent::run([controller, index] {
        OperationResult result;
        result.kind = OperationResult::Kind::Open;
        result.success = controller->open(index, &result.error);
        if (result.success) {
            result.description = controller->deviceDescription();
            result.firmware = controller->firmwareVersion();
        }
        return result;
    }));
}

void Mb2620Panel::sendOnce()
{
    if (busy_ || !connected_) return;
    tu::hardware::Mb2620MessageRequest request;
    request.remoteTerminal = rtAddress_->value();
    request.subaddress = subaddress_->value();
    request.channelA = channel_->currentIndex() == 0;
    request.messageGapUs = gapUs_->value();
    QString parseError;
    if (!parseWords(dataWords_->text(), &request.dataWords, &parseError)) {
        status_->setText(parseError);
        return;
    }
    if (!tu::hardware::Mb2620Controller::isValidRequest(request, &parseError)) {
        status_->setText(parseError);
        return;
    }
    const auto confirmation = QMessageBox::question(
        this, QStringLiteral("Подтверждение передачи MB26.20"),
        QStringLiteral("Передать одно сообщение MIL-STD-1553B?\\n\\n"
                       "ОУ: %1\\nПодадрес: %2\\nКанал: %3\\nСлова: %4\\n"
                       "Интервал: %5 мкс\\n\\nАвтоповтор выключен.")
            .arg(request.remoteTerminal).arg(request.subaddress)
            .arg(request.channelA ? QStringLiteral("A") : QStringLiteral("B"))
            .arg(formatWords(request.dataWords)).arg(request.messageGapUs),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (confirmation != QMessageBox::Yes)
        return;

    setBusy(true);
    status_->setText(QStringLiteral("MB26.20 выполняет однократный обмен…"));
    const auto controller = controller_;
    watcher_.setFuture(QtConcurrent::run([controller, request] {
        OperationResult result;
        result.kind = OperationResult::Kind::Send;
        result.success = controller->sendOnce(request, &result.trace, 1500, &result.error);
        return result;
    }));
}

void Mb2620Panel::onOperationFinished()
{
    const auto result = watcher_.result();
    setBusy(false);

    switch (result.kind) {
    case OperationResult::Kind::Enumerate: {
        deviceList_->clear();
        for (const auto& device : result.devices) {
            const QString serial = device.serialNumber.isEmpty()
                ? QStringLiteral("серийный номер недоступен") : device.serialNumber;
            QString label = QStringLiteral("%1 · #%2 · %3")
                .arg(device.boardName).arg(device.index).arg(serial);
            if (device.busy) label += QStringLiteral(" · занято");
            if (!device.supportsBusController) label += QStringLiteral(" · без КШ");
            deviceList_->addItem(label, device.index);
            const int itemIndex = deviceList_->count() - 1;
            if (device.busy || !device.supportsBusController) {
                if (auto* model = qobject_cast<QStandardItemModel*>(deviceList_->model()))
                    if (auto* item = model->item(itemIndex)) item->setEnabled(false);
            }
        }
        if (!result.success) {
            status_->setText(result.error);
        } else if (result.devices.isEmpty()) {
            status_->setText(QStringLiteral("MB26.20 не найден. Проверьте USB, драйвер FTDI и доступность устройства."));
        } else {
            status_->setText(QStringLiteral("Найдено MB26.20: %1. Выберите устройство и подключитесь.")
                                 .arg(result.devices.size()));
        }
        break;
    }
    case OperationResult::Kind::Open:
        connected_ = result.success;
        setBusy(false);
        if (connected_) {
            status_->setText(QStringLiteral("Подключено: %1 · режим КШ").arg(result.description));
            firmware_->setText(QStringLiteral("Регистр версии USB-микропрограммы: %1").arg(result.firmware));
            trace_->appendPlainText(QStringLiteral("[%1] OPEN · %2 · FW=%3")
                .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
                     result.description, result.firmware));
        } else {
            status_->setText(result.error);
        }
        break;
    case OperationResult::Kind::Close:
        connected_ = false;
        setBusy(false);
        firmware_->setText(QStringLiteral("Микропрограмма: не считана"));
        status_->setText(QStringLiteral("MB26.20 отключён; ресурсы RTL2 освобождены."));
        trace_->appendPlainText(QStringLiteral("[%1] CLOSE")
            .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs)));
        break;
    case OperationResult::Kind::Send: {
        const auto& t = result.trace;
        const auto stamp = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
        QString line = QStringLiteral("[%1] BC→RT RT=%2 SA=%3 CH=%4 DATA[%5]=%6")
            .arg(stamp).arg(rtAddress_->value()).arg(subaddress_->value())
            .arg(channel_->currentIndex() == 0 ? QStringLiteral("A") : QStringLiteral("B"))
            .arg(t.transmittedWords.size()).arg(formatWords(t.transmittedWords));
        if (t.completed) {
            line += QStringLiteral(" · BSW=0x%1 · RT-STATUS=0x%2 · TT=0x%3")
                .arg(t.blockStatusWord, 4, 16, QLatin1Char('0'))
                .arg(t.remoteTerminalStatusWord, 4, 16, QLatin1Char('0'))
                .arg(t.timeTag, 4, 16, QLatin1Char('0')).toUpper();
        }
        trace_->appendPlainText(line);
        trace_->appendPlainText(result.success
            ? QStringLiteral("    PASS · %1").arg(t.resultText)
            : QStringLiteral("    FAIL · %1").arg(result.error));
        status_->setText(result.success ? QStringLiteral("Передача завершена; ответ ОУ получен.")
                                        : result.error);
        break;
    }
    }
}
