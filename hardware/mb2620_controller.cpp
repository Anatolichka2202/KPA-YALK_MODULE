#include "tu/hardware/mb2620_controller.h"

#include <QDeadlineTimer>
#include <QScopeGuard>
#include <QThread>
#include <vector>

#include <algorithm>
#include <mutex>
#include <utility>

#ifdef BRP_WITH_RTL2
#include "rtl2_bridge/rtl2_abi.h"
#endif

namespace tu::hardware {

namespace {
bool sameSerial(const QString& deviceSerial, const QString& expected)
{
    if (deviceSerial == expected) return true;
    // ПУРУМК может хранить числовой серийный номер без нулей слева.
    const auto numericSerial = [](const QString& value) {
        return !value.isEmpty() && std::all_of(value.cbegin(), value.cend(), [](QChar digit) {
            return digit >= u'0' && digit <= u'9';
        });
    };
    if (!numericSerial(deviceSerial) || !numericSerial(expected)) return false;
    bool deviceOk = false, expectedOk = false;
    const auto device = deviceSerial.toULongLong(&deviceOk);
    const auto configured = expected.toULongLong(&expectedOk);
    return deviceOk && expectedOk && device == configured;
}
}

#ifdef BRP_WITH_RTL2
namespace {
std::atomic_bool rtl2InUse{false};
}
#endif

struct Mb2620Controller::Impl {
    mutable std::mutex mutex;
    bool runtimeStarted = false;
    bool cacheActivated = false;
    bool autoUpdateEnabled = false;
    bool cacheInterrupted = false;
    int deviceIndex = -1;
    QString description;
    QString firmware;

#ifdef BRP_WITH_RTL2
    msp_DEVHANDLE device = msp_NOHANDLE;

    bool ensureRuntime(QString* error)
    {
        if (runtimeStarted) return true;
        if (brp_rtl2_abi_v1() != rtl2Layout()) {
            if (error) *error = QStringLiteral("Несовместимый ABI моста RTL2. Проверьте версию SDK и DLL.");
            return false;
        }
        if (rtl2InUse.exchange(true)) {
            if (error) *error = QStringLiteral("RTL2 занят другим сеансом М2620 в приложении.");
            return false;
        }
        const auto result = msp_Startup();
        if (result != msp_NOERROR) {
            rtl2InUse.store(false);
            if (error) *error = QStringLiteral("RTL2 msp_Startup(): ошибка %1.").arg(result);
            return false;
        }
        runtimeStarted = true;
        return true;
    }

    void releaseRuntime()
    {
        if (!runtimeStarted) return;
        msp_Cleanup();
        runtimeStarted = false;
        rtl2InUse.store(false);
    }
#endif
};

Mb2620Controller::Mb2620Controller() : impl_(std::make_unique<Impl>()) {}

Mb2620Controller::~Mb2620Controller()
{
    close();
}

bool Mb2620Controller::isValidRequest(const Mb2620MessageRequest& request, QString* reason)
{
    auto reject = [reason](const QString& text) {
        if (reason) *reason = text;
        return false;
    };
    if (request.remoteTerminal < 0 || request.remoteTerminal > 30)
        return reject(QStringLiteral("Адрес ОУ должен быть в диапазоне 0–30; 31 зарезервирован для broadcast."));
    if (request.subaddress < 1 || request.subaddress > 30)
        return reject(QStringLiteral("Подадрес должен быть в диапазоне 1–30; 0 и 31 используются для mode code."));
    if (request.dataWords.isEmpty() || request.dataWords.size() > 32)
        return reject(QStringLiteral("Для BC→RT требуется от 1 до 32 слов данных."));
    if (reason) reason->clear();
    return true;
}

bool Mb2620Controller::enumerateDevices(QVector<Mb2620DeviceInfo>* devices, QString* error)
{
    if (!devices) {
        if (error) *error = QStringLiteral("Не задан список устройств.");
        return false;
    }
    devices->clear();

#ifndef BRP_WITH_RTL2
    if (error) *error = QStringLiteral(
        "Поддержка RTL2 не включена в сборку. На Windows задайте BRP_ENABLE_MB2620=ON, RTL2_ROOT и RTL2_BRIDGE_DIR.");
    return false;
#else
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->ensureRuntime(error)) return false;
    const auto release = qScopeGuard([this] {
        if (!impl_->device) impl_->releaseRuntime();
    });

