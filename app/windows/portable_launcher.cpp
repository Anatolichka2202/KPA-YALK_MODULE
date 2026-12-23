#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace {
namespace fs = std::filesystem;

class Handle {
public:
    explicit Handle(HANDLE handle) : handle_(handle) {}
    ~Handle() { if (handle_ != INVALID_HANDLE_VALUE && handle_) CloseHandle(handle_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

std::string readFile(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot read " + path.u8string());
    std::string contents{std::istreambuf_iterator<char>(file), {}};
    if (file.bad()) throw std::runtime_error("Cannot read " + path.u8string());
    return contents;
}

// Маркер обновления содержит только имя каталога, одно и то же для запуска и отката.
fs::path selectedRuntime(const fs::path& package)
{
    const auto marker = package / L".brp-active";
    if (!fs::exists(marker)) return package / L"runtime";
    std::ifstream file(marker, std::ios::binary);
    std::string active;
    if (!std::getline(file, active) || active.size() > 32)
        throw std::runtime_error("Invalid BRP update state");
    if (active == "runtime") return package / L"runtime";
    if (active.size() != 32 || !std::all_of(active.begin(), active.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }))
        throw std::runtime_error("Invalid BRP runtime identifier");
    return package / L".brp-versions" / active;
}

void copyProfile(const fs::path& from, const fs::path& to)
{
    auto temporary = to;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    fs::create_directories(to.parent_path());
    fs::copy_file(from, temporary, fs::copy_options::overwrite_existing);
    if (!MoveFileExW(temporary.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw std::runtime_error("Cannot save " + to.u8string());
    }
}

void startRecovery(const fs::path& package)
{
    const auto updater = package / L"runtime" / L"brp_update.exe";
    std::wstring command = L"\"" + updater.wstring() + L"\" repair --package \"" + package.wstring()
        + L"\" --resume " + BRP_PORTABLE_EXE;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(updater.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, package.c_str(), &startup, &process))
        throw std::runtime_error("Cannot start recovery. Run runtime/brp_update.exe repair.");
    const Handle helper(process.hProcess);
    const Handle thread(process.hThread);
}

void checkStableInBackground(const fs::path& package, const fs::path& storage, DWORD application)
{
    const auto feeds = storage / L".brp" / L"feeds.json";
    if (!fs::exists(feeds)) return;
    const auto updater = package / L"runtime" / L"brp_update.exe";
    std::wstring command = L"\"" + updater.wstring() + L"\" notify --package \"" + package.wstring()
        + L"\" --feeds \"" + feeds.wstring() + L"\" --channel stable --after-pid " + std::to_wstring(application);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(updater.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, package.c_str(), &startup, &process)) {
        const Handle helper(process.hProcess);
        const Handle thread(process.hThread);
    }
}

int run(const wchar_t* arguments)
{
    std::wstring module(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    if (!length || length == module.size()) throw std::runtime_error("Cannot locate BRP launcher");
    module.resize(length);
    const auto package = fs::path(module).parent_path();
    const auto installation = package / L".brp-installed";
    const bool installed = fs::exists(installation);
    const auto storageRoot = installed ? fs::u8path(readFile(installation)) : package;
    if (installed && (!storageRoot.is_absolute() || !fs::is_directory(storageRoot / L"data")))
        throw std::runtime_error("Cannot locate BRP user data");
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const Handle lock(CreateFileW((storageRoot / L".brp-lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                                  0, &inheritable, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (lock.get() == INVALID_HANDLE_VALUE)
        throw std::runtime_error("The BRP package is in use or its folder is read-only.");
    if (fs::exists(package / L".brp-launcher-txn")) {
        startRecovery(package);
        return 0;
    }
    const auto runtime = selectedRuntime(package);
    const auto exe = runtime / BRP_PORTABLE_EXE;
    const auto profile = package / L"data" / L"stand_brp.yaml";
    const auto working = runtime / L"data" / L"stand_brp.yaml";
    const bool legacy = !installed && runtime == package / L"runtime";
    std::string initial;
    if (legacy) {
        if (fs::exists(profile)) copyProfile(profile, working);
        initial = readFile(working);
    }
    // Отчёты всех версий остаются в прежнем каталоге поставки.
    if (installed) {
        const auto activeData = runtime == package / L"runtime" ? storageRoot
            : storageRoot / L".brp-versions" / runtime.filename();
        if (!SetEnvironmentVariableW(L"BRP_DATA_ROOT", activeData.c_str()) ||
            !SetEnvironmentVariableW(L"TU_REPORT_DIR", (storageRoot / L"reports").c_str()))
            throw std::runtime_error("Cannot configure BRP user data");
    } else if (!GetEnvironmentVariableW(L"TU_REPORT_DIR", nullptr, 0) && !fs::exists(L"C:/Orbita")) {
        SetEnvironmentVariableW(L"TU_REPORT_DIR", (package / L"runtime" / L"reports").c_str());
    }
    if (!SetEnvironmentVariableW(L"BRP_LOCK_HANDLE",
            std::to_wstring(reinterpret_cast<std::uintptr_t>(lock.get())).c_str()))
        throw std::runtime_error("Cannot prepare BRP package lock");
    std::wstring command = L"\"" + exe.wstring() + L"\"";
    if (*arguments) command += std::wstring(L" ") + arguments;
    // Приложение удерживает блокировку и при аварийном завершении запускателя.
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<char> storage(attributeBytes);
    auto attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes))
        throw std::runtime_error("Cannot prepare BRP process attributes");
    std::unique_ptr<std::remove_pointer_t<PPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)>
        attributeList(attributes, DeleteProcThreadAttributeList);
    HANDLE inherited = lock.get();
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited,
                                   sizeof(inherited), nullptr, nullptr))
        throw std::runtime_error("Cannot pass the BRP package lock");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                        nullptr, runtime.c_str(), &startup.StartupInfo, &process))
        throw std::runtime_error("Cannot start " + exe.u8string() + " (" + std::to_string(GetLastError()) + ")");
    const Handle application(process.hProcess);
    const Handle thread(process.hThread);
    checkStableInBackground(package, storageRoot, process.dwProcessId);
    DWORD code = 1;
    if (WaitForSingleObject(application.get(), INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(application.get(), &code))
        throw std::runtime_error("Cannot obtain BRP exit status");
    if (code == 0xc0000135) throw std::runtime_error("Windows could not find a BRP runtime library.");
    if (legacy && readFile(working) != initial) {
        if (!fs::exists(profile) || readFile(profile) == initial) copyProfile(working, profile);
        else MessageBoxW(nullptr, working.c_str(), L"Изменённый профиль БРП сохранён здесь",
                         MB_OK | MB_ICONINFORMATION);
    }
    return static_cast<int>(code);
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, wchar_t* arguments, int)
{
    try {
        return run(arguments);
    } catch (const std::exception& error) {
        std::wstring message(std::char_traits<char>::length(error.what()) + 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, message.data(), static_cast<int>(message.size()));
        MessageBoxW(nullptr, message.c_str(), L"БРП · запуск приложения", MB_OK | MB_ICONERROR);
        return 1;
    }
}
