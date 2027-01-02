#ifndef LITESHELL_STANDALONE_INPUT_HOOK
#include "os/pch.h"
#include "os/system/UiAccessClient.h"
#endif
#include "os/input/InputHookThread.h"

namespace liteshell::os {

namespace {

inline constexpr UINT kThreadMsgStop = WM_APP + 1;
inline constexpr UINT kThreadMsgVerifyAndResetHook = WM_APP + 2;
inline constexpr UINT kThreadMsgRegisterOsHotkey = WM_APP + 3;
inline constexpr UINT kThreadMsgMouseActivity = WM_APP + 4;
inline constexpr UINT kThreadMsgClearOsHotkeys = WM_APP + 5;
inline constexpr UINT kThreadMsgSuspendLocalHook = WM_APP + 6;
inline constexpr UINT kThreadMsgResumeLocalHook = WM_APP + 7;
inline constexpr UINT kThreadMsgStopAltTabGuardTimer = WM_APP + 8;
inline constexpr UINT kAltTabAliveGuardIntervalMs = 250u;
inline constexpr WORD kMaskKeyVk = 0xE8; // Unassigned VK used to disarm kernel single-Win trigger

std::atomic<InputHookThread*> g_active_hook_instance{nullptr};

[[nodiscard]] constexpr uint64_t HashAsciiLowerFnv1a(std::string_view sv) noexcept {
    uint64_t h = kFnv1aOffsetBasis64;
    for (unsigned char ch : sv) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<unsigned char>(ch - 'A' + 'a');
        }
        h ^= static_cast<uint64_t>(ch);
        h *= kFnv1aPrime64;
    }
    return h;
}

[[nodiscard]] constexpr uint64_t HashWideLowerAsciiFnv1a(std::wstring_view sv) noexcept {
    uint64_t h = kFnv1aOffsetBasis64;
    for (wchar_t wc : sv) {
        uint16_t u = static_cast<uint16_t>(wc);
        if (u >= L'A' && u <= L'Z') {
            u = static_cast<uint16_t>(u - L'A' + L'a');
        }
        if (u <= 0x7Fu) {
            h ^= static_cast<uint64_t>(u & 0xFFu);
            h *= kFnv1aPrime64;
        } else {
            h ^= static_cast<uint64_t>(u & 0xFFu);
            h *= kFnv1aPrime64;
            h ^= static_cast<uint64_t>((u >> 8u) & 0xFFu);
            h *= kFnv1aPrime64;
        }
    }
    return h;
}

[[nodiscard]] constexpr bool StartsWithIgnoreCaseWide(
    std::wstring_view text, std::wstring_view prefix_lower) noexcept {
    if (text.size() < prefix_lower.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix_lower.size(); ++i) {
        wchar_t ch = text[i];
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        if (ch != prefix_lower[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    std::string upper;
    upper.reserve(sv.size());
    for (char c : sv) {
        if (c >= 'a' && c <= 'z') {
            upper.push_back(static_cast<char>(c - 'a' + 'A'));
        } else {
            upper.push_back(c);
        }
    }
    return upper;
}

[[nodiscard]] uint8_t ParseTokenVk(std::string_view token_upper) noexcept {
    if (token_upper.size() == 1) {
        const char ch = token_upper[0];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            return static_cast<uint8_t>(ch);
        }
    }
    if (token_upper.size() >= 2 && token_upper[0] == 'F') {
        int fn_num = 0;
        for (size_t i = 1; i < token_upper.size(); ++i) {
            if (token_upper[i] < '0' || token_upper[i] > '9') {
                fn_num = 0;
                break;
            }
            fn_num = fn_num * 10 + (token_upper[i] - '0');
        }
        if (fn_num >= 1 && fn_num <= 24) {
            return static_cast<uint8_t>(VK_F1 + (fn_num - 1));
        }
    }
    if (token_upper == "ESC" || token_upper == "ESCAPE") return VK_ESCAPE;
    if (token_upper == "SPACE" || token_upper == "SPACEBAR") return VK_SPACE;
    if (token_upper == "TAB") return VK_TAB;
    if (token_upper == "ENTER" || token_upper == "RETURN") return VK_RETURN;
    if (token_upper == "BACK" || token_upper == "BACKSPACE") return VK_BACK;
    if (token_upper == "DEL" || token_upper == "DELETE") return VK_DELETE;
    if (token_upper == "INS" || token_upper == "INSERT") return VK_INSERT;
    if (token_upper == "HOME") return VK_HOME;
    if (token_upper == "END") return VK_END;
    if (token_upper == "PGUP" || token_upper == "PAGEUP") return VK_PRIOR;
    if (token_upper == "PGDN" || token_upper == "PAGEDOWN") return VK_NEXT;
    if (token_upper == "LEFT") return VK_LEFT;
    if (token_upper == "RIGHT") return VK_RIGHT;
    if (token_upper == "UP") return VK_UP;
    if (token_upper == "DOWN") return VK_DOWN;
    if (token_upper == "PAUSE") return VK_PAUSE;
    if (token_upper == "PRTSC" || token_upper == "PRINTSCREEN" || token_upper == "SNAPSHOT") {
        return VK_SNAPSHOT;
    }
    if (token_upper == "PLUS" || token_upper == "=" || token_upper == "OEM_PLUS") return VK_OEM_PLUS;
    if (token_upper == "MINUS" || token_upper == "-" || token_upper == "OEM_MINUS") return VK_OEM_MINUS;
    if (token_upper == "COMMA" || token_upper == "," || token_upper == "OEM_COMMA") return VK_OEM_COMMA;
    if (token_upper == "PERIOD" || token_upper == "." || token_upper == "OEM_PERIOD") return VK_OEM_PERIOD;
    if (token_upper == ";" || token_upper == "SEMICOLON" || token_upper == "OEM_1") return VK_OEM_1;
    if (token_upper == "/" || token_upper == "SLASH" || token_upper == "OEM_2") return VK_OEM_2;
    if (token_upper == "`" || token_upper == "TILDE" || token_upper == "GRAVE" || token_upper == "OEM_3") {
        return VK_OEM_3;
    }
    if (token_upper == "[" || token_upper == "LBRACKET" || token_upper == "OEM_4") return VK_OEM_4;
    if (token_upper == "\\" || token_upper == "BACKSLASH" || token_upper == "OEM_5") return VK_OEM_5;
    if (token_upper == "]" || token_upper == "RBRACKET" || token_upper == "OEM_6") return VK_OEM_6;
    if (token_upper == "'" || token_upper == "QUOTE" || token_upper == "OEM_7") return VK_OEM_7;
    if (token_upper.size() == 7 && token_upper.starts_with("NUMPAD") &&
        token_upper[6] >= '0' && token_upper[6] <= '9') {
        return static_cast<uint8_t>(VK_NUMPAD0 + (token_upper[6] - '0'));
    }
    return 0;
}

[[nodiscard]] constexpr bool IsTransientFlyoutNavigationChord(
    uint8_t active_mods,
    DWORD vk,
    bool accept_mnemonics) noexcept {
    if ((active_mods & (kModWin | kModAlt)) != 0) {
        return false;
    }
    if (accept_mnemonics &&
        (active_mods == kModNone || active_mods == kModShift) &&
        vk >= 'A' && vk <= 'Z') {
        return true;
    }
    switch (vk) {
        case VK_ESCAPE:
        case VK_UP:
        case VK_DOWN:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_BACK:
        case VK_DELETE:
        case VK_F2:
        case VK_APPS:
        case VK_SPACE:
            return active_mods == kModNone;
        case VK_TAB:
            return active_mods == kModNone || active_mods == kModShift;
        case VK_HOME:
        case VK_END:
            return active_mods == kModNone || active_mods == kModCtrl;
        case VK_RETURN:
            return active_mods == kModNone ||
                   active_mods == kModShift ||
                   active_mods == (kModCtrl | kModShift);
        case VK_F10:
            return active_mods == kModShift;
        default:
            return false;
    }
}

} // namespace

std::optional<HotkeyChord> ParseHotkeyString(std::string_view chord_str) noexcept {
    if (chord_str.empty()) {
        return std::nullopt;
    }

    HotkeyChord chord{};
    size_t start = 0;
    while (start <= chord_str.size()) {
        const size_t plus_pos = chord_str.find('+', start);
        const std::string_view raw_part =
            (plus_pos == std::string_view::npos)
                ? chord_str.substr(start)
                : chord_str.substr(start, plus_pos - start);

        const std::string token = TrimAscii(raw_part);
        if (!token.empty()) {
            if (token == "WIN" || token == "SUPER" || token == "META" || token == "LWIN" ||
                token == "RWIN") {
                chord.modifiers |= kModWin;
            } else if (token == "CTRL" || token == "CONTROL" || token == "LCTRL" ||
                       token == "RCTRL") {
                chord.modifiers |= kModCtrl;
            } else if (token == "ALT" || token == "MENU" || token == "LALT" ||
                       token == "RALT") {
                chord.modifiers |= kModAlt;
            } else if (token == "SHIFT" || token == "LSHIFT" || token == "RSHIFT") {
                chord.modifiers |= kModShift;
            } else {
                const uint8_t vk = ParseTokenVk(token);
                if (vk == 0) {
                    return std::nullopt;
                }
                chord.vk_code = vk;
            }
        }

        if (plus_pos == std::string_view::npos) {
            break;
        }
        start = plus_pos + 1;
    }

    if (chord.vk_code == 0) {
        return std::nullopt;
    }
    return chord;
}

std::optional<HotkeyChord> ParseHotkeyString(std::wstring_view chord_str) noexcept {
    std::string narrow;
    narrow.reserve(chord_str.size());
    for (wchar_t wc : chord_str) {
        if (wc > 0x7F) {
            return std::nullopt;
        }
        narrow.push_back(static_cast<char>(wc));
    }
    return ParseHotkeyString(std::string_view{narrow});
}

InputHookThread::InputHookThread() {
    local_suspend_ack_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ClearAllShortcuts();
    const std::array<std::string, 9> defaults = {
        "mstsc.exe",
        "msrdc.exe",
        "msrdcw.exe",
        "vmconnect.exe",
        "vmware-vmx.exe",
        "vmware-remotemks.exe",
        "vmware.exe",
        "vmplayer.exe",
        "virtualboxvm.exe",
    };
    SetPassthroughProcessWhitelist(defaults);
}

InputHookThread::~InputHookThread() noexcept {
    Stop();
    if (local_suspend_ack_event_ != nullptr) {
        ::CloseHandle(local_suspend_ack_event_);
        local_suspend_ack_event_ = nullptr;
    }
}

bool InputHookThread::Start(
    HWND target_hwnd, UINT notify_msg, HotkeyTriggeredCallback async_callback) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    target_hwnd_.store(target_hwnd, std::memory_order_release);
    notify_msg_.store(notify_msg, std::memory_order_release);
    callback_ = std::move(async_callback);
    ResetModifierTracking();
    last_main_heartbeat_ms_.store(::GetTickCount64(), std::memory_order_release);

    ready_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready_event_) {
        return false;
    }

    g_active_hook_instance.store(this, std::memory_order_release);
    worker_thread_ = std::thread(&InputHookThread::ThreadMain, this);

    ::WaitForSingleObject(ready_event_, 3000);
    ::CloseHandle(ready_event_);
    ready_event_ = nullptr;

    if (!running_.load(std::memory_order_acquire)) {
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
        g_active_hook_instance.store(nullptr, std::memory_order_release);
        return false;
    }

    return true;
}

