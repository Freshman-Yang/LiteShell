#include "plugins/clipboard/storage/StorageManager.h"

#include "os/system/FileSystemUtils.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <unordered_set>
#include <vector>

namespace liteshell::plugins::clipboard {

namespace {

constexpr uint32_t kPinnedIndexMagic = 0x4E49504C; // "LPIN"
constexpr uint32_t kPinnedIndexVersionV1 = 1;
constexpr uint32_t kPinnedIndexVersion = 2;

[[nodiscard]] constexpr bool IsLowSurrogateCharLocal(wchar_t ch) noexcept {
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

[[nodiscard]] bool IsSafeChildName(std::wstring_view name) noexcept {
    return os::FileSystemUtils::IsSafeFileName(name);
}

[[nodiscard]] bool WriteBinaryFileAtomicLocal(
    const std::filesystem::path& path,
    const void* data,
    size_t size_bytes) noexcept {
    return os::FileSystemUtils::WriteFileAtomic(path, data, size_bytes);
}

[[nodiscard]] bool WriteUtf16LeFileAtomicLocal(
    const std::filesystem::path& path,
    std::wstring_view text) noexcept {
    return os::FileSystemUtils::WriteFileAtomic(
        path,
        text.data(),
        text.size() * sizeof(wchar_t));
}

[[nodiscard]] bool ReadBinaryFileCapped(
    const std::filesystem::path& path,
    std::vector<uint8_t>& out_bytes,
    size_t max_bytes) {
    out_bytes.clear();
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize == 0 || fsize > max_bytes) {
        return false;
    }
    return os::FileSystemUtils::ReadBinaryFile(path, out_bytes) && !out_bytes.empty();
}

[[nodiscard]] bool ReadUtf16LeFileCapped(
    const std::filesystem::path& path,
    std::wstring& out_text,
    size_t max_bytes) {
    out_text.clear();
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize == 0 || fsize > max_bytes) {
        return false;
    }
    return os::FileSystemUtils::ReadUtf16File(path, out_text);
}

[[nodiscard]] bool FileEqualsBytes(
    const std::filesystem::path& path,
    const void* data,
    size_t size_bytes) noexcept {
    if (!data && size_bytes > 0) {
        return false;
    }
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize != size_bytes) {
        return false;
    }
    if (size_bytes == 0) {
        return true;
    }

    HANDLE h_file = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    constexpr size_t kChunkSize = 64 * 1024;
    uint8_t chunk[kChunkSize];
    const auto* expected = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    bool match = true;

    while (offset < size_bytes) {
        const DWORD to_read = static_cast<DWORD>((std::min)(kChunkSize, size_bytes - offset));
        DWORD bytes_read = 0;
        if (!::ReadFile(h_file, chunk, to_read, &bytes_read, nullptr) || bytes_read != to_read) {
            match = false;
            break;
        }
        if (std::memcmp(chunk, expected + offset, bytes_read) != 0) {
            match = false;
            break;
        }
        offset += bytes_read;
    }

    ::CloseHandle(h_file);
    return match;
}

