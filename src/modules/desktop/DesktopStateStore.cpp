#include "os/pch.h"
#include "DesktopStateStore.h"
#include "common/Constants.h"
#include "os/system/FileSystemUtils.h"
#include <cctype>
#include <charconv>
#include <limits>
#include <sstream>

namespace liteshell::modules::desktop {

namespace {

[[nodiscard]] std::string_view TrimAsciiView(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string TrimAscii(std::string_view sv) noexcept {
    return std::string(TrimAsciiView(sv));
}

[[nodiscard]] bool EqualsWideIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool StartsWithWideIgnoreCase(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return EqualsWideIgnoreCase(str.substr(0, prefix.size()), prefix);
}

[[nodiscard]] std::wstring FormatShortHexHash32(std::wstring_view text) noexcept {
    uint32_t h = 2166136261u;
    for (wchar_t wc : text) {
        const wchar_t lc = (wc >= L'A' && wc <= L'Z') ? static_cast<wchar_t>(wc - L'A' + L'a') : wc;
        h ^= static_cast<uint32_t>(lc & 0xFFu);
        h *= 16777619u;
        h ^= static_cast<uint32_t>((lc >> 8) & 0xFFu);
        h *= 16777619u;
    }
    wchar_t buf[16]{};
    swprintf_s(buf, L"%08X", h);
    return std::wstring(buf);
}

[[nodiscard]] std::wstring ExtractBaseMonitorModelId(std::wstring_view raw_device_id) {
    if (raw_device_id.empty()) {
        return {};
    }
    // Typical dd.DeviceID: "MONITOR\\SDC4161\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001"
    const size_t first_sep = raw_device_id.find(L'\\');
    if (first_sep != std::wstring_view::npos && first_sep + 1 < raw_device_id.size()) {
        const size_t second_sep = raw_device_id.find(L'\\', first_sep + 1);
        const std::wstring_view seg = (second_sep == std::wstring_view::npos)
            ? raw_device_id
            : raw_device_id.substr(0, second_sep);
        if (!seg.empty()) {
            return std::wstring(seg);
        }
    }
    // Fallback for interface style "\\\\?\\DISPLAY#SDC4161#5&...#{guid}"
    const size_t first_hash = raw_device_id.find(L'#');
    if (first_hash != std::wstring_view::npos && first_hash + 1 < raw_device_id.size()) {
        const size_t second_hash = raw_device_id.find(L'#', first_hash + 1);
        if (second_hash != std::wstring_view::npos && second_hash > first_hash + 1) {
            std::wstring out = L"MONITOR\\";
            out.append(raw_device_id.substr(first_hash + 1, second_hash - first_hash - 1));
            return out;
        }
    }
    return {};
}

[[nodiscard]] std::wstring ExtractMonitorInstanceToken(
    std::wstring_view raw_device_id,
    std::wstring_view raw_interface_id,
    std::wstring_view gdi_name) {
    // Prefer PnP interface middle instance token: "\\\\?\\DISPLAY#DELA1B2#5&1234abcd&0&UID4352#{guid}"
    if (!raw_interface_id.empty()) {
        const size_t h1 = raw_interface_id.find(L'#');
        if (h1 != std::wstring_view::npos) {
            const size_t h2 = raw_interface_id.find(L'#', h1 + 1);
            if (h2 != std::wstring_view::npos && h2 + 1 < raw_interface_id.size()) {
                const size_t h3 = raw_interface_id.find(L'#', h2 + 1);
                const std::wstring_view mid = (h3 == std::wstring_view::npos)
                    ? raw_interface_id.substr(h2 + 1)
                    : raw_interface_id.substr(h2 + 1, h3 - h2 - 1);
                if (!mid.empty()) {
                    return FormatShortHexHash32(mid);
                }
            }
        }
    }
    if (!raw_device_id.empty()) {
        return FormatShortHexHash32(raw_device_id);
    }
    return FormatShortHexHash32(gdi_name);
}

[[nodiscard]] std::string StripInlineTomlComment(std::string_view line) {
    bool in_quotes = false;
    bool escaped = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (ch == '\\' && in_quotes) {
            escaped = true;
            continue;
        }
        if (ch == '"') {
            in_quotes = !in_quotes;
            continue;
        }
        if (ch == '#' && !in_quotes) {
            return TrimAscii(line.substr(0, i));
        }
    }
    return TrimAscii(line);
}

[[nodiscard]] std::string EscapeTomlString(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 8);
    for (char ch : raw) {
        switch (ch) {
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

[[nodiscard]] std::string UnescapeTomlString(std::string_view val) {
    val = TrimAsciiView(val);
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
        val.remove_prefix(1);
        val.remove_suffix(1);
        std::string out;
        out.reserve(val.size());
        for (size_t i = 0; i < val.size(); ++i) {
            if (val[i] == '\\' && i + 1 < val.size()) {
                const char next = val[++i];
                switch (next) {
                    case '\\': out.push_back('\\'); break;
                    case '"':  out.push_back('"'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    default:   out.push_back(next); break;
                }
            } else {
                out.push_back(val[i]);
            }
        }
        return out;
    }
    if (val.size() >= 2 && val.front() == '\'' && val.back() == '\'') {
        val.remove_prefix(1);
        val.remove_suffix(1);
    }
    return std::string(val);
}

[[nodiscard]] bool ParseTomlBool(std::string_view val, bool fallback) noexcept {
    const std::string_view trimmed = TrimAsciiView(val);
    if (trimmed == "true" || trimmed == "1") {
        return true;
    }
    if (trimmed == "false" || trimmed == "0") {
        return false;
    }
    return fallback;
}

[[nodiscard]] bool TryParseGridCoordComponent(std::string_view sv, int32_t& out_coord) noexcept {
    sv = TrimAsciiView(sv);
    if (!sv.empty() && sv.front() == '+') {
        sv.remove_prefix(1);
    }
    if (sv.empty()) {
        return false;
    }
    int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return false;
    }
    constexpr int64_t kMaxGridCoord = 16384;
    out_coord = static_cast<int32_t>(std::clamp<int64_t>(parsed, 0, kMaxGridCoord));
    return true;
}

[[nodiscard]] bool ParseTomlPointArray(std::string_view val, PointI& out_pt) noexcept {
    val = TrimAsciiView(val);
    if (val.size() < 3 || val.front() != '[' || val.back() != ']') {
        return false;
    }
    val.remove_prefix(1);
    val.remove_suffix(1);
    const size_t comma = val.find(',');
    if (comma == std::string_view::npos) {
        return false;
    }
    int32_t col = 0;
    int32_t row = 0;
    if (!TryParseGridCoordComponent(val.substr(0, comma), col) ||
        !TryParseGridCoordComponent(val.substr(comma + 1), row)) {
        return false;
    }
    out_pt.x = col;
    out_pt.y = row;
    return true;
}

[[nodiscard]] bool StartsWithAsciiIgnoreCase(std::string_view str, std::string_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        char a = str[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsValidStrictUtf8(std::string_view utf8) noexcept {
    if (utf8.empty()) {
        return true;
    }
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    return ::MultiByteToWideChar(
               CP_UTF8,
               MB_ERR_INVALID_CHARS,
               utf8.data(),
               static_cast<int>(utf8.size()),
               nullptr,
               0) > 0;
}

[[nodiscard]] bool IsValidDesktopStateKey(std::string_view key) noexcept {
    // NTFS max filename component is 255 UTF-16 code units (~765 UTF-8 bytes + domain prefix)
    if (key.empty() || key.size() > 1536) {
        return false;
    }
    const bool valid_domain =
        StartsWithAsciiIgnoreCase(key, "user|") ||
        StartsWithAsciiIgnoreCase(key, "public|") ||
        StartsWithAsciiIgnoreCase(key, "virtual|");
    if (!valid_domain) {
        return false;
    }
    const size_t sep = key.find('|');
    if (sep == std::string_view::npos || sep + 1 >= key.size()) {
        return false;
    }
    // Control characters 0x00..0x1F are strictly illegal in Windows NTFS filenames
    for (unsigned char ch : key) {
        if (ch < 0x20) {
            return false;
        }
    }
    return IsValidStrictUtf8(key);
}

[[nodiscard]] bool TryDecodeValidMonitorId(std::string_view raw_utf8, std::wstring& out_mon_id) {
    out_mon_id.clear();
    if (raw_utf8.empty()) {
        return true;
    }
    if (raw_utf8.size() > 512 || !IsValidStrictUtf8(raw_utf8)) {
        return false;
    }
    std::wstring decoded = os::FileSystemUtils::Utf8ToWide(raw_utf8);
    if (decoded.size() > 256) {
        return false;
    }
    for (wchar_t ch : decoded) {
        if (ch < 0x20 || ch == 0xFFFD) {
            return false;
        }
    }
    out_mon_id = std::move(decoded);
    return true;
}

[[nodiscard]] bool ReadBoundedUtf8Prefix(
    const std::filesystem::path& file_path,
    size_t max_bytes,
    std::string& out_utf8) {
    out_utf8.clear();
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path.wstring(), true);
    HANDLE hfile = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    std::vector<uint8_t> buf(max_bytes);
    size_t total_read = 0;
    while (total_read < max_bytes) {
        const DWORD to_read = static_cast<DWORD>(
            (std::min)(max_bytes - total_read, static_cast<size_t>(64u * 1024u * 1024u)));
        DWORD bytes_read = 0;
        if (!::ReadFile(hfile, buf.data() + total_read, to_read, &bytes_read, nullptr)) {
            ::CloseHandle(hfile);
            return false;
        }
        if (bytes_read == 0) {
            break;
        }
        total_read += bytes_read;
    }
    ::CloseHandle(hfile);

    size_t offset = 0;
    if (total_read >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {
        offset = 3;
    }
    if (total_read <= offset) {
        return true;
    }

    std::string_view sv(reinterpret_cast<const char*>(buf.data() + offset), total_read - offset);
    const size_t last_nl = sv.rfind('\n');
    if (last_nl != std::string_view::npos) {
        sv = sv.substr(0, last_nl + 1);
    } else {
        sv = {};
    }
    out_utf8.assign(sv.data(), sv.size());
    return true;
}

} // namespace

DesktopStateStore::DesktopStateStore() = default;

DesktopStateStore::~DesktopStateStore() {
    Shutdown();
}

bool DesktopStateStore::Initialize(
    core::ConfigCenter* config_center,
    core::ThreadPool* thread_pool) {
    config_center_ = config_center;
    thread_pool_ = thread_pool;
    {
        std::unique_lock lock(state_mutex_);
        last_primary_monitor_id_.clear();
        last_connected_monitor_ids_.clear();
    }

    if (config_center_ != nullptr) {
        state_file_path_ = config_center_->GetStateDir() / kDesktopStateTomlFileName;

        // Seed defaults from config.toml [desktop]
        const auto app_cfg = config_center_->GetConfig();
        view_state_.show_icons = app_cfg.desktop.default_show_icons;
        view_state_.auto_arrange = app_cfg.desktop.default_auto_arrange;
        view_state_.align_to_grid = app_cfg.desktop.default_align_to_grid;
        view_state_.icon_size_tier = shell_view::ParseIconSizeTier(app_cfg.desktop.default_icon_size_tier);
        view_state_.sort_by = shell_view::ParseShellSortField(app_cfg.desktop.default_sort_by);
        view_state_.sort_ascending = app_cfg.desktop.default_sort_ascending;
    } else {
        const auto root_dir = os::FileSystemUtils::ResolveDataRootDirectory();
        state_file_path_ = root_dir / kStateSubDirName / kDesktopStateTomlFileName;
    }

    (void)os::FileSystemUtils::EnsureDirectoryExists(state_file_path_.parent_path());

    StartDebounceWorker();

    // Load persisted state if present; otherwise schedule asynchronous initial state persistence.
    if (!LoadFromDisk()) {
        ScheduleDebouncedSave();
    }

    return true;
}

void DesktopStateStore::Shutdown() noexcept {
    StopDebounceWorker();
    (void)FlushSaveNow();
}

std::filesystem::path DesktopStateStore::GetStateFilePath() const {
    std::shared_lock lock(state_mutex_);
    return state_file_path_;
}

std::string DesktopStateStore::MakeItemStateKey(const shell_view::ShellNamespaceItem& item) {
    switch (item.kind) {
        case shell_view::ShellItemKind::VirtualThisPc:
            return "virtual|this_pc";
        case shell_view::ShellItemKind::VirtualRecycleBin:
            return "virtual|recycle_bin";
        case shell_view::ShellItemKind::VirtualUserFolder:
            return "virtual|user_folder";
        case shell_view::ShellItemKind::VirtualNetwork:
            return "virtual|network";
        default:
            break;
    }
    return MakePhysicalItemStateKey(item.is_public_desktop, item.raw_name);
}

std::string DesktopStateStore::MakePhysicalItemStateKey(
    bool is_public_desktop,
    std::wstring_view raw_file_name) {
    std::string prefix = is_public_desktop ? "public|" : "user|";
    prefix += os::FileSystemUtils::WideToUtf8(raw_file_name);
    return prefix;
}

std::string DesktopStateStore::NormalizeLookupKey(std::string_view key) {
    // Convert UTF-8 -> Wide -> lowercase -> UTF-8 for case-insensitive Windows filename matching
    const std::wstring wide = os::FileSystemUtils::Utf8ToWide(key);
    std::wstring lowered = wide;
    for (wchar_t& ch : lowered) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else {
            ch = static_cast<wchar_t>(reinterpret_cast<uintptr_t>(
                ::CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(ch)))));
        }
    }
    return os::FileSystemUtils::WideToUtf8(lowered);
}

std::vector<ResolvedMonitorHardwareId> DesktopStateStore::ResolveMonitorHardwareIds(
    std::span<const std::wstring> gdi_device_names) {
    struct RawDiscoveredMonitor {
        std::wstring base_id;
        std::wstring instance_tag;
    };

    std::vector<RawDiscoveredMonitor> raw_list;
    raw_list.reserve(gdi_device_names.size());

    for (const auto& gdi_name : gdi_device_names) {
        std::wstring raw_dev_id;
        std::wstring raw_iface_id;
        if (!gdi_name.empty()) {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (::EnumDisplayDevicesW(gdi_name.c_str(), 0, &dd, 0) != FALSE && dd.DeviceID[0] != L'\0') {
                raw_dev_id = dd.DeviceID;
            }
            DISPLAY_DEVICEW dd_if{};
            dd_if.cb = sizeof(dd_if);
            if (::EnumDisplayDevicesW(gdi_name.c_str(), 0, &dd_if, EDD_GET_DEVICE_INTERFACE_NAME) != FALSE &&
                dd_if.DeviceID[0] != L'\0') {
                raw_iface_id = dd_if.DeviceID;
            }
        }

        std::wstring base_id = ExtractBaseMonitorModelId(raw_dev_id);
        if (base_id.empty()) {
            base_id = ExtractBaseMonitorModelId(raw_iface_id);
        }
        if (base_id.empty()) {
            base_id = L"MONITOR\\GENERIC";
        }

        std::wstring inst_tag = ExtractMonitorInstanceToken(raw_dev_id, raw_iface_id, gdi_name);
        raw_list.push_back(RawDiscoveredMonitor{
            .base_id = std::move(base_id),
            .instance_tag = std::move(inst_tag),
        });
    }

    // Count identical model prefixes among simultaneously active monitors
    auto count_same_model = [&](std::wstring_view model_id) noexcept -> size_t {
        size_t n = 0;
        for (const auto& r : raw_list) {
            if (EqualsWideIgnoreCase(r.base_id, model_id)) {
                ++n;
            }
        }
        return n;
    };

    std::vector<ResolvedMonitorHardwareId> out;
    out.reserve(raw_list.size());
    std::unordered_set<std::wstring> used_ids;

    for (size_t i = 0; i < raw_list.size(); ++i) {
        const auto& r = raw_list[i];
        std::wstring full_inst = r.base_id + L"#" + r.instance_tag;
        std::wstring chosen = (count_same_model(r.base_id) > 1) ? full_inst : r.base_id;

        // Guarantee strict uniqueness even on virtual headless display drivers with identical PnP strings
        std::wstring lowered = chosen;
        for (wchar_t& wc : lowered) {
            if (wc >= L'A' && wc <= L'Z') {
                wc = static_cast<wchar_t>(wc - L'A' + L'a');
            }
        }
        if (used_ids.contains(lowered)) {
            chosen = full_inst + L"_" + std::to_wstring(i + 1);
            lowered = chosen;
            for (wchar_t& wc : lowered) {
                if (wc >= L'A' && wc <= L'Z') {
                    wc = static_cast<wchar_t>(wc - L'A' + L'a');
                }
            }
        }
        used_ids.insert(std::move(lowered));

        out.push_back(ResolvedMonitorHardwareId{
            .monitor_id = std::move(chosen),
            .hardware_instance_id = std::move(full_inst),
        });
    }

    return out;
}

DesktopViewState DesktopStateStore::GetViewState() const noexcept {
    std::shared_lock lock(state_mutex_);
    return view_state_;
}

void DesktopStateStore::SetViewState(const DesktopViewState& state, bool schedule_save) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_ != state) {
            view_state_ = state;
            changed = true;
        }
    }
    if (changed && schedule_save) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetShowIcons(bool show) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_.show_icons != show) {
            view_state_.show_icons = show;
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetAutoArrange(bool auto_arrange) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_.auto_arrange != auto_arrange) {
            view_state_.auto_arrange = auto_arrange;
            if (auto_arrange) {
                free_offsets_by_norm_key_.clear();
            }
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetAlignToGrid(bool align_to_grid) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_.align_to_grid != align_to_grid) {
            view_state_.align_to_grid = align_to_grid;
            if (align_to_grid) {
                free_offsets_by_norm_key_.clear();
            }
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetIconSizeTier(shell_view::IconSizeTier tier) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_.icon_size_tier != tier) {
            view_state_.icon_size_tier = tier;
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetSortOrder(shell_view::ShellSortField sort_by, bool ascending) {
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        if (view_state_.sort_by != sort_by || view_state_.sort_ascending != ascending) {
            view_state_.sort_by = sort_by;
            view_state_.sort_ascending = ascending;
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
}

bool DesktopStateStore::StepIconSizeTier(int32_t wheel_step_direction) {
    if (wheel_step_direction == 0) {
        return false;
    }
    bool changed = false;
    {
        std::unique_lock lock(state_mutex_);
        const int32_t cur = static_cast<int32_t>(view_state_.icon_size_tier);
        const int32_t next = std::clamp(cur + (wheel_step_direction > 0 ? 1 : -1), 0, 3);
        const auto next_tier = static_cast<shell_view::IconSizeTier>(next);
        if (next_tier != view_state_.icon_size_tier) {
            view_state_.icon_size_tier = next_tier;
            changed = true;
        }
    }
    if (changed) {
        ScheduleDebouncedSave();
    }
    return changed;
}

PointI DesktopStateStore::FindFirstFreeColumnMajorSlot(
    const std::unordered_set<uint64_t>& occupied_cells,
    int32_t columns,
    int32_t rows,
    PointI preferred_start) noexcept {
    (void)columns;
    const int32_t safe_rows = (std::max)(1, rows);

    if (preferred_start.x >= 0 &&
        preferred_start.y >= 0 && preferred_start.y < safe_rows) {
        if (!occupied_cells.contains(PackCellCoord(preferred_start.x, preferred_start.y))) {
            return preferred_start;
        }
    }

    // Standard Windows column-major search (top-to-bottom within column, then left-to-right).
    // Extend unboundedly across horizontal pages when earlier pages are full so icons never
    // collapse onto (0, 0).
    for (int32_t col = 0; col < (std::numeric_limits<int32_t>::max)(); ++col) {
        for (int32_t row = 0; row < safe_rows; ++row) {
            if (!occupied_cells.contains(PackCellCoord(col, row))) {
                return PointI{col, row};
            }
        }
    }
    return PointI{0, 0};
}

std::vector<ResolvedDesktopItemPlacement> DesktopStateStore::ResolvePlacementsForMonitors(
    std::span<const shell_view::ShellNamespaceItem> items,
    std::span<const MonitorGridCapacity> monitors) {
    std::vector<ResolvedDesktopItemPlacement> result;
    if (monitors.empty()) {
        return result;
    }

    const MonitorGridCapacity* primary_mon = &monitors.front();
    size_t primary_count = 0;
    for (const auto& mon : monitors) {
        if (mon.is_primary) {
            if (primary_count == 0) {
                primary_mon = &mon;
            }
            ++primary_count;
        }
    }

    bool any_persistent_mutation = false;

    const uint64_t now_tick = ::GetTickCount64();

    std::unique_lock lock(state_mutex_);

    // When the user explicitly switches the primary display while both the previous and new
    // primary monitors remain connected (not a hot-plug/unplug transition), swap icon ownership
    // between them so primary-screen desktop icons follow the new main display (matching Windows
    // Explorer / macOS / KDE semantics) without losing or colliding with secondary-screen icons.
    if (primary_count == 1 && !primary_mon->monitor_id.empty()) {
        const auto id_in_list = [](const std::vector<std::wstring>& list,
                                   std::wstring_view target) noexcept {
            for (const auto& id : list) {
                if (EqualsWideIgnoreCase(id, target)) {
                    return true;
                }
            }
            return false;
        };

        if (!last_primary_monitor_id_.empty() &&
            !EqualsWideIgnoreCase(last_primary_monitor_id_, primary_mon->monitor_id)) {
            const MonitorGridCapacity* prev_primary_mon = nullptr;
            for (const auto& mon : monitors) {
                if (EqualsWideIgnoreCase(mon.monitor_id, last_primary_monitor_id_)) {
                    prev_primary_mon = &mon;
                    break;
                }
            }

            if (prev_primary_mon != nullptr &&
                id_in_list(last_connected_monitor_ids_, primary_mon->monitor_id)) {
                const auto matches_monitor = [](std::wstring_view stored_id,
                                                const MonitorGridCapacity& mon) noexcept -> bool {
                    if (stored_id.empty()) {
                        return false;
                    }
                    if (EqualsWideIgnoreCase(stored_id, mon.monitor_id)) {
                        return true;
                    }
                    if (!mon.hardware_instance_id.empty() &&
                        EqualsWideIgnoreCase(stored_id, mon.hardware_instance_id)) {
                        return true;
                    }
                    if (!mon.gdi_device_name.empty() &&
                        EqualsWideIgnoreCase(stored_id, mon.gdi_device_name)) {
                        return true;
                    }
                    return false;
                };

                const auto swap_monitor_id = [&](std::wstring& stored_id) -> bool {
                    if (matches_monitor(stored_id, *prev_primary_mon)) {
                        stored_id = primary_mon->monitor_id;
                        return true;
                    }
                    if (matches_monitor(stored_id, *primary_mon)) {
                        stored_id = prev_primary_mon->monitor_id;
                        return true;
                    }
                    return false;
                };

                for (auto& [norm_key, entry] : items_by_norm_key_) {
                    (void)norm_key;
                    if (swap_monitor_id(entry.monitor_id)) {
                        any_persistent_mutation = true;
                    }
                }
                for (auto& [norm_key, tomb] : tombstones_by_norm_key_) {
                    (void)norm_key;
                    (void)swap_monitor_id(tomb.entry.monitor_id);
                }
                for (auto& [norm_key, mv] : last_monitor_moves_) {
                    (void)norm_key;
                    (void)swap_monitor_id(mv.old_monitor_id);
                    (void)swap_monitor_id(mv.new_monitor_id);
                }
                if (next_item_hint_.active) {
                    (void)swap_monitor_id(next_item_hint_.monitor_id);
                }
            }
        }

        last_primary_monitor_id_ = primary_mon->monitor_id;
        last_connected_monitor_ids_.clear();
        last_connected_monitor_ids_.reserve(monitors.size());
        for (const auto& mon : monitors) {
            last_connected_monitor_ids_.push_back(mon.monitor_id);
        }
    }

    if (items.empty()) {
        lock.unlock();
        if (any_persistent_mutation) {
            ScheduleDebouncedSave();
        }
        return result;
    }

    auto find_connected_monitor = [&](std::wstring& stored_mon_id, bool allow_migrate) -> const MonitorGridCapacity* {
        if (stored_mon_id.empty()) {
            return nullptr;
        }
        // 1. Exact canonical monitor_id match (e.g. "MONITOR\\SDC4161" or "MONITOR\\DELA1B2#tag")
        for (const auto& mon : monitors) {
            if (EqualsWideIgnoreCase(mon.monitor_id, stored_mon_id)) {
                return &mon;
            }
        }
        // 2. Exact hardware_instance_id match (e.g. item saved when 2 identical monitors were active,
        //    now only 1 of them is connected so its active monitor_id reverted to base "MONITOR\\DELA1B2")
        for (const auto& mon : monitors) {
            if (!mon.hardware_instance_id.empty() &&
                EqualsWideIgnoreCase(mon.hardware_instance_id, stored_mon_id)) {
                return &mon;
            }
        }
        // 3. Legacy GDI slot migration ("\\\\.\\DISPLAY1" -> "MONITOR\\SDC4161")
        for (const auto& mon : monitors) {
            if (!mon.gdi_device_name.empty() &&
                EqualsWideIgnoreCase(mon.gdi_device_name, stored_mon_id)) {
                if (allow_migrate) {
                    stored_mon_id = mon.monitor_id;
                    any_persistent_mutation = true;
                }
                return &mon;
            }
        }
        // 4. Base-to-disambiguated upgrade (e.g. saved as "MONITOR\\DELA1B2", now 2 identical displays connected)
        if (stored_mon_id.find(L'#') == std::wstring::npos) {
            const std::wstring prefix = stored_mon_id + L"#";
            for (const auto& mon : monitors) {
                if (StartsWithWideIgnoreCase(mon.monitor_id, prefix)) {
                    if (allow_migrate) {
                        stored_mon_id = mon.monitor_id;
                        any_persistent_mutation = true;
                    }
                    return &mon;
                }
            }
        }
        return nullptr;
    };

    PruneExpiredTombstonesLocked(now_tick);

    // Track occupied cells and monotonic free-slot cursor per active monitor HMONITOR (O(N) total)
    std::unordered_map<HMONITOR, std::unordered_set<uint64_t>> occupied_by_monitor;
    std::unordered_map<HMONITOR, int64_t> free_cursor_by_monitor;

    auto allocate_next_free_slot = [&](HMONITOR mon,
                                       int32_t rows,
                                       PointI preferred_start = PointI{-1, -1}) noexcept -> PointI {
        auto& occupied = occupied_by_monitor[mon];
        const int32_t safe_rows = (std::max)(1, rows);
        if (preferred_start.x >= 0 &&
            preferred_start.y >= 0 && preferred_start.y < safe_rows &&
            !occupied.contains(PackCellCoord(preferred_start.x, preferred_start.y))) {
            return preferred_start;
        }
        int64_t& cursor = free_cursor_by_monitor[mon];
        while (true) {
            const int32_t col = static_cast<int32_t>(cursor / safe_rows);
            const int32_t row = static_cast<int32_t>(cursor % safe_rows);
            ++cursor;
            if (!occupied.contains(PackCellCoord(col, row))) {
                return PointI{col, row};
            }
        }
    };

    result.resize(items.size());

    // If auto_arrange is enabled, preserve each monitor's persisted custom/sorted order
    // (rather than overriding it with raw enumeration order) while packing items compactly
    // column-major with no gaps.
    if (view_state_.auto_arrange) {
        const MonitorGridCapacity* batch_hint_mon = nullptr;
        PointI batch_hint_pos{0, 0};
        bool batch_hint_shift = false;
        if (next_item_hint_.active && (now_tick - next_item_hint_.created_tick_ms <= 5000)) {
            std::wstring hint_mon_id = next_item_hint_.monitor_id;
            batch_hint_mon = find_connected_monitor(hint_mon_id, false);
            if (batch_hint_mon == nullptr) {
                batch_hint_mon = primary_mon;
            }
            batch_hint_pos = next_item_hint_.grid_pos;
            batch_hint_shift = next_item_hint_.shift_if_occupied;
        }

        struct AutoArrangeCandidate {
            size_t item_idx = 0;
            std::string key;
            std::string norm_key;
            const MonitorGridCapacity* target_mon = nullptr;
            std::wstring home_mon_id;
            bool consolidated = false;
            bool is_brand_new = false;
            // Ordering groups within each monitor:
            //   0 = native item with persisted position or explicit insertion hint
            //   1 = brand-new item without insertion hint (appended at end in raw sort order)
            //   2 = temporarily consolidated item from unplugged secondary monitor
            int32_t order_group = 1;
            PointI sort_pos{0, 0};
            int32_t tie_priority = 1; // 0 = newly hinted insertion precedes existing item at same slot
        };

        std::unordered_map<HMONITOR, std::vector<AutoArrangeCandidate>> per_monitor_candidates;
        bool consumed_hint = false;

        for (size_t idx = 0; idx < items.size(); ++idx) {
            const auto& item = items[idx];
            const std::string key = MakeItemStateKey(item);
            const std::string norm_key = NormalizeLookupKey(key);

            auto it = items_by_norm_key_.find(norm_key);
            if (it == items_by_norm_key_.end()) {
                auto tomb_it = tombstones_by_norm_key_.find(norm_key);
                if (tomb_it != tombstones_by_norm_key_.end()) {
                    DesktopItemCoordinateEntry recovered = tomb_it->second.entry;
                    recovered.key = key;
                    it = items_by_norm_key_.emplace(norm_key, std::move(recovered)).first;
                    tombstones_by_norm_key_.erase(tomb_it);
                    any_persistent_mutation = true;
                }
            }

            AutoArrangeCandidate cand{};
            cand.item_idx = idx;
            cand.key = key;
            cand.norm_key = norm_key;
            cand.target_mon = primary_mon;
            cand.home_mon_id = primary_mon->monitor_id;

            if (it != items_by_norm_key_.end()) {
                auto& entry = it->second;
                if (entry.key != key) {
                    entry.key = key;
                }
                if (entry.monitor_id.empty()) {
                    entry.monitor_id = primary_mon->monitor_id;
                    any_persistent_mutation = true;
                }

                if (const auto* connected = find_connected_monitor(entry.monitor_id, true)) {
                    cand.target_mon = connected;
                    cand.home_mon_id = entry.monitor_id;
                    cand.consolidated = false;
                    PointI saved = connected->is_portrait ? entry.portrait_pos : entry.landscape_pos;
                    if (connected->is_portrait && !entry.has_explicit_portrait) {
                        saved = entry.landscape_pos;
                    } else if (!connected->is_portrait && !entry.has_explicit_landscape) {
                        saved = entry.portrait_pos;
                    }
                    cand.order_group = 0;
                    cand.sort_pos = saved;
                    cand.tie_priority = 1;
                } else {
                    cand.target_mon = primary_mon;
                    cand.home_mon_id = entry.monitor_id;
                    cand.consolidated = true;
                    cand.order_group = 2;
                    cand.sort_pos = primary_mon->is_portrait ? entry.portrait_pos : entry.landscape_pos;
                    cand.tie_priority = 1;
                }
            } else {
                cand.is_brand_new = true;
                if (batch_hint_mon != nullptr) {
                    cand.target_mon = batch_hint_mon;
                    cand.home_mon_id = batch_hint_mon->monitor_id;
                    consumed_hint = true;
                    if (batch_hint_shift) {
                        cand.order_group = 0;
                        cand.sort_pos = batch_hint_pos;
                        cand.tie_priority = 0;
                    } else {
                        cand.order_group = 1;
                    }
                } else {
                    cand.order_group = 1;
                }
            }

            per_monitor_candidates[cand.target_mon->monitor].push_back(std::move(cand));
        }

        if (consumed_hint) {
            next_item_hint_.active = false;
            next_item_hint_.shift_if_occupied = false;
        }

        for (auto& [mon_handle, group] : per_monitor_candidates) {
            (void)mon_handle;
            std::stable_sort(
                group.begin(),
                group.end(),
                [](const AutoArrangeCandidate& a, const AutoArrangeCandidate& b) noexcept {
                    if (a.order_group != b.order_group) {
                        return a.order_group < b.order_group;
                    }
                    if (a.order_group == 0 || a.order_group == 2) {
                        if (a.sort_pos.x != b.sort_pos.x) {
                            return a.sort_pos.x < b.sort_pos.x;
                        }
                        if (a.sort_pos.y != b.sort_pos.y) {
                            return a.sort_pos.y < b.sort_pos.y;
                        }
                        if (a.tie_priority != b.tie_priority) {
                            return a.tie_priority < b.tie_priority;
                        }
                    }
                    return a.item_idx < b.item_idx;
                });

            for (const auto& cand : group) {
                auto& occupied = occupied_by_monitor[cand.target_mon->monitor];
                const PointI pos = allocate_next_free_slot(
                    cand.target_mon->monitor, cand.target_mon->rows);
                occupied.insert(PackCellCoord(pos.x, pos.y));

                if (!cand.consolidated) {
                    auto it = items_by_norm_key_.find(cand.norm_key);
                    if (it == items_by_norm_key_.end()) {
                        DesktopItemCoordinateEntry new_entry;
                        new_entry.key = cand.key;
                        new_entry.monitor_id = cand.home_mon_id;
                        new_entry.landscape_pos = pos;
                        new_entry.portrait_pos = pos;
                        new_entry.has_explicit_landscape = !cand.target_mon->is_portrait;
                        new_entry.has_explicit_portrait = cand.target_mon->is_portrait;
                        items_by_norm_key_.emplace(cand.norm_key, std::move(new_entry));
                        any_persistent_mutation = true;
                    } else if (cand.target_mon->is_portrait) {
                        if (it->second.portrait_pos != pos || !it->second.has_explicit_portrait) {
                            it->second.portrait_pos = pos;
                            it->second.has_explicit_portrait = true;
                            any_persistent_mutation = true;
                        }
                    } else {
                        if (it->second.landscape_pos != pos || !it->second.has_explicit_landscape) {
                            it->second.landscape_pos = pos;
                            it->second.has_explicit_landscape = true;
                            any_persistent_mutation = true;
                        }
                    }
                }

                result[cand.item_idx] = ResolvedDesktopItemPlacement{
                    .key = cand.key,
                    .item_id_hash = items[cand.item_idx].id_hash,
                    .active_monitor = cand.target_mon->monitor,
                    .active_monitor_id = cand.target_mon->monitor_id,
                    .home_monitor_id = cand.home_mon_id,
                    .grid_pos = pos,
                    .free_offset_dip = PointF{0.0f, 0.0f},
                    .is_temporarily_consolidated = cand.consolidated,
                };
            }
        }

        lock.unlock();
        if (any_persistent_mutation) {
            ScheduleDebouncedSave();
        }
        return result;
    }

    // Pass 1: Place items that already have persisted coordinates on a currently connected monitor.
    // Sub-pass 1a claims exact in-bounds coordinates first (allowing col >= max_cols on overflow pages
    // so multi-page layouts remain stable and lossless); sub-pass 1b relocates only vertical-overflow
    // (row >= max_rows) or colliding entries without evicting already-valid items.
    struct DeferredRelocationItem {
        size_t item_idx = 0;
        std::string key;
        std::string norm_key;
        const MonitorGridCapacity* connected_mon = nullptr;
        PointI desired{0, 0};
    };

    std::vector<DeferredRelocationItem> deferred_relocations;
    std::vector<size_t> consolidated_indices;
    std::vector<size_t> brand_new_indices;

    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        const std::string key = MakeItemStateKey(item);
        const std::string norm_key = NormalizeLookupKey(key);

        auto it = items_by_norm_key_.find(norm_key);
        if (it == items_by_norm_key_.end()) {
            // Check atomic-save tombstone recovery first!
            auto tomb_it = tombstones_by_norm_key_.find(norm_key);
            if (tomb_it != tombstones_by_norm_key_.end()) {
                DesktopItemCoordinateEntry recovered = tomb_it->second.entry;
                recovered.key = key;
                it = items_by_norm_key_.emplace(norm_key, std::move(recovered)).first;
                tombstones_by_norm_key_.erase(tomb_it);
                any_persistent_mutation = true;
            }
        }

        if (it == items_by_norm_key_.end()) {
            brand_new_indices.push_back(i);
            continue;
        }

        DesktopItemCoordinateEntry& entry = it->second;
        if (entry.key != key) {
            entry.key = key;
        }
        if (entry.monitor_id.empty()) {
            entry.monitor_id = primary_mon->monitor_id;
            any_persistent_mutation = true;
        }

        const MonitorGridCapacity* connected_mon = find_connected_monitor(entry.monitor_id, true);
        if (connected_mon == nullptr) {
            // Home monitor is unplugged -> defer to Pass 2 for temporary consolidation onto primary
            consolidated_indices.push_back(i);
            continue;
        }

        auto& occupied = occupied_by_monitor[connected_mon->monitor];
        const int32_t max_rows = (std::max)(1, connected_mon->rows);

        PointI desired = connected_mon->is_portrait ? entry.portrait_pos : entry.landscape_pos;
        if (connected_mon->is_portrait && !entry.has_explicit_portrait) {
            desired = entry.landscape_pos;
        } else if (!connected_mon->is_portrait && !entry.has_explicit_landscape) {
            desired = entry.portrait_pos;
        }

        const bool valid_slot =
            desired.x >= 0 &&
            desired.y >= 0 && desired.y < max_rows;
        const uint64_t packed = PackCellCoord(desired.x, desired.y);

        if (!valid_slot || occupied.contains(packed)) {
            deferred_relocations.push_back(DeferredRelocationItem{
                .item_idx = i,
                .key = key,
                .norm_key = norm_key,
                .connected_mon = connected_mon,
                .desired = desired,
            });
            continue;
        }

        if (connected_mon->is_portrait && !entry.has_explicit_portrait) {
            entry.portrait_pos = desired;
            entry.has_explicit_portrait = true;
            any_persistent_mutation = true;
        } else if (!connected_mon->is_portrait && !entry.has_explicit_landscape) {
            entry.landscape_pos = desired;
            entry.has_explicit_landscape = true;
            any_persistent_mutation = true;
        }

        occupied.insert(packed);

        PointF free_offset{0.0f, 0.0f};
        if (!view_state_.align_to_grid) {
            if (auto off_it = free_offsets_by_norm_key_.find(norm_key);
                off_it != free_offsets_by_norm_key_.end()) {
                free_offset = off_it->second;
            }
        }

        result[i] = ResolvedDesktopItemPlacement{
            .key = key,
            .item_id_hash = item.id_hash,
            .active_monitor = connected_mon->monitor,
            .active_monitor_id = connected_mon->monitor_id,
            .home_monitor_id = entry.monitor_id,
            .grid_pos = desired,
            .free_offset_dip = free_offset,
            .is_temporarily_consolidated = false,
        };
    }

    // Pass 1b: Relocate vertical-overflow or colliding persisted items into free slots.
    for (const auto& def : deferred_relocations) {
        const auto& item = items[def.item_idx];
        auto& entry = items_by_norm_key_.at(def.norm_key);
        auto& occupied = occupied_by_monitor[def.connected_mon->monitor];
        const int32_t max_rows = (std::max)(1, def.connected_mon->rows);

        const PointI final_pos = allocate_next_free_slot(
            def.connected_mon->monitor, max_rows, def.desired);
        if (def.connected_mon->is_portrait) {
            // Remember portrait wrapped slot without touching landscape_pos!
            if (entry.portrait_pos != final_pos || !entry.has_explicit_portrait) {
                entry.portrait_pos = final_pos;
                entry.has_explicit_portrait = true;
                any_persistent_mutation = true;
            }
        } else {
            // Remember landscape wrapped slot without touching portrait_pos!
            if (entry.landscape_pos != final_pos || !entry.has_explicit_landscape) {
                entry.landscape_pos = final_pos;
                entry.has_explicit_landscape = true;
                any_persistent_mutation = true;
            }
        }

        occupied.insert(PackCellCoord(final_pos.x, final_pos.y));

        PointF free_offset{0.0f, 0.0f};
        if (!view_state_.align_to_grid) {
            if (auto off_it = free_offsets_by_norm_key_.find(def.norm_key);
                off_it != free_offsets_by_norm_key_.end()) {
                free_offset = off_it->second;
            }
        }

        result[def.item_idx] = ResolvedDesktopItemPlacement{
            .key = def.key,
            .item_id_hash = item.id_hash,
            .active_monitor = def.connected_mon->monitor,
            .active_monitor_id = def.connected_mon->monitor_id,
            .home_monitor_id = entry.monitor_id,
            .grid_pos = final_pos,
            .free_offset_dip = free_offset,
            .is_temporarily_consolidated = false,
        };
    }

    // Pass 2: Temporarily consolidate items from unplugged secondary monitors onto primary monitor
    // (Preserving their persistent entry.monitor_id, entry.landscape_pos, entry.portrait_pos!)
    for (size_t i : consolidated_indices) {
        const auto& item = items[i];
        const std::string key = MakeItemStateKey(item);
        const std::string norm_key = NormalizeLookupKey(key);
        const auto& entry = items_by_norm_key_.at(norm_key);

        auto& occupied = occupied_by_monitor[primary_mon->monitor];
        PointI preferred = primary_mon->is_portrait ? entry.portrait_pos : entry.landscape_pos;
        if (preferred.x >= (std::max)(1, primary_mon->columns)) {
            preferred = PointI{-1, -1};
        }
        const PointI temp_pos = allocate_next_free_slot(
            primary_mon->monitor, primary_mon->rows, preferred);
        occupied.insert(PackCellCoord(temp_pos.x, temp_pos.y));

        result[i] = ResolvedDesktopItemPlacement{
            .key = key,
            .item_id_hash = item.id_hash,
            .active_monitor = primary_mon->monitor,
            .active_monitor_id = primary_mon->monitor_id,
            .home_monitor_id = entry.monitor_id,
            .grid_pos = temp_pos,
            .free_offset_dip = PointF{0.0f, 0.0f},
            .is_temporarily_consolidated = true,
        };
    }

    // Pass 3: Brand-new items (allocate column-major free slot or consume next_item_hint_)
    const MonitorGridCapacity* batch_hint_mon = nullptr;
    PointI batch_hint_pos{0, 0};
    bool batch_hint_shift = false;
    if (!brand_new_indices.empty() &&
        next_item_hint_.active &&
        (now_tick - next_item_hint_.created_tick_ms <= 5000)) {
        std::wstring hint_mon_id = next_item_hint_.monitor_id;
        batch_hint_mon = find_connected_monitor(hint_mon_id, false);
        if (batch_hint_mon == nullptr) {
            batch_hint_mon = primary_mon;
        }
        batch_hint_pos = next_item_hint_.grid_pos;
        batch_hint_shift = next_item_hint_.shift_if_occupied;
        next_item_hint_.active = false;
        next_item_hint_.shift_if_occupied = false;
    }

    // Lazily built slot_to_result_idx for Pass 3 shift_occupied (O(N) once instead of O(B*N) per item)
    std::unordered_map<HMONITOR, std::unordered_map<int64_t, size_t>> slot_map_by_monitor;

    bool first_brand_new = true;
    for (size_t i : brand_new_indices) {
        const auto& item = items[i];
        const std::string key = MakeItemStateKey(item);
        const std::string norm_key = NormalizeLookupKey(key);

        const MonitorGridCapacity* target_mon = primary_mon;
        PointI preferred{-1, -1};
        bool shift_occupied = false;

        if (batch_hint_mon != nullptr && (first_brand_new || batch_hint_shift)) {
            target_mon = batch_hint_mon;
            preferred = batch_hint_pos;
            shift_occupied = batch_hint_shift;
        }
        first_brand_new = false;

        auto& occupied = occupied_by_monitor[target_mon->monitor];
        const int32_t safe_rows = (std::max)(1, target_mon->rows);

        if (shift_occupied &&
            preferred.x >= 0 && preferred.y >= 0 && preferred.y < safe_rows &&
            occupied.contains(PackCellCoord(preferred.x, preferred.y))) {
            auto [sm_it, inserted] = slot_map_by_monitor.try_emplace(target_mon->monitor);
            auto& slot_to_result_idx = sm_it->second;
            if (inserted) {
                slot_to_result_idx.reserve(result.size());
                for (size_t r_idx = 0; r_idx < result.size(); ++r_idx) {
                    if (result[r_idx].active_monitor == target_mon->monitor &&
                        result[r_idx].item_id_hash != 0) {
                        const int64_t s = static_cast<int64_t>((std::max)(0, result[r_idx].grid_pos.x)) * safe_rows +
                                          std::clamp(result[r_idx].grid_pos.y, 0, safe_rows - 1);
                        slot_to_result_idx.emplace(s, r_idx);
                    }
                }
            }

            const int64_t start_slot = static_cast<int64_t>((std::max)(0, preferred.x)) * safe_rows +
                                       std::clamp(preferred.y, 0, safe_rows - 1);
            std::vector<int64_t> chain;
            int64_t free_slot = -1;
            const int64_t max_slot = start_slot + static_cast<int64_t>(slot_to_result_idx.size()) + 1;
            for (int64_t s = start_slot; s <= max_slot; ++s) {
                if (!slot_to_result_idx.contains(s)) {
                    free_slot = s;
                    break;
                }
                chain.push_back(s);
            }

            if (free_slot >= 0 && !chain.empty()) {
                int64_t dst_slot = free_slot;
                for (size_t c = chain.size(); c > 0; --c) {
                    const int64_t src_slot = chain[c - 1];
                    const size_t r_idx = slot_to_result_idx.at(src_slot);
                    const PointI dst_pos{
                        static_cast<int32_t>(dst_slot / safe_rows),
                        static_cast<int32_t>(dst_slot % safe_rows),
                    };
                    result[r_idx].grid_pos = dst_pos;
                    slot_to_result_idx[dst_slot] = r_idx;
                    if (!result[r_idx].is_temporarily_consolidated) {
                        const std::string shifted_norm = NormalizeLookupKey(result[r_idx].key);
                        if (auto sh_it = items_by_norm_key_.find(shifted_norm);
                            sh_it != items_by_norm_key_.end()) {
                            if (target_mon->is_portrait) {
                                sh_it->second.portrait_pos = dst_pos;
                                sh_it->second.has_explicit_portrait = true;
                            } else {
                                sh_it->second.landscape_pos = dst_pos;
                                sh_it->second.has_explicit_landscape = true;
                            }
                            any_persistent_mutation = true;
                        }
                    }
                    dst_slot = src_slot;
                }
                slot_to_result_idx.erase(start_slot);
                occupied.erase(PackCellCoord(preferred.x, preferred.y));
                occupied.insert(PackCellCoord(
                    static_cast<int32_t>(free_slot / safe_rows),
                    static_cast<int32_t>(free_slot % safe_rows)));
            }
        }

        const PointI allocated = allocate_next_free_slot(
            target_mon->monitor, safe_rows, preferred);
        occupied.insert(PackCellCoord(allocated.x, allocated.y));
        if (auto sm_it = slot_map_by_monitor.find(target_mon->monitor);
            sm_it != slot_map_by_monitor.end()) {
            const int64_t alloc_slot = static_cast<int64_t>((std::max)(0, allocated.x)) * safe_rows +
                                       std::clamp(allocated.y, 0, safe_rows - 1);
            sm_it->second[alloc_slot] = i;
        }

        if (batch_hint_mon != nullptr && batch_hint_shift) {
            const int64_t next_slot = static_cast<int64_t>((std::max)(0, allocated.x)) * safe_rows +
                                      std::clamp(allocated.y, 0, safe_rows - 1) + 1;
            batch_hint_pos = PointI{
                static_cast<int32_t>(next_slot / safe_rows),
                static_cast<int32_t>(next_slot % safe_rows),
            };
        }

        DesktopItemCoordinateEntry new_entry;
        new_entry.key = key;
        new_entry.monitor_id = target_mon->monitor_id;
        new_entry.landscape_pos = allocated;
        new_entry.portrait_pos = allocated;
        new_entry.has_explicit_landscape = !target_mon->is_portrait;
        new_entry.has_explicit_portrait = target_mon->is_portrait;

        items_by_norm_key_.emplace(norm_key, new_entry);
        any_persistent_mutation = true;

        result[i] = ResolvedDesktopItemPlacement{
            .key = key,
            .item_id_hash = item.id_hash,
            .active_monitor = target_mon->monitor,
            .active_monitor_id = target_mon->monitor_id,
            .home_monitor_id = target_mon->monitor_id,
            .grid_pos = allocated,
            .free_offset_dip = PointF{0.0f, 0.0f},
            .is_temporarily_consolidated = false,
        };
    }

    lock.unlock();
    if (any_persistent_mutation) {
        ScheduleDebouncedSave();
    }
    return result;
}

void DesktopStateStore::SetItemGridPosition(
    const shell_view::ShellNamespaceItem& item,
    std::wstring_view target_monitor_id,
    PointI new_grid_pos,
    bool is_portrait_monitor,
    PointF free_offset_dip) {
    SetItemGridPositionByKey(
        MakeItemStateKey(item),
        target_monitor_id,
        new_grid_pos,
        is_portrait_monitor,
        free_offset_dip);
}

void DesktopStateStore::SetItemGridPositionByKey(
    std::string_view key,
    std::wstring_view target_monitor_id,
    PointI new_grid_pos,
    bool is_portrait_monitor,
    PointF free_offset_dip) {
    const std::string norm_key = NormalizeLookupKey(key);
    new_grid_pos.x = (std::max)(0, new_grid_pos.x);
    new_grid_pos.y = (std::max)(0, new_grid_pos.y);

    {
        std::unique_lock lock(state_mutex_);
        auto existing_it = items_by_norm_key_.find(norm_key);
        const bool existed = (existing_it != items_by_norm_key_.end());
        std::wstring prev_mon_id = existed ? existing_it->second.monitor_id : std::wstring{};
        PointI prev_pos = existed
            ? (is_portrait_monitor ? existing_it->second.portrait_pos : existing_it->second.landscape_pos)
            : new_grid_pos;

        auto& entry = items_by_norm_key_[norm_key];
        entry.key = std::string(key);
        if (!target_monitor_id.empty()) {
            if (!prev_mon_id.empty() && !EqualsWideIgnoreCase(prev_mon_id, target_monitor_id)) {
                last_monitor_moves_[norm_key] = CrossMonitorMoveRecord{
                    .old_monitor_id = prev_mon_id,
                    .new_monitor_id = std::wstring(target_monitor_id),
                    .old_pos = prev_pos,
                    .new_pos = new_grid_pos,
                };
            }
            entry.monitor_id = std::wstring(target_monitor_id);
        }
        if (is_portrait_monitor) {
            entry.portrait_pos = new_grid_pos;
            entry.has_explicit_portrait = true;
            if (!existed || !entry.has_explicit_landscape) {
                entry.landscape_pos = new_grid_pos;
            }
        } else {
            entry.landscape_pos = new_grid_pos;
            entry.has_explicit_landscape = true;
            if (!existed || !entry.has_explicit_portrait) {
                entry.portrait_pos = new_grid_pos;
            }
        }

        if (!view_state_.align_to_grid) {
            free_offsets_by_norm_key_[norm_key] = free_offset_dip;
        } else {
            free_offsets_by_norm_key_.erase(norm_key);
        }
    }

    ScheduleDebouncedSave();
}

void DesktopStateStore::SetItemGridPositionsBatch(
    std::span<const BatchGridPositionUpdate> updates) {
    if (updates.empty()) {
        return;
    }

    {
        std::unique_lock lock(state_mutex_);
        for (const auto& u : updates) {
            if (u.key.empty()) {
                continue;
            }
            const std::string norm_key = NormalizeLookupKey(u.key);
            const PointI new_grid_pos{
                (std::max)(0, u.new_grid_pos.x),
                (std::max)(0, u.new_grid_pos.y),
            };
            auto existing_it = items_by_norm_key_.find(norm_key);
            const bool existed = (existing_it != items_by_norm_key_.end());
            std::wstring prev_mon_id = existed ? existing_it->second.monitor_id : std::wstring{};
            PointI prev_pos = existed
                ? (u.is_portrait_monitor ? existing_it->second.portrait_pos : existing_it->second.landscape_pos)
                : new_grid_pos;

            auto& entry = items_by_norm_key_[norm_key];
            entry.key = u.key;
            if (!u.target_monitor_id.empty()) {
                if (!prev_mon_id.empty() && !EqualsWideIgnoreCase(prev_mon_id, u.target_monitor_id)) {
                    last_monitor_moves_[norm_key] = CrossMonitorMoveRecord{
                        .old_monitor_id = prev_mon_id,
                        .new_monitor_id = u.target_monitor_id,
                        .old_pos = prev_pos,
                        .new_pos = new_grid_pos,
                    };
                }
                entry.monitor_id = u.target_monitor_id;
            }
            if (u.is_portrait_monitor) {
                entry.portrait_pos = new_grid_pos;
                entry.has_explicit_portrait = true;
                if (!existed || !entry.has_explicit_landscape) {
                    entry.landscape_pos = new_grid_pos;
                }
            } else {
                entry.landscape_pos = new_grid_pos;
                entry.has_explicit_landscape = true;
                if (!existed || !entry.has_explicit_portrait) {
                    entry.portrait_pos = new_grid_pos;
                }
            }

            if (!view_state_.align_to_grid) {
                free_offsets_by_norm_key_[norm_key] = u.free_offset_dip;
            } else {
                free_offsets_by_norm_key_.erase(norm_key);
            }
        }
    }

    ScheduleDebouncedSave();
}

void DesktopStateStore::ReassignSortedOrderAcrossMonitors(
    std::span<const shell_view::ShellNamespaceItem> sorted_items,
    std::span<const MonitorGridCapacity> monitors) {
    if (monitors.empty()) {
        return;
    }

    const MonitorGridCapacity* primary_mon = &monitors.front();
    for (const auto& mon : monitors) {
        if (mon.is_primary) {
            primary_mon = &mon;
            break;
        }
    }

    auto resolve_connected_monitor = [&](std::wstring& mon_id) -> const MonitorGridCapacity* {
        if (mon_id.empty()) {
            return nullptr;
        }
        for (const auto& mon : monitors) {
            if (EqualsWideIgnoreCase(mon.monitor_id, mon_id) ||
                (!mon.hardware_instance_id.empty() &&
                 EqualsWideIgnoreCase(mon.hardware_instance_id, mon_id))) {
                return &mon;
            }
        }
        for (const auto& mon : monitors) {
            if (!mon.gdi_device_name.empty() && EqualsWideIgnoreCase(mon.gdi_device_name, mon_id)) {
                mon_id = mon.monitor_id;
                return &mon;
            }
        }
        if (mon_id.find(L'#') == std::wstring::npos) {
            const std::wstring prefix = mon_id + L"#";
            for (const auto& mon : monitors) {
                if (StartsWithWideIgnoreCase(mon.monitor_id, prefix)) {
                    mon_id = mon.monitor_id;
                    return &mon;
                }
            }
        }
        return nullptr;
    };

    std::unordered_map<HMONITOR, size_t> next_slot_by_monitor;
    {
        std::unique_lock lock(state_mutex_);
        free_offsets_by_norm_key_.clear();

        for (const auto& item : sorted_items) {
            const std::string key = MakeItemStateKey(item);
            const std::string norm_key = NormalizeLookupKey(key);

            auto it = items_by_norm_key_.find(norm_key);
            const MonitorGridCapacity* target_mon = primary_mon;

            if (it != items_by_norm_key_.end() && !it->second.monitor_id.empty()) {
                const auto* connected = resolve_connected_monitor(it->second.monitor_id);
                if (connected == nullptr) {
                    // Preserve unplugged secondary monitor's remembered home coordinates untouched!
                    continue;
                }
                target_mon = connected;
            }

            const size_t slot_idx = next_slot_by_monitor[target_mon->monitor]++;
            const int32_t safe_rows = (std::max)(1, target_mon->rows);
            const int32_t col = static_cast<int32_t>(slot_idx) / safe_rows;
            const int32_t row = static_cast<int32_t>(slot_idx) % safe_rows;
            const PointI pos{col, row};

            const bool existed = (it != items_by_norm_key_.end());
            auto& entry = items_by_norm_key_[norm_key];
            entry.key = key;
            if (!existed || entry.monitor_id.empty()) {
                entry.monitor_id = target_mon->monitor_id;
            }

            // Update only the active orientation on that monitor, preserving any independent memory of the opposite orientation!
            if (target_mon->is_portrait) {
                entry.portrait_pos = pos;
                entry.has_explicit_portrait = true;
                if (!existed || !entry.has_explicit_landscape) {
                    entry.landscape_pos = pos;
                }
            } else {
                entry.landscape_pos = pos;
                entry.has_explicit_landscape = true;
                if (!existed || !entry.has_explicit_portrait) {
                    entry.portrait_pos = pos;
                }
            }
        }
    }
    ScheduleDebouncedSave();
}

void DesktopStateStore::ApplyLayoutCoordinateDeltas(
    std::span<const shell_view::DesktopGridCoordDelta> deltas,
    bool is_undo,
    std::span<const shell_view::ShellNamespaceItem> current_items,
    std::span<const MonitorGridCapacity> monitors) {
    if (deltas.empty()) {
        return;
    }

    bool fallback_portrait = false;
    for (const auto& mon : monitors) {
        if (mon.is_primary) {
            fallback_portrait = mon.is_portrait;
            break;
        }
    }

    auto is_monitor_portrait = [&](std::wstring_view mon_id) noexcept -> bool {
        for (const auto& mon : monitors) {
            if (EqualsWideIgnoreCase(mon.monitor_id, mon_id) ||
                (!mon.hardware_instance_id.empty() && EqualsWideIgnoreCase(mon.hardware_instance_id, mon_id)) ||
                (!mon.gdi_device_name.empty() && EqualsWideIgnoreCase(mon.gdi_device_name, mon_id))) {
                return mon.is_portrait;
            }
        }
        return fallback_portrait;
    };

    std::unordered_map<uint64_t, size_t> item_idx_by_hash;
    item_idx_by_hash.reserve(current_items.size());
    for (size_t idx = 0; idx < current_items.size(); ++idx) {
        if (current_items[idx].id_hash != 0) {
            item_idx_by_hash.emplace(current_items[idx].id_hash, idx);
        }
    }

    {
        std::unique_lock lock(state_mutex_);
        for (const auto& delta : deltas) {
            const PointI target_pos = is_undo
                ? PointI{delta.old_col, delta.old_row}
                : PointI{delta.new_col, delta.new_row};

            std::string matched_key;
            if (delta.item_id_hash != 0) {
                if (auto hit = item_idx_by_hash.find(delta.item_id_hash); hit != item_idx_by_hash.end()) {
                    matched_key = MakeItemStateKey(current_items[hit->second]);
                }
            }
            if (matched_key.empty() && !delta.item_path.empty()) {
                const uint64_t path_hash = HashNormalizedPathFnv1a64(
                    os::FileSystemUtils::StripExtendedLengthPrefix(delta.item_path));
                if (auto hit = item_idx_by_hash.find(path_hash); hit != item_idx_by_hash.end()) {
                    matched_key = MakeItemStateKey(current_items[hit->second]);
                }
            }

            if (matched_key.empty() && !delta.item_path.empty()) {
                const std::filesystem::path p(delta.item_path);
                matched_key = MakePhysicalItemStateKey(false, p.filename().wstring());
            }
            if (matched_key.empty()) {
                continue;
            }

            const std::string norm_key = NormalizeLookupKey(matched_key);
            auto it = items_by_norm_key_.find(norm_key);
            if (it != items_by_norm_key_.end()) {
                if (auto mv_it = last_monitor_moves_.find(norm_key); mv_it != last_monitor_moves_.end()) {
                    if (is_undo && delta.new_col == mv_it->second.new_pos.x && delta.new_row == mv_it->second.new_pos.y) {
                        it->second.monitor_id = mv_it->second.old_monitor_id;
                    } else if (!is_undo && delta.old_col == mv_it->second.old_pos.x && delta.old_row == mv_it->second.old_pos.y) {
                        it->second.monitor_id = mv_it->second.new_monitor_id;
                    }
                }

                if (is_monitor_portrait(it->second.monitor_id)) {
                    it->second.portrait_pos = target_pos;
                    it->second.has_explicit_portrait = true;
                } else {
                    it->second.landscape_pos = target_pos;
                    it->second.has_explicit_landscape = true;
                }
            }
        }
    }

    ScheduleDebouncedSave();
}

std::optional<std::pair<int32_t, int32_t>> DesktopStateStore::GetRememberedGridPos(
    const shell_view::ShellNamespaceItem& item,
    bool is_portrait) const {
    const std::string norm_key = NormalizeLookupKey(MakeItemStateKey(item));
    std::shared_lock lock(state_mutex_);
    auto it = items_by_norm_key_.find(norm_key);
    if (it == items_by_norm_key_.end()) {
        return std::nullopt;
    }
    const PointI pos = (is_portrait && it->second.has_explicit_portrait)
        ? it->second.portrait_pos
        : it->second.landscape_pos;
    return std::make_pair(pos.x, pos.y);
}

bool DesktopStateStore::MigrateItemKeyOnRename(
    bool is_public_desktop,
    std::wstring_view old_raw_name,
    std::wstring_view new_raw_name) {
    if (old_raw_name.empty() || new_raw_name.empty()) {
        return false;
    }
    return MigrateItemKeyOnRename(
        MakePhysicalItemStateKey(is_public_desktop, old_raw_name),
        MakePhysicalItemStateKey(is_public_desktop, new_raw_name));
}

bool DesktopStateStore::MigrateItemKeyOnRename(
    std::string_view old_key,
    std::string_view new_key) {
    const std::string old_norm = NormalizeLookupKey(old_key);
    const std::string new_norm = NormalizeLookupKey(new_key);
    if (old_norm.empty() || new_norm.empty()) {
        return false;
    }

    bool migrated = false;
    {
        std::unique_lock lock(state_mutex_);
        auto it = items_by_norm_key_.find(old_norm);
        if (it == items_by_norm_key_.end()) {
            // Also check tombstones in case rename happened via delete+add
            auto tomb_it = tombstones_by_norm_key_.find(old_norm);
            if (tomb_it != tombstones_by_norm_key_.end()) {
                DesktopItemCoordinateEntry entry = std::move(tomb_it->second.entry);
                entry.key = std::string(new_key);
                tombstones_by_norm_key_.erase(tomb_it);
                items_by_norm_key_[new_norm] = std::move(entry);
                migrated = true;
            }
        } else {
            DesktopItemCoordinateEntry entry = std::move(it->second);
            entry.key = std::string(new_key);
            if (old_norm != new_norm) {
                items_by_norm_key_.erase(it);
            }
            items_by_norm_key_[new_norm] = std::move(entry);

            if (auto off_it = free_offsets_by_norm_key_.find(old_norm);
                off_it != free_offsets_by_norm_key_.end()) {
                const PointF offset = off_it->second;
                if (old_norm != new_norm) {
                    free_offsets_by_norm_key_.erase(off_it);
                }
                free_offsets_by_norm_key_[new_norm] = offset;
            }
            migrated = true;
        }
    }

    if (migrated) {
        ScheduleDebouncedSave();
    }
    return migrated;
}

void DesktopStateStore::RecordRemovedItemTombstone(
    bool is_public_desktop,
    std::wstring_view raw_file_name) {
    if (raw_file_name.empty()) {
        return;
    }
    const std::string key = MakePhysicalItemStateKey(is_public_desktop, raw_file_name);
    const std::string norm_key = NormalizeLookupKey(key);
    const uint64_t now_tick = ::GetTickCount64();

    bool removed_persistent = false;
    {
        std::unique_lock lock(state_mutex_);
        PruneExpiredTombstonesLocked(now_tick);
        auto it = items_by_norm_key_.find(norm_key);
        if (it != items_by_norm_key_.end()) {
            tombstones_by_norm_key_[norm_key] = TombstoneEntry{
                .entry = std::move(it->second),
                .removed_tick_ms = now_tick,
            };
            tombstone_expiry_queue_.push_back(TombstoneExpiryNode{
                .norm_key = norm_key,
                .removed_tick_ms = now_tick,
            });
            items_by_norm_key_.erase(it);
            free_offsets_by_norm_key_.erase(norm_key);
            removed_persistent = true;
            PruneExpiredTombstonesLocked(now_tick);
        }
    }
    if (removed_persistent) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::RecordRemovedItemTombstonesBatch(
    std::span<const std::pair<bool, std::wstring>> removed_items) {
    if (removed_items.empty()) {
        return;
    }
    const uint64_t now_tick = ::GetTickCount64();
    bool any_removed_persistent = false;
    {
        std::unique_lock lock(state_mutex_);
        PruneExpiredTombstonesLocked(now_tick);
        for (const auto& [is_public, raw_name] : removed_items) {
            if (raw_name.empty()) {
                continue;
            }
            const std::string key = MakePhysicalItemStateKey(is_public, raw_name);
            const std::string norm_key = NormalizeLookupKey(key);
            auto it = items_by_norm_key_.find(norm_key);
            if (it != items_by_norm_key_.end()) {
                tombstones_by_norm_key_[norm_key] = TombstoneEntry{
                    .entry = std::move(it->second),
                    .removed_tick_ms = now_tick,
                };
                tombstone_expiry_queue_.push_back(TombstoneExpiryNode{
                    .norm_key = norm_key,
                    .removed_tick_ms = now_tick,
                });
                items_by_norm_key_.erase(it);
                free_offsets_by_norm_key_.erase(norm_key);
                any_removed_persistent = true;
            }
        }
        PruneExpiredTombstonesLocked(now_tick);
    }
    if (any_removed_persistent) {
        ScheduleDebouncedSave();
    }
}

void DesktopStateStore::SetNextNewItemPlacementHint(
    std::wstring monitor_id,
    PointI grid_pos,
    bool is_portrait,
    bool shift_if_occupied) {
    std::unique_lock lock(state_mutex_);
    next_item_hint_.monitor_id = std::move(monitor_id);
    next_item_hint_.grid_pos = PointI{(std::max)(0, grid_pos.x), (std::max)(0, grid_pos.y)};
    next_item_hint_.is_portrait = is_portrait;
    next_item_hint_.shift_if_occupied = shift_if_occupied;
    next_item_hint_.created_tick_ms = ::GetTickCount64();
    next_item_hint_.active = true;
}

void DesktopStateStore::PruneExpiredTombstonesLocked(uint64_t now_tick_ms) noexcept {
    constexpr size_t kMaxTombstones = 4096u;
    while (!tombstone_expiry_queue_.empty()) {
        const auto& front = tombstone_expiry_queue_.front();
        const bool expired =
            (now_tick_ms >= front.removed_tick_ms) &&
            ((now_tick_ms - front.removed_tick_ms) > kAtomicSaveTombstoneWindowMs);
        const bool over_cap = (tombstones_by_norm_key_.size() > kMaxTombstones);
        if (!expired && !over_cap) {
            break;
        }
        auto it = tombstones_by_norm_key_.find(front.norm_key);
        if (it != tombstones_by_norm_key_.end() &&
            it->second.removed_tick_ms == front.removed_tick_ms) {
            tombstones_by_norm_key_.erase(it);
        }
        tombstone_expiry_queue_.pop_front();
    }
}

bool DesktopStateStore::LoadFromDisk() {
    std::error_code ec;
    if (!std::filesystem::exists(state_file_path_, ec)) {
        // Only treat truly missing file (not I/O error) as needing initial seed file creation
        return static_cast<bool>(ec);
    }

    constexpr uintmax_t kMaxDesktopStateFileBytes = 16ULL * 1024ULL * 1024ULL;
    const uintmax_t fsize = std::filesystem::file_size(state_file_path_, ec);
    if (!ec && fsize == 0) {
        return false;
    }

    if (!ec && fsize > kMaxDesktopStateFileBytes) {
        // Salvage [view] and valid [[items]] within the first 16 MB without unbounded allocation,
        // then asynchronously rewrite the cleaned state file.
        std::string prefix_utf8;
        for (uint32_t attempt = 0; attempt < 3; ++attempt) {
            if (ReadBoundedUtf8Prefix(
                    state_file_path_,
                    static_cast<size_t>(kMaxDesktopStateFileBytes),
                    prefix_utf8)) {
                (void)ParseFromTomlText(prefix_utf8);
                ScheduleDebouncedSave();
                return true;
            }
            if (attempt + 1 < 3) {
                ::Sleep(15u * (attempt + 1u));
            }
        }
        // Transient lock on an existing file: keep defaults in memory without overwriting disk
        return true;
    }

    std::string utf8_text;
    bool read_ok = false;
    for (uint32_t attempt = 0; attempt < 3; ++attempt) {
        if (os::FileSystemUtils::ReadTextFileUtf8(state_file_path_, utf8_text)) {
            read_ok = true;
            break;
        }
        if (attempt + 1 < 3) {
            ::Sleep(15u * (attempt + 1u));
        }
    }

    if (!read_ok) {
        // Existing non-empty file temporarily locked: do not schedule an empty overwrite
        return true;
    }
    if (utf8_text.empty()) {
        return false;
    }
    return ParseFromTomlText(utf8_text);
}

std::string DesktopStateStore::SerializeToToml() const {
    DesktopViewState view_copy;
    std::vector<DesktopItemCoordinateEntry> entries_sorted;

    {
        std::shared_lock lock(state_mutex_);
        view_copy = view_state_;
        entries_sorted.reserve(items_by_norm_key_.size());
        for (const auto& [norm_k, entry] : items_by_norm_key_) {
            (void)norm_k;
            if (!entry.key.empty()) {
                entries_sorted.push_back(entry);
            }
        }
    }

    std::sort(
        entries_sorted.begin(),
        entries_sorted.end(),
        [](const DesktopItemCoordinateEntry& a, const DesktopItemCoordinateEntry& b) {
            return a.key < b.key;
        });

    std::ostringstream oss;
    oss << "# LiteShell Desktop Runtime State (Auto-generated, 500ms debounced atomic write)\n\n";
    oss << "[view]\n";
    oss << "show_icons = " << (view_copy.show_icons ? "true" : "false") << "\n";
    oss << "auto_arrange = " << (view_copy.auto_arrange ? "true" : "false") << "\n";
    oss << "align_to_grid = " << (view_copy.align_to_grid ? "true" : "false") << "\n";
    oss << "icon_size_tier = \"" << shell_view::ToIconSizeTierString(view_copy.icon_size_tier) << "\"\n";
    oss << "sort_by = \"" << shell_view::ToShellSortFieldString(view_copy.sort_by) << "\"\n";
    oss << "sort_ascending = " << (view_copy.sort_ascending ? "true" : "false") << "\n";

    for (const auto& item : entries_sorted) {
        const std::string mon_utf8 = os::FileSystemUtils::WideToUtf8(item.monitor_id);
        oss << "\n[[items]]\n";
        oss << "key = \"" << EscapeTomlString(item.key) << "\"\n";
        oss << "monitor_id = \"" << EscapeTomlString(mon_utf8) << "\"\n";
        oss << "landscape_pos = [" << item.landscape_pos.x << ", " << item.landscape_pos.y << "]\n";
        oss << "portrait_pos = [" << item.portrait_pos.x << ", " << item.portrait_pos.y << "]\n";
    }

    return oss.str();
}

bool DesktopStateStore::ParseFromTomlText(std::string_view toml_text) {
    enum class Section {
        None,
        View,
        Item,
    };

    DesktopViewState parsed_view = GetViewState();
    std::unordered_map<std::string, DesktopItemCoordinateEntry> parsed_items;
    DesktopItemCoordinateEntry current_item{};
    Section current_section = Section::None;

    bool dropped_corrupt = false;
    auto commit_current_item = [&]() {
        if (current_section == Section::Item) {
            if (!current_item.key.empty() && IsValidDesktopStateKey(current_item.key)) {
                const std::string norm = NormalizeLookupKey(current_item.key);
                if (!norm.empty()) {
                    parsed_items[norm] = current_item;
                } else {
                    dropped_corrupt = true;
                }
            } else {
                dropped_corrupt = true;
            }
        }
        current_item = DesktopItemCoordinateEntry{};
    };

    size_t pos = 0;
    while (pos <= toml_text.size()) {
        const size_t next_nl = toml_text.find('\n', pos);
        const std::string_view raw_line = (next_nl == std::string_view::npos)
            ? toml_text.substr(pos)
            : toml_text.substr(pos, next_nl - pos);
        pos = (next_nl == std::string_view::npos) ? (toml_text.size() + 1) : (next_nl + 1);

        // Fast O(1) guard against corrupted multi-megabyte lines: commit any prior valid item
        // and reset section state so trailing fragments cannot bleed into adjacent items.
        if (raw_line.size() > 4096) {
            commit_current_item();
            current_section = Section::None;
            dropped_corrupt = true;
            continue;
        }

        const std::string line = StripInlineTomlComment(raw_line);
        if (line.empty()) {
            continue;
        }

        if (line == "[view]") {
            commit_current_item();
            current_section = Section::View;
            continue;
        }
        if (line == "[[items]]") {
            commit_current_item();
            current_section = Section::Item;
            continue;
        }
        if (line.front() == '[') {
            commit_current_item();
            current_section = Section::None;
            continue;
        }

        const size_t eq_pos = line.find('=');
        if (eq_pos == std::string::npos) {
            continue;
        }

        const std::string key = TrimAscii(std::string_view(line).substr(0, eq_pos));
        const std::string val = TrimAscii(std::string_view(line).substr(eq_pos + 1));

        if (current_section == Section::View) {
            if (key == "show_icons") {
                parsed_view.show_icons = ParseTomlBool(val, parsed_view.show_icons);
            } else if (key == "auto_arrange") {
                parsed_view.auto_arrange = ParseTomlBool(val, parsed_view.auto_arrange);
            } else if (key == "align_to_grid") {
                parsed_view.align_to_grid = ParseTomlBool(val, parsed_view.align_to_grid);
            } else if (key == "icon_size_tier") {
                parsed_view.icon_size_tier = shell_view::ParseIconSizeTier(UnescapeTomlString(val));
            } else if (key == "sort_by") {
                parsed_view.sort_by = shell_view::ParseShellSortField(UnescapeTomlString(val));
            } else if (key == "sort_ascending") {
                parsed_view.sort_ascending = ParseTomlBool(val, parsed_view.sort_ascending);
            }
        } else if (current_section == Section::Item) {
            if (key == "key") {
                current_item.key = UnescapeTomlString(val);
            } else if (key == "monitor_id") {
                const std::string raw_mon = UnescapeTomlString(val);
                if (!TryDecodeValidMonitorId(raw_mon, current_item.monitor_id)) {
                    // Preserve the item's coordinates and let empty monitor_id fall back to primary monitor
                    dropped_corrupt = true;
                }
            } else if (key == "landscape_pos") {
                PointI pt{};
                if (ParseTomlPointArray(val, pt)) {
                    current_item.landscape_pos = PointI{(std::max)(0, pt.x), (std::max)(0, pt.y)};
                    current_item.has_explicit_landscape = true;
                }
            } else if (key == "portrait_pos") {
                PointI pt{};
                if (ParseTomlPointArray(val, pt)) {
                    current_item.portrait_pos = PointI{(std::max)(0, pt.x), (std::max)(0, pt.y)};
                    current_item.has_explicit_portrait = true;
                }
            }
        }
    }
    commit_current_item();

    {
        std::unique_lock lock(state_mutex_);
        view_state_ = parsed_view;
        items_by_norm_key_ = std::move(parsed_items);
    }
    if (dropped_corrupt) {
        ScheduleDebouncedSave();
    }
    return true;
}

void DesktopStateStore::ScheduleDebouncedSave() {
    std::lock_guard lock(debounce_mutex_);
    save_pending_ = true;
    if (!stop_debounce_worker_ && debounce_timer_ != nullptr) {
        FILETIME due_time{};
        ULARGE_INTEGER ul{};
        ul.QuadPart = static_cast<ULONGLONG>(
            -static_cast<LONGLONG>(kSaveDebounceDelayMs) * 10000LL);
        due_time.dwLowDateTime = ul.LowPart;
        due_time.dwHighDateTime = ul.HighPart;
        ::SetThreadpoolTimer(debounce_timer_, &due_time, 0, 50);
    }
}

bool DesktopStateStore::FlushSaveNow() {
    {
        std::lock_guard lock(debounce_mutex_);
        save_pending_ = false;
    }
    const std::filesystem::path target_path = GetStateFilePath();
    if (target_path.empty()) {
        return false;
    }
    std::lock_guard write_lock(file_write_mutex_);
    const std::string toml_payload = SerializeToToml();
    return os::FileSystemUtils::WriteTextFileAtomic(target_path, toml_payload);
}

void DesktopStateStore::StartDebounceWorker() {
    std::lock_guard lock(debounce_mutex_);
    stop_debounce_worker_ = false;
    if (debounce_timer_ == nullptr) {
        debounce_timer_ = ::CreateThreadpoolTimer(
            &DesktopStateStore::OnDebounceTimerCallback,
            this,
            nullptr);
    }
}

void DesktopStateStore::StopDebounceWorker() noexcept {
    PTP_TIMER timer_to_close = nullptr;
    {
        std::lock_guard lock(debounce_mutex_);
        stop_debounce_worker_ = true;
        timer_to_close = std::exchange(debounce_timer_, nullptr);
    }
    if (timer_to_close != nullptr) {
        ::SetThreadpoolTimer(timer_to_close, nullptr, 0, 0);
        ::WaitForThreadpoolTimerCallbacks(timer_to_close, TRUE);
        ::CloseThreadpoolTimer(timer_to_close);
    }
}

void CALLBACK DesktopStateStore::OnDebounceTimerCallback(
    PTP_CALLBACK_INSTANCE /*instance*/,
    PVOID context,
    PTP_TIMER /*timer*/) noexcept {
    auto* self = static_cast<DesktopStateStore*>(context);
    if (self == nullptr) {
        return;
    }
    bool should_flush = false;
    {
        std::lock_guard lock(self->debounce_mutex_);
        if (!self->stop_debounce_worker_ && self->save_pending_) {
            self->save_pending_ = false;
            should_flush = true;
        }
    }
    if (should_flush) {
        (void)self->FlushSaveNow();
    }
}

} // namespace liteshell::modules::desktop
