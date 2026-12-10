# =============================================================================
# L5: LiteShell.Worker.exe (Ephemeral Out-of-Process Isolation Worker)
# Hosts crash-prone external runtimes (ONNX Runtime OCR, Media Foundation
# hardware video encoders, WGC/DXGI/WASAPI recording pipeline) outside
# LiteShell.Host.exe so driver/runtime faults never crash the desktop shell
# and idle memory residency remains strictly zero.
# =============================================================================

set(LITESHELL_FILE_DESCRIPTION "LiteShell Isolated Worker Process")
set(LITESHELL_INTERNAL_NAME "LiteShell.Worker")
set(LITESHELL_ORIGINAL_FILENAME "LiteShell.Worker.exe")
set(LITESHELL_WORKER_ICON_DEPS "")
if(EXISTS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
    set(LITESHELL_HAS_APP_ICON 1)
    file(TO_CMAKE_PATH "${LITESHELL_RESOURCES_DIR}/icons/app.ico" LITESHELL_APP_ICON_PATH)
    list(APPEND LITESHELL_WORKER_ICON_DEPS "${LITESHELL_RESOURCES_DIR}/icons/app.ico")
else()
    set(LITESHELL_HAS_APP_ICON 0)
    set(LITESHELL_APP_ICON_PATH "")
endif()

set(LITESHELL_WORKER_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/worker_version.rc")
configure_file("${LITESHELL_RESOURCES_DIR}/version.rc.in" "${LITESHELL_WORKER_VERSION_RC}" @ONLY)
if(LITESHELL_WORKER_ICON_DEPS)
    set_source_files_properties("${LITESHELL_WORKER_VERSION_RC}" PROPERTIES OBJECT_DEPENDS "${LITESHELL_WORKER_ICON_DEPS}")
endif()

add_executable(LiteShell.Worker WIN32
    main.cpp
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/common/RecordPathUtils.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/common/RecordPathUtils.cpp"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/CaptureClock.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/CaptureClock.cpp"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/WgcVideoCapturer.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/WgcVideoCapturer.cpp"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/WasapiAudioCapturer.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/WasapiAudioCapturer.cpp"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/MediaOutputMuxer.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/record/MediaOutputMuxer.cpp"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/ocr/PpOcrEngine.h"
    "${CMAKE_SOURCE_DIR}/src/plugins/screen_capture/ocr/PpOcrEngine.cpp"
    "${LITESHELL_WORKER_VERSION_RC}"
    "${LITESHELL_WORKER_MANIFEST}"
)

target_compile_features(LiteShell.Worker PRIVATE cxx_std_20)

target_precompile_headers(LiteShell.Worker REUSE_FROM LiteShell.OS)

target_include_directories(LiteShell.Worker
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/include"
)

target_link_libraries(LiteShell.Worker
    PRIVATE
        LiteShell.OS
        d3d11
        dxgi
        dwmapi
        ole32
        mmdevapi
        avrt
        mfplat
        mfreadwrite
        mfuuid
        propsys
)

if(MSVC)
    target_link_options(LiteShell.Worker PRIVATE
        /MANIFESTUAC:NO
        /DELAYLOAD:mfplat.dll
        /DELAYLOAD:mfreadwrite.dll
        /DELAYLOAD:avrt.dll
    )
    target_link_libraries(LiteShell.Worker PRIVATE delayimp)
endif()
