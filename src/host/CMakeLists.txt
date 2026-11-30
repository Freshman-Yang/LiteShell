# =============================================================================
# L5: LiteShell.Host.exe (Core Shell Host Process & Global Window Scheduler)
# =============================================================================

set(LITESHELL_FILE_DESCRIPTION "LiteShell Core Host Process")
set(LITESHELL_INTERNAL_NAME "LiteShell.Host")
set(LITESHELL_ORIGINAL_FILENAME "LiteShell.Host.exe")
set(LITESHELL_HOST_ICON_DEPS "")
if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
    set(LITESHELL_HAS_APP_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/app.ico" LITESHELL_APP_ICON_PATH)
    list(APPEND LITESHELL_HOST_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
else()
    set(LITESHELL_HAS_APP_ICON 0)
    set(LITESHELL_APP_ICON_PATH "")
endif()

if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/launcher_icon.ico")
    set(LITESHELL_HAS_LAUNCHER_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/launcher_icon.ico" LITESHELL_LAUNCHER_ICON_PATH)
    list(APPEND LITESHELL_HOST_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/launcher_icon.ico")
else()
    set(LITESHELL_HAS_LAUNCHER_ICON 0)
    set(LITESHELL_LAUNCHER_ICON_PATH "")
endif()

set(LITESHELL_HOST_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/host_version.rc")
configure_file("${LITESHELL_RESOURCES_DIR}/version.rc.in" "${LITESHELL_HOST_VERSION_RC}" @ONLY)
if(LITESHELL_HOST_ICON_DEPS)
    set_source_files_properties("${LITESHELL_HOST_VERSION_RC}" PROPERTIES OBJECT_DEPENDS "${LITESHELL_HOST_ICON_DEPS}")
endif()

add_executable(LiteShell.Host WIN32
    main.cpp
    ShellHostApp.h
    ShellHostApp.cpp
    HotkeyRouter.h
    HotkeyRouter.cpp
    SnapLayoutOverlay.h
    SnapLayoutOverlay.cpp
    WindowSnapManager.h
    WindowSnapManager.cpp
    "${LITESHELL_HOST_VERSION_RC}"
    "${LITESHELL_HOST_MANIFEST}"
)

target_compile_features(LiteShell.Host PRIVATE cxx_std_20)

target_include_directories(LiteShell.Host
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.Host
    PRIVATE
        LiteShell.Module.Desktop
        LiteShell.Module.Taskbar
        LiteShell.Module.StartMenu
        LiteShell.Module.Flyouts
        LiteShell.Module.FileManager
        LiteShell.Plugin.Launcher
        LiteShell.Plugin.Clipboard
        LiteShell.Plugin.ScreenCapture
        dbghelp
)

target_precompile_headers(LiteShell.Host REUSE_FROM LiteShell.OS)

if(MSVC)
    # Disable linker's auto-generated default UAC snippet (uiAccess='false') so mt.exe
    # cleanly embeds host.debug.manifest / host.prod.manifest (uiAccess='true') without LNK1327.
    # Delay-load screen-recording Media Foundation / MMCSS libraries with unload support so they
    # cost zero memory until recording starts and can be unloaded after recording finishes.
    target_link_options(LiteShell.Host PRIVATE
        /MANIFESTUAC:NO
        /DELAYLOAD:mfplat.dll
        /DELAYLOAD:mfreadwrite.dll
        /DELAYLOAD:avrt.dll
        /DELAY:UNLOAD
    )
endif()

# Copy default TOML configuration templates alongside the binary output directory
if(EXISTS "${LITESHELL_CONFIG_DEFAULTS_DIR}")
    add_custom_command(TARGET LiteShell.Host POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${LITESHELL_CONFIG_DEFAULTS_DIR}"
            "$<TARGET_FILE_DIR:LiteShell.Host>/resources/config_defaults"
        COMMENT "Copying default TOML configuration templates to output directory"
    )
endif()
