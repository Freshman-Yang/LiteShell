#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"
#include "ui/Widget.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules::file_manager {

enum class PreviewContentKind : uint8_t {
    Empty = 0,
    Loading = 1,
    ImageLightPreview = 2,       // Built-in WIC + D2D adaptive image preview
    TextCodeLightPreview = 3,    // Built-in 64 KB head-truncated line-numbered DirectWrite text preview
    NativeComPreviewHandler = 4, // Out-of-process prevhost.exe IPreviewHandler on dedicated STA thread
    MetadataSummaryFallback = 5, // Folder or unsupported file metadata summary card
};

// ============================================================================
// 3.5.5 PreviewPaneHost: Right-Side On-Demand Preview Pane (Alt+P)
// Layer 1: Zero-Process Built-In Light Preview (WIC Image + 64KB Text/Code with
//          UTF-8/UTF-16/GBK Auto-Detection & Line Numbers).
// Layer 2: Dedicated Background STA Thread & WS_CHILD Surrogate Host for
//          IPreviewHandler ({8895b1c6-b41f-4c1c-a562-0d564250836f}) with
//          150ms Selection Debounce & Immediate Unload() Anti-Locking Guard.
// ============================================================================

class PreviewPaneHost : public ui::Widget {
public:
    inline static constexpr size_t kMaxTextPreviewHeadBytes = 64ULL * 1024ULL; // 64 KB head truncation guard
    inline static constexpr uint32_t kPreviewDebounceDelayMs = 150;            // 150ms selection debounce
    inline static constexpr float kTextLineHeightDip = 20.0f;
    inline static constexpr float kFooterHeightDip = 52.0f;

    PreviewPaneHost();
    ~PreviewPaneHost() override;

