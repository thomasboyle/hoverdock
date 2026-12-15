cmake_minimum_required(VERSION 3.25)

if(NOT WIN32)
    message(FATAL_ERROR "Liquid Glass Dock is a native Windows/MSVC project.")
endif()

project(LiquidGlassDock VERSION 1.1.85 LANGUAGES CXX)

# Tag builds override the version: -DDOCK_VERSION=1.2.3 (release.yml passes the
# git tag through). Defaults to the project version above.
if(DEFINED DOCK_VERSION AND NOT DOCK_VERSION STREQUAL "")
  set(DOCK_EFFECTIVE_VERSION "${DOCK_VERSION}")
else()
  set(DOCK_EFFECTIVE_VERSION "${PROJECT_VERSION}")
endif()

# Update feed identity. Override with -DDOCK_REPO_OWNER=... -DDOCK_REPO_NAME=...
# for forks so auto-updates follow the fork's releases.
set(DOCK_REPO_OWNER "thomasboyle" CACHE STRING "GitHub repo owner for auto-updates")
set(DOCK_REPO_NAME "hoverdock" CACHE STRING "GitHub repo name for auto-updates")

if(NOT MSVC)
    message(FATAL_ERROR "Liquid Glass Dock is a native Windows/MSVC project.")
endif()

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("/std:c++26" DOCK_HAS_CXX26)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_GENERATOR_PLATFORM x64 CACHE STRING "Build x64 only" FORCE)

add_executable(Dock WIN32
    src/main.cpp
    src/DockApp.cpp
    src/QuickSettingsPanel.cpp
    src/DockConfig.cpp
    src/InstalledApps.cpp
    src/NotificationBadges.cpp
    src/Renderer.cpp
    src/Startup.cpp
    src/SystemTray.cpp
    src/SystemTemps.cpp
    src/FanControl.cpp
    src/PeripheralBattery.cpp
    src/Weather.cpp
    src/TypeSafeClient.cpp
    src/Updater.cpp
    src/WindowCatalog.cpp
    src/Bluetooth.cpp
    src/PerfBoost.cpp
    src/RecycleBin.cpp
    src/SpeedTest.cpp
    src/FileSearchIndex.cpp
    src/FileSearch.cpp
    src/SearchHotkey.cpp
    src/MouseHook.cpp
    src/ScreenshotHotkey.cpp
    src/ScreenshotController.cpp
    src/DockSearch.cpp
    src/AiMarkdown.cpp
    src/AiAnswerView.cpp
    src/GroqProtocol.cpp
    src/GroqClient.cpp
    src/AiAttachments.cpp
)

file(GLOB _dock_media_headers
    "C:/Program Files (x86)/Windows Kits/10/Include/*/cppwinrt/winrt/Windows.Media.Control.h")
if(NOT _dock_media_headers)
    message(FATAL_ERROR "Windows SDK cppwinrt headers for Global System Media Transport Controls were not found.")
endif()
list(SORT _dock_media_headers COMPARE NATURAL ORDER DESCENDING)
list(GET _dock_media_headers 0 _dock_media_header)
cmake_path(GET _dock_media_header PARENT_PATH _dock_winrt_ns)
cmake_path(GET _dock_winrt_ns PARENT_PATH DOCK_CPPWINRT_INCLUDE)

target_include_directories(Dock PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${DOCK_CPPWINRT_INCLUDE}"
)


if(DOCK_HAS_CXX26)
    target_compile_options(Dock PRIVATE /std:c++26)
else()
    target_compile_options(Dock PRIVATE /std:c++latest)
endif()

target_compile_definitions(Dock PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    DOCK_VERSION_STRING="${DOCK_EFFECTIVE_VERSION}"
    DOCK_REPO_OWNER="${DOCK_REPO_OWNER}"
    DOCK_REPO_NAME="${DOCK_REPO_NAME}"
    DOCK_EXPECTED_SIGNER_SUBJECT="${DOCK_EXPECTED_SIGNER_SUBJECT}"
)

target_compile_options(Dock PRIVATE
    /W4
    /WX
    /permissive-
    /EHsc
    /Zc:__cplusplus
    /utf-8
    /sdl
    /guard:cf
    $<$<CONFIG:Release>:/O2 /Oi /Gy /Zi>
)

