#include "wire.h"
#include <windows.h>
#include "Lusbapi.h"
#include <cstring>

namespace {
bool command(const QByteArray& text) noexcept
{
    try { return virtual_stand::exchange("ADC " + text) == "OK"; }
    catch (...) { return false; }
}

class Module final : public ILE2010
{
public:
    BOOL WINAPI OpenLDevice(WORD slot) override
    {
        opened = command("OPEN " + QByteArray::number(slot));
        return opened;
    }
    BOOL WINAPI CloseLDevice() override
    {
        if (!opened) return FALSE;
        opened = false;
        return command("CLOSE");
    }
    BOOL WINAPI ReleaseLInstance() override { delete this; return TRUE; }
    HANDLE WINAPI GetModuleHandle() override { return opened ? this : nullptr; }
    BOOL WINAPI LOAD_MODULE(const char*) override { return opened && command("LOAD"); }
    BOOL WINAPI GET_MODULE_DESCRIPTION(MODULE_DESCRIPTION_E2010* description) override
    {
        *description = {};
        return opened && command("DESCRIPTION");
    }
    BOOL WINAPI GET_ADC_PARS(ADC_PARS_E2010* parameters) override
    {
        *parameters = {};
        return opened && command("GET");
    }
    BOOL WINAPI SET_ADC_PARS(ADC_PARS_E2010* parameters) override
    {
        return opened && command("SET " + QByteArray::number(parameters->ChannelsQuantity)
            + ' ' + QByteArray::number(parameters->ControlTable[0])
            + ' ' + QByteArray::number(parameters->AdcRate));
    }
    BOOL WINAPI STOP_ADC() override { return opened && command("STOP"); }
    BOOL WINAPI START_ADC() override { return FALSE; }
    BOOL WINAPI ReadData(IO_REQUEST_LUSBAPI*) override { return FALSE; }
    BOOL WINAPI GetModuleName(char*) override { return FALSE; }
    BOOL WINAPI GetUsbSpeed(BYTE*) override { return FALSE; }
    BOOL WINAPI LowPowerMode(BOOL) override { return FALSE; }
    BOOL WINAPI GetLastErrorInfo(LAST_ERROR_INFO_LUSBAPI*) override { return FALSE; }
    BOOL WINAPI TEST_MODULE(WORD) override { return FALSE; }
    BOOL WINAPI GET_DATA_STATE(DATA_STATE_E2010*) override { return FALSE; }
    BOOL WINAPI DAC_SAMPLE(SHORT*, WORD) override { return FALSE; }
    BOOL WINAPI ENABLE_TTL_OUT(BOOL) override { return FALSE; }
    BOOL WINAPI TTL_IN(WORD*) override { return FALSE; }
    BOOL WINAPI TTL_OUT(WORD) override { return FALSE; }
    BOOL WINAPI ENABLE_FLASH_WRITE(BOOL) override { return FALSE; }
    BOOL WINAPI READ_FLASH_ARRAY(USER_FLASH_E2010*) override { return FALSE; }
    BOOL WINAPI WRITE_FLASH_ARRAY(USER_FLASH_E2010*) override { return FALSE; }
    BOOL WINAPI SAVE_MODULE_DESCRIPTION(MODULE_DESCRIPTION_E2010*) override { return FALSE; }
private:
    bool opened = false;
};
}

extern "C" __declspec(dllexport) DWORD WINAPI GetDllVersion()
{
    return CURRENT_VERSION_LUSBAPI;
}

extern "C" __declspec(dllexport) LPVOID WINAPI CreateLInstance(const char* name)
{
    return name && std::strcmp(name, "e2010") == 0 ? static_cast<ILE2010*>(new Module) : nullptr;
}
