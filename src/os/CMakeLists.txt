# =============================================================================
# L1: LiteShell.OS (OS Adaptation, Protocol Parsers, Input Hook & System Utils)
# =============================================================================

add_library(LiteShell.OS STATIC
    pch.h
    window/Win32Window.h
    window/Win32Window.cpp
    window/ShellHooks.h
    window/ShellHooks.cpp
    window/WorkAreaManager.h
    window/WorkAreaManager.cpp
    protocol/TrayProtocolParser.h
    protocol/TrayProtocolParser.cpp
    protocol/TaskbarListProtocol.h
    protocol/TaskbarListProtocol.cpp
    input/InputHookThread.h
    input/InputHookThread.cpp
    system/ProcessLauncher.h
    system/ProcessLauncher.cpp
    system/WorkerProcess.h
    system/WorkerProcess.cpp
    system/FileSystemUtils.h
    system/FileSystemUtils.cpp
    system/DriveStorageUtils.h
    system/DriveStorageUtils.cpp
    system/GlobalMemoryGuard.h
    system/GlobalMemoryGuard.cpp
    system/PowerAndSession.h
    system/PowerAndSession.cpp
    system/StartupPipeline.h
    system/StartupInternal.h
    system/StartupCommandParser.cpp
    system/StartupAppxParser.cpp
    system/StartupPipeline.cpp
    services/LunarCalendarService.h
    services/LunarCalendarService.cpp
    services/RadioNetworkService.h
    services/RadioNetworkService.cpp
    services/NetworkAdvancedService.h
    services/NetworkAdvancedService.cpp
    services/BluetoothService.h
    services/BluetoothService.cpp
    services/AudioEndpointService.h
    services/AudioEndpointService.cpp
    services/DisplayBrightnessService.h
    services/DisplayBrightnessService.cpp
    services/NightLightService.h
    services/NightLightService.cpp
    services/KeepAwakeService.h
    services/KeepAwakeService.cpp
    services/CastService.h
    services/CastService.cpp
    services/NotificationListenerService.h
    services/NotificationListenerService.cpp
    services/SystemSettingsService.h
    services/SystemSettingsService.cpp
    services/StorageAndGraphicsService.h
    services/StorageAndGraphicsService.cpp
    services/SystemExtrasService.h
    services/SystemExtrasService.cpp
    services/DefenderSecurityService.h
    services/DefenderSecurityService.cpp
    services/WindowsUpdateService.h
    services/WindowsUpdateService.cpp
    services/InputSettingsService.h
    services/InputSettingsService.cpp
    services/OcrModelManager.h
    services/OcrModelManager.cpp
    services/GpuEncoderDiscovery.h
    services/GpuEncoderDiscovery.cpp
)

target_compile_features(LiteShell.OS PUBLIC cxx_std_20)

target_include_directories(LiteShell.OS
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.OS
    PUBLIC
        LiteShell.Common
        user32
        advapi32
        secur32
        shell32
        comctl32
        ole32
        oleaut32
        uuid
        propsys
        wbemuuid
        shlwapi
        dwmapi
        uxtheme
        imm32
        wtsapi32
        powrprof
        dxva2
        mpr
        cfgmgr32
        setupapi
        rstrtmgr
        xmllite
        windowsapp
    PRIVATE
        winhttp
        bcrypt
        wevtapi
)

# Generate shared Precompiled Header for LiteShell.OS and downstream L2~L5 targets
target_precompile_headers(LiteShell.OS
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/pch.h"
)
