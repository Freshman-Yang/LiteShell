#include "os/pch.h"
#include "PinnedTrayStateStore.h"

#include "common/Constants.h"
#include "os/system/FileSystemUtils.h"

#pragma warning(push, 0)
#define TOML_EXCEPTIONS 1
#include <toml++/toml.hpp>
#pragma warning(pop)

namespace liteshell::modules::taskbar {

namespace {

inline constexpr wchar_t kTrayStateTomlFileName[] = L"tray_state.toml";
inline constexpr wchar_t kTrayDragGhostWindowClass[] = L"LiteShell_TrayDragGhostWnd";

[[nodiscard]] std::wstring QueryLiveProcessPathFallback(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (::QueryFullProcessImageNameW(proc, 0, buf, &len) != FALSE && len > 0) {
        out.assign(buf, len);
    }
    ::CloseHandle(proc);
    return out;
}

[[nodiscard]] std::string FormatGuidCanonical(const GUID& g) {
    char buf[64]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "guid:{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
        static_cast<unsigned long>(g.Data1),
        static_cast<unsigned int>(g.Data2),
        static_cast<unsigned int>(g.Data3),
        static_cast<unsigned int>(g.Data4[0]),
        static_cast<unsigned int>(g.Data4[1]),
        static_cast<unsigned int>(g.Data4[2]),
        static_cast<unsigned int>(g.Data4[3]),
        static_cast<unsigned int>(g.Data4[4]),
        static_cast<unsigned int>(g.Data4[5]),
        static_cast<unsigned int>(g.Data4[6]),
        static_cast<unsigned int>(g.Data4[7]));
    return std::string(buf);
}

[[nodiscard]] os::TrayIconEntry CloneTrayEntryLight(const os::TrayIconEntry& src) {
    os::TrayIconEntry copy{};
    copy.key = src.key;
    copy.hwnd = src.hwnd;
    copy.uid = src.uid;
    copy.callback_message = src.callback_message;
    copy.version = src.version;
    copy.state = src.state;
    copy.guid = src.guid;
    copy.has_guid = src.has_guid;
    copy.exe_path = src.exe_path;
    copy.tooltip = src.tooltip;
    copy.icon_bitmap = src.icon_bitmap;
    copy.last_update_tick_ms = src.last_update_tick_ms;
    return copy;
}

LRESULT CALLBACK TrayDragGhostWndProc(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace

// ============================================================================
// PinnedTrayStateStore Implementation
// ============================================================================

bool PinnedTrayStateStore::Initialize(core::ConfigCenter* config_center) {
    std::filesystem::path dir;
    if (config_center != nullptr && !config_center->GetStateDir().empty()) {
        dir = config_center->GetStateDir();
    } else {
        dir = os::FileSystemUtils::ResolveConfigRootDirectory() / kStateSubDirName;
    }
    (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
    return InitializeAtPath(dir / kTrayStateTomlFileName);
}

bool PinnedTrayStateStore::InitializeAtPath(const std::filesystem::path& explicit_state_file) {
    state_file_path_ = explicit_state_file;
    if (state_file_path_.has_parent_path()) {
        (void)os::FileSystemUtils::EnsureDirectoryExists(state_file_path_.parent_path());
    }
    return LoadFromDisk();
}

std::string PinnedTrayStateStore::NormalizeStableId(std::string_view raw_id) {
    while (!raw_id.empty() &&
           (raw_id.front() == ' ' || raw_id.front() == '\t' ||
            raw_id.front() == '\r' || raw_id.front() == '\n')) {
        raw_id.remove_prefix(1);
    }
    while (!raw_id.empty() &&
           (raw_id.back() == ' ' || raw_id.back() == '\t' ||
            raw_id.back() == '\r' || raw_id.back() == '\n')) {
        raw_id.remove_suffix(1);
    }

    std::string out;
    out.reserve(raw_id.size());
    for (char ch : raw_id) {
        if (ch == '/') {
            ch = '\\';
        } else if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        out.push_back(ch);
    }
    return out;
}

std::string PinnedTrayStateStore::ComputeExeFallbackId(const os::TrayIconEntry& entry) {
    std::wstring path_w = entry.exe_path;
    if (path_w.empty() && entry.hwnd != nullptr) {
        path_w = QueryLiveProcessPathFallback(entry.hwnd);
    }
    if (path_w.empty()) {
        return {};
    }
    path_w = os::FileSystemUtils::StripExtendedLengthPrefix(path_w);
    for (wchar_t& wc : path_w) {
        if (wc == L'/') {
            wc = L'\\';
        } else if (wc >= L'A' && wc <= L'Z') {
            wc = static_cast<wchar_t>(wc - L'A' + L'a');
        }
    }
    const std::string utf8_path = os::FileSystemUtils::WideToUtf8(path_w);
    if (utf8_path.empty()) {
        return {};
    }
    return "exe:" + utf8_path + "#" + std::to_string(entry.uid);
}

std::string PinnedTrayStateStore::ComputeStableId(const os::TrayIconEntry& entry) {
    if ((entry.has_guid || entry.key.use_guid) &&
        os::TrayItemKey::IsNonZeroGuid(entry.has_guid ? entry.guid : entry.key.guid)) {
        return FormatGuidCanonical(entry.has_guid ? entry.guid : entry.key.guid);
    }

    std::string exe_id = ComputeExeFallbackId(entry);
    if (!exe_id.empty()) {
        return exe_id;
    }

    char fallback_buf[64]{};
    std::snprintf(
        fallback_buf,
        sizeof(fallback_buf),
        "hwnd:%llx#%u",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(entry.hwnd)),
        entry.uid);
    return std::string(fallback_buf);
}

bool PinnedTrayStateStore::IsPinned(std::string_view stable_id) const noexcept {
    const std::string norm = NormalizeStableId(stable_id);
    if (norm.empty()) {
        return false;
    }
    std::shared_lock lock(mutex_);
    return std::find(pinned_ids_.begin(), pinned_ids_.end(), norm) != pinned_ids_.end();
}

std::optional<size_t> PinnedTrayStateStore::GetPinnedIndex(
    std::string_view stable_id) const noexcept {
    const std::string norm = NormalizeStableId(stable_id);
    if (norm.empty()) {
        return std::nullopt;
    }
    std::shared_lock lock(mutex_);
    auto it = std::find(pinned_ids_.begin(), pinned_ids_.end(), norm);
    if (it == pinned_ids_.end()) {
        return std::nullopt;
    }
    return static_cast<size_t>(std::distance(pinned_ids_.begin(), it));
}

std::optional<size_t> PinnedTrayStateStore::GetEntryPinnedIndex(
    const os::TrayIconEntry& entry) const {
    const std::string primary = ComputeStableId(entry);
    if (auto idx = GetPinnedIndex(primary); idx.has_value()) {
        return idx;
    }
    const std::string fallback = ComputeExeFallbackId(entry);
    if (!fallback.empty() && fallback != primary) {
        return GetPinnedIndex(fallback);
    }
    return std::nullopt;
}

bool PinnedTrayStateStore::IsEntryPinned(const os::TrayIconEntry& entry) const {
    return GetEntryPinnedIndex(entry).has_value();
}

bool PinnedTrayStateStore::PinAt(
    std::string_view stable_id,
    std::optional<size_t> insert_index,
    bool save_immediately) {
    const std::string norm = NormalizeStableId(stable_id);
    if (norm.empty()) {
        return false;
    }

    bool changed = false;
    {
        std::unique_lock lock(mutex_);
        auto existing_it = std::find(pinned_ids_.begin(), pinned_ids_.end(), norm);
        if (existing_it != pinned_ids_.end()) {
            const size_t cur_idx = static_cast<size_t>(std::distance(pinned_ids_.begin(), existing_it));
            const size_t target_idx = insert_index.has_value()
                                          ? (std::min)(*insert_index, pinned_ids_.size() - 1)
                                          : cur_idx;
            if (cur_idx != target_idx) {
                pinned_ids_.erase(existing_it);
                pinned_ids_.insert(
                    pinned_ids_.begin() + static_cast<ptrdiff_t>(target_idx), norm);
                changed = true;
            }
        } else {
            const size_t target_idx = insert_index.has_value()
                                          ? (std::min)(*insert_index, pinned_ids_.size())
                                          : pinned_ids_.size();
            pinned_ids_.insert(
                pinned_ids_.begin() + static_cast<ptrdiff_t>(target_idx), norm);
            changed = true;
        }
    }

    if (changed && save_immediately && !state_file_path_.empty()) {
        (void)SaveNow();
    }
    return true;
}

bool PinnedTrayStateStore::PinEntryAt(
    const os::TrayIconEntry& entry,
    std::optional<size_t> insert_index,
    bool save_immediately) {
    return PinAt(ComputeStableId(entry), insert_index, save_immediately);
}

bool PinnedTrayStateStore::Unpin(std::string_view stable_id, bool save_immediately) {
    const std::string norm = NormalizeStableId(stable_id);
    if (norm.empty()) {
        return false;
    }

    bool removed = false;
    {
        std::unique_lock lock(mutex_);
        auto it = std::find(pinned_ids_.begin(), pinned_ids_.end(), norm);
        if (it != pinned_ids_.end()) {
            pinned_ids_.erase(it);
            removed = true;
        }
    }

    if (removed && save_immediately && !state_file_path_.empty()) {
        (void)SaveNow();
    }
    return removed;
}

bool PinnedTrayStateStore::UnpinEntry(const os::TrayIconEntry& entry, bool save_immediately) {
    bool removed = Unpin(ComputeStableId(entry), false);
    const std::string fallback = ComputeExeFallbackId(entry);
    if (!fallback.empty()) {
        removed = Unpin(fallback, false) || removed;
    }
    if (removed && save_immediately && !state_file_path_.empty()) {
        (void)SaveNow();
    }
    return removed;
}

bool PinnedTrayStateStore::Reorder(
    size_t from_index, size_t to_index, bool save_immediately) {
    bool changed = false;
    {
        std::unique_lock lock(mutex_);
        if (from_index >= pinned_ids_.size() || to_index >= pinned_ids_.size()) {
            return false;
        }
        if (from_index != to_index) {
            std::string moved = std::move(pinned_ids_[from_index]);
            pinned_ids_.erase(pinned_ids_.begin() + static_cast<ptrdiff_t>(from_index));
            pinned_ids_.insert(
                pinned_ids_.begin() + static_cast<ptrdiff_t>(to_index),
                std::move(moved));
            changed = true;
        }
    }

    if (changed && save_immediately && !state_file_path_.empty()) {
        (void)SaveNow();
    }
    return true;
}

std::vector<std::string> PinnedTrayStateStore::GetOrderedPinnedIds() const {
    std::shared_lock lock(mutex_);
    return pinned_ids_;
}

std::vector<os::TrayIconEntry> PinnedTrayStateStore::ResolveOrderedPinnedEntries(
    std::span<const os::TrayIconEntry> all_entries) const {
    std::vector<std::string> ordered_ids;
    {
        std::shared_lock lock(mutex_);
        ordered_ids = pinned_ids_;
    }

    std::vector<os::TrayIconEntry> result;
    if (ordered_ids.empty() || all_entries.empty()) {
        return result;
    }

    std::vector<uint8_t> used(all_entries.size(), 0);
    result.reserve((std::min)(ordered_ids.size(), all_entries.size()));

    for (const auto& pid : ordered_ids) {
        for (size_t i = 0; i < all_entries.size(); ++i) {
            if (used[i] || all_entries[i].IsHidden()) {
                continue;
            }
            const std::string primary = ComputeStableId(all_entries[i]);
            if (primary == pid) {
                used[i] = 1;
                result.push_back(CloneTrayEntryLight(all_entries[i]));
                break;
            }
            const std::string fallback = ComputeExeFallbackId(all_entries[i]);
            if (!fallback.empty() && fallback == pid) {
                used[i] = 1;
                result.push_back(CloneTrayEntryLight(all_entries[i]));
                break;
            }
        }
    }
    return result;
}

bool PinnedTrayStateStore::LoadFromDisk() {
    if (state_file_path_.empty()) {
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(state_file_path_, ec)) {
        std::unique_lock lock(mutex_);
        pinned_ids_.clear();
        return true;
    }

    std::string utf8_text;
    if (!os::FileSystemUtils::ReadTextFileUtf8(state_file_path_, utf8_text)) {
        return false;
    }

    std::unique_lock lock(mutex_);
    return ParseFromTomlTextLocked(utf8_text);
}

bool PinnedTrayStateStore::SaveNow() const {
    if (state_file_path_.empty()) {
        return false;
    }
    if (state_file_path_.has_parent_path()) {
        (void)os::FileSystemUtils::EnsureDirectoryExists(state_file_path_.parent_path());
    }

    std::string serialized;
    {
        std::shared_lock lock(mutex_);
        serialized = SerializeToTomlLocked();
    }
    return os::FileSystemUtils::WriteTextFileAtomic(state_file_path_, serialized);
}

std::string PinnedTrayStateStore::SerializeToTomlLocked() const {
    toml::table root;
    toml::array arr;
    for (const auto& id : pinned_ids_) {
        arr.push_back(id);
    }
    toml::table tray_tbl;
    tray_tbl.insert_or_assign("pinned_ids", std::move(arr));
    root.insert_or_assign("tray", std::move(tray_tbl));

    std::ostringstream oss;
    oss << "# LiteShell System Tray Pinned Icons State\n";
    oss << root << "\n";
    return oss.str();
}

bool PinnedTrayStateStore::ParseFromTomlTextLocked(std::string_view utf8_toml) {
    try {
        toml::table root = toml::parse(utf8_toml);
        std::vector<std::string> parsed;
        if (const auto* tray_tbl = root["tray"].as_table()) {
            if (const auto* arr = (*tray_tbl)["pinned_ids"].as_array()) {
                parsed.reserve(arr->size());
                for (const auto& elem : *arr) {
                    if (auto sv = elem.value<std::string_view>()) {
                        std::string norm = NormalizeStableId(*sv);
                        if (!norm.empty() &&
                            std::find(parsed.begin(), parsed.end(), norm) == parsed.end()) {
                            parsed.push_back(std::move(norm));
                        }
                    }
                }
            }
        }
        pinned_ids_ = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

// ============================================================================
// TrayDragGhostWindow Implementation
// ============================================================================

bool TrayDragGhostWindow::EnsureWindowCreated() noexcept {
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        return true;
    }

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    if (!::GetClassInfoExW(hinst, kTrayDragGhostWindowClass, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &TrayDragGhostWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = kTrayDragGhostWindowClass;
        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }

    hwnd_ = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kTrayDragGhostWindowClass,
        L"",
        WS_POPUP,
        0,
        0,
        36,
        36,
        nullptr,
        nullptr,
        hinst,
        nullptr);
    return hwnd_ != nullptr;
}

void TrayDragGhostWindow::ShowOrMove(
    const os::DecodedIconBitmap& icon_bmp,
    PointI cursor_screen_pt,
    uint32_t dpi,
    bool is_dark_mode) noexcept {
    if (!EnsureWindowCreated()) {
        return;
    }

    const uint32_t safe_dpi = (dpi >= 96) ? dpi : 96;
    const bool need_rerender =
        !visible_ ||
        cached_icon_hash_ != icon_bmp.pixel_hash ||
        cached_dpi_ != safe_dpi ||
        cached_dark_mode_ != is_dark_mode;

    if (need_rerender) {
        RenderLayeredSurface(icon_bmp, cursor_screen_pt, safe_dpi, is_dark_mode);
        cached_icon_hash_ = icon_bmp.pixel_hash;
        cached_dpi_ = safe_dpi;
        cached_dark_mode_ = is_dark_mode;
    } else {
        ::SetWindowPos(
            hwnd_,
            HWND_TOPMOST,
            cursor_screen_pt.x - box_size_px_ / 2,
            cursor_screen_pt.y - box_size_px_ / 2,
            box_size_px_,
            box_size_px_,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    visible_ = true;
}

void TrayDragGhostWindow::RenderLayeredSurface(
    const os::DecodedIconBitmap& icon_bmp,
    PointI cursor_screen_pt,
    uint32_t dpi,
    bool is_dark_mode) noexcept {
    box_size_px_ = (std::max)(24, DipToPhysical(34.0f, dpi));
    const int32_t icon_px = (std::max)(16, DipToPhysical(18.0f, dpi));
    const float radius_px = static_cast<float>(DipToPhysical(7.0f, dpi));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = box_size_px_;
    bmi.bmiHeader.biHeight = -box_size_px_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen_dc = ::GetDC(nullptr);
    HDC mem_dc = ::CreateCompatibleDC(screen_dc);
    HBITMAP dib = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);

    if (mem_dc && dib && bits) {
        HGDIOBJ old_bmp = ::SelectObject(mem_dc, dib);
        auto* px = static_cast<uint8_t*>(bits);

        const uint8_t plate_rgb = is_dark_mode ? 42 : 244;
        const uint8_t border_rgb = is_dark_mode ? 130 : 160;
        const float half = static_cast<float>(box_size_px_) * 0.5f;
        const float inner_half = (std::max)(1.0f, half - radius_px - 0.5f);

        // Draw anti-aliased rounded translucent glass pill in premultiplied BGRA
        for (int32_t y = 0; y < box_size_px_; ++y) {
            for (int32_t x = 0; x < box_size_px_; ++x) {
                const float dx = (std::max)(0.0f, std::abs((static_cast<float>(x) + 0.5f) - half) - inner_half);
                const float dy = (std::max)(0.0f, std::abs((static_cast<float>(y) + 0.5f) - half) - inner_half);
                const float dist = std::sqrt(dx * dx + dy * dy) - radius_px;

                const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(box_size_px_) + static_cast<size_t>(x)) * 4u;
                if (dist >= 0.6f) {
                    px[idx + 0] = px[idx + 1] = px[idx + 2] = px[idx + 3] = 0;
                } else {
                    const float edge_cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
                    const bool on_border = (dist > -1.2f);
                    const float base_alpha = (on_border ? 0.88f : 0.82f) * edge_cov;
                    const uint8_t a = static_cast<uint8_t>(std::lround(base_alpha * 255.0f));
                    const uint8_t c = on_border ? border_rgb : plate_rgb;
                    const uint8_t pm = static_cast<uint8_t>((static_cast<uint32_t>(c) * a + 127u) / 255u);
                    px[idx + 0] = pm;
                    px[idx + 1] = pm;
                    px[idx + 2] = pm;
                    px[idx + 3] = a;
                }
            }
        }

        // Composite bilinearly sampled tray icon centered inside the ghost pill
        if (icon_bmp.IsValid()) {
            const int32_t off = (box_size_px_ - icon_px) / 2;
            for (int32_t iy = 0; iy < icon_px; ++iy) {
                const float v = (static_cast<float>(iy) + 0.5f) *
                                    (static_cast<float>(icon_bmp.height) / static_cast<float>(icon_px)) -
                                0.5f;
                const int32_t sy0 = std::clamp(static_cast<int32_t>(std::floor(v)), 0, icon_bmp.height - 1);
                const int32_t sy1 = std::clamp(sy0 + 1, 0, icon_bmp.height - 1);
                const float fy = std::clamp(v - static_cast<float>(sy0), 0.0f, 1.0f);

                for (int32_t ix = 0; ix < icon_px; ++ix) {
                    const float u = (static_cast<float>(ix) + 0.5f) *
                                        (static_cast<float>(icon_bmp.width) / static_cast<float>(icon_px)) -
                                    0.5f;
                    const int32_t sx0 = std::clamp(static_cast<int32_t>(std::floor(u)), 0, icon_bmp.width - 1);
                    const int32_t sx1 = std::clamp(sx0 + 1, 0, icon_bmp.width - 1);
                    const float fx = std::clamp(u - static_cast<float>(sx0), 0.0f, 1.0f);

                    auto sample_ch = [&](int32_t sx, int32_t sy, size_t ch) -> float {
                        return static_cast<float>(
                            icon_bmp.premultiplied_bgra[(static_cast<size_t>(sy) * static_cast<size_t>(icon_bmp.width) +
                                                         static_cast<size_t>(sx)) *
                                                            4u +
                                                        ch]);
                    };

                    float fg[4]{};
                    for (size_t ch = 0; ch < 4; ++ch) {
                        const float top = sample_ch(sx0, sy0, ch) * (1.0f - fx) + sample_ch(sx1, sy0, ch) * fx;
                        const float bot = sample_ch(sx0, sy1, ch) * (1.0f - fx) + sample_ch(sx1, sy1, ch) * fx;
                        fg[ch] = (top * (1.0f - fy) + bot * fy) * 0.94f;
                    }

                    const int32_t dx = off + ix;
                    const int32_t dy = off + iy;
                    if (dx >= 0 && dx < box_size_px_ && dy >= 0 && dy < box_size_px_) {
                        const size_t dst_i = (static_cast<size_t>(dy) * static_cast<size_t>(box_size_px_) +
                                              static_cast<size_t>(dx)) *
                                             4u;
                        const float inv_fg_a = 1.0f - (fg[3] / 255.0f);
                        for (size_t ch = 0; ch < 4; ++ch) {
                            const float out_c = fg[ch] + static_cast<float>(px[dst_i + ch]) * inv_fg_a;
                            px[dst_i + ch] = static_cast<uint8_t>(std::clamp(std::lround(out_c), 0L, 255L));
                        }
                    }
                }
            }
        }

        POINT pt_dst{cursor_screen_pt.x - box_size_px_ / 2, cursor_screen_pt.y - box_size_px_ / 2};
        SIZE sz{box_size_px_, box_size_px_};
        POINT pt_src{0, 0};
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;

        ::UpdateLayeredWindow(hwnd_, screen_dc, &pt_dst, &sz, mem_dc, &pt_src, 0, &blend, ULW_ALPHA);
        ::SetWindowPos(
            hwnd_,
            HWND_TOPMOST,
            pt_dst.x,
            pt_dst.y,
            box_size_px_,
            box_size_px_,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);

        ::SelectObject(mem_dc, old_bmp);
    }

    if (dib) ::DeleteObject(dib);
    if (mem_dc) ::DeleteDC(mem_dc);
    if (screen_dc) ::ReleaseDC(nullptr, screen_dc);
}

void TrayDragGhostWindow::Hide() noexcept {
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) && visible_) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    visible_ = false;
    cached_icon_hash_ = 0;
}

void TrayDragGhostWindow::Shutdown() noexcept {
    if (hwnd_ != nullptr) {
        if (::IsWindow(hwnd_)) {
            ::DestroyWindow(hwnd_);
        }
        hwnd_ = nullptr;
    }
    visible_ = false;
    cached_icon_hash_ = 0;
}

} // namespace liteshell::modules::taskbar