void RemoveFileQuietLocal(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

void RemoveDirRecursiveQuietLocal(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

[[nodiscard]] int64_t NowEpochMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

template <typename T>
void AppendPod(std::vector<uint8_t>& buf, const T& value) {
    const auto* raw = reinterpret_cast<const uint8_t*>(&value);
    buf.insert(buf.end(), raw, raw + sizeof(T));
}

void AppendWString(std::vector<uint8_t>& buf, const std::wstring& str) {
    const auto len = static_cast<uint32_t>(str.size());
    AppendPod(buf, len);
    if (len > 0) {
        const auto* raw = reinterpret_cast<const uint8_t*>(str.data());
        buf.insert(buf.end(), raw, raw + static_cast<size_t>(len) * sizeof(wchar_t));
    }
}

template <typename T>
bool ReadPod(const uint8_t*& cur, const uint8_t* end, T& out) noexcept {
    if (static_cast<size_t>(end - cur) < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, cur, sizeof(T));
    cur += sizeof(T);
    return true;
}

bool ReadWString(
    const uint8_t*& cur,
    const uint8_t* end,
    std::wstring& out,
    uint32_t max_chars = 65536) {
    uint32_t len = 0;
    if (!ReadPod(cur, end, len) || len > max_chars) {
        return false;
    }
    const size_t bytes_needed = static_cast<size_t>(len) * sizeof(wchar_t);
    if (static_cast<size_t>(end - cur) < bytes_needed) {
        return false;
    }
    out.resize(len);
    if (len > 0) {
        std::memcpy(out.data(), cur, bytes_needed);
    }
    cur += bytes_needed;
    return true;
}

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view str) {
    std::wstring out;
    out.reserve(str.size());
    for (wchar_t ch : str) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] std::wstring BuildFilesPreviewText(const std::vector<std::wstring>& paths) {
    std::wstring out = ClipI18n::Get().filesPrefix;
    for (size_t i = 0; i < paths.size() && out.size() < StorageManager::kMaxPreviewChars; ++i) {
        std::filesystem::path p(paths[i]);
        std::wstring name = p.filename().wstring();
        if (name.empty()) {
            name = paths[i];
        }
        if (i > 0) {
            out.push_back(L'\n');
        }
        out.append(name);
    }
    return StorageManager::MakePreviewText(out, StorageManager::kMaxPreviewChars);
}

void AppendCappedPieceLocal(
    std::wstring& out,
    std::wstring_view piece,
    size_t max_chars,
    bool& truncated) {
    for (size_t i = 0; i < piece.size(); ++i) {
        const wchar_t ch = piece[i];
        if (os::IsHighSurrogateChar(ch)) {
            if (i + 1 >= piece.size() || !IsLowSurrogateCharLocal(piece[i + 1])) {
                continue;
            }
            if (out.size() + 2 > max_chars) {
                truncated = true;
                return;
            }
            out.push_back(ch);
            out.push_back(piece[++i]);
            continue;
        }
        if (IsLowSurrogateCharLocal(ch)) {
            continue;
        }
        if (out.size() + 1 > max_chars) {
            truncated = true;
            return;
        }
        out.push_back(ch);
    }
}

void FinalizeTruncatedRowLocal(std::wstring& row, size_t max_chars) {
    if (row.empty() || max_chars == 0) {
        return;
    }
    while (!row.empty() && row.back() == L' ') {
        row.pop_back();
    }
    if (row.size() >= max_chars) {
        if (row.size() >= 2 && IsLowSurrogateCharLocal(row.back()) &&
            os::IsHighSurrogateChar(row[row.size() - 2])) {
            row.resize(row.size() - 2);
        } else {
            row.pop_back();
        }
    }
    if (!row.empty() && row.back() != L'\x2026') {
        row.push_back(L'\x2026');
    }
}

[[nodiscard]] bool TryBuildTabularPreviewFromPlainText(
    std::wstring_view full_text,
    std::wstring& out_preview,
    size_t max_rows = 7,
    size_t max_chars_per_row = 80) {
    out_preview.clear();
    if (full_text.empty() || max_rows < 2 || max_chars_per_row < 8) {
        return false;
    }

    // Fast pre-check: plain-text TSV must contain at least one tab within the scan window
    constexpr size_t kMaxScanChars = 16384;
    const size_t scan_limit = (std::min)(full_text.size(), kMaxScanChars);
    if (full_text.substr(0, scan_limit).find(L'\t') == std::wstring_view::npos) {
        return false;
    }

    constexpr size_t kMaxLeadingProseChars = 42;
    std::vector<std::wstring> rows;
    rows.reserve(max_rows);
    size_t multi_col_row_count = 0;

    size_t pos = 0;
    size_t scanned_logical_rows = 0;
    constexpr size_t kMaxLogicalRowsToScan = 32;

    while (pos < scan_limit && rows.size() < max_rows && scanned_logical_rows < kMaxLogicalRowsToScan) {
        ++scanned_logical_rows;

        std::wstring row_text;
        bool row_truncated = false;
        size_t non_empty_cells = 0;
        bool row_had_tab = false;

        auto commit_cell = [&](std::wstring_view raw_cell) {
            std::wstring norm = StorageManager::MakePreviewText(raw_cell, max_chars_per_row + 2);
            if (norm.empty()) {
                return;
            }
            if (!row_truncated) {
                if (non_empty_cells > 0) {
                    if (row_text.size() + 3 < max_chars_per_row) {
                        row_text.append(L" | ");
                    } else {
                        row_truncated = true;
                    }
                }
                if (!row_truncated) {
                    AppendCappedPieceLocal(row_text, norm, max_chars_per_row, row_truncated);
                }
            }
            ++non_empty_cells;
        };

        std::wstring cell_buf;
        cell_buf.reserve(64);
        bool at_cell_start = true;
        bool in_quotes = false;

        while (pos < scan_limit) {
            const wchar_t ch = full_text[pos];
            if (in_quotes) {
                if (ch == L'"') {
                    if (pos + 1 < scan_limit && full_text[pos + 1] == L'"') {
                        if (cell_buf.size() < 256) {
                            cell_buf.push_back(L'"');
                        }
                        pos += 2;
                        continue;
                    }
                    in_quotes = false;
                    ++pos;
                    continue;
                }
                if (cell_buf.size() < 256) {
                    cell_buf.push_back(ch);
                }
                ++pos;
                continue;
            }

            if (at_cell_start && ch == L'"') {
                in_quotes = true;
                at_cell_start = false;
                ++pos;
                continue;
            }
            if (ch == L'\t') {
                row_had_tab = true;
                commit_cell(cell_buf);
                cell_buf.clear();
                at_cell_start = true;
                ++pos;
                continue;
            }
            if (ch == L'\r' || ch == L'\n') {
                if (ch == L'\r' && pos + 1 < scan_limit && full_text[pos + 1] == L'\n') {
                    pos += 2;
                } else {
                    ++pos;
                }
                break;
            }

            at_cell_start = false;
            if (cell_buf.size() < 256) {
                cell_buf.push_back(ch);
            }
            ++pos;
        }
        commit_cell(cell_buf);

        if (non_empty_cells == 0) {
            continue;
        }

        // Guard against prose-first text with a TSV block buried later
        if (multi_col_row_count == 0 && non_empty_cells < 2) {
            if (!rows.empty() || row_text.size() > kMaxLeadingProseChars) {
                return false;
            }
        }

        if (row_had_tab && non_empty_cells >= 2) {
            ++multi_col_row_count;
        }
        if (row_truncated) {
            FinalizeTruncatedRowLocal(row_text, max_chars_per_row);
        }
        rows.push_back(std::move(row_text));
    }

    if (multi_col_row_count < 2 || rows.size() < 2) {
        return false;
    }

    for (size_t i = 0; i < rows.size(); ++i) {
        if (i > 0) {
            out_preview.push_back(L'\n');
        }
        out_preview.append(rows[i]);
    }
    return !out_preview.empty();
}

[[nodiscard]] bool BuildTextPreviewFromPayload(
    const RawClipboardPayload& payload,
    std::wstring& out_preview) {
    constexpr size_t kMaxTabularPreviewRows = 7;
    constexpr size_t kMaxTabularCharsPerRow = 80;

    if (!payload.html_bytes.empty() &&
        TryBuildTabularPreviewFromCfHtml(
            payload.html_bytes, out_preview, kMaxTabularPreviewRows, kMaxTabularCharsPerRow)) {
        return true;
    }
    if (!payload.plain_text.empty() &&
        TryBuildTabularPreviewFromPlainText(
            payload.plain_text, out_preview, kMaxTabularPreviewRows, kMaxTabularCharsPerRow)) {
        return true;
    }
    out_preview = StorageManager::MakePreviewText(payload.plain_text, StorageManager::kMaxPreviewChars);
    return false;
}

} // namespace

std::wstring StorageManager::MakePreviewText(std::wstring_view full_text, size_t max_chars) {
    if (full_text.empty() || max_chars == 0) {
        return {};
    }

    auto is_ignorable_format_char = [](wchar_t c) noexcept {
        return c == 0x007FU || c == 0x200BU || c == 0x200CU ||
               c == 0x200EU || c == 0x200FU || c == 0xFEFFU;
    };

    auto is_collapsible_whitespace = [](wchar_t c) noexcept {
        return c <= 0x0020U || c == 0x0085U || c == 0x00A0U || c == 0x1680U ||
               (c >= 0x2000U && c <= 0x200AU) ||
               c == 0x2028U || c == 0x2029U || c == 0x202FU ||
               c == 0x205FU || c == 0x3000U;
    };

    std::wstring preview;
    preview.reserve((std::min<size_t>)(full_text.size(), max_chars + 4));

    bool pending_space = false;

    for (size_t i = 0; i < full_text.size(); ++i) {
        const wchar_t ch = full_text[i];
        if (is_ignorable_format_char(ch)) {
            continue;
        }
        if (is_collapsible_whitespace(ch)) {
            if (!preview.empty()) {
                pending_space = true;
            }
            continue;
        }

        if (os::IsHighSurrogateChar(ch)) {
            if (i + 1 >= full_text.size() || !IsLowSurrogateCharLocal(full_text[i + 1])) {
                continue;
            }
            const size_t needed = (pending_space ? 1U : 0U) + 2U;
            if (preview.size() + needed > max_chars) {
                break;
            }
            if (pending_space) {
                preview.push_back(L' ');
                pending_space = false;
            }
            preview.push_back(ch);
            preview.push_back(full_text[++i]);
            continue;
        }

        if (IsLowSurrogateCharLocal(ch)) {
            continue;
        }

        const size_t needed = (pending_space ? 1U : 0U) + 1U;
        if (preview.size() + needed > max_chars) {
            break;
        }
        if (pending_space) {
            preview.push_back(L' ');
            pending_space = false;
        }
        preview.push_back(ch);
    }

    return preview;
}