void InputHookThread::Stop() noexcept {
    const DWORD tid = thread_id_.exchange(0, std::memory_order_acq_rel);
    if (tid != 0) {
        ::PostThreadMessageW(tid, kThreadMsgStop, 0, 0);
    }

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    InputHookThread* expected = this;
    g_active_hook_instance.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
    running_.store(false, std::memory_order_release);
    ResetModifierTracking();
}

bool InputHookThread::RegisterShortcut(
    uint32_t action_id, HotkeyChord chord, bool prefer_os_hotkey) noexcept {
    if (action_id == 0 || chord.vk_code == 0) {
        return false;
    }

    const size_t idx = ComputeTableIndex(chord.modifiers, chord.vk_code);
    bool forward_remote = false;
    {
        std::lock_guard<std::mutex> lock(shadow_shortcuts_mutex_);
        bool updated = false;
        for (auto& rec : shadow_shortcuts_) {
            if (rec.chord == chord) {
                rec.action_id = action_id;
                rec.prefer_os_hotkey = prefer_os_hotkey;
                updated = true;
                break;
            }
        }
        if (!updated) {
            shadow_shortcuts_.push_back(RegisteredShortcutRecord{action_id, chord, prefer_os_hotkey});
        }
        shortcut_table_[idx].store(action_id, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
        if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
            liteshell::uiaccess::HookSyncFrame frame{};
            frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::RegisterShortcut);
            frame.u32_a = action_id;
            frame.u32_b = chord.modifiers;
            frame.u32_c = chord.vk_code;
            frame.u32_d = prefer_os_hotkey ? 1u : 0u;
            UiAccessClient::Instance().PostHookSyncFrame(frame);
            forward_remote = true;
        }
#endif
    }
    if (forward_remote) {
        return true;
    }

    if (prefer_os_hotkey) {
        const DWORD tid = thread_id_.load(std::memory_order_acquire);
        if (tid != 0) {
            const LPARAM packed =
                MAKELPARAM(chord.modifiers, chord.vk_code);
            ::PostThreadMessageW(
                tid,
                kThreadMsgRegisterOsHotkey,
                static_cast<WPARAM>(action_id),
                packed);
        }
    }

    return true;
}

void InputHookThread::UnregisterShortcut(HotkeyChord chord) noexcept {
    if (chord.vk_code == 0) {
        return;
    }
    const size_t idx = ComputeTableIndex(chord.modifiers, chord.vk_code);
    {
        std::lock_guard<std::mutex> lock(shadow_shortcuts_mutex_);
        std::erase_if(shadow_shortcuts_, [&](const RegisteredShortcutRecord& rec) {
            return rec.chord == chord;
        });
        shortcut_table_[idx].store(0, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
        if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
            liteshell::uiaccess::HookSyncFrame frame{};
            frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::UnregisterShortcut);
            frame.u32_b = chord.modifiers;
            frame.u32_c = chord.vk_code;
            UiAccessClient::Instance().PostHookSyncFrame(frame);
        }
#endif
    }
}

void InputHookThread::ClearAllShortcuts() noexcept {
    {
        std::lock_guard<std::mutex> lock(shadow_shortcuts_mutex_);
        shadow_shortcuts_.clear();
        for (auto& slot : shortcut_table_) {
            slot.store(0, std::memory_order_relaxed);
        }
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
        if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
            liteshell::uiaccess::HookSyncFrame frame{};
            frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::ClearShortcuts);
            UiAccessClient::Instance().PostHookSyncFrame(frame);
        }
#endif
    }
    const DWORD tid = thread_id_.load(std::memory_order_acquire);
    if (tid != 0) {
        ::PostThreadMessageW(tid, kThreadMsgClearOsHotkeys, 0, 0);
    }
}

void InputHookThread::SetSingleWinKeyEnabled(bool enabled) noexcept {
    single_win_enabled_.store(enabled, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetSingleWinEnabled);
        frame.u32_a = enabled ? 1u : 0u;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::SetWinComboPassthroughEnabled(bool enabled) noexcept {
    win_passthrough_enabled_.store(enabled, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetWinPassthroughEnabled);
        frame.u32_a = enabled ? 1u : 0u;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::SetImeToggleObserverWindow(HWND observer_hwnd, UINT notify_msg) noexcept {
    ime_observer_msg_.store(notify_msg, std::memory_order_release);
    ime_observer_hwnd_.store(observer_hwnd, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetImeObserver);
        frame.hwnd_a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(observer_hwnd));
        frame.u32_a = notify_msg;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::ClearImeToggleObserverWindow(HWND expected_hwnd) noexcept {
    if (ime_observer_hwnd_.compare_exchange_strong(
            expected_hwnd, nullptr, std::memory_order_acq_rel)) {
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
        if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
            liteshell::uiaccess::HookSyncFrame frame{};
            frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetImeObserver);
            frame.hwnd_a = 0;
            frame.u32_a = ime_observer_msg_.load(std::memory_order_acquire);
            UiAccessClient::Instance().PostHookSyncFrame(frame);
        }
#endif
    }
}

