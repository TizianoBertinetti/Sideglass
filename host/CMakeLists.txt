cmake_minimum_required(VERSION 3.21)

# Única fuente de versión: el archivo VERSION de la raíz (también la lee Gradle).
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION" SG_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION")
project(SideGlassHost VERSION ${SG_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Runtime de VC++ estático: el exe abre en una PC sin el Redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

configure_file(resources/version.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/version.hpp @ONLY)

# ---- Embedded resources: icon, version info, and Virtual Display Driver settings ----
set(SG_APK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../android/app/build/outputs/apk")
set(SIDEGLASS_APK "" CACHE FILEPATH "APK copied next to SideGlass.exe (default: signed release, else debug)")
set(SG_APK "${SIDEGLASS_APK}")
if(NOT SG_APK)
    if(EXISTS "${SG_APK_DIR}/release/app-release.apk")
        set(SG_APK "${SG_APK_DIR}/release/app-release.apk")
    elseif(EXISTS "${SG_APK_DIR}/debug/app-debug.apk")
        set(SG_APK "${SG_APK_DIR}/debug/app-debug.apk")
    endif()
endif()
set(TS_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/twinscreen.ico")
set(TS_VDD "${CMAKE_CURRENT_SOURCE_DIR}/resources/vdd_settings.xml")
configure_file(resources/twinscreen.rc.in ${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc @ONLY)
set(TS_RC_DEPS "${TS_ICON};${TS_VDD}")
set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc PROPERTIES OBJECT_DEPENDS "${TS_RC_DEPS}")

set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)

add_executable(SideGlass WIN32
    src/main.cpp
    src/gui.cpp
    src/gui_stage.cpp
    src/gui_sections.cpp
    src/gui_tour.cpp
    src/preview_capture.cpp
    src/host_server.cpp
    src/client_session.cpp
    src/pipeline.cpp
    src/touch_input.cpp
    src/secure.cpp
    src/update_check.cpp
    src/updater.cpp
    src/log_sink.cpp
    src/process_util.cpp
    src/adb.cpp
    src/system_setup.cpp
    src/discovery.cpp
    src/display_manager.cpp
    src/dxgi_capture.cpp
    src/d3d11_converter.cpp
    src/mf_encoder.cpp
    src/amf_encoder.cpp
    src/nvenc_encoder.cpp
    src/video_encoder.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc
)

# La app Android va suelta al lado del exe, para que el usuario pueda borrarla.
if(SG_APK AND EXISTS "${SG_APK}")
    add_custom_command(TARGET SideGlass POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${SG_APK}" "$<TARGET_FILE_DIR:SideGlass>/SideGlass.apk")
else()
    message(WARNING "SideGlass: no APK found (build the Android app first)")
endif()
# Probar la actualización contra un servidor local: -DSIDEGLASS_TEST_DOWNLOADS=http://127.0.0.1:8123
set(SIDEGLASS_TEST_DOWNLOADS "" CACHE STRING "Test only: base URL of the releases (never set for a release)")
if(SIDEGLASS_TEST_DOWNLOADS)
    target_compile_definitions(SideGlass PRIVATE SIDEGLASS_TEST_DOWNLOADS=L"${SIDEGLASS_TEST_DOWNLOADS}")
endif()

# GUI subsystem, but keep main(argc, argv): command-line modes attach to the parent console.
# /DEPENDENTLOADFLAG: imported DLLs come from System32, not from the exe's folder (Downloads).
target_link_options(SideGlass PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/ENTRY:mainCRTStartup /DEPENDENTLOADFLAG:0x800>
    $<$<CXX_COMPILER_ID:MSVC>:/DELAYLOAD:mfplat.dll> $<$<CXX_COMPILER_ID:MSVC>:/DELAYLOAD:mf.dll>)

target_include_directories(SideGlass PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}
)
# Dear ImGui (MIT)
target_include_directories(SideGlass SYSTEM PRIVATE ${IMGUI_DIR})

# AMD AMF SDK public headers (MIT, header-only; runtime amfrt64.dll ships with the AMD driver)
target_include_directories(SideGlass SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/amf/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc # NVIDIA NVENC header (MIT); the DLL ships with the driver
)

target_link_libraries(SideGlass PRIVATE
    ws2_32
    iphlpapi
    dxgi
    d3d11
    mfplat
    mfuuid
    mf
    delayimp
    strmiids
    ole32
    winmm
    user32
    gdi32
    advapi32
    avrt
    d3dcompiler
    setupapi
    newdev
    bcrypt
    crypt32
    winhttp
    dwmapi
    shell32
    windowsapp # Windows.Graphics.Capture (window preview)
)

# ---- Tests (ctest): protocol, crypto and setup logic. No window, no capture, only loopback ----
enable_testing()
add_executable(sideglass_tests tests/test_main.cpp src/secure.cpp)
target_include_directories(sideglass_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(sideglass_tests PRIVATE ws2_32 bcrypt crypt32)
target_compile_definitions(sideglass_tests PRIVATE
    SIDEGLASS_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/../protocol/vectors.txt")
add_test(NAME sideglass_tests COMMAND sideglass_tests)

foreach(target SideGlass sideglass_tests)
    target_compile_definitions(${target} PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /Zc:__cplusplus /utf-8>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
    )
endforeach()