std::wstring StorageManager::MakeTabularPreviewText(
    std::wstring_view tabular_text,
    size_t max_rows,
    size_t max_chars_per_row) {
    if (tabular_text.empty() || max_rows == 0 || max_chars_per_row == 0) {
        return {};
    }

    std::wstring out;
    size_t row_count = 0;
    size_t pos = 0;
    while (pos < tabular_text.size() && row_count < max_rows) {
        size_t nl = tabular_text.find_first_of(L"\r\n", pos);
        const std::wstring_view raw_line = (nl == std::wstring_view::npos)
            ? tabular_text.substr(pos)
            : tabular_text.substr(pos, nl - pos);
        if (nl == std::wstring_view::npos) {
            pos = tabular_text.size();
        } else {
            pos = nl + 1;
            if (tabular_text[nl] == L'\r' && pos < tabular_text.size() && tabular_text[pos] == L'\n') {
                ++pos;
            }
        }

        std::wstring clean_line = MakePreviewText(raw_line, max_chars_per_row);
        if (clean_line.empty()) {
            continue;
        }
        if (row_count > 0) {
            out.push_back(L'\n');
        }
        out.append(clean_line);
        ++row_count;
    }
    return out;
}

void StorageManager::Initialize(
    const std::filesystem::path& state_dir,
    uint32_t max_history_items,
    size_t max_asset_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    clips_dir_ = state_dir / L"clip_data";
    pinned_index_path_ = clips_dir_ / L"pinned_index.dat";
    max_history_items_ = max_history_items;
    max_asset_bytes_ = max_asset_bytes;

    std::error_code ec;
    std::filesystem::create_directories(clips_dir_, ec);

    // Unpinned History is strictly session-only; pinned items also populate history_items_.
    history_items_.clear();
    history_id_to_index_.clear();
    LoadPinnedIndexLocked();
    CleanupOrphanFilesLocked();
    initialized_ = true;
}

void StorageManager::ScheduleInitialLoad() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ && !clips_dir_.empty()) {
        LoadPinnedIndexLocked();
        CleanupOrphanFilesLocked();
        initialized_ = true;
    }
}

void StorageManager::Shutdown() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_) {
            return;
        }
    }

    (void)ClearAll(Tab::History);

    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        SavePinnedIndexLocked();
        CleanupOrphanFilesLocked();
        history_items_.clear();
        history_id_to_index_.clear();
        pinned_items_.clear();
        pinned_id_to_index_.clear();
        initialized_ = false;
    }
}

void StorageManager::SetMaxHistoryItems(uint32_t max_items) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (max_history_items_ != max_items) {
        max_history_items_ = max_items;
        if (initialized_ && max_history_items_ > 0) {
            EnforceCapacityLocked();
        }
    }
}

std::filesystem::path StorageManager::GetClipsDir() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clips_dir_;
}

std::filesystem::path StorageManager::GetPinnedIndexPath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pinned_index_path_;
}

std::wstring StorageManager::GetSafeFullPath(const std::wstring& rel_file_name) const {
    if (!IsSafeChildName(rel_file_name)) {
        return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return (clips_dir_ / rel_file_name).wstring();
}

ClipItems StorageManager::GetHistorySnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return history_items_;
}

ClipItems StorageManager::GetPinnedSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pinned_items_;
}

ClipItems StorageManager::FilterItems(Tab tab) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return (tab == Tab::Pinned) ? pinned_items_ : history_items_;
}

std::optional<ClipItem> StorageManager::FindItemById(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = history_id_to_index_.find(id); it != history_id_to_index_.end()) {
        if (it->second < history_items_.size()) {
            return history_items_[it->second];
        }
    }
    if (auto it = pinned_id_to_index_.find(id); it != pinned_id_to_index_.end()) {
        if (it->second < pinned_items_.size()) {
            return pinned_items_[it->second];
        }
    }
    return std::nullopt;
}

void StorageManager::RebuildHistoryIndexLocked() {
    history_id_to_index_.clear();
    if (history_items_.empty()) {
        history_id_to_index_.rehash(0);
        return;
    }
    history_id_to_index_.reserve(history_items_.size());
    for (size_t i = 0; i < history_items_.size(); ++i) {
        history_id_to_index_[history_items_[i].id] = i;
    }
}

void StorageManager::RebuildPinnedIndexLocked() {
    pinned_id_to_index_.clear();
    if (pinned_items_.empty()) {
        pinned_id_to_index_.rehash(0);
        return;
    }
    pinned_id_to_index_.reserve(pinned_items_.size());
    for (size_t i = 0; i < pinned_items_.size(); ++i) {
        pinned_id_to_index_[pinned_items_[i].id] = i;
    }
}

void StorageManager::SavePinnedIndex() const {
    std::lock_guard<std::mutex> lock(mutex_);
    SavePinnedIndexLocked();
}

void StorageManager::LoadPinnedIndex() {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadPinnedIndexLocked();
}

