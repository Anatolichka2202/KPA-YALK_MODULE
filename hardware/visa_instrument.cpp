#include "hardware/visa_instrument.h"

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace tu::hardware {

#ifdef _WIN32
namespace {
// В7 использует общий драйвер VISA. Параллельные сеансы отклоняются,
// чтобы запрос другого прибора не задерживал выполнение операции.
std::mutex visaSessionMutex;
}
#endif

struct VisaInstrument::Impl
{
    explicit Impl(VisaConfig value) : config(std::move(value))
    {
#ifdef _WIN32
        if (!sessionLock.owns_lock())
            throw std::runtime_error("VISA: прибор занят другим сеансом КПА");
        open();
#else
        throw std::runtime_error("VISA доступен только на Windows");
#endif
    }

    ~Impl()
    {
#ifdef _WIN32
        close();
#endif
    }

    VisaConfig config;
    std::string resource;

#ifdef _WIN32
    std::unique_lock<std::mutex> sessionLock{visaSessionMutex, std::try_to_lock};
    using ViStatus = std::int32_t;
    using ViSession = std::uint32_t;
    using ViFindList = std::uint32_t;
    using ViUInt32 = std::uint32_t;
    using ViAttr = std::uint32_t;
    using ViAttrState = std::uintptr_t;
    using OpenDefaultRmFn = ViStatus(WINAPI*)(ViSession*);
    using FindRsrcFn = ViStatus(WINAPI*)(ViSession, const char*, ViFindList*, ViUInt32*, char*);
    using OpenFn = ViStatus(WINAPI*)(ViSession, const char*, ViUInt32, ViUInt32, ViSession*);
    using CloseFn = ViStatus(WINAPI*)(ViSession);
    using ClearFn = ViStatus(WINAPI*)(ViSession);
    using SetAttributeFn = ViStatus(WINAPI*)(ViSession, ViAttr, ViAttrState);
    using WriteFn = ViStatus(WINAPI*)(ViSession, const unsigned char*, ViUInt32, ViUInt32*);
    using ReadFn = ViStatus(WINAPI*)(ViSession, unsigned char*, ViUInt32, ViUInt32*);

    static constexpr ViAttr TimeoutAttribute = 0x3FFF001AU;
    static constexpr ViStatus ResourceNotFound = static_cast<ViStatus>(0xBFFF0011U);

    HMODULE library = nullptr;
    ViSession resourceManager = 0;
    ViSession instrument = 0;
    OpenDefaultRmFn viOpenDefaultRM = nullptr;
    OpenFn viOpen = nullptr;
    CloseFn viClose = nullptr;
    SetAttributeFn viSetAttribute = nullptr;
    WriteFn viWrite = nullptr;
    ReadFn viRead = nullptr;

    template <typename F> F load(const char* name)
    {
        const auto address = GetProcAddress(library, name);
        if (!address) throw std::runtime_error(std::string("VISA function missing: ") + name);
        return reinterpret_cast<F>(address);
    }

    static void ok(ViStatus status, const char* operation)
    {
        if (status < 0) throw std::runtime_error(std::string(operation)
            + " failed, VISA status " + std::to_string(status));
    }

    void open()
    {
        if (config.exactResource.empty() && config.resources.empty())
            throw std::invalid_argument("VISA resource list is empty");
#ifdef BRP_VIRTUAL_STAND
        library = LoadLibraryExW(L"brp_virtual_visa.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
#else
        library = LoadLibraryExW(L"visa64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) library = LoadLibraryExW(L"visa32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#endif
        if (!library) throw std::runtime_error("NI-VISA runtime DLL не найден в System32");
        try {
            viOpenDefaultRM = load<OpenDefaultRmFn>("viOpenDefaultRM");
            viOpen = load<OpenFn>("viOpen");
            viClose = load<CloseFn>("viClose");
            viSetAttribute = load<SetAttributeFn>("viSetAttribute");
            viWrite = load<WriteFn>("viWrite");
            viRead = load<ReadFn>("viRead");
            ok(viOpenDefaultRM(&resourceManager), "viOpenDefaultRM");

            // Повтор открывает тот же ресурс напрямую. Список поиска нужен
            // только при первичном обнаружении прибора по маскам профиля.
            auto address = config.exactResource;
            if (address.empty()) {
                const auto viFindRsrc = load<FindRsrcFn>("viFindRsrc");
                for (const auto& expression : config.resources) {
                    if (expression.empty()) continue;
                    char descriptor[256]{};
                    ViUInt32 count = 0;
                    ViFindList findList = 0;
                    const auto status = viFindRsrc(resourceManager, expression.c_str(),
                        &findList, &count, descriptor);
                    if (status >= 0 && findList) ok(viClose(findList), "viClose(findList)");
                    if (status == ResourceNotFound) continue;
                    ok(status, "viFindRsrc");
                    if (count && descriptor[0]) {
                        address = descriptor;
                        break;
                    }
                }
            }
            if (address.empty()) throw std::runtime_error("VISA прибор не найден");
            ok(viOpen(resourceManager, address.c_str(), 0, 0, &instrument), "viOpen");
            ok(viSetAttribute(instrument, TimeoutAttribute, config.timeoutMilliseconds),
               "viSetAttribute(VI_ATTR_TMO_VALUE)");
            resource = std::move(address);
        } catch (...) {
            close();
            throw;
        }
    }

    void close() noexcept
    {
        if (viClose) {
            if (instrument) viClose(instrument);
            if (resourceManager) viClose(resourceManager);
        }
        instrument = resourceManager = 0;
        if (library) FreeLibrary(library);
        library = nullptr;
        viClose = nullptr;
    }

    void write(const std::string& command)
    {
        if (!instrument) throw std::runtime_error("VISA сессия закрыта");
        ViUInt32 written = 0;
        ok(viWrite(instrument, reinterpret_cast<const unsigned char*>(command.data()),
                   static_cast<ViUInt32>(command.size()), &written), "viWrite");
        if (written != command.size()) throw std::runtime_error("VISA записал неполную команду");
    }

    std::string query(const std::string& command, unsigned delayMilliseconds)
    {
        write(command);
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMilliseconds));
        std::vector<std::uint8_t> buffer(1024);
        ViUInt32 received = 0;
        ok(viRead(instrument, buffer.data(), static_cast<ViUInt32>(buffer.size()), &received), "viRead");
        if (!received) throw std::runtime_error("VISA прибор вернул пустой ответ");
        if (received >= buffer.size()) throw std::runtime_error("VISA ответ переполнил буфер");
        return {reinterpret_cast<const char*>(buffer.data()), received};
    }
#endif
};

VisaInstrument::VisaInstrument(VisaConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
VisaInstrument::~VisaInstrument() = default;

void VisaInstrument::write(const std::string& command)
{
#ifdef _WIN32
    impl_->write(command);
#else
    (void)command;
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

std::string VisaInstrument::query(const std::string& command, unsigned delayMilliseconds)
{
#ifdef _WIN32
    return impl_->query(command, delayMilliseconds);
#else
    (void)command; (void)delayMilliseconds;
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

void VisaInstrument::clear()
{
#ifdef _WIN32
    if (!impl_->instrument) throw std::runtime_error("VISA сессия закрыта");
    // Не требуем viClear на обычном пути, только при восстановлении.
    Impl::ok(impl_->load<Impl::ClearFn>("viClear")(impl_->instrument), "viClear");
#else
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

void VisaInstrument::reconnect()
{
#ifdef _WIN32
    // После сбоя открытия сохраняется адрес для следующей попытки.
    impl_->config.exactResource = impl_->resource;
    impl_->close();
    impl_->open();
#else
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

const std::string& VisaInstrument::resourceName() const { return impl_->resource; }

} // namespace tu::hardware
