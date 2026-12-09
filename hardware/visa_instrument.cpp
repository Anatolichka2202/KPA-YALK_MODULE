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
// This backend is used for the stand meter. Reject overlapping sessions rather
// than blocking a safety-critical procedure behind another instrument request.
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
    ViFindList findList = 0;
    OpenDefaultRmFn viOpenDefaultRM = nullptr;
    FindRsrcFn viFindRsrc = nullptr;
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
        if (config.resources.empty()) throw std::invalid_argument("VISA resource list is empty");
        library = LoadLibraryExW(L"visa64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) library = LoadLibraryExW(L"visa32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) throw std::runtime_error("NI-VISA runtime DLL не найден в System32");
        try {
            viOpenDefaultRM = load<OpenDefaultRmFn>("viOpenDefaultRM");
            viFindRsrc = load<FindRsrcFn>("viFindRsrc");
            viOpen = load<OpenFn>("viOpen");
            viClose = load<CloseFn>("viClose");
            viSetAttribute = load<SetAttributeFn>("viSetAttribute");
            viWrite = load<WriteFn>("viWrite");
            viRead = load<ReadFn>("viRead");
            ok(viOpenDefaultRM(&resourceManager), "viOpenDefaultRM");

            char descriptor[256]{};
            for (const auto& expression : config.resources) {
                if (expression.empty()) continue;
                ViUInt32 count = 0;
                findList = 0;
                const auto status = viFindRsrc(resourceManager, expression.c_str(),
                    &findList, &count, descriptor);
                if (status == ResourceNotFound) continue;
                ok(status, "viFindRsrc");
                if (count && descriptor[0]) break;
                if (findList) { viClose(findList); findList = 0; }
                descriptor[0] = '\0';
            }
            if (!descriptor[0]) throw std::runtime_error("VISA прибор не найден");
            resource = descriptor;
            ok(viOpen(resourceManager, resource.c_str(), 0, 0, &instrument), "viOpen");
            ok(viSetAttribute(instrument, TimeoutAttribute, config.timeoutMilliseconds),
               "viSetAttribute(VI_ATTR_TMO_VALUE)");
            if (findList) { viClose(findList); findList = 0; }
        } catch (...) {
            close();
            throw;
        }
    }

    void close() noexcept
    {
        if (viClose) {
            if (instrument) viClose(instrument);
            if (findList) viClose(findList);
            if (resourceManager) viClose(resourceManager);
        }
        instrument = resourceManager = findList = 0;
        if (library) FreeLibrary(library);
        library = nullptr;
    }

    void write(const std::string& command)
    {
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
    // Не требуем viClear на обычном пути, только при восстановлении.
    Impl::ok(impl_->load<Impl::ClearFn>("viClear")(impl_->instrument), "viClear");
#else
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

void VisaInstrument::reconnect()
{
#ifdef _WIN32
    impl_->close();
    impl_->open();
#else
    throw std::runtime_error("VISA доступен только на Windows");
#endif
}

const std::string& VisaInstrument::resourceName() const { return impl_->resource; }

} // namespace tu::hardware
