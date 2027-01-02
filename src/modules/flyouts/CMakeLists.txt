# =============================================================================
# L4 Module: LiteShell.Module.Flyouts (Calendar, Quick Settings & OSD)
# =============================================================================

add_library(LiteShell.Module.Flyouts STATIC
    FlyoutsModule.h
    FlyoutsModule.cpp
    LunarCalendar.h
    LunarCalendar.cpp
    CalendarFlyoutWindow.h
    CalendarFlyoutWindow.cpp
    QuickSettingsStyle.h
    QuickSettingsWindow.h
    QuickSettingsWindow.cpp
    AudioOutputSubView.h
    AudioOutputSubView.cpp
    WifiSubView.h
    WifiSubView.cpp
    BluetoothSubView.h
    BluetoothSubView.cpp
    HotspotSubView.h
    HotspotSubView.cpp
    ProjectionSubView.h
    ProjectionSubView.cpp
    CastSubView.h
    CastSubView.cpp
    NightLightSubView.h
    NightLightSubView.cpp
    KeepAwakeSubView.h
    KeepAwakeSubView.cpp
    AccessibilitySubView.h
    AccessibilitySubView.cpp
    MiniOsdOverlayWindow.h
    MiniOsdOverlayWindow.cpp
    NotificationToastWindow.h
    NotificationToastWindow.cpp
    NotificationCenterWindow.h
    NotificationCenterWindow.cpp
    RunDialogWindow.h
    RunDialogWindow.cpp
    OpenWithDialogWindow.h
    OpenWithDialogWindow.cpp
    SettingsDialogWindow.h
    SettingsDialogWindow.cpp
    settings/SettingsDialogInternal.h
    settings/SettingsRootWidget.cpp
    settings/SettingsTabPersonalization.cpp
    settings/SettingsTabTaskbar.cpp
    settings/SettingsTabDisplay.cpp
    settings/SettingsTabDevices.cpp
    settings/SettingsTabNetwork.cpp
    settings/SettingsTabTimeLanguage.cpp
    settings/SettingsTabSecurity.cpp
    settings/SettingsTabWindowsUpdate.cpp
    settings/SettingsTabAbout.cpp
    settings/SettingsTabLiteShell.cpp
    DiagnosticBundleExporter.h
    DiagnosticBundleExporter.cpp
    UpdateService.h
    UpdateService.cpp
)

target_include_directories(LiteShell.Module.Flyouts
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Module.Flyouts
    PUBLIC
        LiteShell.ShellView
    PRIVATE
        winhttp
        bcrypt
        crypt32
        winmm
)

target_precompile_headers(LiteShell.Module.Flyouts REUSE_FROM LiteShell.OS)
