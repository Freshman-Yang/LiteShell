#pragma once

#include "os/pch.h"

namespace liteshell::modules {

// ============================================================================
// Start Menu View Mode & Escape Hierarchy State Controller
// ============================================================================

enum class StartMenuSubView : uint8_t {
    Pinned = 0,
    AllApps = 1,
};

enum class StartEscapeOutcome : uint8_t {
    ConsumedStayOpen = 0,
    ReturnToPinned = 1,
    DismissStartMenu = 2,
};

class StartMenuViewController {
public:
    StartMenuViewController() = default;

    void ResetOnOpen() noexcept {
        active_view_ = StartMenuSubView::Pinned;
    }

    [[nodiscard]] StartMenuSubView GetActiveView() const noexcept {
        return active_view_;
    }

    bool ShowPinned() noexcept {
        const bool changed = (active_view_ != StartMenuSubView::Pinned);
        active_view_ = StartMenuSubView::Pinned;
        return changed;
    }

    bool ShowAllApps() noexcept {
        const bool changed = (active_view_ != StartMenuSubView::AllApps);
        active_view_ = StartMenuSubView::AllApps;
        return changed;
    }

    // Hierarchical Escape behavior:
    // 1. Active inline rename, item drag, or alphabet jump overlay -> consumed.
    // 2. AllApps sub-view -> returns to Pinned Grid view.
    // 3. Pinned sub-view -> dismisses Start Menu.
    [[nodiscard]] StartEscapeOutcome HandleEscape(bool had_modal_substate) noexcept {
        if (had_modal_substate) {
            return StartEscapeOutcome::ConsumedStayOpen;
        }
        if (active_view_ == StartMenuSubView::AllApps) {
            active_view_ = StartMenuSubView::Pinned;
            return StartEscapeOutcome::ReturnToPinned;
        }
        return StartEscapeOutcome::DismissStartMenu;
    }

private:
    StartMenuSubView active_view_ = StartMenuSubView::Pinned;
};

} // namespace liteshell::modules
