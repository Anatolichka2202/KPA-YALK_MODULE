#include "e2010_sample_source.h"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace orbita::stand {
namespace {

int integerValue(const std::map<std::string, std::string>& configuration,
                 const std::string& key, int fallback)
{
    const auto iterator = configuration.find(key);
    if (iterator == configuration.end()) return fallback;
    return std::stoi(iterator->second);
}

double doubleValue(const std::map<std::string, std::string>& configuration,
                   const std::string& key, double fallback)
{
    const auto iterator = configuration.find(key);
    if (iterator == configuration.end()) return fallback;
    return std::stod(iterator->second);
}

std::size_t sizeValue(const std::map<std::string, std::string>& configuration,
                      const std::string& key, std::size_t fallback)
{
    const auto iterator = configuration.find(key);
    if (iterator == configuration.end()) return fallback;
    return static_cast<std::size_t>(std::stoull(iterator->second));
}

} // namespace

E2010SampleSource::E2010SampleSource(std::map<std::string, std::string> configuration)
    : configuration_(std::move(configuration))
{
    slot_ = integerValue(configuration_, "slot", 0);
    channel_ = integerValue(configuration_, "channel", 0);
    sampleRateKHz_ = doubleValue(configuration_, "sample_rate_khz", 10000.0);
    bufferWords_ = sizeValue(configuration_, "buffer_words", 1024u * 1024u);

    if (slot_ < 0) throw std::invalid_argument("E2010 slot must be non-negative");
    if (channel_ < 0 || channel_ >= 4) {
        throw std::invalid_argument("E2010 channel must be in range 0..3");
    }
    if (sampleRateKHz_ <= 0.0) {
        throw std::invalid_argument("E2010 sample_rate_khz must be positive");
    }
    if (bufferWords_ == 0) {
        throw std::invalid_argument("E2010 buffer_words must be positive");
    }
}

E2010SampleSource::~E2010SampleSource()
{
    close();
}

void E2010SampleSource::setSamplesCallback(SamplesCallback callback)
{
    samplesCallback_ = std::move(callback);
}

void E2010SampleSource::setErrorCallback(ErrorCallback callback)
{
    errorCallback_ = std::move(callback);
}

void E2010SampleSource::notifyError(const std::string& message) noexcept
{
    try {
        if (errorCallback_) errorCallback_(message);
    } catch (...) {
        // Уведомление об ошибке оборудования не должно завершать поток захвата исключением.
    }
}

#ifdef _WIN32

bool E2010SampleSource::configureHardware()
{
    if (!module_) return false;

    ADC_PARS_E2010 parameters{};
    module_->GET_ADC_PARS(&parameters);

    if (!module_->GET_MODULE_DESCRIPTION(&moduleDescription_)) {
        notifyError("E2010: GET_MODULE_DESCRIPTION failed");
        return false;
    }

    for (int range = 0; range < ADC_INPUT_RANGES_QUANTITY_E2010; ++range) {
        for (int channel = 0; channel < ADC_CHANNELS_QUANTITY_E2010; ++channel) {
            const int index = channel + range * ADC_CHANNELS_QUANTITY_E2010;
            parameters.AdcOffsetCoefs[range][channel] =
                moduleDescription_.Adc.OffsetCalibration[index];
            parameters.AdcScaleCoefs[range][channel] =
                moduleDescription_.Adc.ScaleCalibration[index];
        }
    }

    parameters.IsAdcCorrectionEnabled = TRUE;
    parameters.SynchroPars.StartSource = INT_ADC_START_E2010;
    parameters.SynchroPars.SynhroSource = INT_ADC_CLOCK_E2010;
    parameters.OverloadMode = CLIPPING_OVERLOAD_E2010;
    parameters.ChannelsQuantity = 1;
    parameters.ControlTable[0] = channel_;
    parameters.AdcRate = sampleRateKHz_;
    parameters.InterKadrDelay = 0.0;
    parameters.InputRange[0] = ADC_INPUT_RANGE_3000mV_E2010;
    parameters.InputSwitch[0] = ADC_INPUT_SIGNAL_E2010;
    parameters.SynchroPars.StartDelay = 0;
    parameters.SynchroPars.StopAfterNKadrs = 0;
    parameters.SynchroPars.SynchroAdMode = NO_ANALOG_SYNCHRO_E2010;
    parameters.SynchroPars.SynchroAdChannel = 0;
    parameters.SynchroPars.SynchroAdPorog = 0;
    parameters.SynchroPars.IsBlockDataMarkerEnabled = 0;

    if (!module_->SET_ADC_PARS(&parameters)) {
        notifyError("E2010: SET_ADC_PARS failed");
        return false;
    }

    adcParams_ = parameters;
    for (auto& buffer : buffers_) buffer.resize(bufferWords_);
    module_->STOP_ADC();
    return true;
}

