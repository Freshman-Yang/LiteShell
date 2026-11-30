#pragma once

#include "os/pch.h"

namespace liteshell::plugins::clipboard {

struct CaretAnchorResult {
    POINT anchorPt{0, 0};   // Below-caret (+8px) or cursor (+12, +12) screen point
    POINT caretTopPt{0, 0}; // Top of caret for flipping above when overflowing work area bottom
    bool fromCaret{false};
};

class CaretLocator {
public:
    // 1:1 with LiteClip CaretLocator::CalculatePopupPosition:
    // 1. GetGUIThreadInfo (+8px Y)
    // 2. TryGetCaretViaUIAutomation (IsFocusInsideKnownDirectUiHost whitelist & 35ms budget)
    // 3. GetCursorPos (+12, +12) fallback, clamped cleanly inside monitor rcWork.
    [[nodiscard]] static POINT CalculatePopupPosition(
        int winWidthPx,
        int winHeightPx,
        HWND foregroundTarget = nullptr) noexcept;

    [[nodiscard]] static CaretAnchorResult QueryAnchorPoint(HWND foregroundTarget = nullptr) noexcept;

    [[nodiscard]] static POINT CalculatePopupOriginFromAnchor(
        const CaretAnchorResult& anchor,
        int winWidthPx,
        int winHeightPx) noexcept;
};

} // namespace liteshell::plugins::clipboard
