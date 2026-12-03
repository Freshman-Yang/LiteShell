# =============================================================================
# L5: LiteShell.Watchdog.exe (Minimal Independent Supervisor & Recovery Process)
# Architectural Iron Rule:
# Strictly links ONLY LiteShell.Common and basic Win32 libraries (kernel32,
# user32, advapi32, dbghelp). Zero UI, D2D, COM, Shell32, or WinRT dependencies.
# =============================================================================

set(LITESHELL_FILE_DESCRIPTION "LiteShell Minimal Watchdog and Recovery Process")
set(LITESHELL_INTERNAL_NAME "LiteShell.Watchdog")
set(LITESHELL_ORIGINAL_FILENAME "LiteShell.Watchdog.exe")
set(LITESHELL_WATCHDOG_ICON_DEPS "")
if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
    set(LITESHELL_HAS_APP_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/app.ico" LITESHELL_APP_ICON_PATH)
    list(APPEND LITESHELL_WATCHDOG_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
else()
    set(LITESHELL_HAS_APP_ICON 0)
    set(LITESHELL_APP_ICON_PATH "")
endif()
set(LITESHELL_HAS_LAUNCHER_ICON 0)
set(LITESHELL_LAUNCHER_ICON_PATH "")

set(LITESHELL_WATCHDOG_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/watchdog_version.rc")
configure_file("${LITESHELL_RESOURCES_DIR}/version.rc.in" "${LITESHELL_WATCHDOG_VERSION_RC}" @ONLY)
if(LITESHELL_WATCHDOG_ICON_DEPS)
    set_source_files_properties("${LITESHELL_WATCHDOG_VERSION_RC}" PROPERTIES OBJECT_DEPENDS "${LITESHELL_WATCHDOG_ICON_DEPS}")
endif()

add_executable(LiteShell.Watchdog WIN32
    main.cpp
    EmergencyHotkeys.h
    EmergencyHotkeys.cpp
    MsixExtBridgeServer.h
    MsixExtBridgeServer.cpp
    MediumShellBridgeServer.h
    MediumShellBridgeServer.cpp
    MediumLaunchBridgeServer.h
    MediumLaunchBridgeServer.cpp
    ShellInstaller.h
    ShellInstaller.cpp
    "${LITESHELL_WATCHDOG_VERSION_RC}"
    "${LITESHELL_WATCHDOG_MANIFEST}"
)

target_compile_features(LiteShell.Watchdog PRIVATE cxx_std_20)

target_include_directories(LiteShell.Watchdog
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.Watchdog
    PRIVATE
        LiteShell.Common
        kernel32
        user32
        advapi32
        dbghelp
)

if(MSVC)
    target_link_options(LiteShell.Watchdog PRIVATE /MANIFESTUAC:NO)
endif()
