add_library(LiteShell.Module.Taskbar STATIC
    TaskbarModule.h
    TaskbarModule.cpp
    TaskbarWindow.h
    TaskbarWindow.cpp
    WindowTracker.h
    WindowTracker.cpp
    AppButtonsStripView.h
    AppButtonsStripView.cpp
    StatusAreaStripView.h
    StatusAreaStripView.cpp
    TrayOverflowFlyout.h
    TrayOverflowFlyout.cpp
    ThumbnailPeekFlyout.h
    ThumbnailPeekFlyout.cpp
    AltTabSwitcherWindow.h
    AltTabSwitcherWindow.cpp
    TaskbarContextMenus.h
    TaskbarContextMenus.cpp
    PinnedTrayStateStore.h
    PinnedTrayStateStore.cpp
    TaskbarTooltipPopup.h
    TaskbarTooltipPopup.cpp
    UsbEjectController.h
    UsbEjectController.cpp
)

target_include_directories(LiteShell.Module.Taskbar
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Module.Taskbar
    PUBLIC
        LiteShell.ShellView
)

target_precompile_headers(LiteShell.Module.Taskbar
    REUSE_FROM
        LiteShell.OS
)
