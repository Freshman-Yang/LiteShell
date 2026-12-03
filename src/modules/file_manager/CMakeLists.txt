add_library(LiteShell.Module.FileManager STATIC
    FileManagerStateStore.h
    FileManagerStateStore.cpp
    DirectoryEnumerator.h
    DirectoryEnumerator.cpp
    TabBarController.h
    TabBarController.cpp
    AddressBreadcrumbBar.h
    AddressBreadcrumbBar.cpp
    ExplorerSurfacePalette.h
    ExplorerCommandBar.h
    ExplorerCommandBar.cpp
    NavigationSidebarView.h
    NavigationSidebarView.cpp
    FileListViewport.h
    FileListViewport.cpp
    FileExplorerWindow.h
    FileExplorerWindow.cpp
    ThisPcDrivesView.h
    ThisPcDrivesView.cpp
    RecycleBinView.h
    RecycleBinView.cpp
    DualTrackSearchEngine.h
    DualTrackSearchEngine.cpp
    PreviewPaneHost.h
    PreviewPaneHost.cpp
    ZipArchiveReader.h
    ZipArchiveReader.cpp
    FileManagerModule.h
    FileManagerModule.cpp
)

target_include_directories(LiteShell.Module.FileManager
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(LiteShell.Module.FileManager
    PUBLIC
        LiteShell.ShellView
    PRIVATE
        cfgmgr32
        rstrtmgr
        setupapi
        wevtapi
)

target_precompile_headers(LiteShell.Module.FileManager REUSE_FROM LiteShell.OS)