void StorageManager::LoadPinnedIndexLocked() {
    pinned_items_.clear();
    pinned_id_to_index_.clear();
    history_items_.clear();
    history_id_to_index_.clear();
    next_id_ = 1;

    std::vector<uint8_t> buf;
    if (!ReadBinaryFileCapped(pinned_index_path_, buf, 64ULL * 1024ULL * 1024ULL) || buf.size() < 20) {
        return;
    }

    const uint8_t* cur = buf.data();
    const uint8_t* end = buf.data() + buf.size();

    uint32_t magic = 0;
    uint32_t version = 0;
    uint64_t saved_next_id = 1;
    uint32_t pinned_count = 0;

    if (!ReadPod(cur, end, magic) || magic != kPinnedIndexMagic) {
        return;
    }
    if (!ReadPod(cur, end, version) ||
        (version != kPinnedIndexVersionV1 && version != kPinnedIndexVersion)) {
        return;
    }
    if (!ReadPod(cur, end, saved_next_id) || !ReadPod(cur, end, pinned_count) || pinned_count > 5000) {
        return;
    }

    uint64_t max_seen_id = 0;
    std::unordered_set<uint64_t> seen_ids;

    for (uint32_t i = 0; i < pinned_count; ++i) {
        ClipItem item{};
        uint8_t type_raw = 0;

        if (!ReadPod(cur, end, item.id) ||
            !ReadPod(cur, end, type_raw) ||
            !ReadPod(cur, end, item.contentHash) ||
            !ReadPod(cur, end, item.timestamp) ||
            !ReadPod(cur, end, item.imageWidth) ||
            !ReadPod(cur, end, item.imageHeight) ||
            !ReadWString(cur, end, item.previewText, 4096) ||
            !ReadWString(cur, end, item.textFileName, 512) ||
            !ReadWString(cur, end, item.htmlFileName, 512) ||
            !ReadWString(cur, end, item.rtfFileName, 512) ||
            !ReadWString(cur, end, item.imageFileName, 512) ||
            !ReadWString(cur, end, item.assetDirName, 512) ||
            !ReadPod(cur, end, item.charCount)) {
            break;
        }

        uint32_t file_count = 0;
        if (!ReadPod(cur, end, file_count) || file_count > 4096) {
            break;
        }
        item.filePaths.reserve(file_count);
        bool ok_files = true;
        for (uint32_t f = 0; f < file_count; ++f) {
            std::wstring fp;
            if (!ReadWString(cur, end, fp, 4096)) {
                ok_files = false;
                break;
            }
            if (!fp.empty()) {
                item.filePaths.push_back(std::move(fp));
            }
        }
        if (!ok_files) {
            break;
        }

        if (version >= kPinnedIndexVersion) {
            uint8_t flags_raw = 0;
            if (!ReadPod(cur, end, flags_raw)) {
                break;
            }
            item.imageFirst = (flags_raw & 0x01U) != 0;
            item.isTabularPreview = (flags_raw & 0x02U) != 0;
        }

        if (type_raw > static_cast<uint8_t>(ClipItemType::Files)) {
            continue;
        }
        item.type = static_cast<ClipItemType>(type_raw);

        if (item.id == 0 || seen_ids.contains(item.id)) {
            continue;
        }
        if (!item.textFileName.empty() && !IsSafeChildName(item.textFileName)) continue;
        if (!item.htmlFileName.empty() && !IsSafeChildName(item.htmlFileName)) continue;
        if (!item.rtfFileName.empty() && !IsSafeChildName(item.rtfFileName)) continue;
        if (!item.imageFileName.empty() && !IsSafeChildName(item.imageFileName)) continue;
        if (!item.assetDirName.empty() && !IsSafeChildName(item.assetDirName)) continue;

        std::error_code ec;
        if (item.type == ClipItemType::Image) {
            item.previewText.clear();
            if (item.imageFileName.empty() ||
                !std::filesystem::exists(clips_dir_ / item.imageFileName, ec)) {
                continue;
            }
            const std::wstring candidate_thumb = L"thumb_" + std::to_wstring(item.id) + L".png";
            if (std::filesystem::exists(clips_dir_ / candidate_thumb, ec)) {
                item.thumbFileName = candidate_thumb;
            }
        } else if (item.type == ClipItemType::Files) {
            if (item.filePaths.empty()) {
                continue;
            }
            if (item.previewText.empty()) {
                item.previewText = BuildFilesPreviewText(item.filePaths);
            }
        } else {
            const bool has_txt =
                !item.textFileName.empty() && std::filesystem::exists(clips_dir_ / item.textFileName, ec);
            const bool has_html =
                !item.htmlFileName.empty() && std::filesystem::exists(clips_dir_ / item.htmlFileName, ec);
            const bool has_rtf =
                !item.rtfFileName.empty() && std::filesystem::exists(clips_dir_ / item.rtfFileName, ec);
            if (!has_txt && !has_html && !has_rtf) {
                continue;
            }
            if (!item.imageFileName.empty() &&
                !std::filesystem::exists(clips_dir_ / item.imageFileName, ec)) {
                item.imageFileName.clear();
            }
            if (!item.previewText.empty()) {
                item.previewText = item.isTabularPreview
                    ? MakeTabularPreviewText(item.previewText)
                    : MakePreviewText(item.previewText, kMaxPreviewChars);
                if (item.isTabularPreview && item.previewText.find(L'\n') == std::wstring::npos) {
                    item.isTabularPreview = false;
                }
            }
            if (item.previewText.empty() && item.imageFileName.empty()) {
                continue;
            }
        }

        item.isPinned = true;
        item.clipboardSeqNum = 0;

        seen_ids.insert(item.id);
        max_seen_id = (std::max)(max_seen_id, item.id);
        pinned_items_.push_back(std::move(item));
    }

    history_items_ = pinned_items_;
    std::stable_sort(
        history_items_.begin(),
        history_items_.end(),
        [](const ClipItem& a, const ClipItem& b) {
            return a.timestamp > b.timestamp;
        });

    RebuildPinnedIndexLocked();
    RebuildHistoryIndexLocked();
    next_id_ = (std::max)(saved_next_id, max_seen_id + 1);
}

void StorageManager::SavePinnedIndexLocked() const {
    if (pinned_index_path_.empty()) {
        return;
    }

    std::vector<uint8_t> buf;
    buf.reserve(256 + pinned_items_.size() * 256);

    AppendPod(buf, kPinnedIndexMagic);
    AppendPod(buf, kPinnedIndexVersion);
    AppendPod(buf, next_id_);
    AppendPod(buf, static_cast<uint32_t>(pinned_items_.size()));

    for (const auto& item : pinned_items_) {
        AppendPod(buf, item.id);
        AppendPod(buf, static_cast<uint8_t>(item.type));
        AppendPod(buf, item.contentHash);
        AppendPod(buf, item.timestamp);
        AppendPod(buf, item.imageWidth);
        AppendPod(buf, item.imageHeight);
        AppendWString(buf, item.previewText);
        AppendWString(buf, item.textFileName);
        AppendWString(buf, item.htmlFileName);
        AppendWString(buf, item.rtfFileName);
        AppendWString(buf, item.imageFileName);
        AppendWString(buf, item.assetDirName);
        AppendPod(buf, item.charCount);
        AppendPod(buf, static_cast<uint32_t>(item.filePaths.size()));
        for (const auto& fp : item.filePaths) {
            AppendWString(buf, fp);
        }
        const uint8_t flags_raw =
            (item.imageFirst ? 0x01U : 0x00U) |
            (item.isTabularPreview ? 0x02U : 0x00U);
        AppendPod(buf, flags_raw);
    }

    (void)WriteBinaryFileAtomicLocal(pinned_index_path_, buf.data(), buf.size());
}

