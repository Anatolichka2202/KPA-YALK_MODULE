#include "e2010_sample_source.h"
#include "capture_freshness.h"

#include <algorithm>
#include <chrono>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace orbita::stand {
namespace {

constexpr std::size_t maximumBufferWords = 1024u * 1024u;

int integerValue(const std::map<std::string, std::string>& configuration,
                 const std::string& key, int fallback)
{
    const auto iterator = configuration.find(key);
    if (iterator == configuration.end()) return fallback;
    std::size_t parsed = 0;
    const int value = std::stoi(iterator->second, &parsed);
    if (parsed != iterator->second.size())
        throw std::invalid_argument("E2010 " + key + " must be an integer");
    return value;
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
    std::size_t parsed = 0;
    const auto value = std::stoull(iterator->second, &parsed);
    if (parsed != iterator->second.size() || value > maximumBufferWords)
        throw std::invalid_argument("E2010 buffer_words must be an integer in 1..1048576");
    return static_cast<std::size_t>(value);
}

} // namespace

E2010SampleSource::E2010SampleSource(std::map<std::string, std::string> configuration)
    : configuration_(std::move(configuration))
{
    slot_ = integerValue(configuration_, "slot", 0);
    channel_ = integerValue(configuration_, "channel", 0);
    sampleRateKHz_ = doubleValue(configuration_, "sample_rate_khz", 10000.0);
    bufferWords_ = sizeValue(configuration_, "buffer_words", maximumBufferWords);
    fifoPollMs_ = integerValue(configuration_, "fifo_poll_ms", 0);
    if (fifoPollMs_ < 0) throw std::invalid_argument("E2010 fifo_poll_ms must be non-negative");
    const auto traceCapacity = integerValue(configuration_, "timing_trace_batches", 0);
    if (traceCapacity < 0 || traceCapacity > 131072)
        throw std::invalid_argument("E2010 timing_trace_batches must be in 0..131072");
    timingTraceCapacity_ = static_cast<std::size_t>(traceCapacity);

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

SampleSourceTimingTrace E2010SampleSource::takeTimingTrace() noexcept
{
    auto trace = std::exchange(timingTrace_, {});
    if (trace.discardedBatches && !trace.batches.empty()) {
        const auto oldest = trace.discardedBatches % trace.batches.size();
        std::rotate(trace.batches.begin(), trace.batches.begin() + oldest, trace.batches.end());
    }
    return trace;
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

std::optional<std::uint64_t> E2010SampleSource::freshSampleFence() const noexcept
{
#ifdef _WIN32
    if (!running_.load()) return std::nullopt;
    return continuousCaptureFence(completedWords_.load(), bufferWords_, requestCount_);
#else
    return std::nullopt;
#endif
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
    // Lusbapi округляет размер запроса Rev.A, а нижнее ограничение
    // повышает до 256. Применяем профиль без скрытой смены размера батча.
    if (moduleDescription_.Module.Revision == REVISIONS_E2010[REVISION_A_E2010]
        && bufferWords_ % 256u != 0) {
        notifyError("E2010 Rev.A: buffer_words must be a multiple of 256");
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
    completedBuffer_.resize(bufferWords_);
    module_->STOP_ADC();
    return true;
}

void E2010SampleSource::releaseHardware() noexcept
{
    if (module_) {
        if (!module_->CloseLDevice()) recordStopError("E2010: CloseLDevice failed");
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
    if (pending_[index]) return false;
    auto& overlap = overlap_[index];
    const HANDLE event = overlap.hEvent;
    ZeroMemory(&overlap, sizeof(overlap));
    overlap.hEvent = event;
    if (!ResetEvent(event)) return false;
    requests_[index].Buffer = buffers_[index].data();
    requests_[index].NumberOfWordsToPass = static_cast<DWORD>(bufferWords_);
    requests_[index].NumberOfWordsPassed = 0;
    if (!module_->ReadData(&requests_[index])) return false;
    pending_[index] = true;
    return true;
}

void E2010SampleSource::recordStopError(const char* message) noexcept
{
    if (!stopError_) stopError_ = message;
}

void E2010SampleSource::stopAndDrainIo() noexcept
{
    if (!module_) return;
    // CancelIoEx лишь запрашивает отмену. Буфер и OVERLAPPED должны
    // оставаться живыми до завершения каждого принятого драйвером запроса.
    for (std::size_t i = 0; i < requestCount_; ++i) {
        if (pending_[i] && !CancelIoEx(moduleHandle_, &overlap_[i])
            && GetLastError() != ERROR_NOT_FOUND) {
            recordStopError("E2010: CancelIoEx failed");
        }
    }
    if (!module_->STOP_ADC()) recordStopError("E2010: STOP_ADC failed");
    for (std::size_t i = 0; i < requestCount_; ++i) {
        if (!pending_[i]) continue;
        DWORD bytesTransferred = 0;
        if (!GetOverlappedResult(moduleHandle_, &overlap_[i], &bytesTransferred, TRUE)
            && GetLastError() != ERROR_OPERATION_ABORTED) {
            recordStopError("E2010: I/O completion during stop failed");
        }
        pending_[i] = false;
    }
}

bool E2010SampleSource::start()
{
    if (running_.load()) return true;
    if (!open() || !module_) return false;

    if (readerThread_.joinable()) readerThread_.join();
    timingTrace_.batches.clear();
    timingTrace_.discardedBatches = 0;
    timingTrace_.batches.reserve(timingTraceCapacity_);
    stopError_ = nullptr;
    closeIoEvents();
    // Lusbapi 3.3, §§4.5.2–4.5.3: STOP_ADC перед новым сбором.
    if (!module_->STOP_ADC()) {
        recordStopError("E2010: STOP_ADC before start failed");
        notifyError(stopError_);
        return false;
    }
    BYTE usbSpeed = INVALID_USB_SPEED_LUSBAPI;
    std::optional<bool> usbHighSpeed;
    if (module_->GetUsbSpeed(&usbSpeed) && (usbSpeed == USB20_LUSBAPI || usbSpeed == USB11_LUSBAPI))
        usbHighSpeed = usbSpeed == USB20_LUSBAPI;
    stopEvent_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        notifyError("E2010: cannot create stop event");
        return false;
    }

    // Таймаут приложения в мс. Lusbapi использует TimeOut только
    // для синхронного ReadData, поэтому в асинхронном запросе он равен 0.
    readWaitMs_ = static_cast<DWORD>(static_cast<double>(bufferWords_) / adcParams_.AdcRate) + 1000u;
    for (std::size_t index = 0; index < requestCount_; ++index) {
        ZeroMemory(&overlap_[index], sizeof(OVERLAPPED));
        overlap_[index].hEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        if (!overlap_[index].hEvent) {
            notifyError("E2010: cannot create I/O event");
            closeIoEvents();
            return false;
        }
        requests_[index].NumberOfWordsToPass = static_cast<DWORD>(bufferWords_);
        requests_[index].NumberOfWordsPassed = 0;
        requests_[index].Overlapped = &overlap_[index];
        requests_[index].TimeOut = 0;
    }

    // Lusbapi 3.3, §4.5.6: очередь независимых запросов до START_ADC.
    for (std::size_t index = 0; index < requestCount_; ++index) {
        if (!submitRead(index)) {
            notifyError("E2010: initial ReadData failed");
            stopAndDrainIo();
            closeIoEvents();
            return false;
        }
    }
    completedWords_ = 0;
    fifoChecksRequested_ = fifoChecksDone_ = 0;
    diagnostics_.reset();
    if (!module_->START_ADC()) {
        notifyError("E2010: START_ADC failed");
        stopAndDrainIo();
        closeIoEvents();
        return false;
    }

    stopRequested_ = false;
    running_ = true;
    try {
        readerThread_ = std::thread(&E2010SampleSource::readerLoop, this, usbHighSpeed);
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
    // readerLoop завершает все I/O перед выходом.
    closeIoEvents();
}

void E2010SampleSource::close() noexcept
{
    stop();
    releaseHardware();
    open_ = false;
}

void E2010SampleSource::readerLoop(std::optional<bool> usbHighSpeed)
{
    std::size_t index = 0;
    using Clock = std::chrono::steady_clock;
    const auto origin = Clock::now();
    auto nextStateCheck = origin;
    auto lastSubmission = origin;
    const bool recordTiming = timingTraceCapacity_ != 0;
    if (recordTiming) timingTrace_.startUnixUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::chrono::microseconds longestSubmissionGap{};
    bool overrunReported = false;
    SampleSourceDiagnostics stats;
    stats.usbHighSpeed = usbHighSpeed;
    const auto usSince = [](auto start) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    };

    try {
        while (!stopRequested_.load()) {
            SampleBatchTiming timing;
            const auto waitStarted = recordTiming ? Clock::now() : origin;
            HANDLE waitObjects[2] = {stopEvent_, overlap_[index].hEvent};
            const DWORD waitResult = WaitForMultipleObjects(
                2, waitObjects, FALSE, readWaitMs_);
            if (waitResult == WAIT_OBJECT_0) break;
            if (waitResult == WAIT_TIMEOUT) {
                // Таймаут ожидания не означает завершения overlapped I/O.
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
            const auto completed = Clock::now();
            pending_[index] = false;
            if (recordTiming) {
                timing.request = static_cast<unsigned>(index);
                timing.waitUs = usSince(waitStarted);
                timing.completedUs = usSince(origin);
            }

            const auto words = static_cast<std::size_t>(bytesTransferred / sizeof(int16_t));
            // Неполный/повреждённый батч нельзя выдавать за непрерывный поток.
            if (bytesTransferred % sizeof(int16_t) != 0 || words == 0
                || words != bufferWords_ || words != requests_[index].NumberOfWordsToPass
                || words > buffers_[index].size()) {
                notifyError("E2010: incomplete or invalid ADC read");
                break;
            }

            completedWords_.fetch_add(words);
            if (stopRequested_.load()) break;
            // Завершённый запрос уже не использует буфер. Подставляем
            // запасной и снова ставим ReadData до выделения и копирования.
            buffers_[index].swap(completedBuffer_);
            const auto submitStarted = recordTiming ? Clock::now() : origin;
            stats.maxRequeueUs = (std::max)(stats.maxRequeueUs, usSince(completed));
            if (!submitRead(index)) {
                notifyError("E2010: ReadData failed");
                break;
            }
            const auto submitted = Clock::now();
            if (recordTiming) {
                timing.submitUs = usSince(submitStarted);
                timing.readGapUs = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(submitted - lastSubmission).count());
                timing.completedWords = completedWords_.load(std::memory_order_relaxed);
            }
            longestSubmissionGap = (std::max)(longestSubmissionGap,
                std::chrono::duration_cast<std::chrono::microseconds>(submitted - lastSubmission));
            lastSubmission = submitted;
            // Порядок доставки совпадает с порядком постановки запросов.
            index = (index + 1) % requestCount_;
            const auto copyStarted = recordTiming ? Clock::now() : origin;
            const auto* begin = completedBuffer_.data();
            std::vector<int16_t> samples(begin, begin + words);
            if (recordTiming) timing.copyUs = usSince(copyStarted);
            // Не выполняем запрос состояния из второго потока и не задерживаем
            // повторную постановку ReadData. Опционально, для A/B на стенде.
            const auto requestedChecks = fifoChecksRequested_.load();
            if (requestedChecks != fifoChecksDone_ || (fifoPollMs_ > 0 && Clock::now() >= nextStateCheck)) {
                DATA_STATE_E2010 state{};
                const auto pollStarted = Clock::now();
                const auto polled = module_->GET_DATA_STATE(&state);
                const auto pollUs = usSince(pollStarted);
                stats.maxFifoPollUs = (std::max)(stats.maxFifoPollUs, pollUs);
                if (!polled) {
                    notifyError("E2010: GET_DATA_STATE failed");
                    break;
                }
                ++stats.fifoPolls;
                // Lusbapi сообщает размер FIFO в отсчётах, отчёт БРП ведётся в байтах.
                const auto fifoBytes = std::uint64_t{state.CurBufferFilling} * sizeof(int16_t);
                const auto fifoMaxBytes = std::uint64_t{state.MaxOfBufferFilling} * sizeof(int16_t);
                const auto fifoCapacityBytes = std::uint64_t{state.BufferSize} * sizeof(int16_t);
                stats.fifoMaxBytes = (std::max)(stats.fifoMaxBytes, fifoMaxBytes);
                stats.fifoCapacityBytes = fifoCapacityBytes;
                const bool overrun = state.BufferOverrun & (1u << BUFFER_OVERRUN_E2010);
                if (recordTiming) {
                    timing.fifoPolled = true;
                    timing.pollUs = pollUs;
                    timing.fifoBytes = fifoBytes;
                    timing.fifoMaxBytes = fifoMaxBytes;
                    timing.fifoCapacityBytes = fifoCapacityBytes;
                    timing.fifoOverrun = overrun;
                }
                if (overrun && !overrunReported) {
                    ++stats.overruns;
                    std::ostringstream detail;
                    detail << "E2010: ADC buffer overrun; completed_words=" << completedWords_.load()
                           << "; max_read_gap_us=" << longestSubmissionGap.count()
                           << "; fifo_bytes=" << fifoBytes
                           << "; fifo_max_bytes=" << fifoMaxBytes
                           << "; fifo_capacity_bytes=" << fifoCapacityBytes;
                    notifyError(detail.str());
                }
                overrunReported = overrun;
                fifoChecksDone_ = requestedChecks;
                nextStateCheck = Clock::now() + std::chrono::milliseconds(fifoPollMs_);
            }
            if (samplesCallback_) {
                const auto callbackStarted = Clock::now();
                samplesCallback_(std::move(samples));
                timing.callbackUs = usSince(callbackStarted);
                stats.maxCallbackUs = (std::max)(stats.maxCallbackUs, timing.callbackUs);
            }
            // В потоке чтения нет файловых операций и выделения памяти для трассы.
            if (recordTiming) {
                if (timingTrace_.batches.size() < timingTraceCapacity_) timingTrace_.batches.push_back(timing);
                else timingTrace_.batches[timingTrace_.discardedBatches++ % timingTraceCapacity_] = timing;
            }
        }
    } catch (const std::exception& error) {
        notifyError(std::string("E2010: reader exception: ") + error.what());
    } catch (...) {
        notifyError("E2010: reader exception");
    }

    stats.maxReadGapUs = longestSubmissionGap.count();
    stopAndDrainIo();
    if (!stopError_) {
        // После STOP_ADC признак относится к завершённому захвату,
        // пока следующий START_ADC его не сбросил.
        DATA_STATE_E2010 state{};
        if (!module_->GET_DATA_STATE(&state)) recordStopError("E2010: final GET_DATA_STATE failed");
        else {
            ++stats.fifoPolls;
            const auto fifoMaxBytes = std::uint64_t{state.MaxOfBufferFilling} * sizeof(int16_t);
            stats.fifoMaxBytes = (std::max)(stats.fifoMaxBytes, fifoMaxBytes);
            stats.fifoCapacityBytes = std::uint64_t{state.BufferSize} * sizeof(int16_t);
            if (!overrunReported && (state.BufferOverrun & (1u << BUFFER_OVERRUN_E2010))) ++stats.overruns;
        }
    }
    diagnostics_ = stats;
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
