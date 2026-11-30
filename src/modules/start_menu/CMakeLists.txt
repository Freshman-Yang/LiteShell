# =============================================================================
# L4: LiteShell.Module.StartMenu (3.3 Start Menu Module)
# Strict physical isolation: internal headers are PRIVATE; only src/ is exposed
# so Host can include "modules/start_menu/StartMenuModule.h".
# =============================================================================

add_library(LiteShell.Module.StartMenu STATIC
    StartMenuModule.h
    StartMenuModule.cpp
    StartMenuState.h
    StartPinnedGridView.h
    StartPinnedGridView.cpp
    StartAllAppsView.h
    StartAllAppsView.cpp
    StartBottomBarView.h
    StartBottomBarView.cpp
)

target_compile_features(LiteShell.Module.StartMenu PUBLIC cxx_std_20)

target_include_directories(LiteShell.Module.StartMenu
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Module.StartMenu
    PUBLIC
        LiteShell.ShellView
)

target_precompile_headers(LiteShell.Module.StartMenu REUSE_FROM LiteShell.OS)
