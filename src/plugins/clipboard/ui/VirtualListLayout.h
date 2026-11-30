#pragma once

#include "plugins/clipboard/ui/ThemeAndLayout.h"
#include <algorithm>
#include <deque>

namespace liteshell::plugins::clipboard {

enum class HitRegionType : uint8_t {
    None = 0,
    TopBarDragArea,
    TabHistory,
    TabPinned,
    ClearAllButton,
    CardBody,
    CardPlainPasteButton,
    CardCopyButton = CardPlainPasteButton,
    CardDeleteButton,
    CardPinButton,
    Scrollbar,
};

struct HitTestResult {
    HitRegionType region = HitRegionType::None;
    uint64_t itemId = 0;
};

struct DropTargetSlot {
    size_t slotIndex = 0;           // Insertion slot [0, items.size()]
    size_t targetItemIndex = 0;     // Resulting index after move [0, items.size() - 1]
    float indicatorContentY = 0.0f; // Insertion line Y in content coordinates (DIP)
    bool isEffectiveMove = false;   // True if moving actually changes item order
};

struct UIViewState {
    Tab activeTab = Tab::History;
    float scrollOffsetY = 0.0f;
    uint64_t selectedItemId = 0;
    uint64_t hoveredItemId = 0;
    HitRegionType hoveredRegion = HitRegionType::None;
    uint64_t draggingItemId = 0;
    bool showDropIndicator = false;
    float dropIndicatorY = 0.0f;
    bool isDraggingScrollbar = false;
};

// Fixed UI Geometry (DIP) matching LiteClip-main
inline constexpr float kViewportTopDip = Layout::TOP_BAR_HEIGHT + Layout::NAV_BAR_HEIGHT; // 76.0f

inline constexpr D2D1_RECT_F kNavSegmentTrackRect = { 12.0f, 42.0f, 92.0f, 70.0f };
inline constexpr D2D1_RECT_F kTabHistoryRect = { 14.0f, 44.0f, 51.0f, 68.0f };
inline constexpr D2D1_RECT_F kTabPinnedRect = { 53.0f, 44.0f, 90.0f, 68.0f };
inline constexpr D2D1_RECT_F kClearAllBtnRect = { 282.0f, 43.0f, 348.0f, 69.0f };

// Card right-side vertical 3-button action strip (32 DIP wide: Top=Pin, Middle=PlainPaste, Bottom=Delete)
[[nodiscard]] inline constexpr D2D1_RECT_F GetCardPinBtnRect(float cardTop) noexcept {
    constexpr float cardRight = Layout::WINDOW_WIDTH - Layout::LIST_PAD_HORZ; // 348.0f
    constexpr float btnLeft = cardRight - Layout::CARD_ACTION_WIDTH;          // 316.0f
    return { btnLeft, cardTop, cardRight, cardTop + 26.0f };
}

[[nodiscard]] inline constexpr D2D1_RECT_F GetCardPlainPasteBtnRect(float cardTop) noexcept {
    constexpr float cardRight = Layout::WINDOW_WIDTH - Layout::LIST_PAD_HORZ; // 348.0f
    constexpr float btnLeft = cardRight - Layout::CARD_ACTION_WIDTH;          // 316.0f
    return { btnLeft, cardTop + 25.0f, cardRight, cardTop + 51.0f };
}

[[nodiscard]] inline constexpr D2D1_RECT_F GetCardCopyBtnRect(float cardTop) noexcept {
    return GetCardPlainPasteBtnRect(cardTop);
}

[[nodiscard]] inline constexpr D2D1_RECT_F GetCardDeleteBtnRect(float cardTop, float cardHeight = Layout::CARD_TEXT_HEIGHT) noexcept {
    constexpr float cardRight = Layout::WINDOW_WIDTH - Layout::LIST_PAD_HORZ; // 348.0f
    constexpr float btnLeft = cardRight - Layout::CARD_ACTION_WIDTH;          // 316.0f
    const float cardBottom = cardTop + cardHeight;
    return { btnLeft, cardBottom - 26.0f, cardRight, cardBottom };
}

[[nodiscard]] constexpr bool IsImageClipItem(const ClipItem& item) noexcept {
    return item.type == ClipItemType::Image;
}

[[nodiscard]] constexpr bool IsFilesClipItem(const ClipItem& item) noexcept {
    return item.type == ClipItemType::Files;
}

[[nodiscard]] inline bool IsMixedPreviewClipItem(const ClipItem& item) noexcept {
    return item.type != ClipItemType::Image &&
           item.type != ClipItemType::Files &&
           !item.imageFileName.empty() &&
           !item.previewText.empty();
}

[[nodiscard]] inline bool HasClipPreviewImage(const ClipItem& item) noexcept {
    return IsImageClipItem(item) || IsMixedPreviewClipItem(item);
}

// Plain-text paste is applicable whenever the item carries text content
[[nodiscard]] inline bool CanPlainTextPaste(const ClipItem& item) noexcept {
    if (IsImageClipItem(item) || IsFilesClipItem(item)) {
        return false;
    }
    return !item.textFileName.empty() || !item.previewText.empty();
}

[[nodiscard]] inline float GetClipCardHeight(const ClipItem& item) noexcept {
    return HasClipPreviewImage(item) ? Layout::CARD_IMAGE_HEIGHT : Layout::CARD_TEXT_HEIGHT;
}

[[nodiscard]] constexpr bool PointInRect(float x, float y, const D2D1_RECT_F& rc) noexcept {
    return x >= rc.left && x <= rc.right && y >= rc.top && y <= rc.bottom;
}

struct ScrollbarMetrics {
    bool isVisible = false;
    float trackTop = 0.0f;
    float trackBottom = 0.0f;
    float trackHeight = 0.0f;
    float thumbTop = 0.0f;
    float thumbBottom = 0.0f;
    float thumbHeight = 0.0f;
    float scrollableTrackHeight = 0.0f;
    float maxScroll = 0.0f;
};

[[nodiscard]] inline ScrollbarMetrics CalculateScrollbarMetrics(float totalContentHeight, float scrollOffsetY) noexcept {
    ScrollbarMetrics m{};
    if (totalContentHeight <= Layout::VIEWPORT_HEIGHT) {
        return m;
    }

    m.isVisible = true;
    m.trackTop = kViewportTopDip + 4.0f;
    m.trackBottom = Layout::WINDOW_HEIGHT - 4.0f;
    m.trackHeight = (std::max)(1.0f, m.trackBottom - m.trackTop);

    const float visibleRatio = std::clamp(Layout::VIEWPORT_HEIGHT / totalContentHeight, 0.08f, 1.0f);
    m.thumbHeight = (std::max)(28.0f, m.trackHeight * visibleRatio);
    m.scrollableTrackHeight = (std::max)(1.0f, m.trackHeight - m.thumbHeight);

    m.maxScroll = (std::max)(1.0f, totalContentHeight - Layout::VIEWPORT_HEIGHT);
    const float scrollRatio = std::clamp(scrollOffsetY / m.maxScroll, 0.0f, 1.0f);
    m.thumbTop = m.trackTop + m.scrollableTrackHeight * scrollRatio;
    m.thumbBottom = m.thumbTop + m.thumbHeight;
    return m;
}

class VirtualListLayout {
public:
    VirtualListLayout() = default;
    ~VirtualListLayout() = default;

