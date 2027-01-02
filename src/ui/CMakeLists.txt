# =============================================================================
# L3: LiteShell.LiteUI (Windowless DirectUI Micro-Framework & Orthogonal Controls)
# =============================================================================

add_library(LiteShell.LiteUI STATIC
    Widget.h
    Widget.cpp
    LayoutEngine.h
    LayoutEngine.cpp
    VirtualizedViewport.h
    VirtualizedViewport.cpp
    AnimationScheduler.h
    AnimationScheduler.cpp
    SmoothScrollController.h
    controls/ButtonControl.h
    controls/ButtonControl.cpp
    controls/SplitTileControl.h
    controls/SplitTileControl.cpp
    controls/SliderControl.h
    controls/SliderControl.cpp
    controls/ToggleSwitchControl.h
    controls/ToggleSwitchControl.cpp
    controls/InlineEditBox.h
    controls/InlineEditBox.cpp
    controls/ScrollBarControl.h
    controls/ScrollBarControl.cpp
    controls/MarqueeSelectionBox.h
    controls/MarqueeSelectionBox.cpp
    controls/TooltipOverlay.h
    controls/TooltipOverlay.cpp
    controls/PopupMenuWindow.h
    controls/PopupMenuWindow.cpp
    controls/MessageDialogWindow.h
    controls/MessageDialogWindow.cpp
    controls/ItemCheckboxPainter.h
)

target_compile_features(LiteShell.LiteUI PUBLIC cxx_std_20)

target_include_directories(LiteShell.LiteUI
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.LiteUI
    PUBLIC
        LiteShell.Core
)

target_precompile_headers(LiteShell.LiteUI REUSE_FROM LiteShell.OS)
