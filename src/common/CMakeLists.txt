# =============================================================================
# L0: LiteShell.Common (Zero-Dependency Shared Header-Only Contract Layer)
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
)
