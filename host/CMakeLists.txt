cmake_minimum_required(VERSION 3.21)
project(TwinScreenHost VERSION 0.4.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- Embedded resources: icon, Virtual Display Driver settings and (if built) the Android app ----
set(TWINSCREEN_APK "${CMAKE_CURRENT_SOURCE_DIR}/../android/app/build/outputs/apk/debug/app-debug.apk"
    CACHE FILEPATH "APK embedded in TwinScreen.exe (installed on the tablet from the GUI)")
set(TS_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/twinscreen.ico")
set(TS_VDD "${CMAKE_CURRENT_SOURCE_DIR}/resources/vdd_settings.xml")
if(EXISTS "${TWINSCREEN_APK}")
    file(TO_CMAKE_PATH "${TWINSCREEN_APK}" TS_APK)
    set(TS_APK_LINE "202 RCDATA \"${TS_APK}\"")
    message(STATUS "TwinScreen: embedding Android app ${TS_APK}")
else()
    set(TS_APK_LINE "")
    message(STATUS "TwinScreen: no APK found at ${TWINSCREEN_APK} (build the Android app first to embed it)")
endif()
configure_file(resources/twinscreen.rc.in ${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc @ONLY)
set(TS_RC_DEPS "${TS_ICON};${TS_VDD}")
if(TS_APK_LINE)
    list(APPEND TS_RC_DEPS "${TWINSCREEN_APK}")
endif()
set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc PROPERTIES OBJECT_DEPENDS "${TS_RC_DEPS}")

set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)

add_executable(TwinScreen WIN32
    src/main.cpp
    src/gui.cpp
    src/preview_capture.cpp
    src/host_server.cpp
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
    src/video_encoder.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/twinscreen.rc
)

# GUI subsystem, but keep main(argc, argv): command-line modes attach to the parent console.
target_link_options(TwinScreen PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/ENTRY:mainCRTStartup>)

target_include_directories(TwinScreen PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
# Dear ImGui (MIT)
target_include_directories(TwinScreen SYSTEM PRIVATE ${IMGUI_DIR})

# AMD AMF SDK public headers (MIT, header-only; runtime amfrt64.dll ships with the AMD driver)
target_include_directories(TwinScreen SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/amf/include
)

target_compile_definitions(TwinScreen PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

target_link_libraries(TwinScreen PRIVATE
    ws2_32
    iphlpapi
    dxgi
    d3d11
    mfplat
    mfuuid
    mf
    strmiids
    ole32
    winmm
    user32
    gdi32
    avrt
    d3dcompiler
    setupapi
    dwmapi
    shell32
    windowsapp # Windows.Graphics.Capture (window preview)
)

target_compile_options(TwinScreen PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /Zc:__cplusplus /utf-8>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
)
