#include "wire.h"
#include <cstdint>
#include <cstring>
#include <windows.h>

namespace {
constexpr int NotFound = static_cast<int>(0xBFFF0011U);
constexpr int IoError = static_cast<int>(0xBFFF003EU);
constexpr char Resource[] = "USB0::0x164E::0x0DAD::VIRTUAL::INSTR";
QByteArray pending;
int timeout = 1000;
}

#define VISA extern "C" __declspec(dllexport) int WINAPI
VISA viOpenDefaultRM(unsigned* session) { *session = 1; return 0; }

VISA viFindRsrc(unsigned session, const char* pattern, unsigned* list,
                unsigned* count, char* descriptor)
{
    if (session != 1 || (!std::strstr(pattern, "0x164E") && !std::strstr(pattern, "5710")))
        return NotFound;
    try {
        if (virtual_stand::exchange("V7 FIND") != "OK") return NotFound;
        *list = 2;
        *count = 1;
        std::strcpy(descriptor, Resource);
        return 0;
    } catch (...) { return IoError; }
}

VISA viOpen(unsigned session, const char* resource, unsigned, unsigned, unsigned* instrument)
{
    if (session != 1 || std::strcmp(resource, Resource)) return NotFound;
    try {
        if (virtual_stand::exchange("V7 OPEN") != "OK") return NotFound;
        *instrument = 3;
        return 0;
    } catch (...) { return IoError; }
}

VISA viClose(unsigned session)
{
    if (session != 3) return 0;
    pending.clear();
    try { return virtual_stand::exchange("V7 CLOSE") == "OK" ? 0 : IoError; }
    catch (...) { return IoError; }
}

VISA viSetAttribute(unsigned session, unsigned attribute, std::uintptr_t value)
{
    if (session != 3 || attribute != 0x3FFF001AU || value > 60000) return IoError;
    timeout = int(value);
    return 0;
}

VISA viClear(unsigned session)
{
    if (session != 3) return IoError;
    pending.clear();
    try { return virtual_stand::exchange("V7 CLEAR") == "OK" ? 0 : IoError; }
    catch (...) { return IoError; }
}

VISA viWrite(unsigned session, const unsigned char* input, unsigned length, unsigned* written)
{
    if (session != 3) return IoError;
    pending = QByteArray(reinterpret_cast<const char*>(input), length).trimmed();
    *written = length;
    return 0;
}

VISA viRead(unsigned session, unsigned char* output, unsigned capacity, unsigned* received)
{
    if (session != 3 || pending.isEmpty()) return IoError;
    try {
        auto result = virtual_stand::exchange("V7 " + pending, timeout);
        pending.clear();
        if (result.startsWith("ERR ") || result.size() + 1 > capacity) return IoError;
        result.append('\n');
        std::memcpy(output, result.constData(), result.size());
        *received = unsigned(result.size());
        return 0;
    } catch (...) { return IoError; }
}
