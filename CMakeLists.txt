cmake_minimum_required(VERSION 3.25)
cmake_policy(SET CMP0141 NEW)

# 使用内嵌调试信息（/Z7）替代独立 PDB（/Zi /FS），避免 mspdbsrv 在隔离环境中冲突且加速 Ninja 并行编译
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
set(CMAKE_CXX_FLAGS_INIT "/utf-8")

project(MacDock VERSION 4.3.1 LANGUAGES C CXX RC)

if(NOT MSVC)
    message(FATAL_ERROR "MacDock 需要 MSVC 工具链（Visual Studio 2022 Build Tools）")
endif()

# Ninja must match the raw /showIncludes output, including on installations
# with only a localized VC language pack. CMake 3.31 can decode UTF-8 as ACP.
if(CMAKE_GENERATOR MATCHES "^Ninja" AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(_dep_dir "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/MacDockIncludeProbe")
    file(MAKE_DIRECTORY "${_dep_dir}")
    file(WRITE "${_dep_dir}/macdock_depcheck.h" "\n")
    file(WRITE "${_dep_dir}/probe.cpp" "#include \"macdock_depcheck.h\"\n")
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /utf-8 /showIncludes /Zs probe.cpp
        WORKING_DIRECTORY "${_dep_dir}" ENCODING NONE
        OUTPUT_VARIABLE _dep_text ERROR_VARIABLE _dep_text RESULT_VARIABLE _dep_rc)
    if(_dep_rc EQUAL 0 AND _dep_text MATCHES "([^\r\n]+:)[ \t]+[^\r\n]*macdock_depcheck\\.h")
        set(CMAKE_CL_SHOWINCLUDES_PREFIX "${CMAKE_MATCH_1} ")
    endif()
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 静态 CRT：输出零运行时依赖的原生可执行文件
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