void StorageManager::DeleteItemFilesIfUnreferencedLocked(const ClipItem& item) const noexcept {
    if (clips_dir_.empty()) {
        return;
    }

    auto is_referenced = [&](const std::wstring& name) -> bool {
        if (name.empty()) return false;
        const std::wstring target_lower = ToLowerWide(name);
        auto check_list = [&](const ClipItems& list) -> bool {
            for (const auto& other : list) {
                if (!other.textFileName.empty() && ToLowerWide(other.textFileName) == target_lower) return true;
                if (!other.htmlFileName.empty() && ToLowerWide(other.htmlFileName) == target_lower) return true;
                if (!other.rtfFileName.empty() && ToLowerWide(other.rtfFileName) == target_lower) return true;
                if (!other.imageFileName.empty() && ToLowerWide(other.imageFileName) == target_lower) return true;
                if (!other.thumbFileName.empty() && ToLowerWide(other.thumbFileName) == target_lower) return true;
                if (!other.assetDirName.empty() && ToLowerWide(other.assetDirName) == target_lower) return true;
            }
            return false;
        };
        return check_list(history_items_) || check_list(pinned_items_);
    };

    if (!item.textFileName.empty() && IsSafeChildName(item.textFileName) && !is_referenced(item.textFileName)) {
        RemoveFileQuietLocal(clips_dir_ / item.textFileName);
    }
    if (!item.htmlFileName.empty() && IsSafeChildName(item.htmlFileName) && !is_referenced(item.htmlFileName)) {
        RemoveFileQuietLocal(clips_dir_ / item.htmlFileName);
    }
    if (!item.rtfFileName.empty() && IsSafeChildName(item.rtfFileName) && !is_referenced(item.rtfFileName)) {
        RemoveFileQuietLocal(clips_dir_ / item.rtfFileName);
    }
    if (!item.imageFileName.empty() && IsSafeChildName(item.imageFileName) && !is_referenced(item.imageFileName)) {
        RemoveFileQuietLocal(clips_dir_ / item.imageFileName);
    }
    if (!item.thumbFileName.empty() && IsSafeChildName(item.thumbFileName) && !is_referenced(item.thumbFileName)) {
        RemoveFileQuietLocal(clips_dir_ / item.thumbFileName);
    }
    if (!item.assetDirName.empty() && IsSafeChildName(item.assetDirName) && !is_referenced(item.assetDirName)) {
        RemoveDirRecursiveQuietLocal(clips_dir_ / item.assetDirName);
    }
}

void StorageManager::EnforceCapacityLocked() {
    if (max_history_items_ == 0 || history_items_.size() <= max_history_items_) {
        return;
    }

    while (history_items_.size() > max_history_items_) {
        // Prefer evicting the oldest unpinned item first, just like LiteClip-main
        auto revIt = std::find_if(history_items_.rbegin(), history_items_.rend(), [](const ClipItem& it) {
            return !it.isPinned;
        });
        if (revIt == history_items_.rend()) {
            break;
        }
        auto forwardIt = std::prev(revIt.base());
        ClipItem evicted = std::move(*forwardIt);
        history_items_.erase(forwardIt);
        DeleteItemFilesIfUnreferencedLocked(evicted);
    }

    RebuildHistoryIndexLocked();
}

void StorageManager::CleanupOrphanFiles() {
    std::lock_guard<std::mutex> lock(mutex_);
    CleanupOrphanFilesLocked();
}

void StorageManager::CleanupOrphanFilesLocked() const noexcept {
    if (clips_dir_.empty()) {
        return;
    }

    std::unordered_set<std::wstring> referenced_lower;
    referenced_lower.insert(L"pinned_index.dat");

    auto mark_ref = [&](const std::wstring& rel_name) {
        if (!rel_name.empty()) {
            referenced_lower.insert(ToLowerWide(rel_name));
        }
    };

    for (const auto& item : pinned_items_) {
        mark_ref(item.textFileName);
        mark_ref(item.htmlFileName);
        mark_ref(item.rtfFileName);
        mark_ref(item.imageFileName);
        mark_ref(item.thumbFileName);
        mark_ref(item.assetDirName);
    }
    for (const auto& item : history_items_) {
        mark_ref(item.textFileName);
        mark_ref(item.htmlFileName);
        mark_ref(item.rtfFileName);
        mark_ref(item.imageFileName);
        mark_ref(item.thumbFileName);
        mark_ref(item.assetDirName);
    }

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(clips_dir_, ec)) {
        std::wstring lower = ToLowerWide(entry.path().filename().wstring());
        if (lower.ends_with(L".tmp") || !referenced_lower.contains(lower)) {
            if (entry.is_directory(ec)) {
                RemoveDirRecursiveQuietLocal(entry.path());
            } else {
                RemoveFileQuietLocal(entry.path());
            }
        }
    }
}

void StorageManager::CleanupUnpinnedFilesLocked() const noexcept {
    CleanupOrphanFilesLocked();
}

std::wstring StorageManager::GenerateScreenshotFileNameLocked() const {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    const wchar_t* prefix = ClipI18n::Get().screenshotPrefix;
    wchar_t base_name[96]{};
    swprintf_s(
        base_name,
        L"%s%04u%02u%02u_%02u%02u%02u",
        prefix,
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond);

    std::wstring candidate = std::wstring(base_name) + L".png";
    std::error_code ec;
    if (!std::filesystem::exists(clips_dir_ / candidate, ec)) {
        return candidate;
    }

    for (uint32_t suffix = 1; suffix < 10000; ++suffix) {
        candidate = std::wstring(base_name) + L"_" + std::to_wstring(suffix) + L".png";
        if (!std::filesystem::exists(clips_dir_ / candidate, ec)) {
            return candidate;
        }
    }
    return std::wstring(base_name) + L"_" + std::to_wstring(::GetTickCount64()) + L".png";
}