# Release PDBs: no codegen change, but crash dumps become analyzable.
# Delay-load heavy subsystems (D3D12/D3D11/DXGI/DComp/DirectWrite, Magnifier,
# networking, Bluetooth/HID/SetupAPI, PDH, crypto/crash dumps) so Windows
# enters wWinMain and lifts startup priority immediately on cold boot instead
# of stalling in the loader behind Defender and boot disk I/O.
target_link_options(Dock PRIVATE
    /guard:cf
    /CETCOMPAT
    /IGNORE:4199
    /DELAYLOAD:d3d12.dll
    /DELAYLOAD:d3d11.dll
    /DELAYLOAD:dxgi.dll
    /DELAYLOAD:dcomp.dll
    /DELAYLOAD:dwrite.dll
    /DELAYLOAD:magnification.dll
    /DELAYLOAD:winhttp.dll
    /DELAYLOAD:wlanapi.dll
    /DELAYLOAD:iphlpapi.dll
    /DELAYLOAD:BluetoothApis.dll
    /DELAYLOAD:bthprops.cpl
    /DELAYLOAD:cfgmgr32.dll
    /DELAYLOAD:powrprof.dll
    /DELAYLOAD:dxva2.dll
    /DELAYLOAD:pdh.dll
    /DELAYLOAD:setupapi.dll
    /DELAYLOAD:hid.dll
    /DELAYLOAD:dbghelp.dll
    /DELAYLOAD:crypt32.dll
    /DELAYLOAD:wintrust.dll
    /DELAYLOAD:version.dll
    $<$<CONFIG:Release>:/DEBUG>
)

set_property(TARGET Dock PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)

target_link_libraries(Dock PRIVATE
    delayimp
    d3d12
    d3d11
    dxgi
    dcomp
    dwmapi
    dwrite
    shcore
    shell32
    ole32
    oleaut32
    taskschd
    advapi32
    propsys
    windowscodecs
    gdi32
    magnification
    version
    wtsapi32
    psapi
    winhttp
    comctl32
    wlanapi
    iphlpapi
    Bthprops
    Ws2_32
    Cfgmgr32
    runtimeobject
    powrprof
    dxva2
    UIAutomationCore
    wbemuuid
    pdh
    setupapi
    hid
    winmm
    dbghelp
    crypt32
    wintrust
)

