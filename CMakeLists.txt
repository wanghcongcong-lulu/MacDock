cmake_minimum_required(VERSION 3.25)
cmake_policy(SET CMP0141 NEW)

# 使用内嵌调试信息（/Z7）替代独立 PDB（/Zi /FS），避免 mspdbsrv 在隔离环境中冲突且加速 Ninja 并行编译
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
set(CMAKE_CXX_FLAGS_INIT "/utf-8")

project(MacDock VERSION 4.0.2 LANGUAGES CXX RC)

if(NOT MSVC)
    message(FATAL_ERROR "MacDock 需要 MSVC 工具链（Visual Studio 2022 Build Tools）")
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
    res/MacDock.rc
    res/app.manifest)

target_include_directories(MacDock PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/res)
target_precompile_headers(MacDock PRIVATE ${CMAKE_SOURCE_DIR}/src/pch.h)

target_compile_definitions(MacDock PRIVATE
    UNICODE _UNICODE NOMINMAX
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
    taskschd ws2_32 secur32 crypt32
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
    d2d1 dwrite dwmapi gdi32 user32 shell32 shlwapi ole32 oleaut32 uuid windowscodecs crypt32 winhttp windowsapp)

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
    src/ui/MacAppIcons.cpp)
target_include_directories(LayoutTests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/res)
target_precompile_headers(LayoutTests PRIVATE ${CMAKE_SOURCE_DIR}/src/pch.h)
target_compile_definitions(LayoutTests PRIVATE
    UNICODE _UNICODE NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
target_compile_options(LayoutTests PRIVATE /W4 /permissive- /utf-8 /bigobj /EHsc /wd4100)
target_link_libraries(LayoutTests PRIVATE
    d3d11 dxgi dxguid d2d1 dwrite dwmapi dcomp gdi32 shlwapi propsys
    ole32 oleaut32 shell32 uuid advapi32 user32 windowscodecs winhttp wininet iphlpapi powrprof dxva2 imm32
    taskschd ws2_32 secur32 crypt32 windowsapp)
add_test(NAME LayoutTests COMMAND LayoutTests)

# 小组件图库纯逻辑测试（网格排列、内置目录、第三方提供方 ID 校验），不依赖窗口与 GPU
add_executable(WidgetGalleryTests tests/WidgetGalleryTests.cpp)
target_include_directories(WidgetGalleryTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(WidgetGalleryTests PRIVATE UNICODE _UNICODE NOMINMAX)
target_compile_options(WidgetGalleryTests PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_test(NAME WidgetGalleryTests COMMAND WidgetGalleryTests)

# 第三方基础卡片提供方：清单/数据解析、限制、路径安全、坏包隔离（使用临时目录，不触碰真实用户目录）
add_executable(ProviderStoreTests tests/ProviderStoreTests.cpp src/widgets/ProviderStore.cpp)
target_include_directories(ProviderStoreTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_precompile_headers(ProviderStoreTests PRIVATE ${CMAKE_SOURCE_DIR}/src/pch.h)
target_compile_definitions(ProviderStoreTests PRIVATE
    UNICODE _UNICODE NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
target_compile_options(ProviderStoreTests PRIVATE /W4 /permissive- /utf-8 /bigobj /EHsc)
target_link_libraries(ProviderStoreTests PRIVATE shlwapi windowsapp)
add_test(NAME ProviderStoreTests COMMAND ProviderStoreTests)

# Portable backup tests use only isolated data and simulated OneDrive folders.
add_library(BackupTestSupport STATIC src/app/Config.cpp src/app/BackupSnapshot.cpp
    src/app/OneDriveConfigBackup.cpp src/core/Log.cpp)
target_include_directories(BackupTestSupport PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(BackupTestSupport PUBLIC UNICODE _UNICODE NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000B)
target_compile_options(BackupTestSupport PUBLIC /W4 /permissive- /utf-8 /bigobj /EHsc)
target_precompile_headers(BackupTestSupport PRIVATE ${CMAKE_SOURCE_DIR}/src/pch.h)
target_link_libraries(BackupTestSupport PUBLIC windowsapp crypt32 shlwapi shell32 ole32 uuid advapi32)
foreach(test_name BackupSnapshotTests OneDriveBackupTests)
    add_executable(${test_name} tests/${test_name}.cpp)
    target_precompile_headers(${test_name} REUSE_FROM BackupTestSupport)
    target_link_libraries(${test_name} PRIVATE BackupTestSupport)
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()