    const int count = msp_GetNumberOfDevices();
    if (count < 0) {
        if (error) *error = QStringLiteral("RTL2 msp_GetNumberOfDevices(): ошибка %1.")
                                .arg(msp_GetLastError());
        return false;
    }

    for (int i = 0; i < count; ++i) {
        msp_DeviceInfoEx info{};
        const auto result = msp_GetDeviceInfoEx(i, &info);
        if (result != msp_NOERROR)
            continue;
        if (info.BoardTypeId != msp_BOARD_MB2620 || info.BusType != msp_Bus_USB
            || info.LType != mspLT_PLM_BU)
            continue;

        Mb2620DeviceInfo item;
        item.index = i;
        item.boardName = info.BoardTypeName
            ? QString::fromLocal8Bit(info.BoardTypeName) : QStringLiteral("MB26.20");
        item.serialNumber = info.SerialNumber
            ? QString::fromWCharArray(info.SerialNumber) : QString{};
        item.busName = QStringLiteral("USB / FTDI");
        item.busy = info.Busy != 0;
        item.supportsBusController = (info.ModesMask & msp_MODE_BC) != 0;
        devices->push_back(std::move(item));
    }

    if (error) error->clear();
    return true;
#endif
}

bool Mb2620Controller::open(int deviceIndex, QString* error)
{
    return openDevice(deviceIndex, {}, error);
}

bool Mb2620Controller::openSerial(const QString& serial, QString* error)
{
    QVector<Mb2620DeviceInfo> devices;
    if (!enumerateDevices(&devices, error)) return false;
    const auto matches = [&serial](const Mb2620DeviceInfo& device) {
        return sameSerial(device.serialNumber, serial) && device.supportsBusController;
    };
    if (serial.isEmpty() || std::count_if(devices.cbegin(), devices.cend(), matches) != 1) {
        if (error) *error = QStringLiteral("USB М2620 с SN %1 и режимом КШ не найден однозначно.").arg(serial);
        return false;
    }
    return openDevice(std::find_if(devices.cbegin(), devices.cend(), matches)->index, serial, error);
}

