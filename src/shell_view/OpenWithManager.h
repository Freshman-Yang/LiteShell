#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"

namespace liteshell::shell_view {

class IconExtractionPipeline;

enum class OpenWithAppKind : uint8_t {
    ExePath = 0,
    UwpAumid = 1,
    AssocHandler = 2,
};

struct OpenWithAppEntry {
    OpenWithAppKind kind{OpenWithAppKind::ExePath};
    std::wstring id_key;               // Lowercase dedup key (exe path, AUMID, or handler name)
    std::wstring ui_name;              // Display name shown in UI
    std::wstring exe_or_internal_name; // Executable path or IAssocHandler::GetName()
    std::wstring aumid;                // UWP AppUserModelID if packaged app
    std::wstring prog_id;              // Associated ProgId if known
    std::wstring icon_location;        // Raw icon path or indirect resource string
    int icon_index{0};
    bool is_recommended{false};
    bool is_current_default{false};
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap_icon;
};

// ============================================================================
// OpenWithManager: Candidate App Enumeration, UWP/Win32 Icon Extraction,
// Submenu MRU Memory, and User-Level File Association ("Always" / "Just once")
// ============================================================================

class OpenWithManager {
public:
    inline static constexpr wchar_t kLiteShellAssocRegBase[] =
        L"Software\\LiteShell\\FileAssociations";

    // Extracts lowercase file extension including leading dot (e.g. L".7z"),
    // or empty string if the file has no extension.
    [[nodiscard]] static std::wstring ExtractLowerExtension(std::wstring_view file_path);

    // Enumerates all candidate local apps for the Open-With dialog:
    // Current default -> LiteShell MRU & Recommended apps -> Other registered apps.
    // Filters out Microsoft Store / OpenWith.exe / missing binaries.
    [[nodiscard]] static std::vector<OpenWithAppEntry> EnumerateAppsForFile(
        const std::wstring& file_path,
        core::RenderEngine* render_engine = nullptr,
        uint32_t icon_size_px = 32);

    // Enumerates remembered MRU + recommended apps for the right-click "Open with" submenu.
    [[nodiscard]] static std::vector<OpenWithAppEntry> EnumerateSubmenuAppsForFile(
        const std::wstring& file_path,
        core::RenderEngine* render_engine = nullptr,
        size_t max_count = 12,
        uint32_t icon_size_px = 32);

    // Fast-path lookup for only the current default app's D2D icon (avoids full SHAssocEnumHandlers
    // and OpenWithList scans when building the top-level "Open" menu item).
    [[nodiscard]] static Microsoft::WRL::ComPtr<ID2D1Bitmap1> ResolveDefaultAppBitmapIcon(
        const std::wstring& file_path,
        core::RenderEngine* render_engine,
        uint32_t icon_size_px = 32);

    // Builds an OpenWithAppEntry from a user-browsed executable path (.exe/.bat/.cmd),
    // resolving FileDescription version metadata and icon.
    [[nodiscard]] static std::optional<OpenWithAppEntry> CreateEntryFromExecutablePath(
        const std::wstring& exe_path,
        core::RenderEngine* render_engine = nullptr,
        uint32_t icon_size_px = 32);

    // Extracts CPU PBGRA icon pixels (supports UWP AUMID, @{...} indirect strings, and Win32 icons).
    [[nodiscard]] static Result<core::CpuBitmapData> ExtractAppCpuPixels(
        const OpenWithAppEntry& entry,
        uint32_t size_px = 32);

    // Extracts D2D bitmap icon on top of ExtractAppCpuPixels.
    [[nodiscard]] static Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractAppBitmapIcon(
        core::RenderEngine* render_engine,
        const OpenWithAppEntry& entry,
        uint32_t size_px = 32);

    // Used by IconExtractionPipeline: if LiteShell has a user-bound "Always" override for
    // ext_with_dot (e.g. L".7z" or L".txt"), extracts that bound handler's icon pixels.
    [[nodiscard]] static std::optional<core::CpuBitmapData> TryExtractOverrideTypeIconPixels(
        std::wstring_view ext_with_dot,
        uint32_t size_px);

    // Executes "Just once" (set_always = false) or "Always" (set_always = true):
    // - Always records MRU (LiteShell MRU + HKCU FileExts\<ext>\OpenWithList)
    // - If set_always && has extension: writes HKCU\Software\LiteShell\FileAssociations\<ext>,
    //   writes HKCU\Software\Classes\<ext> + ProgId, fires SHChangeNotify(SHCNE_ASSOCCHANGED),
    //   invalidates IconExtractionPipeline cache, and posts FileAssociationChangedEvent.
    // - Opens file_path with the selected app asynchronously.
    static void InvokeAppForFile(
        const std::wstring& file_path,
        const OpenWithAppEntry& entry,
        bool set_always,
        core::ThreadPool* thread_pool = nullptr,
        core::EventBus* event_bus = nullptr,
        IconExtractionPipeline* icon_pipeline = nullptr);
};

} // namespace liteshell::shell_view