void E2010SampleSource::releaseHardware() noexcept
{
    if (module_) {
        module_->STOP_ADC();
        module_->CloseLDevice();
        module_->ReleaseLInstance();
        module_ = nullptr;
    }
    moduleHandle_ = nullptr;
    createInstance_ = nullptr;
    getDllVersion_ = nullptr;
    if (lusbapiDll_) {
        FreeLibrary(lusbapiDll_);
        lusbapiDll_ = nullptr;
    }
}

void E2010SampleSource::closeIoEvents() noexcept
{
    for (auto& overlap : overlap_) {
        if (overlap.hEvent) CloseHandle(overlap.hEvent);
        overlap.hEvent = nullptr;
    }
    if (stopEvent_) CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
}

bool E2010SampleSource::open()
{
    if (open_.load()) return true;

    lusbapiDll_ = LoadLibraryA("Lusbapi64.dll");
    if (!lusbapiDll_) {
        notifyError("E2010: failed to load Lusbapi64.dll");
        return false;
    }

    getDllVersion_ = reinterpret_cast<GetDllVersionFn>(
        GetProcAddress(lusbapiDll_, "GetDllVersion"));
    createInstance_ = reinterpret_cast<CreateInstanceFn>(
        GetProcAddress(lusbapiDll_, "CreateLInstance"));
    if (!getDllVersion_ || !createInstance_) {
        notifyError("E2010: required Lusbapi functions are missing");
        releaseHardware();
        return false;
    }

    if (getDllVersion_() != CURRENT_VERSION_LUSBAPI) {
        notifyError("E2010: incompatible Lusbapi64.dll version");
        releaseHardware();
        return false;
    }

    module_ = createInstance_("e2010");
    if (!module_) {
        notifyError("E2010: CreateLInstance failed");
        releaseHardware();
        return false;
    }

    if (!module_->OpenLDevice(slot_)) {
        notifyError("E2010: OpenLDevice failed for slot " + std::to_string(slot_));
        releaseHardware();
        return false;
    }

    moduleHandle_ = module_->GetModuleHandle();
    if (!moduleHandle_) {
        notifyError("E2010: GetModuleHandle failed");
        releaseHardware();
        return false;
    }

    if (!module_->LOAD_MODULE(nullptr)) {
        notifyError("E2010: LOAD_MODULE failed");
        releaseHardware();
        return false;
    }

    if (!configureHardware()) {
        releaseHardware();
        return false;
    }

    open_ = true;
    return true;
}

bool E2010SampleSource::submitRead(std::size_t index)
{
    auto& overlap = overlap_[index];
    const HANDLE event = overlap.hEvent;
    ZeroMemory(&overlap, sizeof(overlap));
    overlap.hEvent = event;
    ResetEvent(event);
    requests_[index].NumberOfWordsToPass = static_cast<DWORD>(bufferWords_);
    requests_[index].NumberOfWordsPassed = 0;
    if (!module_->ReadData(&requests_[index])) return false;
    pending_[index] = true;
    return true;
}

void E2010SampleSource::stopAndDrainIo() noexcept
{
    if (!module_) return;
    // Отменяем незавершённые запросы и ждём их завершения до закрытия событий.
    for (std::size_t i = 0; i < requestCount_; ++i) {
        if (pending_[i]) CancelIoEx(moduleHandle_, &overlap_[i]);
    }
    module_->STOP_ADC();
    for (std::size_t i = 0; i < requestCount_; ++i) {
        if (!pending_[i]) continue;
        DWORD transferred = 0;
        GetOverlappedResult(moduleHandle_, &overlap_[i], &transferred, TRUE);
        pending_[i] = false;
    }
}

bool E2010SampleSource::start()
{
    if (running_.load()) return true;
    if (!open() || !module_) return false;

    if (readerThread_.joinable()) readerThread_.join();
    closeIoEvents();
    stopEvent_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        notifyError("E2010: cannot create stop event");
        return false;
    }

    for (std::size_t index = 0; index < requestCount_; ++index) {
        ZeroMemory(&overlap_[index], sizeof(OVERLAPPED));
        overlap_[index].hEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        if (!overlap_[index].hEvent) {
            notifyError("E2010: cannot create I/O event");
            closeIoEvents();
            return false;
        }

        requests_[index].Buffer = buffers_[index].data();
        requests_[index].NumberOfWordsToPass = static_cast<DWORD>(bufferWords_);
        requests_[index].NumberOfWordsPassed = 0;
        requests_[index].Overlapped = &overlap_[index];
        requests_[index].TimeOut =
            static_cast<DWORD>(static_cast<double>(bufferWords_) / adcParams_.AdcRate) + 1000u;
    }

    // Очередь запросов в ядре Windows готова до запуска АЦП.
    for (std::size_t index = 0; index < requestCount_; ++index) {
        if (!submitRead(index)) {
            notifyError("E2010: initial ReadData failed");
            stopAndDrainIo();
            closeIoEvents();
            return false;
        }
    }

    if (!module_->START_ADC()) {
        notifyError("E2010: START_ADC failed");
        stopAndDrainIo();
        closeIoEvents();
        return false;
    }

    stopRequested_ = false;
    running_ = true;
    try {
        readerThread_ = std::thread(&E2010SampleSource::readerLoop, this);
    } catch (...) {
        running_ = false;
        stopAndDrainIo();
        closeIoEvents();
        notifyError("E2010: cannot start reader thread");
        return false;
    }
    return true;
}

