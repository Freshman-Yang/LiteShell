# =============================================================================
# L3.5: LiteShell.ShellView (Shared Shell Namespace, Icons, Pinned, Menu, DragDrop & FileOp)
# =============================================================================

add_library(LiteShell.ShellView STATIC
    AppCatalogBridge.h
    DesktopNamespaceModel.h
    DesktopNamespaceModel.cpp
    CloudSyncRootManager.h
    CloudSyncRootManager.cpp
    ThisPcNamespaceManager.h
    ThisPcNamespaceManager.cpp
    PortableDeviceManager.h
    PortableDeviceManager.cpp
    IconExtractionPipeline.h
    IconExtractionPipeline.cpp
    PinnedItemsManager.h
    PinnedItemsManager.cpp
    Win11StartMenuMigrator.h
    Win11StartMenuMigrator.cpp
    NativeContextMenuHost.h
    NativeContextMenuHost.cpp
    ShellContextExtensionManager.h
    ShellContextExtensionManager.cpp
    OpenWithManager.h
    OpenWithManager.cpp
    FileOperationEngine.h
    FileOperationEngine.cpp
    OleDragDropEngine.h
    OleDragDropEngine.cpp
    InlineRenameController.h
    InlineRenameController.cpp
)

target_compile_features(LiteShell.ShellView PUBLIC cxx_std_20)

target_include_directories(LiteShell.ShellView
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(LiteShell.ShellView
    PUBLIC
        LiteShell.LiteUI
        mpr
        bcrypt
        cldapi
        portabledeviceguids
)

target_precompile_headers(LiteShell.ShellView REUSE_FROM LiteShell.OS)
