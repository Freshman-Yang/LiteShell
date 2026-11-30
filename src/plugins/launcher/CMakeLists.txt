# =============================================================================
# L4: LiteShell.Plugin.Launcher (Win+S Fast App, UWP, Settings & Command Search)
# =============================================================================

add_library(LiteShell.ThirdParty.TinyExpr STATIC
    "${CMAKE_SOURCE_DIR}/third_party/tinyexpr/src/tinyexpr.c"
)

target_include_directories(LiteShell.ThirdParty.TinyExpr
    PUBLIC
        "${CMAKE_SOURCE_DIR}/third_party/tinyexpr/include"
)

target_compile_definitions(LiteShell.ThirdParty.TinyExpr
    PRIVATE
        TE_POW_FROM_RIGHT
        TE_MAX_DEPTH=64
)

if(MSVC)
    target_compile_options(LiteShell.ThirdParty.TinyExpr PRIVATE
        /wd4055
        /wd4152
        /wd4200
        /wd4201
        /wd4244
        /wd4706
    )
endif()

add_library(LiteShell.Plugin.Launcher STATIC
    CalculatorEvaluator.h
    CalculatorEvaluator.cpp
    LauncherPlugin.h
    LauncherPlugin.cpp
    LauncherFlyoutWindow.h
    LauncherFlyoutWindow.cpp
    LauncherIconManager.h
    LauncherIconManager.cpp
    ProcessHelper.h
    ProcessHelper.cpp
    SearchManager.h
    SearchManager.cpp
    providers/SettingsProvider.h
    providers/Win32Provider.h
    providers/Win32Provider.cpp
    providers/UwpProvider.h
    providers/UwpProvider.cpp
)

target_compile_features(LiteShell.Plugin.Launcher PUBLIC cxx_std_20)

target_include_directories(LiteShell.Plugin.Launcher
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Plugin.Launcher
    PUBLIC
        LiteShell.ShellView
    PRIVATE
        LiteShell.ThirdParty.TinyExpr
        comctl32
        imm32
        dwmapi
        shcore
        uxtheme
)

target_precompile_headers(LiteShell.Plugin.Launcher REUSE_FROM LiteShell.OS)
