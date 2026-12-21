# =============================================================================
# L5: LiteShell.Setup.exe (Zero-Dependency Native Deployment Launcher)
# Thin C++20 console wrapper around co-located Deploy.ps1 so users can
# double-click to install without hitting Notepad association or PowerShell
# execution policy blocks.
# =============================================================================

set(LITESHELL_FILE_DESCRIPTION "LiteShell Setup Launcher")
set(LITESHELL_INTERNAL_NAME "LiteShell.Setup")
set(LITESHELL_ORIGINAL_FILENAME "LiteShell.Setup.exe")
set(LITESHELL_SETUP_ICON_DEPS "")
if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
    set(LITESHELL_HAS_APP_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/app.ico" LITESHELL_APP_ICON_PATH)
    list(APPEND LITESHELL_SETUP_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
else()
    set(LITESHELL_HAS_APP_ICON 0)
    set(LITESHELL_APP_ICON_PATH "")
endif()

set(LITESHELL_SETUP_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/setup_version.rc")
configure_file("${LITESHELL_RESOURCES_DIR}/version.rc.in" "${LITESHELL_SETUP_VERSION_RC}" @ONLY)
if(LITESHELL_SETUP_ICON_DEPS)
    set_source_files_properties("${LITESHELL_SETUP_VERSION_RC}" PROPERTIES OBJECT_DEPENDS "${LITESHELL_SETUP_ICON_DEPS}")
endif()

add_executable(LiteShell.Setup
    main.cpp
    "${LITESHELL_SETUP_VERSION_RC}"
    "${LITESHELL_RESOURCES_DIR}/manifests/setup.manifest"
)

target_compile_features(LiteShell.Setup PRIVATE cxx_std_20)

target_include_directories(LiteShell.Setup
    PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.Setup
    PRIVATE
        kernel32
        user32
        advapi32
        shell32
        bcrypt
        crypt32
)

if(MSVC)
    target_link_options(LiteShell.Setup PRIVATE /MANIFESTUAC:NO)
endif()