set(DOCK_EXPECTED_SIGNER_SUBJECT "" CACHE STRING "Expected Authenticode signer subject for auto-updates (optional)")
set(DOCK_SHADER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/Shaders.hlsl")
set(DOCK_SHADER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")

find_program(DXC_EXECUTABLE
    NAMES dxc.exe
    HINTS
        "$ENV{WindowsSdkDir}bin/x64"
        "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64"
)

if(NOT DXC_EXECUTABLE)
    message(FATAL_ERROR
        "dxc.exe from the installed Windows SDK was not found. "
        "Set -DDXC_EXECUTABLE=\"C:/Program Files (x86)/Windows Kits/10/bin/<SDK>/x64/dxc.exe\".")
endif()

function(add_dxc_header output variable target entrypoint)
    add_custom_command(
        OUTPUT "${DOCK_SHADER_OUTPUT_DIR}/${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${DOCK_SHADER_OUTPUT_DIR}"
        COMMAND "${DXC_EXECUTABLE}" -nologo -E "${entrypoint}" -T "${target}"
                -O3 -Ges -HV 2021 -Vn "${variable}"
                -Fh "${DOCK_SHADER_OUTPUT_DIR}/${output}" "${DOCK_SHADER_SOURCE}"
        DEPENDS "${DOCK_SHADER_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}/src/DockTheme.hlsli"
        VERBATIM
        COMMENT "Compiling ${target} ${entrypoint}"
    )
    list(APPEND DOCK_SHADER_HEADERS "${DOCK_SHADER_OUTPUT_DIR}/${output}")
    set(DOCK_SHADER_HEADERS "${DOCK_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()

add_dxc_header(glass_vs_60.h gGlassVs60 vs_6_0 FullscreenVS)
add_dxc_header(glass_ps_60.h gGlassPs60 ps_6_0 GlassPS)
add_dxc_header(blur_ps_60.h gBlurPs60 ps_6_0 BlurHPS)
add_dxc_header(blurv_ps_60.h gBlurVPs60 ps_6_0 BlurVPS)
add_dxc_header(blurh2_ps_60.h gBlurH2Ps60 ps_6_0 BlurHPS2)
add_dxc_header(icon_vs_60.h gIconVs60 vs_6_0 IconVS)
add_dxc_header(icon_ps_60.h gIconPs60 ps_6_0 IconPS)
add_dxc_header(glass_vs_66.h gGlassVs66 vs_6_6 FullscreenVS)
add_dxc_header(glass_ps_66.h gGlassPs66 ps_6_6 GlassPS)
add_dxc_header(blur_ps_66.h gBlurPs66 ps_6_6 BlurHPS)
add_dxc_header(blurv_ps_66.h gBlurVPs66 ps_6_6 BlurVPS)
add_dxc_header(blurh2_ps_66.h gBlurH2Ps66 ps_6_6 BlurHPS2)
add_dxc_header(icon_vs_66.h gIconVs66 vs_6_6 IconVS)
add_dxc_header(icon_ps_66.h gIconPs66 ps_6_6 IconPS)

add_custom_target(DockShaders DEPENDS ${DOCK_SHADER_HEADERS})
add_dependencies(Dock DockShaders)

set_property(TARGET Dock PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:Dock>")


# --- Search engine tests (opt-in: -DDOCK_BUILD_TESTS=ON) -------------------
#   FileSearchIndexTests   portable index unit tests (also build off-Windows)
#   FileSearchIndexBench   query benchmark at real-volume scale
#   FileSearchServiceTests real-disk MFT/journal/helper integration (elevated)
#   TrayIconsTests         system tray detection against the live shell
#   AiMarkdownTests        AI answer Markdown parser (portable)
#   GroqProtocolTests      Groq request/stream/source handling (portable)
#   AiPipelineBench        AI answer streaming/request benchmark (portable)
option(DOCK_BUILD_TESTS "Build the Search engine tests" OFF)
if(DOCK_BUILD_TESTS)
    enable_testing()
    function(add_dock_test name)
        add_executable(${name} ${ARGN})
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(${name} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(${name} PRIVATE /W4 /WX /permissive- /EHsc /utf-8
            $<IF:$<BOOL:${DOCK_HAS_CXX26}>,/std:c++26,/std:c++latest>)
    endfunction()
    add_dock_test(FileSearchIndexTests tests/FileSearchIndexTests.cpp src/FileSearchIndex.cpp)
    add_dock_test(FileSearchIndexBench tests/FileSearchIndexBench.cpp src/FileSearchIndex.cpp)
    add_dock_test(FileSearchServiceTests tests/FileSearchServiceTests.cpp src/FileSearch.cpp
        src/FileSearchIndex.cpp)
    target_link_libraries(FileSearchServiceTests PRIVATE taskschd ole32 oleaut32 shell32 advapi32 wintrust)
    # System tray detection against the live shell (a child adds a real icon).
    add_dock_test(TrayIconsTests tests/TrayIconsTests.cpp src/SystemTray.cpp)
    target_link_libraries(TrayIconsTests PRIVATE ole32 oleaut32 shell32 user32 gdi32 advapi32 dwmapi
        powrprof wlanapi dxva2 UIAutomationCore propsys shlwapi)
    add_test(NAME FileSearchIndexTests COMMAND FileSearchIndexTests)
    # Search AI answers: Markdown parsing and the Groq protocol (portable).
    add_dock_test(AiMarkdownTests tests/AiMarkdownTests.cpp src/AiMarkdown.cpp)
    add_dock_test(GroqProtocolTests tests/GroqProtocolTests.cpp src/GroqProtocol.cpp)
    add_dock_test(WindowsSettingsCatalogTests tests/WindowsSettingsCatalogTests.cpp src/FileSearchIndex.cpp)
    add_dock_test(SearchAnimationTests tests/SearchAnimationTests.cpp)
    add_dock_test(DockReorderAnimationTests tests/DockReorderAnimationTests.cpp)
    add_dock_test(AudioPolicyTests tests/AudioPolicyTests.cpp)
    add_dock_test(BluetoothPolicyTests tests/BluetoothPolicyTests.cpp)
    add_dock_test(WakePolicyTests tests/WakePolicyTests.cpp)
    add_dock_test(ActiveDockPolicyTests tests/ActiveDockPolicyTests.cpp)
    add_dock_test(DeviceLostPolicyTests tests/DeviceLostPolicyTests.cpp)
    add_dock_test(WindowActivationPolicyTests tests/WindowActivationPolicyTests.cpp)
    add_dock_test(TrayIconPolicyTests tests/TrayIconPolicyTests.cpp)
    add_dock_test(FanControlPolicyTests tests/FanControlPolicyTests.cpp)
    add_dock_test(PeripheralBatteryTests tests/PeripheralBatteryTests.cpp)
    add_dock_test(PerfBoostPolicyTests tests/PerfBoostPolicyTests.cpp)
    add_dock_test(HoverPreviewPolicyTests tests/HoverPreviewPolicyTests.cpp)
    add_dock_test(ScreenshotModelTests tests/ScreenshotModelTests.cpp)
    add_dock_test(IconDiskCacheTests tests/IconDiskCacheTests.cpp)
    add_dock_test(DockConfigTests tests/DockConfigTests.cpp src/DockConfig.cpp src/GroqProtocol.cpp)
    target_link_libraries(DockConfigTests PRIVATE ole32 shell32 advapi32 crypt32)
    # AI answer pipeline benchmark (streaming parse/convert, request JSON); not a CTest.
    add_dock_test(AiPipelineBench tests/AiPipelineBench.cpp src/AiMarkdown.cpp src/GroqProtocol.cpp)
    add_dock_test(FanControlBench tests/FanControlBench.cpp)
    add_dock_test(PerfBoostBench tests/PerfBoostBench.cpp)
    add_dock_test(BluetoothBench tests/BluetoothBench.cpp)
    add_dock_test(ScreenshotBench tests/ScreenshotBench.cpp)
    add_test(NAME AiMarkdownTests COMMAND AiMarkdownTests)
    add_test(NAME GroqProtocolTests COMMAND GroqProtocolTests)
    add_test(NAME WindowsSettingsCatalogTests COMMAND WindowsSettingsCatalogTests)
    add_test(NAME SearchAnimationTests COMMAND SearchAnimationTests)
    add_test(NAME DockReorderAnimationTests COMMAND DockReorderAnimationTests)
    add_test(NAME AudioPolicyTests COMMAND AudioPolicyTests)
    add_test(NAME BluetoothPolicyTests COMMAND BluetoothPolicyTests)
    add_test(NAME WakePolicyTests COMMAND WakePolicyTests)
    add_test(NAME ActiveDockPolicyTests COMMAND ActiveDockPolicyTests)
    add_test(NAME DeviceLostPolicyTests COMMAND DeviceLostPolicyTests)
    add_test(NAME WindowActivationPolicyTests COMMAND WindowActivationPolicyTests)
    add_test(NAME TrayIconPolicyTests COMMAND TrayIconPolicyTests)
    add_test(NAME FanControlPolicyTests COMMAND FanControlPolicyTests)
    add_test(NAME PeripheralBatteryTests COMMAND PeripheralBatteryTests)
    add_test(NAME PerfBoostPolicyTests COMMAND PerfBoostPolicyTests)
    add_test(NAME HoverPreviewPolicyTests COMMAND HoverPreviewPolicyTests)
    add_test(NAME ScreenshotModelTests COMMAND ScreenshotModelTests)
    add_test(NAME IconDiskCacheTests COMMAND IconDiskCacheTests)
    add_test(NAME DockConfigTests COMMAND DockConfigTests)
endif()

# Signed PawnIO IntelMSR blob header (third_party/pawnio/IntelMsrBin.h).
target_include_directories(Dock PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pawnio")

# --- NSIS installer -------------------------------------------------------
# Per-user install (no elevation) so silent auto-updates work without UAC:
#   cmake --build out --config Release --target installer
# Requires makensis on PATH (winget install NSIS.NSIS, or the CI job).
find_program(MAKENSIS_EXECUTABLE NAMES makensis makensis.exe)
if(MAKENSIS_EXECUTABLE)
    set(DOCK_INSTALLER_OUTPUT "${CMAKE_BINARY_DIR}/Hoverdock-Setup-${DOCK_EFFECTIVE_VERSION}.exe")
    # NSIS File does not match forward-slash paths, but CMake paths always use
    # them: stage the exe via cmake -E (which accepts either form) and hand
    # makensis native backslash paths only.
    file(TO_NATIVE_PATH "${CMAKE_BINARY_DIR}/staging/Dock.exe" DOCK_STAGED_EXE_NATIVE)
    file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}" DOCK_SRC_DIR_NATIVE)
    file(TO_NATIVE_PATH "${DOCK_INSTALLER_OUTPUT}" DOCK_INSTALLER_OUTPUT_NATIVE)
    file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/installer/hoverdock.nsi" DOCK_NSI_NATIVE)
    add_custom_target(installer
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/staging"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Dock>"
            "${CMAKE_BINARY_DIR}/staging/Dock.exe"
        COMMAND "${MAKENSIS_EXECUTABLE}"
            /DVERSION=${DOCK_EFFECTIVE_VERSION}
            "/DSRCBIN=${DOCK_STAGED_EXE_NATIVE}"
            "/DSRCDIR=${DOCK_SRC_DIR_NATIVE}"
            "/DOUTFILE=${DOCK_INSTALLER_OUTPUT_NATIVE}"
            "${DOCK_NSI_NATIVE}"
        DEPENDS Dock
        COMMENT "Building NSIS installer ${DOCK_INSTALLER_OUTPUT}"
        VERBATIM
    )
else()
    add_custom_target(installer
        COMMAND "${CMAKE_COMMAND}" -E echo "makensis not found on PATH; install NSIS to build the installer."
        COMMAND_EXPAND_LISTS
    )
endif()


