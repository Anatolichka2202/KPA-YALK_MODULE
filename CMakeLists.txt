cmake_minimum_required(VERSION 3.20)
project(BrpTuMinimal VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
option(BRP_TU_ONLY "Собрать только редакцию ТУ" OFF)
set(brp_unified OFF)
if(BRP_TU_ONLY OR NOT DEFINED BRP_ENABLE_MANUAL_TESTS)
    set(brp_unified ON)
    set(BRP_ENABLE_MANUAL_TESTS OFF)
endif()
set(brp_build_engineering ${BRP_ENABLE_MANUAL_TESTS})
if(brp_unified AND NOT BRP_TU_ONLY)
    set(brp_build_engineering ON)
endif()
set(BRP_COUNTER_SOURCE "baremetal" CACHE STRING "Источник счётчика RS-485: baremetal или manual")
set_property(CACHE BRP_COUNTER_SOURCE PROPERTY STRINGS baremetal manual)
if(NOT BRP_COUNTER_SOURCE STREQUAL "baremetal" AND NOT BRP_COUNTER_SOURCE STREQUAL "manual")
    message(FATAL_ERROR "BRP_COUNTER_SOURCE должен быть baremetal или manual")
endif()
option(BRP_ENABLE_MB2620 "Включить аппаратный контроллер MB26.20 через RTL2 5.6 (Windows x64)" OFF)
set(RTL2_ROOT "$ENV{BRP_RTL2_ROOT}" CACHE PATH "Корень распакованного SDK RTL2 5.6")
set(RTL2_BRIDGE_DIR "$ENV{BRP_RTL2_BRIDGE_DIR}" CACHE PATH "Каталог с DLL и импортной библиотекой моста RTL2, собранного MSVC")
set(RTL2_FTD2XX_DLL "$ENV{BRP_RTL2_FTD2XX_DLL}" CACHE FILEPATH "64-bit ftd2xx.dll из FTDI D2XX runtime (не входит в архив RTL2)")
find_package(Qt6 6.8 REQUIRED COMPONENTS Core Widgets SerialPort Network Concurrent)
if(brp_build_engineering)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Sql)
endif()
qt_standard_project_setup()

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yaml-cpp/CMakeLists.txt")
    message(FATAL_ERROR "Выполните git submodule update --init для yaml-cpp")
endif()
set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/yaml-cpp EXCLUDE_FROM_ALL)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
    target_compile_options(yaml-cpp PRIVATE -include cstdint)
endif()

add_subdirectory(orbita)

add_library(yafk_data STATIC integrations/yafk/src/data_processor.cpp)
target_include_directories(yafk_data PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/integrations/yafk/include")

qt_add_library(tu_hardware STATIC
    hardware/akip1160.cpp
    hardware/isd_router.cpp
    hardware/e2010_sample_source.cpp
    hardware/serial_tx_worker.cpp
    hardware/serial_tx_worker.h
    hardware/mb2620_controller.cpp
    hardware/mb2620_profile.cpp
    hardware/visa_instrument.cpp
    hardware/v7_meter.cpp
)
target_include_directories(tu_hardware
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/hardware/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lusbapi"
)
target_link_libraries(tu_hardware PRIVATE Qt6::SerialPort Qt6::Network)

if(BRP_ENABLE_MB2620)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "Поддержка контроллера MB26.20 через мост RTL2 доступна на Windows x64.")
    endif()
    if(NOT EXISTS "${RTL2_ROOT}/include/rtl2/access.h")
        message(FATAL_ERROR "Не найден ${RTL2_ROOT}/include/rtl2/access.h. Укажите RTL2_ROOT — корень распакованного rtl2-5.6.zip.")
    endif()
    set(rtl2_bridge_dll "${RTL2_BRIDGE_DIR}/brp_rtl2_bridge.dll")
    set(rtl2_bridge_implib "${RTL2_BRIDGE_DIR}/brp_rtl2_bridge.lib")
    if(NOT EXISTS "${rtl2_bridge_dll}" OR NOT EXISTS "${rtl2_bridge_implib}")
        message(FATAL_ERROR "Соберите hardware/rtl2_bridge через MSVC и задайте RTL2_BRIDGE_DIR.")
    endif()
    add_library(brp_rtl2_bridge SHARED IMPORTED)
    set_target_properties(brp_rtl2_bridge PROPERTIES
        IMPORTED_LOCATION "${rtl2_bridge_dll}"
        IMPORTED_IMPLIB "${rtl2_bridge_implib}"
        INTERFACE_INCLUDE_DIRECTORIES "${RTL2_ROOT}/include")
    target_link_libraries(tu_hardware PRIVATE brp_rtl2_bridge)
    target_compile_definitions(tu_hardware PRIVATE BRP_WITH_RTL2=1)
    if(RTL2_FTD2XX_DLL AND NOT EXISTS "${RTL2_FTD2XX_DLL}")
        message(FATAL_ERROR "Не найден FTDI D2XX runtime: ${RTL2_FTD2XX_DLL}")
    endif()
