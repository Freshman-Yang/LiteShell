# =============================================================================
# L2: LiteShell.Core (Part A & Part B: Core Services + Shared D2D Render Engine)
# =============================================================================

add_library(LiteShell.Core STATIC
    async/ThreadPool.h
    async/ThreadPool.cpp
    text/GeneratedPinyinMap.inc
    text/PinyinMatcher.h
    text/PinyinMatcher.cpp
    bus/IShellModule.h
    bus/EventBus.h
    bus/EventBus.cpp
    config/ConfigCenter.h
    config/ConfigCenter.cpp
    config/ThemeManager.h
    config/ThemeManager.cpp
    render/RenderEngine.h
    render/RenderEngine.cpp
    render/SwapChainSurface.h
    render/SwapChainSurface.cpp
    render/BrushAndFontCache.h
    render/BrushAndFontCache.cpp
    render/TextureResourcePool.h
    render/TextureResourcePool.cpp
    render/WallpaperThumbCache.h
    render/WallpaperThumbCache.cpp
)

target_compile_features(LiteShell.Core PUBLIC cxx_std_20)

target_include_directories(LiteShell.Core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.Core
    PUBLIC
        LiteShell.OS
        d2d1
        d3d11
        dxgi
        dcomp
        dwrite
        windowscodecs
        shcore
)

target_precompile_headers(LiteShell.Core REUSE_FROM LiteShell.OS)