void InputHookThread::SetTransientNavigationWindow(HWND nav_hwnd, bool accept_mnemonics) noexcept {
    ::AcquireSRWLockExclusive(&transient_nav_lock_);
    transient_nav_hwnd_ = nav_hwnd;
    transient_nav_accept_mnemonics_ = (nav_hwnd != nullptr) && accept_mnemonics;
    ++transient_nav_gen_;
    ::ReleaseSRWLockExclusive(&transient_nav_lock_);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetTransientNav);
        frame.hwnd_a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nav_hwnd));
        frame.u32_a = (nav_hwnd != nullptr && accept_mnemonics) ? 1u : 0u;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::ClearTransientNavigationWindow(HWND expected_hwnd) noexcept {
    bool cleared = false;
    ::AcquireSRWLockExclusive(&transient_nav_lock_);
    if (transient_nav_hwnd_ == expected_hwnd) {
        transient_nav_hwnd_ = nullptr;
        transient_nav_accept_mnemonics_ = false;
        ++transient_nav_gen_;
        cleared = true;
    }
    ::ReleaseSRWLockExclusive(&transient_nav_lock_);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (cleared && remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetTransientNav);
        frame.hwnd_a = 0;
        frame.u32_a = 0;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::SetAltTabTargetWindow(HWND target_hwnd, UINT notify_msg) noexcept {
    alt_tab_msg_.store(notify_msg, std::memory_order_release);
    alt_tab_target_hwnd_.store(target_hwnd, std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetAltTabTarget);
        frame.hwnd_a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target_hwnd));
        frame.u32_a = notify_msg;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::ClearAltTabTargetWindow(HWND expected_hwnd) noexcept {
    if (alt_tab_target_hwnd_.compare_exchange_strong(
            expected_hwnd, nullptr, std::memory_order_acq_rel)) {
        alt_tab_session_active_.store(false, std::memory_order_release);
        alt_tab_sticky_.store(false, std::memory_order_release);
        if (const DWORD tid = thread_id_.load(std::memory_order_acquire); tid != 0) {
            ::PostThreadMessageW(tid, kThreadMsgStopAltTabGuardTimer, 0, 0);
        }
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
        if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
            liteshell::uiaccess::HookSyncFrame frame{};
            frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetAltTabTarget);
            frame.hwnd_a = 0;
            frame.u32_a = alt_tab_msg_.load(std::memory_order_acquire);
            UiAccessClient::Instance().PostHookSyncFrame(frame);
        }
#endif
    }
}

void InputHookThread::SetAltTabEnabled(bool enabled) noexcept {
    alt_tab_enabled_.store(enabled, std::memory_order_release);
    if (!enabled && alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
        alt_tab_sticky_.store(false, std::memory_order_release);
        if (const DWORD tid = thread_id_.load(std::memory_order_acquire); tid != 0) {
            ::PostThreadMessageW(tid, kThreadMsgStopAltTabGuardTimer, 0, 0);
        }
        PostAltTabCommand(AltTabHookCommand::Cancel);
    }
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetAltTabEnabled);
        frame.u32_a = enabled ? 1u : 0u;
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::EndAltTabSessionFromUi() noexcept {
    alt_tab_session_active_.store(false, std::memory_order_release);
    alt_tab_sticky_.store(false, std::memory_order_release);
    if (const DWORD tid = thread_id_.load(std::memory_order_acquire); tid != 0) {
        ::PostThreadMessageW(tid, kThreadMsgStopAltTabGuardTimer, 0, 0);
    }
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::EndAltTabSession);
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::SetPassthroughProcessHashes(std::span<const uint64_t> hashes) noexcept {
    const uint32_t next_slot = (writer_passthrough_slot_ + 1u) & 3u;
    writer_passthrough_slot_ = next_slot;

    PassthroughSnapshot& snap = passthrough_slots_[next_slot];
    snap.count = 0;
    for (uint64_t h : hashes) {
        if (h == 0 || snap.count >= kMaxPassthroughWhitelist) {
            break;
        }
        snap.name_hashes[snap.count++] = h;
    }
    active_passthrough_slot_.store(next_slot, std::memory_order_release);
}

void InputHookThread::SetPassthroughProcessWhitelist(
    std::span<const std::string> utf8_exe_names) noexcept {
    const uint32_t next_slot = (writer_passthrough_slot_ + 1u) & 3u;
    writer_passthrough_slot_ = next_slot;

    PassthroughSnapshot& snap = passthrough_slots_[next_slot];
    snap.count = 0;

    auto append_hash = [&](uint64_t h) noexcept {
        if (h == 0 || snap.count >= kMaxPassthroughWhitelist) {
            return;
        }
        for (uint32_t i = 0; i < snap.count; ++i) {
            if (snap.name_hashes[i] == h) {
                return;
            }
        }
        snap.name_hashes[snap.count++] = h;
    };

    // Always include built-in core RDP/VM whitelist
    constexpr std::array<std::string_view, 9> kBuiltins = {
        "mstsc.exe",
        "msrdc.exe",
        "msrdcw.exe",
        "vmconnect.exe",
        "vmware-vmx.exe",
        "vmware-remotemks.exe",
        "vmware.exe",
        "vmplayer.exe",
        "virtualboxvm.exe",
    };
    for (std::string_view name : kBuiltins) {
        append_hash(HashAsciiLowerFnv1a(name));
    }

    for (const std::string& raw_entry : utf8_exe_names) {
        std::string_view sv = raw_entry;
        const size_t slash = sv.find_last_of("\\/");
        if (slash != std::string_view::npos) {
            sv.remove_prefix(slash + 1);
        }
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
            sv.remove_suffix(1);
        }
        if (!sv.empty()) {
            append_hash(HashAsciiLowerFnv1a(sv));
        }
    }

    active_passthrough_slot_.store(next_slot, std::memory_order_release);

#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SetPassthroughHashes);
        frame.hash_count = snap.count;
        for (uint32_t i = 0; i < snap.count; ++i) {
            frame.hashes[i] = snap.name_hashes[i];
        }
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

void InputHookThread::NotifyMouseOrPointerActivity() noexcept {
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::NotifyMouseActivity);
        UiAccessClient::Instance().PostHookSyncFrame(frame);
        return;
    }
#endif
    const auto state = win_cycle_state_.load(std::memory_order_acquire);
    if (state == WinKeyCycleState::PressedPure) {
        win_cycle_state_.store(WinKeyCycleState::ComboConsumed, std::memory_order_release);
        const DWORD tid = thread_id_.load(std::memory_order_acquire);
        if (tid != 0) {
            ::PostThreadMessageW(tid, kThreadMsgMouseActivity, 0, 0);
        } else {
            InjectDummyMaskKey();
        }
    }
}

void InputHookThread::OnSessionUnlockOrPowerResume() noexcept {
    ResetModifierTracking();
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::SessionUnlockOrResume);
        UiAccessClient::Instance().PostHookSyncFrame(frame);
        return;
    }
#endif
    const DWORD tid = thread_id_.load(std::memory_order_acquire);
    if (tid != 0) {
        ::PostThreadMessageW(tid, kThreadMsgVerifyAndResetHook, 0, 0);
    }
}

void InputHookThread::NotifyMainThreadHeartbeat() noexcept {
    last_main_heartbeat_ms_.store(::GetTickCount64(), std::memory_order_release);
#ifndef LITESHELL_STANDALONE_INPUT_HOOK
    if (remote_uiaccess_active_.load(std::memory_order_acquire)) {
        liteshell::uiaccess::HookSyncFrame frame{};
        frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::Heartbeat);
        UiAccessClient::Instance().PostHookSyncFrame(frame);
    }
#endif
}

