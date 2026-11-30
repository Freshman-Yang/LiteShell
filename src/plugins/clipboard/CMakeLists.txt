add_library(LiteShell.Plugin.Clipboard STATIC
    ClipboardPlugin.h
    ClipboardPlugin.cpp
    ClipboardFlyoutWindow.h
    ClipboardFlyoutWindow.cpp
    ClipboardFlyoutRender.cpp
    ui/ThemeAndLayout.h
    ui/VirtualListLayout.h
    ui/VirtualListLayout.cpp
    clipboard/ClipboardMonitor.h
    clipboard/ClipboardMonitor.cpp
    clipboard/HtmlFormatProcessor.h
    clipboard/HtmlFormatProcessor.cpp
    clipboard/ImageCodecWic.h
    clipboard/ImageCodecWic.cpp
    clipboard/OfficePolicy.h
    clipboard/OfficePolicy.cpp
    storage/StorageManager.h
    storage/StorageManager.cpp
    interaction/CaretLocator.h
    interaction/CaretLocator.cpp
    interaction/InputInjector.h
    interaction/InputInjector.cpp
    interaction/OleDragDrop.h
    interaction/OleDragDrop.cpp
)

target_compile_features(LiteShell.Plugin.Clipboard PUBLIC cxx_std_20)

target_precompile_headers(LiteShell.Plugin.Clipboard REUSE_FROM LiteShell.OS)

target_include_directories(LiteShell.Plugin.Clipboard
    PUBLIC
        ${CMAKE_SOURCE_DIR}/src
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(LiteShell.Plugin.Clipboard
    PUBLIC
        LiteShell.ShellView
    PRIVATE
        imm32
        ole32
        oleacc
        winmm
)