void E2010SampleSource::stop() noexcept
{
    // Поток чтения может сбросить running_ самостоятельно при ошибке ввода-вывода.
    // Ресурсы освобождаются и в этом случае.
    // Подаём сигнал остановки, ждём поток и закрываем дескрипторы событий.
    running_ = false;
    stopRequested_ = true;
    if (stopEvent_) SetEvent(stopEvent_);
    if (readerThread_.joinable()) readerThread_.join();
    if (module_) module_->STOP_ADC();
    closeIoEvents();
}

void E2010SampleSource::close() noexcept
{
    stop();
    releaseHardware();
    open_ = false;
}

void E2010SampleSource::readerLoop()
{
    using Clock = std::chrono::steady_clock;
    auto nextStateCheck = Clock::now() + std::chrono::seconds(1);
    std::size_t index = 0;

    try {
        while (!stopRequested_.load()) {
            HANDLE waitObjects[2] = {stopEvent_, overlap_[index].hEvent};
            const DWORD waitResult = WaitForMultipleObjects(
                2, waitObjects, FALSE, requests_[index].TimeOut);

            if (waitResult == WAIT_OBJECT_0) break;
            if (waitResult == WAIT_TIMEOUT) {
                // TimeOut не завершает асинхронный запрос. Не переиспользуем OVERLAPPED.
                notifyError("E2010: data wait timeout");
                break;
            }
            if (waitResult != WAIT_OBJECT_0 + 1) {
                notifyError("E2010: WaitForMultipleObjects failed");
                break;
            }

            DWORD bytesTransferred = 0;
            if (!GetOverlappedResult(moduleHandle_, &overlap_[index], &bytesTransferred, FALSE)) {
                notifyError("E2010: GetOverlappedResult failed, code="
                            + std::to_string(GetLastError()));
                break;
            }
            pending_[index] = false;

            if (bytesTransferred % sizeof(int16_t) != 0
                || bytesTransferred / sizeof(int16_t) != requests_[index].NumberOfWordsToPass
                || bytesTransferred / sizeof(int16_t) > buffers_[index].size()) {
                notifyError("E2010: incomplete or invalid ADC read");
                break;
            }

            const auto words = static_cast<std::size_t>(bytesTransferred / sizeof(int16_t));
            const auto* begin = buffers_[index].data();
            std::vector<int16_t> samples(begin, begin + words);

            // Сначала возвращаем освободившийся буфер драйверу, потом передаём данные.
            if (!submitRead(index)) {
                notifyError("E2010: ReadData failed");
                break;
            }
            index = (index + 1) % requestCount_;

            if (Clock::now() >= nextStateCheck) {
                DATA_STATE_E2010 state{};
                if (!module_->GET_DATA_STATE(&state)) {
                    notifyError("E2010: GET_DATA_STATE failed");
                    break;
                }
                if (state.BufferOverrun & (1u << BUFFER_OVERRUN_E2010)) {
                    notifyError("E2010: ADC buffer overrun, samples lost; FIFO max="
                                + std::to_string(state.MaxOfBufferFillingPercent) + "%");
                    break;
                }
                nextStateCheck = Clock::now() + std::chrono::seconds(1);
            }

            if (samplesCallback_) samplesCallback_(std::move(samples));
        }
    } catch (const std::exception& error) {
        notifyError(std::string("E2010: reader exception: ") + error.what());
    } catch (...) {
        notifyError("E2010: reader exception");
    }

    stopAndDrainIo();
    running_ = false;
}

#else

bool E2010SampleSource::open()
{
    notifyError("E2010 sample source is available only on Windows");
    return false;
}

bool E2010SampleSource::start()
{
    notifyError("E2010 sample source is available only on Windows");
    return false;
}

void E2010SampleSource::stop() noexcept
{
    running_ = false;
    if (readerThread_.joinable()) readerThread_.join();
}

void E2010SampleSource::close() noexcept
{
    stop();
    open_ = false;
}

void E2010SampleSource::readerLoop()
{
}

#endif

std::unique_ptr<ISampleSource> createE2010SampleSource(
    const std::map<std::string, std::string>& configuration)
{
    return std::make_unique<E2010SampleSource>(configuration);
}

} // namespace orbita::stand