#ifndef LITESHELL_STANDALONE_INPUT_HOOK
void InputHookThread::OnRemoteUiAccessConnected() noexcept {
    // Suspend local hook and wait briefly for OS hotkeys to unregister BEFORE syncing to helper
    // so RegisterHotKey in LiteShell.UIAccess.exe does not collide.
    if (const DWORD tid = thread_id_.load(std::memory_order_acquire); tid != 0) {
        if (local_suspend_ack_event_ != nullptr) {
            ::ResetEvent(local_suspend_ack_event_);
        }
        if (::PostThreadMessageW(tid, kThreadMsgSuspendLocalHook, 0, 0) &&
            local_suspend_ack_event_ != nullptr) {
            (void)::WaitForSingleObject(local_suspend_ack_event_, 200);
        }
    }

    // Hold shadow_shortcuts_mutex_ across remote_uiaccess_active_ activation, ResetAndSync,
    // and shortcut replay so Main UI Thread shortcut mutations cannot interleave out of order.
    std::lock_guard<std::mutex> lock(shadow_shortcuts_mutex_);
    remote_uiaccess_active_.store(true, std::memory_order_release);

    liteshell::uiaccess::HookSyncFrame init_frame{};
    init_frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::ResetAndSync);
    init_frame.hwnd_a = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(target_hwnd_.load(std::memory_order_acquire)));
    init_frame.u32_a = notify_msg_.load(std::memory_order_acquire);
    init_frame.hwnd_b = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(ime_observer_hwnd_.load(std::memory_order_acquire)));
    init_frame.u32_b = ime_observer_msg_.load(std::memory_order_acquire);
    {
        ::AcquireSRWLockShared(&transient_nav_lock_);
        init_frame.hwnd_c = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(transient_nav_hwnd_));
        if (transient_nav_accept_mnemonics_) {
            init_frame.flags |= (1u << 2);
        }
        ::ReleaseSRWLockShared(&transient_nav_lock_);
    }
    init_frame.hwnd_d = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(alt_tab_target_hwnd_.load(std::memory_order_acquire)));
    init_frame.u32_c = alt_tab_msg_.load(std::memory_order_acquire);
    if (single_win_enabled_.load(std::memory_order_acquire)) {
        init_frame.flags |= (1u << 0);
    }
    if (win_passthrough_enabled_.load(std::memory_order_acquire)) {
        init_frame.flags |= (1u << 1);
    }
    if (alt_tab_enabled_.load(std::memory_order_acquire)) {
        init_frame.flags |= (1u << 3);
    }
    {
        const uint32_t slot = active_passthrough_slot_.load(std::memory_order_acquire) & 3u;
        const PassthroughSnapshot& snap = passthrough_slots_[slot];
        init_frame.hash_count = snap.count;
        for (uint32_t i = 0; i < snap.count; ++i) {
            init_frame.hashes[i] = snap.name_hashes[i];
        }
    }
    UiAccessClient::Instance().PostHookSyncFrame(init_frame);

    for (const auto& rec : shadow_shortcuts_) {
        liteshell::uiaccess::HookSyncFrame sc_frame{};
        sc_frame.cmd = static_cast<uint32_t>(liteshell::uiaccess::HookCmd::RegisterShortcut);
        sc_frame.u32_a = rec.action_id;
        sc_frame.u32_b = rec.chord.modifiers;
        sc_frame.u32_c = rec.chord.vk_code;
        sc_frame.u32_d = rec.prefer_os_hotkey ? 1u : 0u;
        UiAccessClient::Instance().PostHookSyncFrame(sc_frame);
    }
}