bool Mb2620Controller::openDevice(int deviceIndex, const QString& serial, QString* error)
{
#ifndef BRP_WITH_RTL2
    Q_UNUSED(deviceIndex);
    Q_UNUSED(serial);
    if (error) *error = QStringLiteral(
        "Поддержка RTL2 не включена в сборку. На Windows задайте BRP_ENABLE_MB2620=ON, RTL2_ROOT и RTL2_BRIDGE_DIR.");
    return false;
#else
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->device) {
        if (error) *error = QStringLiteral("MB26.20 уже открыт.");
        return false;
    }
    if (!impl_->ensureRuntime(error)) return false;
    const auto release = qScopeGuard([this] {
        if (!impl_->device) impl_->releaseRuntime();
    });

    msp_DeviceInfoEx info{};
    auto result = msp_GetDeviceInfoEx(deviceIndex, &info);
    if (result != msp_NOERROR || info.BoardTypeId != msp_BOARD_MB2620
        || info.BusType != msp_Bus_USB || info.LType != mspLT_PLM_BU
        || (info.ModesMask & msp_MODE_BC) == 0
        || (!serial.isEmpty() && (!info.SerialNumber || !sameSerial(QString::fromWCharArray(info.SerialNumber), serial)))) {
        if (error) *error = QStringLiteral("Выбранное устройство не подтверждено как MB26.20 USB с режимом КШ.");
        return false;
    }
    if (info.Busy) {
        if (error) *error = QStringLiteral("MB26.20 занят другим приложением.");
        return false;
    }

    impl_->device = msp_Open(deviceIndex);
    if (!impl_->device) {
        if (error) *error = QStringLiteral("Не удалось открыть MB26.20: RTL2 error %1.")
                                .arg(msp_GetLastError());
        return false;
    }
    impl_->deviceIndex = deviceIndex;
    auto releaseOpenedDevice = [&] {
        if (impl_->autoUpdateEnabled) {
            cash_AutoUpdateOff(impl_->device);
            impl_->autoUpdateEnabled = false;
        }
        if (impl_->cacheInterrupted) {
            cash_CashWorkResumption(impl_->device);
            impl_->cacheInterrupted = false;
        }
        if (impl_->device) {
            msp_Reset(impl_->device);
            if (impl_->cacheActivated) cash_WriteLatch(impl_->device);
        }
        if (impl_->cacheActivated) {
            cash_ReleaseDeviceCash(impl_->device);
            impl_->cacheActivated = false;
        }
        if (impl_->device) {
            msp_Close(impl_->device);
            impl_->device = msp_NOHANDLE;
        }
        impl_->deviceIndex = -1;
        impl_->description.clear();
        impl_->firmware.clear();
    };
    impl_->description = QStringLiteral("%1 · USB · устройство #%2")
        .arg(info.BoardTypeName ? QString::fromLocal8Bit(info.BoardTypeName) : QStringLiteral("MB26.20"))
        .arg(deviceIndex);

    const auto firmwareWord = msp_ReadReg(impl_->device, mspRR_EXTERNAL_USB_FIRMWARE_VERSION);
    impl_->firmware = QStringLiteral("0x%1").arg(firmwareWord, 4, 16, QLatin1Char('0')).toUpper();

    result = cash_ActivateDeviceCash(impl_->device);
    if (result != msp_NOERROR) {
        if (error) *error = QStringLiteral("cash_ActivateDeviceCash(): RTL2 error %1.").arg(result);
        releaseOpenedDevice();
        return false;
    }
    impl_->cacheActivated = true;

    static const msp_FLAGID bcFlags[] = {
        mspF_ENHANCED_MODE,
        mspF_256WORD_BOUNDARY_DISABLE,
        mspF_MESSAGE_GAP_TIMER_ENABLED,
        mspF_INTERNAL_TRIGGER_ENABLED,
        mspF_EXPANDED_BC_CONTROL_WORD,
        0
    };
    result = msp_Configure(impl_->device, msp_MODE_BC + msp_MODE_ENHANCED, bcFlags, nullptr);
    if (result != msp_NOERROR) {
        if (error) *error = QStringLiteral("msp_Configure(BC): RTL2 error %1.").arg(result);
        releaseOpenedDevice();
        return false;
    }
    result = cash_WriteLatch(impl_->device);
    if (result != msp_NOERROR) {
        if (error) *error = QStringLiteral("cash_WriteLatch после конфигурации: RTL2 error %1.").arg(result);
        releaseOpenedDevice();
        return false;
    }

    if (error) error->clear();
    return true;
#endif
}

bool Mb2620Controller::isOpen() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
#ifdef BRP_WITH_RTL2
    return impl_->device != msp_NOHANDLE;
#else
    return false;
#endif
}

QString Mb2620Controller::deviceDescription() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->description;
}

QString Mb2620Controller::firmwareVersion() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->firmware;
}

