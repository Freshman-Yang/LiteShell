add_library(LiteShell.Plugin.ScreenCapture STATIC
    ScreenCapturePlugin.h
    ScreenCapturePlugin.cpp
    common/CaptureTypes.h
    common/CaptureCommon.h
    common/CaptureCommon.cpp
    common/SelectionOverlayWindow.h
    common/SelectionOverlayWindow.cpp
    snip/SnipSession.h
    snip/SnipSession.cpp
    record/RecordSession.h
    record/RecordSession.cpp
    record/WgcVideoCapturer.h
    record/WgcVideoCapturer.cpp
    record/WasapiAudioCapturer.h
    record/WasapiAudioCapturer.cpp
    record/MediaOutputMuxer.h
    record/MediaOutputMuxer.cpp
    record/RecordControlWindow.h
    record/RecordControlWindow.cpp
    record/RecordTargetIndicatorWindow.h
    record/RecordTargetIndicatorWindow.cpp
    ocr/PpOcrEngine.h
    ocr/PpOcrEngine.cpp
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
        ${CMAKE_SOURCE_DIR}/third_party/onnxruntime/include
)

target_link_libraries(LiteShell.Plugin.ScreenCapture
    PUBLIC
        LiteShell.Core
    PRIVATE
        dwmapi
        ole32
        mmdevapi
        avrt
        mfplat
        mfreadwrite
        mfuuid
        propsys
        $<$<CXX_COMPILER_ID:MSVC>:delayimp>
)