void InputHookThread::OnRemoteUiAccessDisconnected() noexcept {
    if (!remote_uiaccess_active_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (const DWORD tid = thread_id_.load(std::memory_order_acquire); tid != 0) {
        ::PostThreadMessageW(tid, kThreadMsgResumeLocalHook, 0, 0);
    }
}
#endif

void InputHookThread::InjectDummyMaskKey() noexcept {
    // Injects unassigned virtual key 0xE8 down + up tagged with kInputInjectionSignature.
    // Disarms single-Win Start Menu trigger in win32k while keeping physical VK_LWIN/VK_RWIN
    // completely unintercepted so the Win modifier never gets stuck.
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = kMaskKeyVk;
    inputs[0].ki.dwFlags = 0;
    inputs[0].ki.dwExtraInfo = kInputInjectionSignature;

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = kMaskKeyVk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[1].ki.dwExtraInfo = kInputInjectionSignature;

    ::SendInput(2, inputs, sizeof(INPUT));
}

void InputHookThread::ThreadMain() {
    // Dedicated input thread must run at TIME_CRITICAL priority to never hit LowLevelHooksTimeout
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    // Force creation of thread message queue before signaling ready
    MSG msg{};
    ::PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    thread_id_.store(::GetCurrentThreadId(), std::memory_order_release);

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    keyboard_hook_ = ::SetWindowsHookExW(
        WH_KEYBOARD_LL, &InputHookThread::LowLevelKeyboardProc, hinst, 0);
    // Do NOT install WH_MOUSE_LL at startup! WH_MOUSE_LL is installed strictly on-demand
    // while VK_LWIN / VK_RWIN is physically held in PressedPure state (0% idle mouse overhead).
    mouse_hook_ = nullptr;

    hook_installed_.store(keyboard_hook_ != nullptr, std::memory_order_release);
    // Keep worker thread running even if desktop was locked during early startup so
    // OnSessionUnlockOrPowerResume() can install hooks as soon as WinSta0\Default unlocks.
    running_.store(true, std::memory_order_release);
    if (ready_event_) {
        ::SetEvent(ready_event_);
    }

    std::vector<int> registered_os_hotkey_ids;
    registered_os_hotkey_ids.reserve(32);
    bool local_hook_suspended = false;

    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kThreadMsgStop) {
            break;
        }

        if (msg.message == kThreadMsgSuspendLocalHook) {
            local_hook_suspended = true;
            ResetModifierTracking();
            swallowed_key_down_.fill(false);
            transient_nav_key_down_.fill(false);
            for (int id : registered_os_hotkey_ids) {
                ::UnregisterHotKey(nullptr, id);
            }
            registered_os_hotkey_ids.clear();
            UnhookMouseHookIfActive();
            StopAltTabAliveGuardTimer();
            if (keyboard_hook_ != nullptr) {
                ::UnhookWindowsHookEx(keyboard_hook_);
                keyboard_hook_ = nullptr;
            }
            hook_installed_.store(false, std::memory_order_release);
            if (local_suspend_ack_event_ != nullptr) {
                ::SetEvent(local_suspend_ack_event_);
            }
            continue;
        }

        if (msg.message == kThreadMsgResumeLocalHook) {
            local_hook_suspended = false;
            ResetModifierTracking();
            swallowed_key_down_.fill(false);
            transient_nav_key_down_.fill(false);
            if (keyboard_hook_ == nullptr) {
                keyboard_hook_ = ::SetWindowsHookExW(
                    WH_KEYBOARD_LL, &InputHookThread::LowLevelKeyboardProc, hinst, 0);
                hook_installed_.store(keyboard_hook_ != nullptr, std::memory_order_release);
            }
            // Replay shortcut_table_ and OS hotkeys from shadow_shortcuts_.
            std::vector<RegisteredShortcutRecord> shortcuts_copy;
            {
                std::lock_guard<std::mutex> lock(shadow_shortcuts_mutex_);
                shortcuts_copy = shadow_shortcuts_;
            }
            for (const auto& rec : shortcuts_copy) {
                const size_t idx = ComputeTableIndex(rec.chord.modifiers, rec.chord.vk_code);
                shortcut_table_[idx].store(rec.action_id, std::memory_order_release);
                if (rec.prefer_os_hotkey) {
                    UINT win32_mods = MOD_NOREPEAT;
                    if ((rec.chord.modifiers & kModWin) != 0) win32_mods |= MOD_WIN;
                    if ((rec.chord.modifiers & kModCtrl) != 0) win32_mods |= MOD_CONTROL;
                    if ((rec.chord.modifiers & kModAlt) != 0) win32_mods |= MOD_ALT;
                    if ((rec.chord.modifiers & kModShift) != 0) win32_mods |= MOD_SHIFT;
                    if (::RegisterHotKey(nullptr, static_cast<int>(rec.action_id), win32_mods, rec.chord.vk_code)) {
                        registered_os_hotkey_ids.push_back(static_cast<int>(rec.action_id));
                        shortcut_table_[idx].store(0, std::memory_order_release);
                    }
                }
            }
            continue;
        }

        if (msg.message == kThreadMsgVerifyAndResetHook) {
            ResetModifierTracking();
            swallowed_key_down_.fill(false);
            transient_nav_key_down_.fill(false);
            shift_ime_cycle_state_ = WinKeyCycleState::Idle;
            ime_space_combo_armed_ = false;
            cached_fg_hwnd_ = nullptr;
            cached_fg_pid_ = 0;

            if (local_hook_suspended) {
                continue;
            }

            if (keyboard_hook_ != nullptr) {
                ::UnhookWindowsHookEx(keyboard_hook_);
                keyboard_hook_ = nullptr;
            }
            UnhookMouseHookIfActive();
            StopAltTabAliveGuardTimer();

            keyboard_hook_ = ::SetWindowsHookExW(
                WH_KEYBOARD_LL, &InputHookThread::LowLevelKeyboardProc, hinst, 0);
            hook_installed_.store(keyboard_hook_ != nullptr, std::memory_order_release);
            continue;
        }

        if (msg.message == kThreadMsgMouseActivity) {
            InjectDummyMaskKey();
            UnhookMouseHookIfActive();
            continue;
        }

        if (msg.message == kThreadMsgClearOsHotkeys) {
            for (int id : registered_os_hotkey_ids) {
                ::UnregisterHotKey(nullptr, id);
            }
            registered_os_hotkey_ids.clear();
            continue;
        }

        if (msg.message == kThreadMsgRegisterOsHotkey) {
            if (local_hook_suspended) {
                continue;
            }
            const int id = static_cast<int>(msg.wParam);
            const uint8_t mods = static_cast<uint8_t>(LOWORD(msg.lParam));
            const uint8_t vk = static_cast<uint8_t>(HIWORD(msg.lParam));

            UINT win32_mods = MOD_NOREPEAT;
            if ((mods & kModWin) != 0) win32_mods |= MOD_WIN;
            if ((mods & kModCtrl) != 0) win32_mods |= MOD_CONTROL;
            if ((mods & kModAlt) != 0) win32_mods |= MOD_ALT;
            if ((mods & kModShift) != 0) win32_mods |= MOD_SHIFT;

            if (::RegisterHotKey(nullptr, id, win32_mods, vk)) {
                registered_os_hotkey_ids.push_back(id);
                // Remove from WH_KEYBOARD_LL table if OS RegisterHotKey succeeded on first track
                const size_t idx = ComputeTableIndex(mods, vk);
                shortcut_table_[idx].store(0, std::memory_order_release);
            }
            continue;
        }

        if (msg.message == kThreadMsgStopAltTabGuardTimer) {
            StopAltTabAliveGuardTimer();
            continue;
        }

        if (msg.message == WM_TIMER &&
            alt_tab_guard_timer_id_ != 0 &&
            msg.wParam == alt_tab_guard_timer_id_) {
            if (!alt_tab_session_active_.load(std::memory_order_acquire) ||
                alt_tab_sticky_.load(std::memory_order_acquire)) {
                StopAltTabAliveGuardTimer();
            } else {
                const bool alt_still_down =
                    ((::GetAsyncKeyState(VK_LMENU) & 0x8000) != 0) ||
                    ((::GetAsyncKeyState(VK_RMENU) & 0x8000) != 0) ||
                    ((::GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
                if (!alt_still_down) {
                    lalt_down_.store(false, std::memory_order_relaxed);
                    ralt_down_.store(false, std::memory_order_relaxed);
                    StopAltTabAliveGuardTimer();
                    if (alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
                        PostAltTabCommand(AltTabHookCommand::Commit);
                    }
                }
            }
            continue;
        }

        if (msg.message == WM_HOTKEY) {
            const auto action_id = static_cast<uint32_t>(msg.wParam);
            if (auto interceptor = immediate_interceptor_.load(std::memory_order_acquire);
                interceptor != nullptr) {
                (void)interceptor(
                    action_id,
                    immediate_interceptor_ctx_.load(std::memory_order_acquire));
            }
            PostActionToTarget(action_id, HotkeyChord{});
            continue;
        }

        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    for (int id : registered_os_hotkey_ids) {
        ::UnregisterHotKey(nullptr, id);
    }

    UnhookMouseHookIfActive();
    StopAltTabAliveGuardTimer();
    if (keyboard_hook_ != nullptr) {
        ::UnhookWindowsHookEx(keyboard_hook_);
        keyboard_hook_ = nullptr;
    }

    hook_installed_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

void InputHookThread::EnsureMouseHookInstalled() noexcept {
    if (mouse_hook_ == nullptr) {
        mouse_hook_ = ::SetWindowsHookExW(
            WH_MOUSE_LL,
            &InputHookThread::LowLevelMouseProc,
            ::GetModuleHandleW(nullptr),
            0);
    }
}

void InputHookThread::UnhookMouseHookIfActive() noexcept {
    if (mouse_hook_ != nullptr) {
        ::UnhookWindowsHookEx(mouse_hook_);
        mouse_hook_ = nullptr;
    }
}

void InputHookThread::EnsureAltTabAliveGuardTimer() noexcept {
    if (alt_tab_guard_timer_id_ == 0) {
        alt_tab_guard_timer_id_ = ::SetTimer(nullptr, 0, kAltTabAliveGuardIntervalMs, nullptr);
    }
}

void InputHookThread::StopAltTabAliveGuardTimer() noexcept {
    if (alt_tab_guard_timer_id_ != 0) {
        ::KillTimer(nullptr, alt_tab_guard_timer_id_);
        alt_tab_guard_timer_id_ = 0;
    }
}

LRESULT CALLBACK InputHookThread::LowLevelKeyboardProc(
    int n_code, WPARAM wparam, LPARAM lparam) noexcept {
    if (n_code == HC_ACTION && lparam != 0) {
        InputHookThread* self = g_active_hook_instance.load(std::memory_order_acquire);
        if (self != nullptr) {
            return self->HandleKeyboardHook(
                n_code, wparam, reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam));
        }
    }
    return ::CallNextHookEx(nullptr, n_code, wparam, lparam);
}

LRESULT CALLBACK InputHookThread::LowLevelMouseProc(
    int n_code, WPARAM wparam, LPARAM lparam) noexcept {
    // Zero-overhead fast-path: NEVER process or post global WM_MOUSEMOVE
    if (wparam == WM_MOUSEMOVE || n_code != HC_ACTION) {
        return ::CallNextHookEx(nullptr, n_code, wparam, lparam);
    }
    InputHookThread* self = g_active_hook_instance.load(std::memory_order_acquire);
    if (self != nullptr) {
        return self->HandleMouseHook(n_code, wparam, lparam);
    }
    return ::CallNextHookEx(nullptr, n_code, wparam, lparam);
}

LRESULT InputHookThread::HandleMouseHook(
    int n_code, WPARAM wparam, LPARAM lparam) noexcept {
    bool consumed_win_cycle = false;
    if (wparam == WM_LBUTTONDOWN || wparam == WM_RBUTTONDOWN ||
        wparam == WM_MBUTTONDOWN || wparam == WM_XBUTTONDOWN ||
        wparam == WM_MOUSEWHEEL || wparam == WM_MOUSEHWHEEL) {
        if (win_cycle_state_.load(std::memory_order_relaxed) == WinKeyCycleState::PressedPure) {
            win_cycle_state_.store(WinKeyCycleState::ComboConsumed, std::memory_order_release);
            InjectDummyMaskKey();
            consumed_win_cycle = true;
        } else {
            consumed_win_cycle = true;
        }
        if (shift_ime_cycle_state_ == WinKeyCycleState::PressedPure) {
            shift_ime_cycle_state_ = WinKeyCycleState::ComboConsumed;
        }
    }
    const LRESULT next = ::CallNextHookEx(nullptr, n_code, wparam, lparam);
    if (consumed_win_cycle) {
        UnhookMouseHookIfActive();
    }
    return next;
}

bool InputHookThread::IsForegroundFullscreenPassthroughClient() noexcept {
    if (!win_passthrough_enabled_.load(std::memory_order_relaxed)) {
        return false;
    }

    const HWND fg = ::GetForegroundWindow();
    if (fg == nullptr || !::IsWindowVisible(fg) || ::IsIconic(fg)) {
        return false;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }

    const uint32_t slot = active_passthrough_slot_.load(std::memory_order_acquire);
    if (fg != cached_fg_hwnd_ || pid != cached_fg_pid_ || slot != cached_whitelist_slot_) {
        cached_fg_hwnd_ = fg;
        cached_fg_pid_ = pid;
        cached_whitelist_slot_ = slot;
        cached_is_passthrough_exe_ = false;

        wchar_t cls[128]{};
        const int cls_len = ::GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
        const std::wstring_view cls_view(cls, cls_len > 0 ? static_cast<size_t>(cls_len) : 0u);
        if (cls_view == L"TscShellContainerClass" || cls_view == L"IHWindowClass" ||
            cls_view == L"VMPlayerFrame" || cls_view == L"VMUIFrame") {
            cached_is_passthrough_exe_ = true;
        } else {
            HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hproc != nullptr) {
                wchar_t exe_buf[MAX_PATH * 2]{};
                DWORD exe_len = static_cast<DWORD>(std::size(exe_buf));
                if (::QueryFullProcessImageNameW(hproc, 0, exe_buf, &exe_len) != FALSE &&
                    exe_len > 0) {
                    std::wstring_view full_view(exe_buf, exe_len);
                    const size_t sep = full_view.find_last_of(L"\\/");
                    const std::wstring_view base_name =
                        (sep == std::wstring_view::npos) ? full_view : full_view.substr(sep + 1);
                    if (StartsWithIgnoreCaseWide(base_name, L"qemu-system-")) {
                        cached_is_passthrough_exe_ = true;
                    } else {
                        const uint64_t h = HashWideLowerAsciiFnv1a(base_name);
                        const PassthroughSnapshot& snap = passthrough_slots_[slot & 3u];
                        for (uint32_t i = 0; i < snap.count; ++i) {
                            if (snap.name_hashes[i] == h) {
                                cached_is_passthrough_exe_ = true;
                                break;
                            }
                        }
                    }
                }
                ::CloseHandle(hproc);
            }
        }
    }

    if (!cached_is_passthrough_exe_) {
        return false;
    }

    const HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (mon == nullptr) {
        return false;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(MONITORINFO);
    if (!::GetMonitorInfoW(mon, &mi)) {
        return false;
    }

    RECT vis_rc{};
    if (FAILED(::DwmGetWindowAttribute(
            fg, DWMWA_EXTENDED_FRAME_BOUNDS, &vis_rc, sizeof(vis_rc)))) {
        if (!::GetWindowRect(fg, &vis_rc)) {
            return false;
        }
    }

    return vis_rc.left <= mi.rcMonitor.left &&
           vis_rc.top <= mi.rcMonitor.top &&
           vis_rc.right >= mi.rcMonitor.right &&
           vis_rc.bottom >= mi.rcMonitor.bottom;
}

LRESULT InputHookThread::HandleKeyboardHook(
    int n_code, WPARAM wparam, const KBDLLHOOKSTRUCT* kbd) noexcept {
    const DWORD vk = kbd->vkCode;
    const bool is_key_down = (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN);
    const bool is_key_up = (wparam == WM_KEYUP || wparam == WM_SYSKEYUP);

    // 1. Check self-injection signature first to prevent recursive loop,
    // but still clear modifier-down tracking on injected key-up so modifiers never stick.
    if (kbd->dwExtraInfo == kInputInjectionSignature) {
        if (is_key_up) {
            if (vk == VK_LWIN) lwin_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_RWIN) rwin_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_LCONTROL || vk == VK_CONTROL) lctrl_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_RCONTROL) rctrl_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_LMENU || vk == VK_MENU) lalt_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_RMENU) ralt_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_LSHIFT || vk == VK_SHIFT) lshift_down_.store(false, std::memory_order_relaxed);
            else if (vk == VK_RSHIFT) rshift_down_.store(false, std::memory_order_relaxed);
        }
        return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
    }

    // 2. Single Win key state machine: NEVER swallow VK_LWIN or VK_RWIN
    if (vk == VK_LWIN || vk == VK_RWIN) {
        if (is_key_down && alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
            StopAltTabAliveGuardTimer();
            PostAltTabCommand(AltTabHookCommand::Cancel);
        }
        if (is_key_down) {
            const bool was_any_win_down =
                lwin_down_.load(std::memory_order_relaxed) ||
                rwin_down_.load(std::memory_order_relaxed);

            if (vk == VK_LWIN) {
                lwin_down_.store(true, std::memory_order_relaxed);
            } else {
                rwin_down_.store(true, std::memory_order_relaxed);
            }

            if (!was_any_win_down) {
                const bool other_mods_down =
                    lctrl_down_.load(std::memory_order_relaxed) ||
                    rctrl_down_.load(std::memory_order_relaxed) ||
                    lalt_down_.load(std::memory_order_relaxed) ||
                    ralt_down_.load(std::memory_order_relaxed) ||
                    lshift_down_.load(std::memory_order_relaxed) ||
                    rshift_down_.load(std::memory_order_relaxed);

                // If foreground is a fullscreen RDP/VM client, pass through
                // single-Win & Win combos completely untouched to the remote/guest OS.
                const bool passthrough_remote =
                    !other_mods_down && IsForegroundFullscreenPassthroughClient();

                const WinKeyCycleState next_win_state =
                    (other_mods_down || passthrough_remote)
                        ? WinKeyCycleState::ComboConsumed
                        : WinKeyCycleState::PressedPure;
                win_cycle_state_.store(next_win_state, std::memory_order_release);
                if (next_win_state == WinKeyCycleState::PressedPure) {
                    EnsureMouseHookInstalled();
                } else {
                    UnhookMouseHookIfActive();
                }
            }
        } else if (is_key_up) {
            if (vk == VK_LWIN) {
                lwin_down_.store(false, std::memory_order_relaxed);
            } else {
                rwin_down_.store(false, std::memory_order_relaxed);
            }

            const bool still_win_down =
                lwin_down_.load(std::memory_order_relaxed) ||
                rwin_down_.load(std::memory_order_relaxed);

            if (!still_win_down) {
                UnhookMouseHookIfActive();
                const WinKeyCycleState end_state =
                    win_cycle_state_.exchange(WinKeyCycleState::Idle, std::memory_order_acq_rel);

                if (end_state == WinKeyCycleState::PressedPure &&
                    single_win_enabled_.load(std::memory_order_relaxed) &&
                    !IsForegroundFullscreenPassthroughClient()) {
                    // Inject 0xE8 mask key before VK_LWIN/VK_RWIN keyup finishes processing so
                    // Explorer/OS doesn't pop its own Start Menu, then notify LiteShell Start Menu!
                    InjectDummyMaskKey();
                    PostActionToTarget(
                        kSingleWinKeyActionId, HotkeyChord{kModWin, static_cast<uint8_t>(vk)});
                }
            }
        }

        return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
    }

    // 3. Track Ctrl / Alt / Shift modifier state changes & bare-Shift IME toggle cycle
    if (vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL ||
        vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU ||
        vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT) {
        const bool is_shift_vk = (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT);
        const bool was_any_shift_down =
            lshift_down_.load(std::memory_order_relaxed) ||
            rshift_down_.load(std::memory_order_relaxed);

        if (vk == VK_LCONTROL || vk == VK_CONTROL) lctrl_down_.store(is_key_down, std::memory_order_relaxed);
        if (vk == VK_RCONTROL) rctrl_down_.store(is_key_down, std::memory_order_relaxed);
        if (vk == VK_LMENU || vk == VK_MENU) lalt_down_.store(is_key_down, std::memory_order_relaxed);
        if (vk == VK_RMENU) ralt_down_.store(is_key_down, std::memory_order_relaxed);
        if (vk == VK_LSHIFT || vk == VK_SHIFT) lshift_down_.store(is_key_down, std::memory_order_relaxed);
        if (vk == VK_RSHIFT) rshift_down_.store(is_key_down, std::memory_order_relaxed);

        if (is_key_up && (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU)) {
            const bool still_alt_down =
                lalt_down_.load(std::memory_order_relaxed) ||
                ralt_down_.load(std::memory_order_relaxed);
            if (!still_alt_down &&
                !alt_tab_sticky_.load(std::memory_order_acquire) &&
                alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
                StopAltTabAliveGuardTimer();
                PostAltTabCommand(AltTabHookCommand::Commit);
            }
        }

        if (is_shift_vk) {
            if (is_key_down && !was_any_shift_down) {
                const bool win_down =
                    lwin_down_.load(std::memory_order_relaxed) ||
                    rwin_down_.load(std::memory_order_relaxed);
                shift_ime_cycle_state_ =
                    win_down ? WinKeyCycleState::ComboConsumed : WinKeyCycleState::PressedPure;
            } else if (is_key_up) {
                const bool still_shift_down =
                    lshift_down_.load(std::memory_order_relaxed) ||
                    rshift_down_.load(std::memory_order_relaxed);
                if (!still_shift_down) {
                    const bool should_notify =
                        (shift_ime_cycle_state_ == WinKeyCycleState::PressedPure);
                    shift_ime_cycle_state_ = WinKeyCycleState::Idle;
                    if (should_notify) {
                        PostImeToggleCandidate();
                    }
                }
            }
        }

        if (is_key_down &&
            win_cycle_state_.load(std::memory_order_relaxed) == WinKeyCycleState::PressedPure) {
            win_cycle_state_.store(WinKeyCycleState::ComboConsumed, std::memory_order_release);
            UnhookMouseHookIfActive();
        }
        return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
    }

    // Any normal key press while Shift is held marks Shift as a chord/uppercase input, not a bare Shift IME toggle
    if (is_key_down && shift_ime_cycle_state_ == WinKeyCycleState::PressedPure) {
        shift_ime_cycle_state_ = WinKeyCycleState::ComboConsumed;
    }

    // Observe Ctrl+Space / Win+Space / CapsLock / IME hardware keys on key-up (never swallowed)
    if (vk == VK_SPACE) {
        if (is_key_down) {
            const bool ctrl_or_win =
                lctrl_down_.load(std::memory_order_relaxed) ||
                rctrl_down_.load(std::memory_order_relaxed) ||
                lwin_down_.load(std::memory_order_relaxed) ||
                rwin_down_.load(std::memory_order_relaxed);
            if (ctrl_or_win) {
                ime_space_combo_armed_ = true;
            }
        } else if (is_key_up && ime_space_combo_armed_) {
            ime_space_combo_armed_ = false;
            PostImeToggleCandidate();
        }
    } else if (is_key_up &&
               (vk == VK_CAPITAL || vk == VK_CONVERT || vk == VK_NONCONVERT ||
                vk == VK_MODECHANGE || vk == VK_KANA || vk == VK_KANJI)) {
        PostImeToggleCandidate();
    }

    // 4. Suppress orphan WM_KEYUP if we swallowed the matching primary key WM_KEYDOWN
    if (is_key_up && vk > 0 && vk < 256 && swallowed_key_down_[vk]) {
        swallowed_key_down_[vk] = false;
        if (transient_nav_key_down_[vk]) {
            transient_nav_key_down_[vk] = false;
            ::AcquireSRWLockShared(&transient_nav_lock_);
            const HWND nav_hwnd = transient_nav_hwnd_;
            ::ReleaseSRWLockShared(&transient_nav_lock_);
            if (nav_hwnd != nullptr && ::IsWindow(nav_hwnd) != FALSE) {
                LPARAM up_lp = 1 | (static_cast<LPARAM>(kbd->scanCode & 0xFFu) << 16) |
                               (1LL << 30) | (1LL << 31);
                if ((kbd->flags & LLKHF_EXTENDED) != 0) {
                    up_lp |= (1LL << 24);
                }
                ::PostMessageW(nav_hwnd, WM_KEYUP, static_cast<WPARAM>(vk), up_lp);
            }
        }
        return 1;
    }

    // 5. Primary key press lookup & fullscreen RDP/VM passthrough
    if (is_key_down && vk > 0 && vk < 256) {
        ReconcileModifierStateWithOs();

        uint8_t active_mods = kModNone;
        if (lwin_down_.load(std::memory_order_relaxed) ||
            rwin_down_.load(std::memory_order_relaxed)) {
            active_mods |= kModWin;
        }
        if (lctrl_down_.load(std::memory_order_relaxed) ||
            rctrl_down_.load(std::memory_order_relaxed)) {
            active_mods |= kModCtrl;
        }
        if (lalt_down_.load(std::memory_order_relaxed) ||
            ralt_down_.load(std::memory_order_relaxed)) {
            active_mods |= kModAlt;
        }
        if (lshift_down_.load(std::memory_order_relaxed) ||
            rshift_down_.load(std::memory_order_relaxed)) {
            active_mods |= kModShift;
        }

        // Fullscreen RDP / VM client receives ALL Win combinations untouched
        if ((active_mods & kModWin) != 0 && IsForegroundFullscreenPassthroughClient()) {
            win_cycle_state_.store(WinKeyCycleState::ComboConsumed, std::memory_order_release);
            UnhookMouseHookIfActive();
            return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
        }

        if (win_cycle_state_.load(std::memory_order_relaxed) == WinKeyCycleState::PressedPure) {
            win_cycle_state_.store(WinKeyCycleState::ComboConsumed, std::memory_order_release);
            UnhookMouseHookIfActive();
        }

        // Custom Alt+Tab / Ctrl+Alt+Tab switcher state machine (modal + sticky navigation).
        // Must run in WH_KEYBOARD_LL because Windows reserves MOD_ALT+VK_TAB from RegisterHotKey.
        {
            const bool session_active = alt_tab_session_active_.load(std::memory_order_acquire);
            const bool sticky_active = alt_tab_sticky_.load(std::memory_order_acquire);
            if (session_active && !sticky_active && (active_mods & kModAlt) == 0) {
                StopAltTabAliveGuardTimer();
                if (alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
                    PostAltTabCommand(AltTabHookCommand::Commit);
                }
            } else {
                const HWND alt_tab_hwnd = alt_tab_target_hwnd_.load(std::memory_order_acquire);
                const bool alt_tab_ready =
                    alt_tab_enabled_.load(std::memory_order_acquire) &&
                    alt_tab_hwnd != nullptr;
                const uint64_t hb_ms = last_main_heartbeat_ms_.load(std::memory_order_relaxed);
                const uint64_t now_ms = ::GetTickCount64();
                const bool host_responsive =
                    (hb_ms == 0 || now_ms < hb_ms || (now_ms - hb_ms) <= kHeartbeatTimeoutMs);

                if (session_active) {
                    if (!alt_tab_ready || !host_responsive) {
                        alt_tab_sticky_.store(false, std::memory_order_release);
                        StopAltTabAliveGuardTimer();
                        if (alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
                            PostAltTabCommand(AltTabHookCommand::Cancel);
                        }
                    } else if (vk == VK_TAB && (active_mods & kModWin) == 0 &&
                               (sticky_active || (active_mods & kModCtrl) == 0)) {
                        swallowed_key_down_[vk] = true;
                        transient_nav_key_down_[vk] = false;
                        PostAltTabCommand(
                            (active_mods & kModShift) != 0
                                ? AltTabHookCommand::StepBackward
                                : AltTabHookCommand::StepForward);
                        return 1;
                    } else if (vk == VK_ESCAPE) {
                        alt_tab_sticky_.store(false, std::memory_order_release);
                        alt_tab_session_active_.store(false, std::memory_order_release);
                        StopAltTabAliveGuardTimer();
                        swallowed_key_down_[vk] = true;
                        transient_nav_key_down_[vk] = false;
                        PostAltTabCommand(AltTabHookCommand::Cancel);
                        return 1;
                    } else if (vk == VK_RETURN || vk == VK_SPACE) {
                        alt_tab_sticky_.store(false, std::memory_order_release);
                        alt_tab_session_active_.store(false, std::memory_order_release);
                        StopAltTabAliveGuardTimer();
                        swallowed_key_down_[vk] = true;
                        transient_nav_key_down_[vk] = false;
                        PostAltTabCommand(AltTabHookCommand::Commit);
                        return 1;
                    } else if ((vk == VK_DELETE || vk == 'W') &&
                               (active_mods & (kModCtrl | kModWin)) == 0) {
                        swallowed_key_down_[vk] = true;
                        transient_nav_key_down_[vk] = false;
                        PostAltTabCommand(AltTabHookCommand::CloseSelected);
                        return 1;
                    } else if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
                               vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT) {
                        swallowed_key_down_[vk] = true;
                        transient_nav_key_down_[vk] = false;
                        AltTabHookCommand nav_cmd = AltTabHookCommand::MoveRight;
                        if (vk == VK_LEFT) nav_cmd = AltTabHookCommand::MoveLeft;
                        else if (vk == VK_RIGHT) nav_cmd = AltTabHookCommand::MoveRight;
                        else if (vk == VK_UP) nav_cmd = AltTabHookCommand::MoveUp;
                        else if (vk == VK_DOWN) nav_cmd = AltTabHookCommand::MoveDown;
                        else if (vk == VK_HOME) nav_cmd = AltTabHookCommand::MoveHome;
                        else if (vk == VK_END) nav_cmd = AltTabHookCommand::MoveEnd;
                        else if (vk == VK_PRIOR) nav_cmd = AltTabHookCommand::PageUp;
                        else if (vk == VK_NEXT) nav_cmd = AltTabHookCommand::PageDown;
                        PostAltTabCommand(nav_cmd);
                        return 1;
                    } else {
                        alt_tab_sticky_.store(false, std::memory_order_release);
                        StopAltTabAliveGuardTimer();
                        if (alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
                            PostAltTabCommand(AltTabHookCommand::Cancel);
                        }
                    }
                } else if (vk == VK_TAB &&
                           (active_mods & kModAlt) != 0 &&
                           (active_mods & kModWin) == 0 &&
                           alt_tab_ready &&
                           host_responsive &&
                           !IsForegroundFullscreenPassthroughClient()) {
                    const bool is_sticky = (active_mods & kModCtrl) != 0;
                    alt_tab_sticky_.store(is_sticky, std::memory_order_release);
                    alt_tab_session_active_.store(true, std::memory_order_release);
                    if (!is_sticky) {
                        EnsureAltTabAliveGuardTimer();
                    }
                    // Inject unassigned mask key 0xE8 while Alt is held so releasing Alt
                    // never activates the foreground application's menu bar / ribbon KeyTips.
                    InjectDummyMaskKey();
                    swallowed_key_down_[vk] = true;
                    transient_nav_key_down_[vk] = false;
                    if (is_sticky) {
                        PostAltTabCommand(
                            (active_mods & kModShift) != 0
                                ? AltTabHookCommand::StepBackwardSticky
                                : AltTabHookCommand::StepForwardSticky);
                    } else {
                        PostAltTabCommand(
                            (active_mods & kModShift) != 0
                                ? AltTabHookCommand::StepBackward
                                : AltTabHookCommand::StepForward);
                    }
                    return 1;
                }
            }
        }

        // O(1) nanosecond lookup in precomputed 256x16 table
        const size_t idx = ComputeTableIndex(active_mods, static_cast<uint8_t>(vk));
        const uint32_t action_id =
            shortcut_table_[idx].load(std::memory_order_acquire);

        if (action_id != 0) {
            bool force_passthrough = false;
            if (auto interceptor = immediate_interceptor_.load(std::memory_order_acquire);
                interceptor != nullptr) {
                force_passthrough = interceptor(
                    action_id,
                    immediate_interceptor_ctx_.load(std::memory_order_acquire));
            }

            const uint64_t hb_ms = last_main_heartbeat_ms_.load(std::memory_order_relaxed);
            const uint64_t now_ms = ::GetTickCount64();
            const bool heartbeat_timed_out =
                (hb_ms != 0 && now_ms >= hb_ms && (now_ms - hb_ms) > kHeartbeatTimeoutMs);

            if (force_passthrough) {
                if (!heartbeat_timed_out) {
                    PostActionToTarget(
                        action_id, HotkeyChord{active_mods, static_cast<uint8_t>(vk)});
                }
                return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
            }

            // If Host main UI thread is hung beyond kHeartbeatTimeoutMs, do not swallow chords;
            // let them pass through to OS / Watchdog's RegisterHotKey.
            if (heartbeat_timed_out) {
                return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
            }
            if ((active_mods & kModWin) != 0) {
                InjectDummyMaskKey();
            }
            swallowed_key_down_[vk] = true;
            transient_nav_key_down_[vk] = false;
            PostActionToTarget(
                action_id, HotkeyChord{active_mods, static_cast<uint8_t>(vk)});
            return 1; // Intercept primary key & disarm kernel Start Menu trigger
        }

        // Route navigation/mnemonic keys to an open non-activating shell flyout (StartMenu,
        // QuickSettings, Calendar, Win+X / context menus) without stealing focus.
        HWND nav_hwnd = nullptr;
        bool nav_accept_mnemonics = false;
        uint64_t nav_gen = 0;
        ::AcquireSRWLockShared(&transient_nav_lock_);
        nav_hwnd = transient_nav_hwnd_;
        nav_accept_mnemonics = transient_nav_accept_mnemonics_;
        nav_gen = transient_nav_gen_;
        ::ReleaseSRWLockShared(&transient_nav_lock_);

        if (nav_hwnd != nullptr) {
            if (!::IsWindow(nav_hwnd) || !::IsWindowVisible(nav_hwnd)) {
                ::AcquireSRWLockExclusive(&transient_nav_lock_);
                if (transient_nav_hwnd_ == nav_hwnd && transient_nav_gen_ == nav_gen) {
                    transient_nav_hwnd_ = nullptr;
                    transient_nav_accept_mnemonics_ = false;
                    ++transient_nav_gen_;
                }
                ::ReleaseSRWLockExclusive(&transient_nav_lock_);
            } else if (IsTransientFlyoutNavigationChord(active_mods, vk, nav_accept_mnemonics)) {
                const uint64_t hb_ms = last_main_heartbeat_ms_.load(std::memory_order_relaxed);
                const uint64_t now_ms = ::GetTickCount64();
                const bool host_responsive =
                    (hb_ms == 0 || now_ms < hb_ms || (now_ms - hb_ms) <= kHeartbeatTimeoutMs);
                const HWND fg = ::GetForegroundWindow();
                const bool nav_owns_fg =
                    (fg == nav_hwnd) ||
                    (fg != nullptr && ::GetWindow(fg, GW_OWNER) == nav_hwnd);
                if (host_responsive && !nav_owns_fg) {
                    const bool was_repeat = swallowed_key_down_[vk];
                    swallowed_key_down_[vk] = true;
                    transient_nav_key_down_[vk] = true;
                    LPARAM down_lp = 1 | (static_cast<LPARAM>(kbd->scanCode & 0xFFu) << 16);
                    if ((kbd->flags & LLKHF_EXTENDED) != 0) {
                        down_lp |= (1LL << 24);
                    }
                    if (was_repeat) {
                        down_lp |= (1LL << 30);
                    }
                    ::PostMessageW(nav_hwnd, WM_KEYDOWN, static_cast<WPARAM>(vk), down_lp);
                    return 1;
                }
            }
        }

        // Guarantee hardware volume keys (VK_VOLUME_UP / VK_VOLUME_DOWN / VK_VOLUME_MUTE)
        // adjust system volume and wake the Volume OSD even when no standard window translates
        // them into WM_APPCOMMAND / HSHELL_APPCOMMAND (deduplicated with 30ms guard in AudioEndpointService).
        if (active_mods == kModNone) {
            if (vk == VK_VOLUME_UP) {
                PostActionToTarget(
                    kVolumeUpKeyActionId, HotkeyChord{kModNone, static_cast<uint8_t>(vk)});
            } else if (vk == VK_VOLUME_DOWN) {
                PostActionToTarget(
                    kVolumeDownKeyActionId, HotkeyChord{kModNone, static_cast<uint8_t>(vk)});
            } else if (vk == VK_VOLUME_MUTE) {
                PostActionToTarget(
                    kVolumeMuteKeyActionId, HotkeyChord{kModNone, static_cast<uint8_t>(vk)});
            }
        }
    }

    return ::CallNextHookEx(nullptr, n_code, wparam, reinterpret_cast<LPARAM>(kbd));
}

