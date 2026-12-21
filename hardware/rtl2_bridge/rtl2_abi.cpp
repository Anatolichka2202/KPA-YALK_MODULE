#include "rtl2_abi.h"

extern "C" std::uint64_t brp_rtl2_abi_v1() noexcept
{
    return tu::hardware::rtl2Layout();
}