bool StorageManager::AddCapturedPayload(const RawClipboardPayload& payload) {
    if (payload.kind == ClipPayloadKind::Empty || payload.content_hash == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return false;
    }

    const int64_t now_ms = NowEpochMs();
    std::wstring candidate_preview;
    bool candidate_is_tabular = false;
    if (payload.kind == ClipPayloadKind::PlainText || payload.kind == ClipPayloadKind::RichText) {
        candidate_is_tabular = BuildTextPreviewFromPayload(payload, candidate_preview);
    }
    constexpr size_t kLargeTextThresholdBytes = 2ULL * 1024ULL * 1024ULL;
    const size_t candidate_text_bytes = payload.plain_text.size() * sizeof(wchar_t);

    auto isSameContent = [&](const ClipItem& existing) -> bool {
        if (existing.contentHash != payload.content_hash) {
            return false;
        }
        if (payload.kind == ClipPayloadKind::Files) {
            return existing.type == ClipItemType::Files && existing.filePaths == payload.file_paths;
        }
        if (payload.kind == ClipPayloadKind::Image) {
            if (existing.type != ClipItemType::Image ||
                existing.imageWidth != payload.img_width ||
                existing.imageHeight != payload.img_height ||
                existing.htmlFileName.empty() != payload.html_bytes.empty() ||
                existing.rtfFileName.empty() != payload.rtf_bytes.empty() ||
                existing.imageFileName.empty()) {
                return false;
            }
            return FileEqualsBytes(
                clips_dir_ / existing.imageFileName,
                payload.png_bytes.data(),
                payload.png_bytes.size());
        }
        if (existing.type == ClipItemType::Image || existing.type == ClipItemType::Files) {
            return false;
        }
        if (existing.charCount != static_cast<uint32_t>(payload.plain_text.size()) ||
            existing.htmlFileName.empty() != payload.html_bytes.empty() ||
            existing.rtfFileName.empty() != payload.rtf_bytes.empty()) {
            return false;
        }
        if (candidate_text_bytes > kLargeTextThresholdBytes) {
            if (existing.textFileName.empty()) {
                return false;
            }
            return FileEqualsBytes(
                clips_dir_ / existing.textFileName,
                payload.plain_text.data(),
                candidate_text_bytes);
        }
        return existing.isTabularPreview == candidate_is_tabular &&
               existing.previewText == candidate_preview;
    };

    // 1. Deduplication in session history: if top item already matches, update timestamp & sequence number and return false
    if (!history_items_.empty()) {
        if (isSameContent(history_items_.front())) {
            history_items_.front().timestamp = now_ms;
            history_items_.front().clipboardSeqNum = payload.clipboard_seq_num;
            if (history_items_.front().isPinned) {
                if (auto pit = pinned_id_to_index_.find(history_items_.front().id);
                    pit != pinned_id_to_index_.end() && pit->second < pinned_items_.size()) {
                    pinned_items_[pit->second].timestamp = now_ms;
                    pinned_items_[pit->second].clipboardSeqNum = payload.clipboard_seq_num;
                }
            }
            return false;
        }

        for (size_t i = 1; i < history_items_.size(); ++i) {
            if (isSameContent(history_items_[i])) {
                ClipItem existing = std::move(history_items_[i]);
                existing.timestamp = now_ms;
                existing.clipboardSeqNum = payload.clipboard_seq_num;

                if (existing.isPinned) {
                    if (auto pit = pinned_id_to_index_.find(existing.id);
                        pit != pinned_id_to_index_.end() && pit->second < pinned_items_.size()) {
                        pinned_items_[pit->second].timestamp = now_ms;
                        pinned_items_[pit->second].clipboardSeqNum = payload.clipboard_seq_num;
                    }
                }

                history_items_.erase(history_items_.begin() + static_cast<std::ptrdiff_t>(i));
                history_items_.push_front(std::move(existing));
                RebuildHistoryIndexLocked();
                return true;
            }
        }
    }

    // Check if an identical item already exists in pinned_items_ from a previous session
    for (size_t i = 0; i < pinned_items_.size(); ++i) {
        if (isSameContent(pinned_items_[i])) {
            pinned_items_[i].timestamp = now_ms;
            pinned_items_[i].clipboardSeqNum = payload.clipboard_seq_num;
            ClipItem copy_for_hist = pinned_items_[i];
            copy_for_hist.isPinned = true;
            history_items_.push_front(std::move(copy_for_hist));
            RebuildHistoryIndexLocked();
            EnforceCapacityLocked();
            return true;
        }
    }

    // 2. Write new item payload files into clip_data (session-only until pinned)
    const uint64_t id = next_id_++;
    ClipItem item{};
    item.id = id;
    item.contentHash = payload.content_hash;
    item.timestamp = now_ms;
    item.clipboardSeqNum = payload.clipboard_seq_num;
    item.isPinned = false;

    if (payload.kind == ClipPayloadKind::Files) {
        if (payload.file_paths.empty()) {
            return false;
        }
        item.type = ClipItemType::Files;
        item.filePaths = payload.file_paths;
        item.previewText = BuildFilesPreviewText(payload.file_paths);
        item.charCount = static_cast<uint32_t>(payload.file_paths.size());
    } else if (payload.kind == ClipPayloadKind::Image) {
        if (payload.png_bytes.empty()) {
            return false;
        }
        item.type = ClipItemType::Image;
        item.imageWidth = payload.img_width;
        item.imageHeight = payload.img_height;
        item.previewText.clear();
        item.imageFileName = GenerateScreenshotFileNameLocked();

        if (!WriteBinaryFileAtomicLocal(
                clips_dir_ / item.imageFileName,
                payload.png_bytes.data(),
                payload.png_bytes.size())) {
            return false;
        }

        if (!payload.thumb_png_bytes.empty()) {
            const std::wstring thumb_name = L"thumb_" + std::to_wstring(id) + L".png";
            if (WriteBinaryFileAtomicLocal(
                    clips_dir_ / thumb_name,
                    payload.thumb_png_bytes.data(),
                    payload.thumb_png_bytes.size())) {
                item.thumbFileName = thumb_name;
            }
        }

        std::vector<uint8_t> html_copy = payload.html_bytes;
        if (!html_copy.empty() && !payload.html_local_asset_files.empty()) {
            const std::wstring asset_dir = L"assets_" + std::to_wstring(id);
            if (HtmlFormatProcessor::PersistHtmlAssetsAndRewriteUris(
                    html_copy,
                    payload.html_local_asset_files,
                    clips_dir_ / asset_dir,
                    max_asset_bytes_)) {
                item.assetDirName = asset_dir;
            }
        }
        if (!html_copy.empty()) {
            const std::wstring html_name = L"html_" + std::to_wstring(id) + L".bin";
            if (WriteBinaryFileAtomicLocal(clips_dir_ / html_name, html_copy.data(), html_copy.size())) {
                item.htmlFileName = html_name;
            }
        }
        if (!payload.rtf_bytes.empty()) {
            const std::wstring rtf_name = L"rtf_" + std::to_wstring(id) + L".bin";
            if (WriteBinaryFileAtomicLocal(
                    clips_dir_ / rtf_name, payload.rtf_bytes.data(), payload.rtf_bytes.size())) {
                item.rtfFileName = rtf_name;
            }
        }
    } else if (payload.kind == ClipPayloadKind::PlainText || payload.kind == ClipPayloadKind::RichText) {
        if (payload.plain_text.empty() && payload.html_bytes.empty() && payload.rtf_bytes.empty()) {
            return false;
        }

        item.previewText = candidate_preview;
        item.isTabularPreview = candidate_is_tabular;
        item.charCount = static_cast<uint32_t>(payload.plain_text.size());

        if (!payload.plain_text.empty()) {
            const std::wstring txt_name = L"txt_" + std::to_wstring(id) + L".bin";
            if (!WriteUtf16LeFileAtomicLocal(clips_dir_ / txt_name, payload.plain_text)) {
                return false;
            }
            item.textFileName = txt_name;
        }

        std::vector<uint8_t> html_copy = payload.html_bytes;
        if (!html_copy.empty() && !payload.html_local_asset_files.empty()) {
            const std::wstring asset_dir = L"assets_" + std::to_wstring(id);
            if (HtmlFormatProcessor::PersistHtmlAssetsAndRewriteUris(
                    html_copy,
                    payload.html_local_asset_files,
                    clips_dir_ / asset_dir,
                    max_asset_bytes_)) {
                item.assetDirName = asset_dir;
            }
        }

        if (!html_copy.empty()) {
            const std::wstring html_name = L"html_" + std::to_wstring(id) + L".bin";
            if (WriteBinaryFileAtomicLocal(clips_dir_ / html_name, html_copy.data(), html_copy.size())) {
                item.htmlFileName = html_name;
            }
        }

        if (!payload.rtf_bytes.empty()) {
            const std::wstring rtf_name = L"rtf_" + std::to_wstring(id) + L".bin";
            if (WriteBinaryFileAtomicLocal(
                    clips_dir_ / rtf_name, payload.rtf_bytes.data(), payload.rtf_bytes.size())) {
                item.rtfFileName = rtf_name;
            }
        }

        if (!payload.png_bytes.empty() && !item.previewText.empty()) {
            const std::wstring thumb_name = L"thumb_" + std::to_wstring(id) + L".png";
            if (WriteBinaryFileAtomicLocal(
                    clips_dir_ / thumb_name, payload.png_bytes.data(), payload.png_bytes.size())) {
                item.imageFileName = thumb_name;
                item.imageWidth = payload.img_width;
                item.imageHeight = payload.img_height;
                item.imageFirst = payload.image_before_text;
            }
        }

        item.type = (!item.htmlFileName.empty() || !item.rtfFileName.empty())
            ? ClipItemType::RichText
            : ClipItemType::PlainText;

        if ((item.textFileName.empty() && item.htmlFileName.empty() && item.rtfFileName.empty()) ||
            (item.previewText.empty() && item.imageFileName.empty())) {
            DeleteItemFilesIfUnreferencedLocked(item);
            return false;
        }
    } else {
        return false;
    }

    history_items_.push_front(std::move(item));
    RebuildHistoryIndexLocked();
    EnforceCapacityLocked();
    return true;
}

