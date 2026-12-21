#pragma once

#if !defined(_WIN64) || (!defined(_M_X64) && !defined(__x86_64__))
#error RTL2 bridge ABI requires Windows x64
#endif

#include <cstddef>
#include <cstdint>

#include <rtl2/access.h>
#include <rtl2/bc.h>
#include <rtl2/cash.h>
#include <rtl2/config.h>
#include <rtl2/errors.h>

extern "C" std::uint64_t brp_rtl2_abi_v1() noexcept;

namespace tu::hardware {

constexpr std::uint64_t rtl2Layout() noexcept
{
    // Сверяем раскладку структур, которые приложение передаёт драйверу по указателю.
    // Идентификатор считается независимо в MSVC и в компиляторе приложения.
    constexpr std::size_t layout[] = {
        sizeof(void*), sizeof(msp_WCHAR), sizeof(msp_ERROR), sizeof(msp_WORD), sizeof(msp_FLAGID),
        sizeof(msp_DeviceInfoEx), alignof(msp_DeviceInfoEx),
        offsetof(msp_DeviceInfoEx, BoardTypeId), offsetof(msp_DeviceInfoEx, BusType),
        offsetof(msp_DeviceInfoEx, LType), offsetof(msp_DeviceInfoEx, BoardTypeName),
        offsetof(msp_DeviceInfoEx, SerialNumber), offsetof(msp_DeviceInfoEx, Busy),
        offsetof(msp_DeviceInfoEx, ModesMask),
        sizeof(msp_Message), alignof(msp_Message), offsetof(msp_Message, bsw),
        offsetof(msp_Message, StatusWord1), offsetof(msp_Message, timetag),
        offsetof(msp_Message, dataWordCount), offsetof(msp_Message, Data)
    };
    std::uint64_t signature = 14695981039346656037ull;
    for (const auto field : layout)
        signature = (signature ^ field) * 1099511628211ull;
    return signature;
}

} // namespace tu::hardware
