#include "plugins/clipboard/interaction/CaretLocator.h"

#include <algorithm>

namespace liteshell::plugins::clipboard {

CaretAnchorResult CaretLocator::QueryAnchorPoint(HWND foregroundTarget) noexcept {
    CaretAnchorResult res{};

    HWND fgWnd = (foregroundTarget && ::IsWindow(foregroundTarget))
        ? foregroundTarget
        : ::GetForegroundWindow();

    GUITHREADINFO gti{};
    gti.cbSize = sizeof(GUITHREADINFO);
    BOOL gotGti = FALSE;
    if (fgWnd != nullptr) {
        const DWORD fgThreadId = ::GetWindowThreadProcessId(fgWnd, nullptr);
        if (fgThreadId != 0) {
            gotGti = ::GetGUIThreadInfo(fgThreadId, &gti);
        }
    }
    if (!gotGti) {
        gti.cbSize = sizeof(GUITHREADINFO);
        gotGti = ::GetGUIThreadInfo(0, &gti);
    }

    // 1. Standard Win32 GUIThreadInfo caret (fast, 0ms, zero COM/RPC)
    if (gotGti && gti.hwndCaret != nullptr &&
        (gti.flags & GUI_CARETBLINKING) != 0 &&
        ::IsWindowVisible(gti.hwndCaret)) {
        if (gti.rcCaret.left != 0 || gti.rcCaret.top != 0 ||
            gti.rcCaret.right != 0 || gti.rcCaret.bottom != 0) {
            POINT bottomPt{ gti.rcCaret.left, gti.rcCaret.bottom };
            POINT topPt{ gti.rcCaret.left, gti.rcCaret.top };
            if (::ClientToScreen(gti.hwndCaret, &bottomPt) &&
                ::ClientToScreen(gti.hwndCaret, &topPt) &&
                (topPt.x != 0 || topPt.y != 0)) {
                res.anchorPt = bottomPt;
                res.anchorPt.y += 8;
                res.caretTopPt = topPt;
                res.fromCaret = true;
            }
        }
    }

    // 2. Mouse cursor fallback (+12, +12)
    if (!res.fromCaret) {
        ::GetCursorPos(&res.anchorPt);
        res.anchorPt.x += 12;
        res.anchorPt.y += 12;
        res.caretTopPt = res.anchorPt;
    }

    return res;
}

POINT CaretLocator::CalculatePopupOriginFromAnchor(
    const CaretAnchorResult& anchor,
    int winWidthPx,
    int winHeightPx) noexcept {
    HMONITOR hMonitor = ::MonitorFromPoint(anchor.anchorPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(MONITORINFO);
    if (!::GetMonitorInfoW(hMonitor, &mi)) {
        return anchor.anchorPt;
    }

    const RECT& rcWork = mi.rcWork;
    constexpr int kSafeMargin = 8;

    int x = anchor.anchorPt.x;
    int y = anchor.anchorPt.y;

    if (x + winWidthPx > rcWork.right - kSafeMargin) {
        x = rcWork.right - winWidthPx - kSafeMargin;
    }
    if (x < rcWork.left + kSafeMargin) {
        x = rcWork.left + kSafeMargin;
    }

    if (y + winHeightPx > rcWork.bottom - kSafeMargin) {
        if (anchor.fromCaret) {
            const int aboveY = anchor.caretTopPt.y - winHeightPx - kSafeMargin;
            if (aboveY >= rcWork.top + kSafeMargin) {
                y = aboveY;
            } else {
                y = (std::max)(static_cast<int>(rcWork.top) + kSafeMargin,
                               static_cast<int>(rcWork.bottom) - winHeightPx - kSafeMargin);
            }
        } else {
            y = (std::max)(static_cast<int>(rcWork.top) + kSafeMargin,
                           static_cast<int>(rcWork.bottom) - winHeightPx - kSafeMargin);
        }
    }
    if (y < rcWork.top + kSafeMargin) {
        y = rcWork.top + kSafeMargin;
    }

    return POINT{ x, y };
}

POINT CaretLocator::CalculatePopupPosition(
    int winWidthPx,
    int winHeightPx,
    HWND foregroundTarget) noexcept {
    const CaretAnchorResult anchor = QueryAnchorPoint(foregroundTarget);
    return CalculatePopupOriginFromAnchor(anchor, winWidthPx, winHeightPx);
}

} // namespace liteshell::plugins::clipboard