    void Initialize(
        HWND parent_explorer_hwnd,
        core::RenderEngine* render_engine,
        core::TextureResourcePool* texture_pool,
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // Preview Target Routing, 150ms Debounce & Zero-Memory Collapse
    // ------------------------------------------------------------------------

    // Updates the previewed file path and open/closed state.
    // When pane_open == false, immediately unloads any active IPreviewHandler and frees buffers.
    void UpdatePreviewTarget(const std::wstring& file_path, bool pane_open);

    // Immediately unloads any active IPreviewHandler and closes file streams (called before
    // F2 rename, Delete, or USB drive safe eject to prevent file locking).
    void UnloadCurrentPreview() noexcept;
    void UnloadCurrentPreviewSync(uint32_t timeout_ms = 400) noexcept;
    void UnloadIfMatchingPath(std::wstring_view target_path) noexcept;
    void UnloadIfMatchingAnyPath(std::span<const std::wstring> target_paths) noexcept;
    void UnloadIfUnderDrive(wchar_t drive_letter) noexcept;

    [[nodiscard]] PreviewContentKind GetActiveContentKind() const noexcept { return content_kind_; }
    [[nodiscard]] const std::wstring& GetActiveFilePath() const noexcept { return active_file_path_; }

    // ------------------------------------------------------------------------
    // Static Format Classification, 64KB Safe Text Reader & Registry Resolver
    // ------------------------------------------------------------------------

    [[nodiscard]] static bool IsBuiltInImageExtension(std::wstring_view lowercase_ext) noexcept;
    [[nodiscard]] static bool IsBuiltInVideoExtension(std::wstring_view lowercase_ext) noexcept;
    [[nodiscard]] static bool IsBuiltInTextOrCodeExtension(std::wstring_view lowercase_ext) noexcept;

    // Reads at most the first 64 KB (65536 bytes) of a file in read-only non-locking mode
    // (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE), closes the handle immediately,
    // auto-detects UTF-8 / UTF-16LE / UTF-16BE / GBK (CP936), and splits into lines.
    [[nodiscard]] static bool ReadTextFileHead64Kb(
        const std::wstring& file_path,
        std::vector<std::wstring>& out_lines,
        std::wstring& out_encoding_name,
        bool& out_was_truncated,
        uint64_t& out_total_file_bytes);

    // Queries HKCR\<ext>\ShellEx\{8895b1c6-b41f-4c1c-a562-0d564250836f} (and ProgID /
    // SystemFileAssociations fallbacks) to resolve a registered IPreviewHandler CLSID.
    [[nodiscard]] static std::optional<CLSID> ResolvePreviewHandlerClsid(
        std::wstring_view lowercase_ext);

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;

private:
    struct StaHostState;

    void StartDedicatedStaHostThread();
    void StopDedicatedStaHostThread() noexcept;
    static void DedicatedStaThreadLoop(std::shared_ptr<StaHostState> state);
    void EnqueueStaCommand(std::function<void()> cmd, bool high_priority = false);

    void DispatchDebouncedPreviewLoad(uint64_t request_id, std::wstring file_path);
    void LoadCloudPlaceholderPreviewAsync(uint64_t request_id, const std::wstring& file_path);
    void LoadImageLightPreviewAsync(uint64_t request_id, const std::wstring& file_path);
    void LoadVideoThumbnailPreviewAsync(uint64_t request_id, const std::wstring& file_path);
    void LoadTextLightPreviewAsync(uint64_t request_id, const std::wstring& file_path);
    void LoadNativePreviewHandlerOnSta(
        uint64_t request_id,
        const std::wstring& file_path,
        const CLSID& handler_clsid);
    void PopulateMetadataFallback(const std::wstring& file_path, bool is_cloud_placeholder = false);

    void SyncNativeChildWindowBounds();
    void HideAndUnloadNativeHandlerOnSta(bool wait_for_release = false, uint32_t timeout_ms = 400) noexcept;

    std::shared_ptr<std::atomic<bool>> alive_token_;
    std::shared_ptr<std::atomic<uint64_t>> preview_req_token_;
    HWND parent_hwnd_ = nullptr;
    core::RenderEngine* render_engine_ = nullptr;
    core::TextureResourcePool* texture_pool_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    core::EventBus* event_bus_ = nullptr;

    bool pane_open_ = false;
    std::wstring active_file_path_;
    std::wstring active_display_name_;
    std::wstring active_extension_;
    PreviewContentKind content_kind_ = PreviewContentKind::Empty;

    std::atomic<uint64_t> preview_request_id_{0};

    // Layer 1A: Image & Type Icon Light Preview state
    struct MetadataRow {
        std::wstring label;
        std::wstring value;
        RectF hit_rect_dip{};
        bool value_trimmed = false;
    };

    [[nodiscard]] float ComputeDetailsZoneHeightDip() const noexcept;
    void PopulateStructuredMetadataRows(const std::wstring& file_path, bool is_cloud_placeholder);

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> preview_bitmap_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> type_icon_bitmap_;
    bool is_directory_target_ = false;
    uint32_t image_width_px_ = 0;
    uint32_t image_height_px_ = 0;
    uint64_t file_size_bytes_ = 0;
    std::wstring footer_meta_line1_;
    std::wstring footer_meta_line2_;
    std::vector<MetadataRow> metadata_rows_;
    RectF title_rect_dip_{};
    bool title_trimmed_ = false;
    RectF footer_line1_rect_dip_{};
    bool footer_line1_trimmed_ = false;
    RectF footer_line2_rect_dip_{};
    bool footer_line2_trimmed_ = false;

    // Layer 1B: 64KB Text / Code Light Preview state
    std::vector<std::wstring> text_lines_;
    std::wstring detected_encoding_;
    bool text_truncated_at_64kb_ = false;
    float text_scroll_y_dip_ = 0.0f;
    std::shared_ptr<ui::ScrollBarControl> v_scrollbar_;
    ui::SmoothScrollController smooth_scroll_;

    // Layer 2: Dedicated Background STA Thread & Main-Thread-Owned WS_CHILD Surrogate Window
    HWND preview_child_hwnd_ = nullptr;
    std::thread preview_sta_thread_;
    std::shared_ptr<StaHostState> sta_state_;
};

} // namespace liteshell::modules::file_manager