bool StorageManager::LoadItemPayload(
    uint64_t id,
    RawClipboardPayload& out_payload,
    bool plain_text_only) const {
    out_payload = RawClipboardPayload{};

    ClipItem item_copy{};
    std::filesystem::path base_dir;
    size_t max_bytes = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = history_id_to_index_.find(id);
        if (it != history_id_to_index_.end() && it->second < history_items_.size()) {
            item_copy = history_items_[it->second];
        } else {
            auto pit = pinned_id_to_index_.find(id);
            if (pit == pinned_id_to_index_.end() || pit->second >= pinned_items_.size()) {
                return false;
            }
            item_copy = pinned_items_[pit->second];
        }
        base_dir = clips_dir_;
        max_bytes = (std::max<size_t>)(max_asset_bytes_, 64ULL * 1024ULL * 1024ULL);
    }

    out_payload.content_hash = item_copy.contentHash;
    out_payload.clipboard_seq_num = item_copy.clipboardSeqNum;

    if (item_copy.type == ClipItemType::Files) {
        if (item_copy.filePaths.empty()) {
            return false;
        }
        std::wstring joined;
        for (size_t i = 0; i < item_copy.filePaths.size(); ++i) {
            if (i > 0) {
                joined.push_back(L'\n');
            }
            joined.append(item_copy.filePaths[i]);
        }
        out_payload.plain_text = std::move(joined);
        if (plain_text_only) {
            out_payload.kind = ClipPayloadKind::PlainText;
            return !out_payload.plain_text.empty();
        }
        out_payload.file_paths = std::move(item_copy.filePaths);
        out_payload.kind = ClipPayloadKind::Files;
        return true;
    }

    if (item_copy.type == ClipItemType::Image) {
        if (plain_text_only || item_copy.imageFileName.empty() ||
            !IsSafeChildName(item_copy.imageFileName)) {
            return false;
        }
        if (!ReadBinaryFileCapped(base_dir / item_copy.imageFileName, out_payload.png_bytes, max_bytes)) {
            return false;
        }
        if (!item_copy.htmlFileName.empty() && IsSafeChildName(item_copy.htmlFileName)) {
            (void)ReadBinaryFileCapped(base_dir / item_copy.htmlFileName, out_payload.html_bytes, max_bytes);
        }
        if (!item_copy.rtfFileName.empty() && IsSafeChildName(item_copy.rtfFileName)) {
            (void)ReadBinaryFileCapped(base_dir / item_copy.rtfFileName, out_payload.rtf_bytes, max_bytes);
        }
        out_payload.kind = ClipPayloadKind::Image;
        out_payload.img_width = item_copy.imageWidth;
        out_payload.img_height = item_copy.imageHeight;
        return !out_payload.png_bytes.empty();
    }

    if (!item_copy.textFileName.empty() && IsSafeChildName(item_copy.textFileName)) {
        (void)ReadUtf16LeFileCapped(base_dir / item_copy.textFileName, out_payload.plain_text, max_bytes);
    }
    if (out_payload.plain_text.empty() && !item_copy.previewText.empty()) {
        out_payload.plain_text = item_copy.previewText;
    }

    if (!plain_text_only && item_copy.type == ClipItemType::RichText) {
        if (!item_copy.htmlFileName.empty() && IsSafeChildName(item_copy.htmlFileName)) {
            (void)ReadBinaryFileCapped(base_dir / item_copy.htmlFileName, out_payload.html_bytes, max_bytes);
        }
        if (!item_copy.rtfFileName.empty() && IsSafeChildName(item_copy.rtfFileName)) {
            (void)ReadBinaryFileCapped(base_dir / item_copy.rtfFileName, out_payload.rtf_bytes, max_bytes);
        }
    }

    if (plain_text_only) {
        if (out_payload.plain_text.empty()) {
            return false;
        }
        out_payload.kind = ClipPayloadKind::PlainText;
        return true;
    }

    out_payload.kind = (!out_payload.html_bytes.empty() || !out_payload.rtf_bytes.empty())
        ? ClipPayloadKind::RichText
        : ClipPayloadKind::PlainText;

    return !out_payload.plain_text.empty() || !out_payload.html_bytes.empty() || !out_payload.rtf_bytes.empty();
}

bool StorageManager::TogglePin(uint64_t id) {
    bool cur_pinned = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pinned_id_to_index_.contains(id)) {
            cur_pinned = true;
        } else if (auto it = history_id_to_index_.find(id);
                   it != history_id_to_index_.end() && it->second < history_items_.size()) {
            cur_pinned = history_items_[it->second].isPinned;
        } else {
            return false;
        }
    }
    return SetItemPinned(id, !cur_pinned);
}

