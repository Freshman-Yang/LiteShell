#pragma once

#include "os/pch.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 投影" Sub-View inside Quick Settings (Native In-Process Topology)
// - Queries active multi-monitor topology via QueryDisplayConfig(QDC_DATABASE_CURRENT)
// - Applies topology directly via SetDisplayConfig(SDC_APPLY | SDC_TOPOLOGY_*)
// - NEVER invokes DisplaySwitch.exe or ms-settings:display!
// ============================================================================

enum class ProjectionTopologyMode : uint8_t {
    Internal = 0, // 仅电脑屏幕 (SDC_TOPOLOGY_INTERNAL)
    Clone    = 1, // 复制       (SDC_TOPOLOGY_CLONE)
    Extend   = 2, // 扩展       (SDC_TOPOLOGY_EXTEND)
    External = 3, // 仅第二屏幕 (SDC_TOPOLOGY_EXTERNAL)
};

class ProjectionSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;
    using TopologyChangedCallback = std::function<void(ProjectionTopologyMode)>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kOptionRowHeightDip = 52.0f;
    inline static constexpr float kOptionRowGapDip = 6.0f;

    ProjectionSubView();
    ~ProjectionSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void OnSubViewShown() noexcept;
    void OnSubViewHidden() noexcept;
    void RefreshCurrentTopology() noexcept;
    bool ApplyTopologyMode(ProjectionTopologyMode mode) noexcept;

    [[nodiscard]] ProjectionTopologyMode GetActiveTopologyMode() const noexcept {
        return active_mode_;
    }

    [[nodiscard]] static uint32_t CountAvailableDisplayTargets() noexcept;
    [[nodiscard]] static ProjectionTopologyMode QuerySystemTopologyMode() noexcept;
    [[nodiscard]] static UINT32 ToSetDisplayConfigFlag(ProjectionTopologyMode mode) noexcept;

    void SetOnBackRequested(SimpleCallback callback) {
        on_back_requested_ = std::move(callback);
    }
    void SetOnTopologyChanged(TopologyChangedCallback callback) {
        on_topology_changed_ = std::move(callback);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestOptionRow(PointF local_pt) const noexcept;
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void ScrollOptionIntoView(size_t idx);
    void FocusOption(size_t idx, bool from_kb = true);

    ShellHostContext ctx_{};
    ProjectionTopologyMode active_mode_ = ProjectionTopologyMode::Internal;
    std::wstring status_text_;

    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    size_t kb_focus_index_ = 0;
    ui::SmoothScrollController smooth_scroll_;
    float scroll_offset_y_ = 0.0f;

    std::shared_ptr<ButtonControl> back_btn_;

    SimpleCallback on_back_requested_;
    TopologyChangedCallback on_topology_changed_;
};

} // namespace liteshell::modules
