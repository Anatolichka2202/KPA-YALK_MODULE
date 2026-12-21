cmake_minimum_required(VERSION 3.20)
project(BrpRtl2Bridge LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Мост RTL2 собирается для Windows x64 компилятором MSVC.")
endif()

set(RTL2_ROOT "" CACHE PATH "Корень распакованного SDK RTL2 5.6")
set(rtl2_library "${RTL2_ROOT}/lib/vc2012/x64/Release/rtl2.lib")
if(NOT EXISTS "${RTL2_ROOT}/include/rtl2/access.h" OR NOT EXISTS "${rtl2_library}")
    message(FATAL_ERROR "Укажите RTL2_ROOT с заголовками и MSVC x64 библиотекой RTL2 5.6.")
endif()

add_library(brp_rtl2_bridge SHARED rtl2_abi.cpp rtl2_bridge.def)
target_compile_features(brp_rtl2_bridge PRIVATE cxx_std_17)
target_include_directories(brp_rtl2_bridge PRIVATE "${RTL2_ROOT}/include")
# SDK собран до перехода MSVC на UCRT и импортирует прежние функции stdio.
target_link_libraries(brp_rtl2_bridge PRIVATE "${rtl2_library}" legacy_stdio_definitions)
install(TARGETS brp_rtl2_bridge RUNTIME DESTINATION . ARCHIVE DESTINATION .)
