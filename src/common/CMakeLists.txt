# =============================================================================
# L0: LiteShell.Log (Zero-Dependency Win32 Lightweight Logger & Dump Retention)
# =============================================================================

add_library(LiteShell.Log STATIC
    Logger.h
    Logger.cpp
)

target_compile_features(LiteShell.Log PUBLIC cxx_std_20)

target_include_directories(LiteShell.Log
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.Log
    PRIVATE
        kernel32
        advapi32
)

# =============================================================================
# L0: LiteShell.Common (Zero-Dependency Shared Contract Layer)
# =============================================================================

add_library(LiteShell.Common INTERFACE)

target_compile_features(LiteShell.Common INTERFACE cxx_std_20)

target_include_directories(LiteShell.Common
    INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/third_party/wil/include"
        "${CMAKE_SOURCE_DIR}/third_party/tomlplusplus/include"
)

target_link_libraries(LiteShell.Common
    INTERFACE
        LiteShell.Log
)

target_sources(LiteShell.Common
    INTERFACE
        FILE_SET HEADERS
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
        FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/Constants.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/Types.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/Hash.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/I18n.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/ImeCompat.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/Logger.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/ProcessPriority.h"
)