bool StorageManager::SetItemPinned(uint64_t id, bool pinned) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto hit = history_id_to_index_.find(id);
    auto pit = pinned_id_to_index_.find(id);
    if (hit == history_id_to_index_.end() && pit == pinned_id_to_index_.end()) {
        return false;
    }

    if (pinned) {
        if (pit != pinned_id_to_index_.end()) {
            if (hit != history_id_to_index_.end() && hit->second < history_items_.size()) {
                history_items_[hit->second].isPinned = true;
            }
            return true;
        }
        if (hit == history_id_to_index_.end() || hit->second >= history_items_.size()) {
            return false;
        }
        ClipItem& hist_item = history_items_[hit->second];
        hist_item.isPinned = true;
        pinned_items_.push_front(hist_item);
        RebuildPinnedIndexLocked();
    } else {
        ClipItem removed_pin_copy{};
        bool had_pinned = false;
        if (hit != history_id_to_index_.end() && hit->second < history_items_.size()) {
            history_items_[hit->second].isPinned = false;
        }
        if (pit != pinned_id_to_index_.end() && pit->second < pinned_items_.size()) {
            removed_pin_copy = pinned_items_[pit->second];
            had_pinned = true;
            pinned_items_.erase(pinned_items_.begin() + static_cast<std::ptrdiff_t>(pit->second));
            pinned_items_.shrink_to_fit();
            RebuildPinnedIndexLocked();
        }
        // Never delete a pinned item's disk files when unpinning!
        // Ensure it remains in session history as an unpinned item.
        if (had_pinned && hit == history_id_to_index_.end()) {
            removed_pin_copy.isPinned = false;
            const auto insert_pos = std::find_if(
                history_items_.begin(),
                history_items_.end(),
                [ts = removed_pin_copy.timestamp](const ClipItem& existing) {
                    return existing.timestamp < ts;
                });
            history_items_.insert(insert_pos, std::move(removed_pin_copy));
            RebuildHistoryIndexLocked();
        }
    }

    SavePinnedIndexLocked();
    return true;
}

bool StorageManager::MoveItem(Tab tab, uint64_t id, size_t target_index) {
    if (tab == Tab::Pinned) {
        return MovePinnedItem(id, target_index);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (history_items_.size() < 2) {
        return false;
    }
    auto hit = history_id_to_index_.find(id);
    if (hit == history_id_to_index_.end() || hit->second >= history_items_.size()) {
        return false;
    }

    const size_t from_index = hit->second;
    const size_t clamped_target = (std::min)(target_index, history_items_.size() - 1);
    if (from_index == clamped_target) {
        return false;
    }

    ClipItem moving = std::move(history_items_[from_index]);
    history_items_.erase(history_items_.begin() + static_cast<std::ptrdiff_t>(from_index));
    history_items_.insert(
        history_items_.begin() + static_cast<std::ptrdiff_t>(clamped_target),
        std::move(moving));

    RebuildHistoryIndexLocked();
    return true;
}

bool StorageManager::MovePinnedItem(uint64_t id, size_t target_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pinned_items_.size() < 2) {
        return false;
    }

    auto pit = pinned_id_to_index_.find(id);
    if (pit == pinned_id_to_index_.end() || pit->second >= pinned_items_.size()) {
        return false;
    }

    const size_t from_index = pit->second;
    const size_t clamped_target = (std::min)(target_index, pinned_items_.size() - 1);
    if (from_index == clamped_target) {
        return false;
    }

    ClipItem moving = std::move(pinned_items_[from_index]);
    pinned_items_.erase(pinned_items_.begin() + static_cast<std::ptrdiff_t>(from_index));
    pinned_items_.insert(
        pinned_items_.begin() + static_cast<std::ptrdiff_t>(clamped_target),
        std::move(moving));

    RebuildPinnedIndexLocked();
    SavePinnedIndexLocked();
    return true;
}

void StorageManager::UpdateItemSeqNum(uint64_t id, DWORD new_seq_num) noexcept {
    if (id == 0 || new_seq_num == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto hit = history_id_to_index_.find(id);
        hit != history_id_to_index_.end() && hit->second < history_items_.size()) {
        history_items_[hit->second].clipboardSeqNum = new_seq_num;
    }
    if (auto pit = pinned_id_to_index_.find(id);
        pit != pinned_id_to_index_.end() && pit->second < pinned_items_.size()) {
        pinned_items_[pit->second].clipboardSeqNum = new_seq_num;
    }
}

bool StorageManager::DeleteItem(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto hit = history_id_to_index_.find(id);
    auto pit = pinned_id_to_index_.find(id);
    if (hit == history_id_to_index_.end() && pit == pinned_id_to_index_.end()) {
        return false;
    }

    ClipItem victim{};
    bool got_victim = false;
    bool pinned_changed = false;

    if (hit != history_id_to_index_.end() && hit->second < history_items_.size()) {
        victim = history_items_[hit->second];
        got_victim = true;
        history_items_.erase(history_items_.begin() + static_cast<std::ptrdiff_t>(hit->second));
        history_items_.shrink_to_fit();
        RebuildHistoryIndexLocked();
    }

    if (pit != pinned_id_to_index_.end() && pit->second < pinned_items_.size()) {
        if (!got_victim) {
            victim = pinned_items_[pit->second];
            got_victim = true;
        }
        pinned_items_.erase(pinned_items_.begin() + static_cast<std::ptrdiff_t>(pit->second));
        pinned_items_.shrink_to_fit();
        RebuildPinnedIndexLocked();
        pinned_changed = true;
    }

    if (got_victim) {
        DeleteItemFilesIfUnreferencedLocked(victim);
    }

    if (pinned_changed) {
        SavePinnedIndexLocked();
    }
    return true;
}

bool StorageManager::ClearUnpinnedHistory() {
    return ClearAll(Tab::History);
}

bool StorageManager::ClearAll(Tab tab) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tab == Tab::Pinned) {
        ClipItems old_pinned = std::move(pinned_items_);
        pinned_items_.clear();
        pinned_items_.shrink_to_fit();
        pinned_id_to_index_.clear();
        pinned_id_to_index_.rehash(0);

        std::unordered_set<uint64_t> old_pinned_ids;
        old_pinned_ids.reserve(old_pinned.size());
        for (const auto& item : old_pinned) {
            old_pinned_ids.insert(item.id);
        }

        ClipItems kept_unpinned;
        std::vector<ClipItem> removed_pinned_from_history;
        for (auto& item : history_items_) {
            if (item.isPinned || old_pinned_ids.contains(item.id)) {
                removed_pinned_from_history.push_back(std::move(item));
            } else {
                kept_unpinned.push_back(std::move(item));
            }
        }

        history_items_ = std::move(kept_unpinned);
        history_items_.shrink_to_fit();
        RebuildHistoryIndexLocked();

        for (const auto& item : old_pinned) {
            DeleteItemFilesIfUnreferencedLocked(item);
        }
        for (const auto& item : removed_pinned_from_history) {
            DeleteItemFilesIfUnreferencedLocked(item);
        }

        SavePinnedIndexLocked();
        return true;
    }

    // Tab::History: Delete disk files for all !item.isPinned items in history_items_,
    // retain all item.isPinned items in history_items_, rebuild indices, and always return true.
    ClipItems kept_pinned;
    std::vector<ClipItem> removed_unpinned;
    for (auto& item : history_items_) {
        if (item.isPinned) {
            kept_pinned.push_back(std::move(item));
        } else {
            removed_unpinned.push_back(std::move(item));
        }
    }

    history_items_ = std::move(kept_pinned);
    history_items_.shrink_to_fit();
    RebuildHistoryIndexLocked();

    for (const auto& item : removed_unpinned) {
        DeleteItemFilesIfUnreferencedLocked(item);
    }
    return true;
}

} // namespace liteshell::plugins::clipboard
