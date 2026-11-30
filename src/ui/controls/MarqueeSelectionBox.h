#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

enum class MarqueeCombineMode : uint8_t {
    Replace = 0, // Normal left-drag: replaces current selection
    Invert = 1,  // Ctrl + left-drag: toggles/inverts selection of intersected items
    Append = 2,  // Shift + left-drag: appends/unions intersected items to selection
};

enum class DetailsRowDragZone : uint8_t {
    MarqueeSelection = 0, // Triggers rubber-band marquee selection
    OleItemDrag = 1,      // Triggers OLE file drag-and-drop
};

// ============================================================================
// 4.1.3 MarqueeSelectionBox: Document-Space Translucent Accent Rubber-Band Box
// ============================================================================

class MarqueeSelectionBox {
public:
    using SelectionRectChangedCallback = std::function<void(const RectF& document_rect_dip, MarqueeCombineMode mode)>;

    inline static constexpr float kDragDebounceThresholdDip = 4.0f;      // 4px debounce
    inline static constexpr float kDetailsLeftMarqueeMarginDip = 8.0f;   // leftmost 8 DIP margin

    MarqueeSelectionBox() = default;
    ~MarqueeSelectionBox() = default;

    // Resolves MarqueeCombineMode from keyboard modifiers (Ctrl -> Invert, Shift -> Append).
    [[nodiscard]] static constexpr MarqueeCombineMode ResolveCombineMode(KeyModifiers modifiers) noexcept {
        if (HasKeyModifier(modifiers, KeyModifiers::Ctrl)) {
            return MarqueeCombineMode::Invert;
        }
        if (HasKeyModifier(modifiers, KeyModifiers::Shift)) {
            return MarqueeCombineMode::Append;
        }
        return MarqueeCombineMode::Replace;
    }

    // Conflict-free hit-test arbitration for Details View rows.
    // Returns OleItemDrag ONLY when:
    //   - local_row_x_dip >= kDetailsLeftMarqueeMarginDip (8 DIP), AND
    //   - (row_already_selected OR local_row_x_dip <= icon_and_filename_right_dip).
    // Otherwise (left 8 DIP margin, blank space right of filename, attribute columns, or below list)
    // returns MarqueeSelection.
    [[nodiscard]] static constexpr DetailsRowDragZone ClassifyDetailsRowHitZone(
        float local_row_x_dip,
        float icon_and_filename_right_dip,
        bool row_already_selected) noexcept {
        if (local_row_x_dip < kDetailsLeftMarqueeMarginDip) {
            return DetailsRowDragZone::MarqueeSelection;
        }
        if (row_already_selected || local_row_x_dip <= icon_and_filename_right_dip) {
            return DetailsRowDragZone::OleItemDrag;
        }
        return DetailsRowDragZone::MarqueeSelection;
    }

    void SetOnSelectionRectChanged(SelectionRectChangedCallback callback);

    // Arms potential marquee tracking on Left Mouse Down in document space.
    // Actual active marquee begins once pointer movement exceeds kDragDebounceThresholdDip (4 DIP),
    // or immediately if immediate_activate is true.
    void ArmAtDocumentPoint(
        PointF document_anchor_dip,
        KeyModifiers modifiers = KeyModifiers::None,
        bool immediate_activate = false) noexcept;

    // Updates the current pointer position in document space (called on mouse move AND on Edge Auto-Scroll tick).
    // Returns true if the marquee is active and its document rectangle changed.
    bool UpdateDocumentPoint(PointF document_current_dip);

    // Finishes or cancels the marquee gesture.
    void End() noexcept;

    [[nodiscard]] bool IsArmed() const noexcept { return is_armed_; }
    [[nodiscard]] bool IsActive() const noexcept { return is_active_; }
    [[nodiscard]] MarqueeCombineMode GetCombineMode() const noexcept { return combine_mode_; }

    [[nodiscard]] PointF GetAnchorDocumentPoint() const noexcept { return anchor_doc_pos_dip_; }
    [[nodiscard]] PointF GetCurrentDocumentPoint() const noexcept { return current_doc_pos_dip_; }

    // Normalized bounding rectangle in Document Space.
    [[nodiscard]] RectF GetDocumentRect() const noexcept;

    // Projects the Document Space rectangle into Viewport Local DIP coordinates given current scroll offset.
    [[nodiscard]] RectF GetViewportRect(
        PointF scroll_offset_dip,
        PointF viewport_content_origin_dip = PointF{0.0f, 0.0f}) const noexcept;

    // Renders the semi-transparent accent fill and 1 DIP accent border in viewport local coordinates.
    void Paint(
        const PaintContext& ctx,
        PointF scroll_offset_dip,
        PointF viewport_content_origin_dip = PointF{0.0f, 0.0f}) const;

private:
    bool is_armed_ = false;
    bool is_active_ = false;
    MarqueeCombineMode combine_mode_ = MarqueeCombineMode::Replace;
    PointF anchor_doc_pos_dip_{0.0f, 0.0f};
    PointF current_doc_pos_dip_{0.0f, 0.0f};
    SelectionRectChangedCallback on_rect_changed_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::DetailsRowDragZone;
using ui::MarqueeCombineMode;
using ui::MarqueeSelectionBox;
} // namespace liteshell