bool Mb2620Controller::sendOnce(const Mb2620MessageRequest& request,
                                Mb2620TraceRecord* trace,
                                int timeoutMs,
                                QString* error)
{
    QString validationError;
    if (!isValidRequest(request, &validationError)) {
        if (error) *error = validationError;
        return false;
    }
    if (!trace) {
        if (error) *error = QStringLiteral("Не задан объект трассировки.");
        return false;
    }
    if (timeoutMs < 100 || timeoutMs > 30000) {
        if (error) *error = QStringLiteral("Тайм-аут должен быть в диапазоне 100–30000 мс.");
        return false;
    }

#ifndef BRP_WITH_RTL2
    if (error) *error = QStringLiteral("Поддержка RTL2 не включена в сборку.");
    return false;
#else
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->device) {
        if (error) *error = QStringLiteral("MB26.20 не подключён.");
        return false;
    }

    msp_Message message{};
    std::vector<msp_WORD> dataWords;
    dataWords.reserve(static_cast<std::size_t>(request.dataWords.size()));
    for (const auto word : request.dataWords)
        dataWords.push_back(static_cast<msp_WORD>(word));
    const auto channel = request.channelA ? msp_BCCW_CHANNEL_A : msp_BCCW_CHANNEL_B;
    if (!msp_BCtoRT(&message, request.remoteTerminal, request.subaddress,
                    static_cast<msp_BYTE>(dataWords.size()), dataWords.data(), channel)) {
        if (error) *error = QStringLiteral("msp_BCtoRT(): неверный формат сообщения.");
        return false;
    }

    const auto messageHandle = msp_CreateMessage(impl_->device, &message);
    if (!messageHandle) {
        if (error) *error = QStringLiteral("msp_CreateMessage(): RTL2 error %1.").arg(msp_GetLastError());
        return false;
    }

    // One-shot diagnostic frame. Autorepeat is deliberately not enabled:
    // RT address/subaddress/data mapping must be verified before periodic bus traffic.
    const auto frame = msp_CreateFrame(impl_->device, 1000, 1); // 100 ms frame container.
    if (!frame) {
        msp_DestroyMessage(messageHandle);
        if (error) *error = QStringLiteral("msp_CreateFrame(): RTL2 error %1.").arg(msp_GetLastError());
        return false;
    }

    auto cleanupFrame = [&] {
        msp_DestroyFrame(frame);
        msp_DestroyMessage(messageHandle);
    };

    auto result = msp_AddMessage(frame, messageHandle,
                                 static_cast<msp_WORD>(200));
    if (result != msp_NOERROR) {
        cleanupFrame();
        if (error) *error = QStringLiteral("msp_AddMessage(): RTL2 error %1.").arg(result);
        return false;
    }
    result = msp_LoadFrame(frame, msp_STK_A);
    if (result != msp_NOERROR) {
        cleanupFrame();
        if (error) *error = QStringLiteral("msp_LoadFrame(): RTL2 error %1.").arg(result);
        return false;
    }
    result = cash_WriteLatch(impl_->device);
    if (result != msp_NOERROR) {
        cleanupFrame();
        if (error) *error = QStringLiteral("cash_WriteLatch перед запуском: RTL2 error %1.").arg(result);
        return false;
    }

    // Follow the RTL2 USB example: configure and load the frame first,
    // then start synchronized cache updates immediately before BC execution.
    if (!impl_->autoUpdateEnabled && !impl_->cacheInterrupted) {
        cash_Tune(cash_UpdateModeSync);
        result = cash_AutoUpdateOn(impl_->device);
        if (result == msp_NOERROR) {
            impl_->autoUpdateEnabled = true;
        } else if (result == msp_ERROR_UNSUPPORTED_FUNCTION) {
            result = cash_CashInterruption(impl_->device);
            if (result != msp_NOERROR) {
                cleanupFrame();
                if (error) *error = QStringLiteral(
                    "Автообновления RTL2 недоступны, а переход на прямой обмен не удался: error %1.")
                                        .arg(result);
                return false;
            }
            impl_->cacheInterrupted = true;
        } else {
            cleanupFrame();
            if (error) *error = QStringLiteral("cash_AutoUpdateOn(): RTL2 error %1.").arg(result);
            return false;
        }
    }

    result = msp_Start(impl_->device);
    if (result != msp_NOERROR) {
        cleanupFrame();
        if (error) *error = QStringLiteral("msp_Start(): RTL2 error %1.").arg(result);
        return false;
    }
    result = cash_WriteLatch(impl_->device);
    if (result != msp_NOERROR) {
        msp_Reset(impl_->device);
        cash_WriteLatch(impl_->device);
        cleanupFrame();
        if (error) *error = QStringLiteral("Не удалось передать команду START в MB26.20: RTL2 error %1.")
                                .arg(result);
        return false;
    }

    const auto deadline = QDeadlineTimer(timeoutMs);
    msp_Message received{};
    msp_ERROR retrieveResult = msp_ERROR_NO_NEXT_MESSAGE;
    while (!deadline.hasExpired()) {
        if (impl_->autoUpdateEnabled) {
            result = cash_RetrievePreparationLatch(frame);
            if (result != msp_NOERROR) {
                msp_Reset(impl_->device);
                cash_WriteLatch(impl_->device);
                cleanupFrame();
                if (error) *error = QStringLiteral("cash_RetrievePreparationLatch(): RTL2 error %1.")
                                        .arg(result);
                return false;
            }
        }

        retrieveResult = msp_RetrieveMessage(frame, msp_NEXT_MESSAGE, &received);
        if (retrieveResult == msp_NOERROR)
            break;
        if (retrieveResult != msp_ERROR_NO_NEXT_MESSAGE
            && retrieveResult != msp_ERROR_MESSAGE_IN_PROGRESS) {
            msp_Reset(impl_->device);
            cash_WriteLatch(impl_->device);
            cleanupFrame();
            if (error) *error = QStringLiteral("msp_RetrieveMessage(): RTL2 error %1.")
                                    .arg(retrieveResult);
            return false;
        }
        QThread::msleep(1);
    }

    if (retrieveResult != msp_NOERROR) {
        msp_Reset(impl_->device);
        cash_WriteLatch(impl_->device);
        cleanupFrame();
        if (error) *error = QStringLiteral("Тайм-аут ожидания завершения сообщения КШ (%1 мс).")
                                .arg(timeoutMs);
        return false;
    }

    trace->completed = (received.bsw & msp_BSW_BC_EOM) != 0;
    trace->blockStatusWord = received.bsw;
    trace->remoteTerminalStatusWord = received.StatusWord1;
    trace->timeTag = received.timetag;
    trace->transmittedWords.clear();
    for (int i = 0; i < received.dataWordCount && i < 32; ++i)
        trace->transmittedWords.push_back(received.Data[i]);

    const bool noResponse = (received.bsw & msp_BSW_BC_NO_RESPONSE_TIMEOUT) != 0;
    const bool hasError = (received.bsw & (msp_BSW_BC_ERROR_FLAG
        | msp_BSW_BC_FORMAT_ERROR | msp_BSW_BC_LOOP_TEST_FAIL
        | msp_BSW_BC_STATUS_RESPONSE_ERROR | msp_BSW_BC_WORD_COUNT_ERROR
        | msp_BSW_BC_INCORRECT_SYNC_TYPE | msp_BSW_BC_INVALID_WORD)) != 0;
    bool dataMismatch = received.dataWordCount != request.dataWords.size();
    for (int i = 0; !dataMismatch && i < request.dataWords.size(); ++i)
        dataMismatch = received.Data[i] != request.dataWords[i];
    const bool wrongStatusAddress = !noResponse
        && ((received.StatusWord1 >> 11) & 0x1F) != request.remoteTerminal;
    const bool rtRejectedOrBusy = (received.StatusWord1
        & (msp_STATUS_MESSAGE_ERROR | msp_STATUS_BUSY)) != 0;
    trace->success = trace->completed && !noResponse && !hasError
        && !dataMismatch && !wrongStatusAddress && !rtRejectedOrBusy;
    if (trace->success) {
        trace->resultText = QStringLiteral("КШ завершил сообщение; ответное слово состояния ОУ получено, запись DATA совпадает с запросом.");
    } else if (noResponse) {
        trace->resultText = QStringLiteral("ОУ не ответило на команду в установленное окно ответа.");
    } else if (hasError) {
        trace->resultText = QStringLiteral("КШ зафиксировал ошибку BSW=0x%1.")
            .arg(trace->blockStatusWord, 4, 16, QLatin1Char('0')).toUpper();
    } else if (dataMismatch) {
        trace->resultText = QStringLiteral("Полученный образ DATA не совпал с переданным запросом.");
    } else if (wrongStatusAddress) {
        trace->resultText = QStringLiteral("Адрес ОУ в ответном Status Word не совпал с адресом команды.");
    } else if (rtRejectedOrBusy) {
        trace->resultText = QStringLiteral("ОУ выставило Message Error или Busy в ответном Status Word.");
    } else {
        trace->resultText = QStringLiteral("Кадр КШ не завершился: признак EOM отсутствует.");
    }

    cleanupFrame();
    if (error) {
        if (trace->success) error->clear();
        else *error = trace->resultText;
    }
    return trace->success;