endif()

qt_add_library(brp_frames STATIC
    procedures/frame_checks.cpp
    integrations/orbita/src/orbita_sample_bridge.cpp
    integrations/orbita/src/orbita_sample_simulator.cpp
)
target_include_directories(brp_frames
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/procedures"
           "${CMAKE_CURRENT_SOURCE_DIR}/integrations/orbita/include"
           "${CMAKE_CURRENT_SOURCE_DIR}/hardware/include"
)
target_link_libraries(brp_frames PUBLIC orbita PRIVATE yaml-cpp)

find_package(Git QUIET)
set(brp_build_revision_header "${CMAKE_CURRENT_BINARY_DIR}/brp_build_revision.h")
add_custom_target(brp_build_revision
    COMMAND "${CMAKE_COMMAND}"
        "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DOUTPUT_FILE=${brp_build_revision_header}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/app/write_build_revision.cmake"
    BYPRODUCTS "${brp_build_revision_header}"
    VERBATIM
)

if(WIN32)
    enable_language(RC)
endif()

file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/seed_brp_stand.cmake" CONTENT [=[
if(NOT EXISTS "${destination}/stand_brp.yaml")
    file(COPY "${source}" DESTINATION "${destination}")
endif()
]=] @ONLY)

function(brp_add_edition ui app launcher runtime_data manual variant)
    qt_add_library(${ui} STATIC
        app/portable_state.cpp
        app/tu_report_writer.cpp
        model/run_types.cpp
        ui/brp_tu_window.cpp
        ui/mb2620_panel.cpp
        ui/address_set_model.cpp
        ui/test_page.cpp
        ui/tu_flow_widget.cpp
        ui/run_journal_overlay.cpp
        ui/encoding_utils.cpp
    )
    add_dependencies(${ui} brp_build_revision)
    target_compile_definitions(${ui} PUBLIC BRP_ENABLE_MANUAL_TESTS=$<BOOL:${manual}>
        BRP_COUNTER_BAREMETAL=$<STREQUAL:${BRP_COUNTER_SOURCE},baremetal>)
    target_include_directories(${ui}
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/ui"
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    )
    target_link_libraries(${ui}
        PUBLIC Qt6::Widgets
        PRIVATE brp_frames tu_hardware yafk_data yaml-cpp Qt6::SerialPort Qt6::Concurrent
    )

    if(MINGW)
        target_compile_options(${ui} PRIVATE -Wa,-mbig-obj)
    endif()

    if(manual)
        target_sources(${ui} PRIVATE ui/metadata_service.cpp ui/metadata_service.h)
        target_link_libraries(${ui} PRIVATE Qt6::Sql)
    endif()

    qt_add_executable(${app} WIN32 app/main.cpp)
    target_link_libraries(${app} PRIVATE ${ui})
    set(edition_dir "${CMAKE_CURRENT_BINARY_DIR}/editions/${variant}/$<CONFIG>")
    if(brp_unified)
        set_target_properties(${app} PROPERTIES OUTPUT_NAME "${variant}" RUNTIME_OUTPUT_DIRECTORY "${edition_dir}/runtime")
    endif()

    if(WIN32)
        target_sources(${app} PRIVATE app/windows/runtime_session.cpp)
        set(brp_icon_name "${variant}")
        set(BRP_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/app/windows/${brp_icon_name}.ico")
        set(brp_icon_resource "${CMAKE_CURRENT_BINARY_DIR}/${variant}_icon.rc")
        configure_file(app/windows/brp_app_icon.rc.in "${brp_icon_resource}" @ONLY)
        set_source_files_properties("${brp_icon_resource}" PROPERTIES OBJECT_DEPENDS "${BRP_APP_ICON}")
        target_sources(${app} PRIVATE "${brp_icon_resource}")
        add_executable(${launcher} WIN32 app/windows/portable_launcher.cpp "${brp_icon_resource}")
        if(brp_unified)
            set_target_properties(${launcher} PROPERTIES OUTPUT_NAME "${variant}" RUNTIME_OUTPUT_DIRECTORY "${edition_dir}")
        endif()
        target_compile_definitions(${launcher} PRIVATE UNICODE _UNICODE BRP_PORTABLE_EXE=L"${brp_icon_name}.exe")
        if(MSVC)
            set_property(TARGET ${launcher} PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
            target_compile_options(${launcher} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
        elseif(MINGW)
            target_link_options(${launcher} PRIVATE -municode -static)
        endif()
    endif()

    # Явный состав данных позволяет выпускать ТУ без инженерной базы и профилей.
    set(brp_runtime_files
        data/stand_brp.yaml
        data/frame_checks.yaml
        data/brp_addresses.json
    )
    if(manual)
        list(APPEND brp_runtime_files
            data/e2010_monitor.json
            data/parameters.db
            data/yagr_wiring.yaml
        )
    endif()
    list(TRANSFORM brp_runtime_files PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
    # The stand profile is mutable runtime configuration, not a generated resource.
    # Seed it only when absent. Rebuilding must not erase discovered connections.
    set(brp_refresh_files ${brp_runtime_files})
    list(REMOVE_ITEM brp_refresh_files "${CMAKE_CURRENT_SOURCE_DIR}/data/stand_brp.yaml")
    add_custom_target(${runtime_data} ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${app}>/data"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${brp_refresh_files} "$<TARGET_FILE_DIR:${app}>/data"
        COMMAND ${CMAKE_COMMAND}
            "-Dsource=${CMAKE_CURRENT_SOURCE_DIR}/data/stand_brp.yaml"
            "-Ddestination=$<TARGET_FILE_DIR:${app}>/data"
            -P "${CMAKE_CURRENT_BINARY_DIR}/seed_brp_stand.cmake"
        DEPENDS ${app}
        VERBATIM
    )
    if(NOT manual AND NOT brp_unified)
        # При переключении конфигурации убираем только известные инженерные файлы из каталога сборки.
        add_custom_command(TARGET ${runtime_data} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -f
                "$<TARGET_FILE_DIR:${app}>/data/e2010_monitor.json"
                "$<TARGET_FILE_DIR:${app}>/data/parameters.db"
                "$<TARGET_FILE_DIR:${app}>/data/yagr_wiring.yaml"
            VERBATIM
        )
    endif()
    if(brp_unified)
        install(TARGETS ${app} RUNTIME DESTINATION runtime COMPONENT brp_payload)
        if(WIN32)
            install(TARGETS ${launcher} RUNTIME DESTINATION . COMPONENT brp_payload)
        endif()
        install(FILES ${brp_runtime_files} DESTINATION runtime/data COMPONENT brp_payload)
        install(FILES ${brp_runtime_files} DESTINATION data COMPONENT brp_payload)
    else()
        install(TARGETS ${app} RUNTIME DESTINATION .)
    endif()
    if(BRP_ENABLE_MB2620)
        list(APPEND runtime_dlls "$<TARGET_FILE:brp_rtl2_bridge>")
    endif()
    if(BRP_ENABLE_MB2620 AND RTL2_FTD2XX_DLL)
        list(APPEND runtime_dlls "${RTL2_FTD2XX_DLL}")
    endif()
    if(WIN32)
        list(APPEND runtime_dlls "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lusbapi/Lusbapi64.dll")
    endif()
    if(runtime_dlls)
        add_custom_command(TARGET ${runtime_data} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${runtime_dlls} "$<TARGET_FILE_DIR:${app}>" VERBATIM)
        if(NOT brp_unified)
            install(FILES ${runtime_dlls} DESTINATION .)
        endif()
    endif()
    if(NOT brp_unified)
        install(FILES ${brp_runtime_files} DESTINATION data)
    endif()
endfunction()

set(brp_primary_variant brp_tu)
if(BRP_ENABLE_MANUAL_TESTS)
    set(brp_primary_variant brp_debug)
endif()
brp_add_edition(brp_ui tu_app brp_portable_launcher brp_runtime_data
    "${BRP_ENABLE_MANUAL_TESTS}" "${brp_primary_variant}")
if(brp_unified AND brp_build_engineering)
    brp_add_edition(brp_ui_engineering brp_app_engineering brp_launcher_engineering brp_runtime_engineering ON brp_debug)
endif()
if(WIN32 AND brp_unified)
    add_executable(brp_update app/windows/brp_update.cpp app/windows/release_manifest.cpp app/windows/update_transaction.cpp)
    target_link_libraries(brp_update PRIVATE Qt6::Core Qt6::Network crypt32)
    install(TARGETS brp_update RUNTIME DESTINATION runtime COMPONENT brp_payload)
    include(cmake/BrpDelivery.cmake)
endif()

option(BRP_BUILD_E2010_STRESS "Собрать отдельную утилиту нагрузки Е20-10" OFF)
if(BRP_BUILD_E2010_STRESS)
    qt_add_executable(brp_e2010_stress app/e2010_stress.cpp)
    target_link_libraries(brp_e2010_stress PRIVATE Qt6::Core brp_frames tu_hardware yaml-cpp)
    target_include_directories(brp_e2010_stress PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    add_dependencies(brp_e2010_stress brp_build_revision)
    if(WIN32)
        add_custom_command(TARGET brp_e2010_stress POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lusbapi/Lusbapi64.dll"
                "$<TARGET_FILE_DIR:brp_e2010_stress>"
            VERBATIM)
    endif()
endif()

if(BUILD_TESTING)
    add_executable(yafk_data_test tests/yafk_data_test.cpp)
    target_link_libraries(yafk_data_test PRIVATE yafk_data)
    add_test(NAME yafk.data COMMAND yafk_data_test)
    set_tests_properties(yafk.data PROPERTIES TIMEOUT 5)

    qt_add_executable(brp_frame_checks_test tests/frame_checks_test.cpp)
    target_link_libraries(brp_frame_checks_test PRIVATE brp_frames yaml-cpp)
    add_test(NAME brp.frame_checks COMMAND brp_frame_checks_test
        "${CMAKE_CURRENT_SOURCE_DIR}/data/frame_checks.yaml")
    set_tests_properties(brp.frame_checks PROPERTIES TIMEOUT 15)

    qt_add_executable(orbita_m8_test tests/orbita_m8_test.cpp)
    target_link_libraries(orbita_m8_test PRIVATE brp_frames Qt6::Core)
    add_test(NAME orbita.m8 COMMAND orbita_m8_test)
    set_tests_properties(orbita.m8 PROPERTIES TIMEOUT 15)

    qt_add_executable(serial_tx_worker_test tests/serial_tx_worker_test.cpp)
    target_link_libraries(serial_tx_worker_test PRIVATE brp_frames tu_hardware Qt6::Core Qt6::SerialPort)
    add_test(NAME brp.serial_tx_worker COMMAND serial_tx_worker_test)
    set_tests_properties(brp.serial_tx_worker PROPERTIES TIMEOUT 15)

    qt_add_executable(brp_counter_capture_test tests/counter_capture_test.cpp)
    target_link_libraries(brp_counter_capture_test PRIVATE tu_hardware)
    add_test(NAME brp.counter_capture COMMAND brp_counter_capture_test)
    set_tests_properties(brp.counter_capture PROPERTIES TIMEOUT 15)

    qt_add_executable(brp_m16_origin_test tests/m16_origin_test.cpp)
    target_link_libraries(brp_m16_origin_test PRIVATE brp_frames Qt6::Core)
    add_test(NAME brp.m16_origin COMMAND brp_m16_origin_test)
    set_tests_properties(brp.m16_origin PROPERTIES TIMEOUT 20)

    qt_add_executable(mb2620_request_test tests/mb2620_request_test.cpp)
    target_link_libraries(mb2620_request_test PRIVATE tu_hardware Qt6::Core)
    add_test(NAME mb2620.request_validation COMMAND mb2620_request_test)
    set_tests_properties(mb2620.request_validation PROPERTIES TIMEOUT 5)
    if(BRP_ENABLE_MB2620)
        target_compile_definitions(mb2620_request_test PRIVATE BRP_WITH_RTL2=1)
        target_link_libraries(mb2620_request_test PRIVATE brp_rtl2_bridge)
        add_dependencies(mb2620_request_test brp_runtime_data)
    endif()

    qt_add_executable(brp_v7_exchange_test tests/v7_exchange_test.cpp)
    target_link_libraries(brp_v7_exchange_test PRIVATE tu_hardware)
    add_test(NAME brp.v7_exchange COMMAND brp_v7_exchange_test)
    set_tests_properties(brp.v7_exchange PROPERTIES TIMEOUT 15)

    qt_add_executable(brp_scenario_test tests/brp_scenario_test.cpp)
    target_link_libraries(brp_scenario_test PRIVATE
        brp_ui orbita tu_hardware Qt6::Network Qt6::Concurrent)
    add_dependencies(brp_scenario_test brp_runtime_data)
    if(brp_unified)
        set_target_properties(brp_scenario_test mb2620_request_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:tu_app>")
    endif()
    if(TARGET brp_app_engineering)
        qt_add_executable(brp_scenario_engineering tests/brp_scenario_test.cpp)
        target_link_libraries(brp_scenario_engineering PRIVATE
            brp_ui_engineering orbita tu_hardware Qt6::Network Qt6::Concurrent)
        add_dependencies(brp_scenario_engineering brp_runtime_engineering)
        set_target_properties(brp_scenario_engineering PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:brp_app_engineering>")
        add_test(NAME brp.engineering.scenario COMMAND brp_scenario_engineering -platform offscreen)
        add_test(NAME brp.engineering.adc_recovery COMMAND brp_scenario_engineering -platform offscreen --adc-recovery)
        add_test(NAME brp.engineering.power_limits COMMAND brp_scenario_engineering -platform offscreen --power-limits)
        add_test(NAME brp.engineering.yasm COMMAND brp_scenario_engineering -platform offscreen --yasm-simulation)
        set_tests_properties(brp.engineering.scenario brp.engineering.adc_recovery
            brp.engineering.power_limits brp.engineering.yasm PROPERTIES TIMEOUT 120)
        if(WIN32)
            set_tests_properties(brp.engineering.scenario brp.engineering.adc_recovery
                brp.engineering.power_limits brp.engineering.yasm PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
        endif()
    endif()
    add_test(NAME brp.scenario COMMAND brp_scenario_test -platform offscreen)
    set_tests_properties(brp.scenario PROPERTIES TIMEOUT 120)
    add_test(NAME brp.adc_recovery COMMAND brp_scenario_test -platform offscreen --adc-recovery)
    set_tests_properties(brp.adc_recovery PROPERTIES TIMEOUT 120)
    if(BRP_ENABLE_MANUAL_TESTS)
        add_test(NAME brp.power_limits COMMAND brp_scenario_test -platform offscreen --power-limits)
        set_tests_properties(brp.power_limits PROPERTIES TIMEOUT 120)
        add_test(NAME brp.yasm_simulation COMMAND brp_scenario_test -platform offscreen --yasm-simulation)
        set_tests_properties(brp.yasm_simulation PROPERTIES TIMEOUT 45)
    endif()
    if(WIN32)
        set_tests_properties(brp.frame_checks brp.scenario brp.adc_recovery orbita.m8 brp.serial_tx_worker brp.counter_capture brp.v7_exchange brp.m16_origin mb2620.request_validation
            PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
        if(BRP_ENABLE_MANUAL_TESTS)
            set_tests_properties(brp.power_limits brp.yasm_simulation PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
        endif()
    endif()
endif()
