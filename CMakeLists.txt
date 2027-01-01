cmake_minimum_required(VERSION 3.24)

# Resolve project version:
#   1. Explicit -DLITESHELL_VERSION=X.Y.Z (used by CI on release tags)
#   2. Exact git tag vX.Y.Z on HEAD (for tagged local builds)
#   3. Fallback baseline version 1.0.0
set(LITESHELL_VERSION "" CACHE STRING "Override LiteShell semantic version (X.Y.Z)")
set(LITESHELL_PROJECT_VERSION "${LITESHELL_VERSION}")
if(NOT LITESHELL_PROJECT_VERSION)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --exact-match --match "v[0-9]*.[0-9]*.[0-9]*"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE LITESHELL_GIT_TAG
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE LITESHELL_GIT_TAG_RC
        )
        if(LITESHELL_GIT_TAG_RC EQUAL 0 AND LITESHELL_GIT_TAG MATCHES "^v([0-9]+\\.[0-9]+\\.[0-9]+)$")
            set(LITESHELL_PROJECT_VERSION "${CMAKE_MATCH_1}")
        endif()
    endif()
endif()
string(REGEX REPLACE "^[vV]" "" LITESHELL_PROJECT_VERSION "${LITESHELL_PROJECT_VERSION}")
if(NOT LITESHELL_PROJECT_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    set(LITESHELL_PROJECT_VERSION "1.0.0")
endif()

project(LiteShell
    VERSION ${LITESHELL_PROJECT_VERSION}
    DESCRIPTION "Lightweight Windows 11 Custom Shell"
    LANGUAGES C CXX RC
)

# -----------------------------------------------------------------------------
# Global Build Options
# -----------------------------------------------------------------------------
option(LITESHELL_ENABLE_UIACCESS "Embed uiAccess=true manifest for production deployment" OFF)

# -----------------------------------------------------------------------------
# Language Standard & Global Target Properties
# -----------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# LiteShell does not use C++20 modules; disable per-TU cl.exe -scanDependencies passes under CMake 3.28+ / Ninja.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Statically link MSVC runtime (/MT in Release, /MTd in Debug) so LiteShell.Host.exe
# and LiteShell.Watchdog.exe have zero external VCRUNTIME140/MSVCP140/UCRT DLL
# dependencies on clean Windows 11 installations without VC++ Redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# -----------------------------------------------------------------------------
# Global Definitions & MSVC Compiler / Linker Flags
# -----------------------------------------------------------------------------
add_compile_definitions(
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    LITESHELL_VERSION_STR="${PROJECT_VERSION}"
    LITESHELL_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    LITESHELL_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    LITESHELL_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

if(MSVC)
    add_compile_options(
        /utf-8
        /W4
        /permissive-
        /EHsc
        /Zc:__cplusplus
        /Zc:inline
    )
    if(NOT CMAKE_GENERATOR MATCHES "Ninja")
        add_compile_options(/MP)
    endif()

    # Keep baseline x64 (SSE2) globally so x64 builds run cleanly on non-AVX2 CPUs/VMs;
    # hot SIMD paths (e.g. DualTrackSearchEngine) use MSVC <immintrin.h> AVX2 intrinsics
    # guarded by runtime CPUID + OS XGETBV checks. ARM64 natively maps to NEON.

    # Release optimization & hardening flags: intrinsic expansion, function-level & global data
    # sections, Control Flow Guard (/guard:cf on x64 & ARM64), plus embedded C7 debug info (/Z7)
    # so Release links clean external .pdb symbols without Ninja parallel vc140.pdb lock contention.
    add_compile_options(
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Oi>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Gy>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Gw>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/guard:cf>
        $<$<CONFIG:Release,MinSizeRel>:/Z7>
    )

    # Release linker flags: external PDB symbols (not packaged into release zips),
    # Control Flow Guard (/GUARD:CF), strip unreferenced symbols, fold identical COMDATs,
    # and strip local PDB paths for /Brepro.
    add_link_options(
        $<$<CONFIG:Release,MinSizeRel>:/DEBUG:FULL>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/PDBALTPATH:%_PDB%>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/GUARD:CF>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/OPT:REF>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/OPT:ICF>
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Brepro>
    )
endif()

# -----------------------------------------------------------------------------
# Version & Manifest Resource Paths Exported to Subdirectories
# -----------------------------------------------------------------------------
set(LITESHELL_RESOURCES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources")
set(LITESHELL_CONFIG_DEFAULTS_DIR "${LITESHELL_RESOURCES_DIR}/config_defaults")
set(LITESHELL_WORKER_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/worker.manifest")
if(LITESHELL_ENABLE_UIACCESS)
    set(LITESHELL_WATCHDOG_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/watchdog.prod.manifest")
    set(LITESHELL_HOST_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/host.prod.manifest")
    set(LITESHELL_UIACCESS_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/uiaccess.prod.manifest")
else()
    set(LITESHELL_WATCHDOG_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/watchdog.debug.manifest")
    set(LITESHELL_HOST_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/host.debug.manifest")
    set(LITESHELL_UIACCESS_MANIFEST "${LITESHELL_RESOURCES_DIR}/manifests/uiaccess.debug.manifest")
endif()

# -----------------------------------------------------------------------------
# Layered Subdirectory Topology (DAG)
# Wrapped with EXISTS checks so early build steps configure & compile cleanly
# before downstream module directories are created.
# -----------------------------------------------------------------------------

# L0: Zero-dependency shared contracts (INTERFACE)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/common/CMakeLists.txt")
    add_subdirectory(src/common)
endif()

# L1: OS adaptation & system services (STATIC, owns shared PCH)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/os/CMakeLists.txt")
    add_subdirectory(src/os)
endif()

# L2: Core infrastructure & shared D2D render engine (STATIC)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/CMakeLists.txt")
    add_subdirectory(src/core)
endif()

# L3: Windowless UI micro-framework (STATIC)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/CMakeLists.txt")
    add_subdirectory(src/ui)
endif()

# L3.5: Shared shell view & file operation engine (STATIC)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/shell_view/CMakeLists.txt")
    add_subdirectory(src/shell_view)
endif()

# L4: Core shell modules (STATIC, PRIVATE include isolation)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/desktop/CMakeLists.txt")
    add_subdirectory(src/modules/desktop)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/taskbar/CMakeLists.txt")
    add_subdirectory(src/modules/taskbar)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/start_menu/CMakeLists.txt")
    add_subdirectory(src/modules/start_menu)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/flyouts/CMakeLists.txt")
    add_subdirectory(src/modules/flyouts)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/file_manager/CMakeLists.txt")
    add_subdirectory(src/modules/file_manager)
endif()

# L4: Cohesive feature plugins (STATIC, PRIVATE include isolation)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/launcher/CMakeLists.txt")
    add_subdirectory(src/plugins/launcher)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/clipboard/CMakeLists.txt")
    add_subdirectory(src/plugins/clipboard)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/screen_capture/CMakeLists.txt")
    add_subdirectory(src/plugins/screen_capture)
endif()

# L5: Top-level executables (WIN32)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/host/CMakeLists.txt")
    add_subdirectory(src/host)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/watchdog/CMakeLists.txt")
    add_subdirectory(src/watchdog)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/CMakeLists.txt")
    add_subdirectory(src/worker)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/setup/CMakeLists.txt")
    add_subdirectory(src/setup)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/uiaccess/CMakeLists.txt")
    add_subdirectory(src/uiaccess)
endif()

