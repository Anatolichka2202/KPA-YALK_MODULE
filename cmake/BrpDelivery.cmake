set(BRP_VC_RUNTIME_DLL "$ENV{BRP_VC_RUNTIME_DLL}" CACHE FILEPATH "Разрешённый к распространению vcruntime140.dll для моста RTL2")
set(BRP_DIST_DIR "${CMAKE_SOURCE_DIR}/dist" CACHE PATH "Каталог результатов упаковки БРП")
get_filename_component(brp_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
set(brp_flavor TU-only)
set(brp_package_targets tu_app brp_portable_launcher brp_update)
if(TARGET brp_app_engineering)
    set(brp_flavor Full)
    list(APPEND brp_package_targets brp_app_engineering brp_launcher_engineering)
endif()

set(brp_stage "${CMAKE_BINARY_DIR}/delivery/$<CONFIG>/${brp_flavor}")
set(brp_generated "${CMAKE_CURRENT_BINARY_DIR}/brp-delivery-$<CONFIG>.cmake")
set(brp_delivery_settings [=[
set(build [==[@CMAKE_BINARY_DIR@]==])
set(source [==[@CMAKE_SOURCE_DIR@]==])
set(stage [==[@brp_stage@]==])
set(config "$<CONFIG>")
set(flavor "@brp_flavor@")
set(version "@PROJECT_VERSION@")
set(qt "@Qt6_VERSION@")
set(qt_bin [==[$<TARGET_FILE_DIR:Qt6::Core>]==])
set(compiler [==[@CMAKE_CXX_COMPILER@]==])
set(compiler_version "@CMAKE_CXX_COMPILER_VERSION@")
set(compiler_id "@CMAKE_CXX_COMPILER_ID@")
set(compiler_bin [==[@brp_compiler_bin@]==])
set(generator "@CMAKE_GENERATOR@")
set(counter "@BRP_COUNTER_SOURCE@")
set(rtl2_enabled "@BRP_ENABLE_MB2620@")
set(rtl2_bridge [==[@RTL2_BRIDGE_DIR@/brp_rtl2_bridge.dll]==])
set(rtl2_sdk_header [==[@RTL2_ROOT@/include/rtl2/access.h]==])
set(rtl2_ftdi [==[@RTL2_FTD2XX_DLL@]==])
set(vc_runtime [==[@BRP_VC_RUNTIME_DLL@]==])
set(git [==[@GIT_EXECUTABLE@]==])
]=])
string(CONFIGURE "${brp_delivery_settings}" brp_delivery_settings @ONLY)
file(GENERATE OUTPUT "${brp_generated}" CONTENT "${brp_delivery_settings}")

set(brp_package_inputs "${CMAKE_SOURCE_DIR}/third_party/lusbapi/Lusbapi64.dll"
    "${CMAKE_SOURCE_DIR}/data/stand_brp.yaml" "${CMAKE_SOURCE_DIR}/data/frame_checks.yaml"
    "${CMAKE_SOURCE_DIR}/data/brp_addresses.json")
if(TARGET brp_app_engineering)
    list(APPEND brp_package_inputs "${CMAKE_SOURCE_DIR}/data/yagr_wiring.yaml"
        "${CMAKE_SOURCE_DIR}/data/e2010_monitor.json" "${CMAKE_SOURCE_DIR}/data/parameters.db")
endif()
foreach(file IN ITEMS "${RTL2_BRIDGE_DIR}/brp_rtl2_bridge.dll" "${RTL2_FTD2XX_DLL}" "${BRP_VC_RUNTIME_DLL}")
    if(EXISTS "${file}")
        list(APPEND brp_package_inputs "${file}")
    endif()
endforeach()
add_custom_command(OUTPUT "${brp_stage}/ready.stamp"
    COMMAND ${CMAKE_COMMAND} "-DSETTINGS=${brp_generated}" -P "${CMAKE_CURRENT_LIST_DIR}/PreparePayload.cmake"
    DEPENDS ${brp_package_targets} ${brp_package_inputs} "${brp_generated}"
        "${CMAKE_CURRENT_LIST_DIR}/PreparePayload.cmake"
    VERBATIM)
add_custom_target(brp_prepare_payload DEPENDS "${brp_stage}/ready.stamp")
add_custom_target(package_portable
    COMMAND ${CMAKE_COMMAND} "-DSETTINGS=${brp_generated}" "-DDIST=${BRP_DIST_DIR}"
        -P "${CMAKE_CURRENT_LIST_DIR}/PackagePortable.cmake"
    DEPENDS brp_prepare_payload VERBATIM)
find_program(BRP_ISCC NAMES ISCC.exe
    HINTS "${CMAKE_SOURCE_DIR}/build/qa/tools/InnoSetup" ENV BRP_INNO_ROOT
    PATHS "$ENV{ProgramFiles}/Inno Setup 6" "$ENV{LOCALAPPDATA}/Programs/Inno Setup 6")
add_custom_target(package_installer
    COMMAND ${CMAKE_COMMAND} "-DSETTINGS=${brp_generated}" "-DDIST=${BRP_DIST_DIR}"
        "-DISCC=${BRP_ISCC}" -P "${CMAKE_CURRENT_LIST_DIR}/PackageInstaller.cmake"
    DEPENDS brp_prepare_payload VERBATIM)
add_custom_target(package_update
    COMMAND ${CMAKE_COMMAND} "-DSETTINGS=${brp_generated}" "-DDIST=${BRP_DIST_DIR}"
        -P "${CMAKE_CURRENT_LIST_DIR}/PackageUpdate.cmake"
    DEPENDS brp_prepare_payload VERBATIM)