file(GLOB_RECURSE MACDOCK_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/src/*.cpp
    ${CMAKE_SOURCE_DIR}/src/*.h)

add_executable(MacDock WIN32
    ${MACDOCK_SOURCES}
    third_party/miniz/miniz.c
    res/MacDock.rc
    res/app.manifest)

target_include_directories(MacDock PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/res ${CMAKE_SOURCE_DIR}/third_party/miniz)
target_precompile_headers(MacDock PRIVATE ${CMAKE_SOURCE_DIR}/src/pch.h)

target_compile_definitions(MacDock PRIVATE
    UNICODE _UNICODE NOMINMAX MINIZ_NO_STDIO
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)

target_compile_options(MacDock PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /bigobj /Zc:__cplusplus /EHsc /wd4100>
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O2 /GL /Gw /Gy /guard:cf>)

target_link_options(MacDock PRIVATE
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /RELEASE /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /CETCOMPAT /guard:cf>)

target_link_libraries(MacDock PRIVATE
    d3d11 dxgi dxguid d2d1 dwrite dwmapi dcomp shcore shlwapi shell32
    ole32 oleaut32 uuid user32 gdi32 advapi32 windowscodecs propsys powrprof
    comdlg32 wininet winhttp dxva2 wbemuuid iphlpapi bthprops imm32
    taskschd ws2_32 secur32 crypt32 bcrypt
    CoreMessaging windowsapp)

# 独立进程版「灵动岛」内置小软件 (MacDockIsland.exe —— 与 Dock/Finder 栏进程级隔离，零冲突)
add_executable(MacDockIsland WIN32
    tools/DynamicIsland/main.cpp
    tools/DynamicIsland/island.rc
    res/app.manifest)
target_include_directories(MacDockIsland PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(MacDockIsland PRIVATE
    UNICODE _UNICODE NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
target_compile_options(MacDockIsland PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /bigobj /Zc:__cplusplus /EHsc /wd4100>
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O2 /GL /Gw /Gy /guard:cf>)
target_link_options(MacDockIsland PRIVATE
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /RELEASE /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /CETCOMPAT /guard:cf>)
target_link_libraries(MacDockIsland PRIVATE
    advapi32 d2d1 dwrite dwmapi gdi32 user32 shell32 shlwapi ole32 oleaut32 uuid windowscodecs crypt32 winhttp windowsapp)

# Optional, local-only diagnostics for a private internal validation build.
# The normal build excludes both the test scene and its input substitutes.
option(MACDOCK_INTERNAL_VERIFY "Build offline-only clients, NOT for installation or normal startup" OFF)
if(MACDOCK_INTERNAL_VERIFY)
    target_compile_definitions(MacDock PRIVATE MACDOCK_INTERNAL_VERIFY=1)
    target_compile_definitions(MacDockIsland PRIVATE MACDOCK_INTERNAL_VERIFY=1)
    target_sources(MacDock PRIVATE tests/InternalClientProbe.cpp)
    target_precompile_headers(MacDock PRIVATE ${CMAKE_SOURCE_DIR}/tests/OfflineClientApis.h)
    target_link_libraries(MacDock PRIVATE psapi)
    foreach(offline_client MacDock MacDockIsland)
        target_compile_options(${offline_client} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Gy /Gw>)
        target_link_options(${offline_client} PRIVATE /OPT:REF /INCREMENTAL:NO)
    endforeach()
endif()

enable_testing()
add_executable(LayoutTests
    tests/LayoutTests.cpp
    src/app/Config.cpp
    src/app/Theme.cpp
    src/core/FrameClock.cpp
    src/core/Log.cpp
    src/dock/DockLayout.cpp
    src/render/FontManager.cpp
    src/shell/AppResolver.cpp
    src/shell/ClipboardService.cpp
    src/shell/CompatRules.cpp
    src/shell/BugReportService.cpp
    src/shell/FileIndexEngine.cpp
    src/shell/FullscreenDetector.cpp
    src/shell/IconCache.cpp
    src/shell/HotkeyManager.cpp
    src/shell/IconExtractor.cpp
    src/shell/IslandHubService.cpp
    src/shell/Launcher.cpp
    src/shell/MediaSession.cpp
    src/shell/NotificationFeed.cpp
    src/shell/SystemAudio.cpp
    src/shell/TaskbarController.cpp
    src/shell/TrayBridge.cpp
    src/shell/UpdateChecker.cpp
    src/shell/WallpaperManager.cpp
    src/shell/WatchdogGuard.cpp
    src/shell/WeatherService.cpp
    src/ui/MacAppIcons.cpp
    third_party/miniz/miniz.c)
set_source_files_properties(third_party/miniz/miniz.c PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_OPTIONS "/W0"
    COMPILE_DEFINITIONS "MINIZ_NO_STDIO")
target_include_directories(LayoutTests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/res ${CMAKE_SOURCE_DIR}/installer ${CMAKE_SOURCE_DIR}/third_party/miniz)
target_precompile_headers(LayoutTests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/pch.h
    ${CMAKE_SOURCE_DIR}/tests/OfflineLayoutApis.h)
target_compile_definitions(LayoutTests PRIVATE
    MACDOCK_TEST_SOURCE_ROOT=L\"${CMAKE_CURRENT_SOURCE_DIR}\"
    UNICODE _UNICODE NOMINMAX MINIZ_NO_STDIO
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
target_compile_options(LayoutTests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /bigobj /EHsc /wd4100>)
target_link_libraries(LayoutTests PRIVATE
    d3d11 dxgi dxguid d2d1 dwrite dwmapi dcomp shcore gdi32 shlwapi propsys
    ole32 oleaut32 shell32 uuid advapi32 user32 windowscodecs winhttp wininet iphlpapi powrprof dxva2 imm32
    taskschd ws2_32 secur32 crypt32 bcrypt windowsapp)
# Static-only service tests do not need unused OS/connection paths in the
# debug PE. Drop unreferenced functions as well as avoiding incremental residue.
if(MSVC)
    target_compile_options(LayoutTests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Gy /Gw>)
    target_link_options(LayoutTests PRIVATE /OPT:REF /INCREMENTAL:NO)
endif()
add_test(NAME LayoutTests COMMAND LayoutTests)

# Headless Direct2D tests and optional PNG preview. No installation or visible window.
add_executable(GlassRenderTests tests/GlassRenderTests.cpp)
target_include_directories(GlassRenderTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(GlassRenderTests PRIVATE NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
target_compile_options(GlassRenderTests PRIVATE /W4 /utf-8 /EHsc /permissive-)
target_link_libraries(GlassRenderTests PRIVATE d3d11 d2d1 dxgi dwrite ole32 windowscodecs windowsapp)
add_test(NAME GlassRenderTests COMMAND GlassRenderTests)

# 4.1.7 maintenance-line regressions. Each test uses synthetic inputs only.
function(macdock_regression name)
    add_executable(${name} tests/${name}.cpp ${ARGN})
    target_include_directories(${name} PRIVATE src res third_party/miniz)
    target_compile_definitions(${name} PRIVATE UNICODE _UNICODE NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
    target_compile_options(${name} PRIVATE /W4 /utf-8 /permissive- /bigobj /EHsc /Zc:__cplusplus /wd4100)
    target_link_libraries(${name} PRIVATE user32 shell32 ole32 uuid windowsapp)
endfunction()

macdock_regression(TrayIconTests)
add_test(NAME TrayIconTests COMMAND TrayIconTests)
set_tests_properties(TrayIconTests PROPERTIES TIMEOUT 25)

macdock_regression(RecycleBinTests)
macdock_regression(RecycleBinWatchTests)
add_test(NAME RecycleBinWatchTests COMMAND RecycleBinWatchTests)
add_test(NAME RecycleBinTests COMMAND RecycleBinTests)
add_test(NAME RecycleBinSlowShell COMMAND RecycleBinTests --slow)
set_tests_properties(RecycleBinSlowShell PROPERTIES TIMEOUT 55 LABELS "slow")

macdock_regression(ActivationTests src/dock/DockLayout.cpp src/shell/AppResolver.cpp)
target_link_libraries(ActivationTests PRIVATE shlwapi oleaut32 advapi32 propsys version gdi32)
add_test(NAME ActivationTests COMMAND ActivationTests)

macdock_regression(BasketTests)
set(MACDOCK_TEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/work" CACHE PATH "Isolated regression fixtures")
file(MAKE_DIRECTORY "${MACDOCK_TEST_DIR}/basket")
file(TO_NATIVE_PATH "${MACDOCK_TEST_DIR}/basket" MACDOCK_BASKET_TEST_DIR)
add_test(NAME BasketTests COMMAND BasketTests "${MACDOCK_BASKET_TEST_DIR}")

macdock_regression(DisplayTests)
target_link_libraries(DisplayTests PRIVATE d2d1 dwrite windowscodecs dwmapi gdi32 shlwapi)
add_test(NAME DisplayTests COMMAND DisplayTests)

macdock_regression(IslandRegressionTests)
target_link_libraries(IslandRegressionTests PRIVATE advapi32 d2d1 dwrite dwmapi gdi32 shlwapi oleaut32 windowscodecs crypt32 winhttp imm32)
add_test(NAME IslandRegressionTests COMMAND IslandRegressionTests)

macdock_regression(IslandLifecycleTests)
target_link_libraries(IslandLifecycleTests PRIVATE advapi32 d2d1 dwrite dwmapi gdi32 shlwapi oleaut32 windowscodecs crypt32 winhttp imm32)
add_test(NAME IslandLifecycleTests COMMAND IslandLifecycleTests)

macdock_regression(DeviceTests)
add_test(NAME DeviceTests COMMAND DeviceTests)

macdock_regression(DockRevealTests)
add_test(NAME DockRevealTests COMMAND DockRevealTests)

macdock_regression(TaskbarTests)
target_link_libraries(TaskbarTests PRIVATE shcore gdi32 dwmapi)
add_test(NAME TaskbarTests COMMAND TaskbarTests)

macdock_regression(ConfigGuardTests src/app/Config.cpp src/core/Log.cpp)
target_compile_definitions(ConfigGuardTests PRIVATE MACDOCK_TEST_SOURCE_ROOT=L\"${CMAKE_CURRENT_SOURCE_DIR}\")
target_link_libraries(ConfigGuardTests PRIVATE crypt32 advapi32 shlwapi)
add_test(NAME ConfigGuardTests COMMAND ConfigGuardTests "${MACDOCK_TEST_DIR}")

# 4.2.1. Real temporary file I/O, synthetic process and registration policy.
macdock_regression(Install421Tests)
target_include_directories(Install421Tests PRIVATE installer)
add_test(NAME Install421Tests COMMAND Install421Tests "${MACDOCK_TEST_DIR}")
set_tests_properties(Install421Tests PROPERTIES WORKING_DIRECTORY "${MACDOCK_TEST_DIR}" TIMEOUT 60)

macdock_regression(Contrast421Tests)
target_compile_definitions(Contrast421Tests PRIVATE MACDOCK_INTERNAL_VERIFY=1)
target_compile_options(Contrast421Tests PRIVATE /Gy /Gw)
target_link_libraries(Contrast421Tests PRIVATE d2d1 dwrite windowscodecs)
target_link_options(Contrast421Tests PRIVATE /OPT:REF /INCREMENTAL:NO)
add_test(NAME Contrast421Tests COMMAND Contrast421Tests)
set_tests_properties(Contrast421Tests PROPERTIES TIMEOUT 60)

macdock_regression(Dock421PixelTests src/dock/DockLayout.cpp)
add_test(NAME Dock421PixelTests COMMAND Dock421PixelTests)
set_tests_properties(Dock421PixelTests PROPERTIES TIMEOUT 25)

macdock_regression(StageOwnershipTests)
add_test(NAME StageOwnershipTests COMMAND StageOwnershipTests)

macdock_regression(WatchdogTests)
add_test(NAME WatchdogTests COMMAND WatchdogTests)

macdock_regression(HostMessageLoopTests)
add_test(NAME HostMessageLoopTests COMMAND HostMessageLoopTests)

macdock_regression(MediaPolicyTests)
add_test(NAME MediaPolicyTests COMMAND MediaPolicyTests)

macdock_regression(HistoryGuardTests)
target_link_libraries(HistoryGuardTests PRIVATE bcrypt)
add_test(NAME HistoryGuardTests COMMAND HistoryGuardTests "${MACDOCK_TEST_DIR}")

macdock_regression(FusionTests)
add_test(NAME FusionTests COMMAND FusionTests)

# This source-only navigation check needs no Windows profile or network.
find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME SettingsCatalogTests COMMAND "${Python3_EXECUTABLE}" -I -B -X utf8
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/SettingsCatalogTests.py")
    add_test(NAME ReleaseGateTests COMMAND "${Python3_EXECUTABLE}" -I -B -X utf8
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/ReleaseGateTests.py")
endif()