void InputHookThread::ResetModifierTracking() noexcept {
    lwin_down_.store(false, std::memory_order_relaxed);
    rwin_down_.store(false, std::memory_order_relaxed);
    lctrl_down_.store(false, std::memory_order_relaxed);
    rctrl_down_.store(false, std::memory_order_relaxed);
    lalt_down_.store(false, std::memory_order_relaxed);
    ralt_down_.store(false, std::memory_order_relaxed);
    lshift_down_.store(false, std::memory_order_relaxed);
    rshift_down_.store(false, std::memory_order_relaxed);
    win_cycle_state_.store(WinKeyCycleState::Idle, std::memory_order_release);
    alt_tab_sticky_.store(false, std::memory_order_release);
    StopAltTabAliveGuardTimer();
    if (alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
        PostAltTabCommand(AltTabHookCommand::Cancel);
    }
}

void InputHookThread::ReconcileModifierStateWithOs() noexcept {
    auto reconcile_flag = [](std::atomic<bool>& flag, int vk_code) noexcept {
        if (flag.load(std::memory_order_relaxed)) {
            if ((::GetAsyncKeyState(vk_code) & 0x8000) == 0) {
                flag.store(false, std::memory_order_relaxed);
            }
        }
    };
    reconcile_flag(lwin_down_, VK_LWIN);
    reconcile_flag(rwin_down_, VK_RWIN);
    reconcile_flag(lctrl_down_, VK_LCONTROL);
    reconcile_flag(rctrl_down_, VK_RCONTROL);
    reconcile_flag(lalt_down_, VK_LMENU);
    reconcile_flag(ralt_down_, VK_RMENU);
    reconcile_flag(lshift_down_, VK_LSHIFT);
    reconcile_flag(rshift_down_, VK_RSHIFT);
}

