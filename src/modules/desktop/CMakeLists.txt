# =============================================================================
# L4: LiteShell.Module.Desktop (3.1 Desktop Host, Dual Wallpaper & Icon Grid)
# =============================================================================

add_library(LiteShell.Module.Desktop STATIC
    DesktopModule.h
    DesktopModule.cpp
    WallpaperRenderer.h
    WallpaperRenderer.cpp
    DesktopGridView.h
    DesktopGridView.cpp
    DesktopStateStore.h
    DesktopStateStore.cpp
)

target_compile_features(LiteShell.Module.Desktop PUBLIC cxx_std_20)

# 7.2.2 L4 Module Header Isolation Contract:
# Internal headers are strictly PRIVATE; only src/ is exposed PUBLIC so
# LiteShell.Host can include "modules/desktop/DesktopModule.h".
target_include_directories(LiteShell.Module.Desktop
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Module.Desktop
    PUBLIC
        LiteShell.ShellView
)

target_precompile_headers(LiteShell.Module.Desktop REUSE_FROM LiteShell.OS)
