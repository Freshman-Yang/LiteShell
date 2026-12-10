add_library(LiteShell.Plugin.ScreenCapture STATIC
    ScreenCapturePlugin.h
    ScreenCapturePlugin.cpp
    common/CaptureTypes.h
    common/CaptureCommon.h
    common/CaptureCommon.cpp
    common/RecordPathUtils.h
    common/RecordPathUtils.cpp
    common/SelectionOverlayWindow.h
    common/SelectionOverlayWindow.cpp
    snip/SnipSession.h
    snip/SnipSession.cpp
    record/CaptureClock.h
    record/CaptureClock.cpp
    record/AudioDeviceEnumerator.cpp
    record/RecordSession.h
    record/RecordSession.cpp
    record/RecordControlWindow.h
    record/RecordControlWindow.cpp
    record/RecordTargetIndicatorWindow.h
    record/RecordTargetIndicatorWindow.cpp
    ocr/PpOcrEngine.h
    ocr/PpOcrWorkerClient.cpp
    ocr/TextExtractSession.h
    ocr/TextExtractSession.cpp
)

target_compile_features(LiteShell.Plugin.ScreenCapture PUBLIC cxx_std_20)

target_precompile_headers(LiteShell.Plugin.ScreenCapture REUSE_FROM LiteShell.OS)

target_include_directories(LiteShell.Plugin.ScreenCapture
    PUBLIC
        ${CMAKE_SOURCE_DIR}/src
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(LiteShell.Plugin.ScreenCapture
    PUBLIC
        LiteShell.Core
    PRIVATE
        dwmapi
        ole32
        mmdevapi
        propsys
)