    void EnsureLayoutCache(const ClipItems& items) const;

    [[nodiscard]] float CalculateTotalContentHeight(const ClipItems& items) const;

    [[nodiscard]] size_t FindFirstVisibleCandidateIndex(float viewStart) const;

    [[nodiscard]] float GetItemTopY(size_t index) const noexcept {
        return prefixTopY_[index] - layoutOrigin_;
    }

    [[nodiscard]] float GetCachedTotalHeight() const noexcept {
        return cachedTotalHeight_;
    }

    [[nodiscard]] bool GetItemVerticalBounds(
        uint64_t itemId,
        const ClipItems& items,
        float& outTopY,
        float& outBottomY) const;

    [[nodiscard]] HitTestResult HitTest(
        float dipX,
        float dipY,
        const ClipItems& items,
        const UIViewState& state) const;

    [[nodiscard]] DropTargetSlot CalculateDropSlot(
        float dipY,
        uint64_t draggingItemId,
        const ClipItems& items,
        const UIViewState& state) const;

    void InvalidateCache() const noexcept {
        cachedItemsPtr_ = nullptr;
        cachedItemCount_ = 0;
    }

    void ReleaseMemory() const noexcept;

private:
    mutable std::deque<float> prefixTopY_;
    mutable float layoutOrigin_ = 0.0f;
    mutable float cachedTotalHeight_ = 0.0f;
    mutable const ClipItems* cachedItemsPtr_ = nullptr;
    mutable size_t cachedItemCount_ = 0;
    mutable uint64_t cachedFirstId_ = 0;
    mutable int64_t cachedFirstTimestamp_ = 0;
    mutable uint64_t cachedLastId_ = 0;
};

} // namespace liteshell::plugins::clipboard
