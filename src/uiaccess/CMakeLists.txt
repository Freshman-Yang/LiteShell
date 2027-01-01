# =============================================================================
# L5: LiteShell.UIAccess.exe (Minimal Headless UIAccess Input & Window Broker)
# Architectural Iron Rule:
# Strictly links ONLY LiteShell.Common and minimal Win32 libraries (kernel32,
# user32, advapi32, dwmapi). Zero UI, D2D/D3D, COM, Shell32, or WinRT.
# Only binary in LiteShell carrying uiAccess="true" in production builds.
# =============================================================================

set(LITESHELL_FILE_DESCRIPTION "LiteShell Headless UIAccess Input and Window Broker")
set(LITESHELL_INTERNAL_NAME "LiteShell.UIAccess")
set(LITESHELL_ORIGINAL_FILENAME "LiteShell.UIAccess.exe")
set(LITESHELL_UIACCESS_ICON_DEPS "")
if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
    set(LITESHELL_HAS_APP_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/app.ico" LITESHELL_APP_ICON_PATH)
    list(APPEND LITESHELL_UIACCESS_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
else()
    set(LITESHELL_HAS_APP_ICON 0)
    set(LITESHELL_APP_ICON_PATH "")
endif()

set(LITESHELL_UIACCESS_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/uiaccess_version.rc")
configure_file("${LITESHELL_RESOURCES_DIR}/version.rc.in" "${LITESHELL_UIACCESS_VERSION_RC}" @ONLY)
if(LITESHELL_UIACCESS_ICON_DEPS)
    set_source_files_properties("${LITESHELL_UIACCESS_VERSION_RC}" PROPERTIES OBJECT_DEPENDS "${LITESHELL_UIACCESS_ICON_DEPS}")
endif()

add_executable(LiteShell.UIAccess WIN32
    main.cpp
    "${CMAKE_SOURCE_DIR}/src/os/input/InputHookThread.cpp"
    "${LITESHELL_UIACCESS_VERSION_RC}"
    "${LITESHELL_UIACCESS_MANIFEST}"
)

target_compile_features(LiteShell.UIAccess PRIVATE cxx_std_20)

target_compile_definitions(LiteShell.UIAccess
    PRIVATE
        LITESHELL_STANDALONE_INPUT_HOOK=1
)

target_include_directories(LiteShell.UIAccess
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.UIAccess
    PRIVATE
        LiteShell.Common
        kernel32
        user32
        advapi32
        dwmapi
)

if(MSVC)
    target_link_options(LiteShell.UIAccess PRIVATE /MANIFESTUAC:NO)
endif()