#endif
}

bool Mb2620Controller::transmitFrame(const QVector<Mb2620FrameMessage>& messages, int timeoutMs,
                                    const std::atomic_bool& stop, const std::function<void()>& started,
                                    QString* error)
{
    if (error) error->clear();
    const auto fail = [error](const QString& detail) {
        if (error) *error = detail;
        return false;
    };
#ifndef BRP_WITH_RTL2
    Q_UNUSED(messages);
    Q_UNUSED(timeoutMs);
    Q_UNUSED(stop);
    Q_UNUSED(started);
    return fail(QStringLiteral("Поддержка RTL2 не включена в сборку."));
#else
    if (messages.isEmpty() || messages.size() > 64 || timeoutMs <= 0 || timeoutMs > 30000)
        return fail(QStringLiteral("Некорректная длина кадра или время передачи М2620."));
    unsigned periodUs = 0;
    for (const auto& item : messages) {
        if (!isValidRequest(item.request, error)) return false;
        if (item.intervalUs < std::max(200, 20 * (static_cast<int>(item.request.dataWords.size()) + 2) + 24))
            return fail(QStringLiteral("Недостаточный интервал между сообщениями М2620."));
        periodUs += item.intervalUs;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (stop.load()) return true;
    if (!impl_->device) return fail(QStringLiteral("М2620 не подключён."));
    const auto frame = msp_CreateFrame(impl_->device, static_cast<msp_WORD>((periodUs + 99) / 100),
                                       static_cast<msp_WORD>(messages.size()));
    if (!frame) return fail(QStringLiteral("msp_CreateFrame(): RTL2 %1.").arg(msp_GetLastError()));
    QVector<msp_MSGHANDLE> handles;
    handles.reserve(messages.size());
    const auto cleanup = qScopeGuard([&] {
        msp_DestroyFrame(frame);
        for (const auto handle : handles) msp_DestroyMessage(handle);
    });
    const auto rtlError = [&fail](const char* operation, msp_ERROR result) {
        return fail(QStringLiteral("%1: RTL2 %2.").arg(QString::fromLatin1(operation)).arg(result));
    };
    for (const auto& item : messages) {
        const auto& request = item.request;
        msp_Message message{};
        std::vector<msp_WORD> words(request.dataWords.begin(), request.dataWords.end());
        const auto channel = request.channelA ? msp_BCCW_CHANNEL_A : msp_BCCW_CHANNEL_B;
        if (!msp_BCtoRT(&message, request.remoteTerminal, request.subaddress,
                        static_cast<msp_BYTE>(words.size()), words.data(), channel))
            return fail(QStringLiteral("RTL2 отклонил формат сообщения кадра М2620."));
        const auto handle = msp_CreateMessage(impl_->device, &message);
        if (!handle) return rtlError("msp_CreateMessage", msp_GetLastError());
        handles.append(handle);
        const auto result = msp_AddMessage(frame, handle, item.intervalUs);
        if (result != msp_NOERROR) return rtlError("msp_AddMessage", result);
    }
    auto result = msp_LoadFrame(frame, msp_STK_A | msp_AUTOREPEAT);
    if (result != msp_NOERROR) return rtlError("msp_LoadFrame", result);
    result = cash_WriteLatch(impl_->device);
    if (result != msp_NOERROR) return rtlError("cash_WriteLatch (кадр)", result);
    if (stop.load()) return true;

    const auto startCommand = msp_Start(impl_->device);
    const auto startFlush = startCommand == msp_NOERROR ? cash_WriteLatch(impl_->device) : startCommand;
    if (startFlush == msp_NOERROR) {
        started();
        const QDeadlineTimer deadline(timeoutMs);
        while (!stop.load() && !deadline.hasExpired()) QThread::msleep(10);
    }
    // Подтверждаем сброс до освобождения кадра, в том числе при ошибке START.
    result = msp_Reset(impl_->device);
    if (result != msp_NOERROR) return rtlError("msp_Reset (остановка передачи)", result);
    result = cash_WriteLatch(impl_->device);
    if (result != msp_NOERROR) return rtlError("cash_WriteLatch (остановка передачи)", result);
    return startFlush == msp_NOERROR || rtlError("START М2620", startFlush);
#endif
}

void Mb2620Controller::close() noexcept
{
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
#ifdef BRP_WITH_RTL2
    if (impl_->device) {
        if (impl_->autoUpdateEnabled) {
            cash_AutoUpdateOff(impl_->device);
            impl_->autoUpdateEnabled = false;
        }
        if (impl_->cacheInterrupted) {
            cash_CashWorkResumption(impl_->device);
            impl_->cacheInterrupted = false;
        }
        msp_Reset(impl_->device);
        if (impl_->cacheActivated)
            cash_WriteLatch(impl_->device);
        if (impl_->cacheActivated) {
            cash_ReleaseDeviceCash(impl_->device);
            impl_->cacheActivated = false;
        }
        msp_Close(impl_->device);
        impl_->device = msp_NOHANDLE;
    }
    impl_->releaseRuntime();
#endif
    impl_->deviceIndex = -1;
    impl_->description.clear();
    impl_->firmware.clear();
}

} // namespace tu::hardware