void InputHookThread::PostActionToTarget(
    uint32_t action_id, HotkeyChord chord) noexcept {
    HWND hwnd = target_hwnd_.load(std::memory_order_acquire);
    const UINT msg = notify_msg_.load(std::memory_order_acquire);
    if (hwnd != nullptr && msg != 0) {
        const LPARAM lp = MAKELPARAM(chord.modifiers, chord.vk_code);
        ::PostMessageW(hwnd, msg, static_cast<WPARAM>(action_id), lp);
        return;
    }
    if (callback_) {
        try {
            callback_(action_id);
        } catch (...) {
        }
    }
}

void InputHookThread::PostImeToggleCandidate() noexcept {
    HWND hwnd = ime_observer_hwnd_.load(std::memory_order_acquire);
    const UINT msg = ime_observer_msg_.load(std::memory_order_acquire);
    if (hwnd != nullptr && msg != 0) {
        ::PostMessageW(hwnd, msg, 0, 0);
    }
}

void InputHookThread::PostAltTabCommand(AltTabHookCommand cmd) noexcept {
    HWND hwnd = alt_tab_target_hwnd_.load(std::memory_order_acquire);
    const UINT msg = alt_tab_msg_.load(std::memory_order_acquire);
    if (hwnd != nullptr && msg != 0) {
        ::PostMessageW(hwnd, msg, static_cast<WPARAM>(cmd), 0);
    }
}

} // namespace liteshell::os
