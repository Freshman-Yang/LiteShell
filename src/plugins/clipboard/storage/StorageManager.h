#pragma once

#include "os/pch.h"
#include "plugins/clipboard/clipboard/HtmlFormatProcessor.h"
#include "plugins/clipboard/ui/ThemeAndLayout.h"
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace liteshell::plugins::clipboard {

class StorageManager {
public:
    static constexpr size_t kMaxPreviewChars = 200;

    StorageManager() = default;
    ~StorageManager() noexcept {
        Shutdown();
    }

    StorageManager(const StorageManager&) = delete;
    StorageManager& operator=(const StorageManager&) = delete;

    void Initialize(
        const std::filesystem::path& state_dir,
        uint32_t max_history_items = 0,
        size_t max_asset_bytes = 32ULL * 1024ULL * 1024ULL);

    void ScheduleInitialLoad();

    void Shutdown() noexcept;

    void CleanupOrphanFiles();

    void SetMaxHistoryItems(uint32_t max_items);
    [[nodiscard]] uint32_t GetMaxHistoryItems() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return max_history_items_;
    }

    void SetMaxAssetBytes(size_t max_asset_bytes) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        max_asset_bytes_ = max_asset_bytes;
    }

    [[nodiscard]] std::filesystem::path GetClipsDir() const;
    [[nodiscard]] std::filesystem::path GetPinnedIndexPath() const;
    [[nodiscard]] std::wstring GetSafeFullPath(const std::wstring& rel_file_name) const;

    // Snapshots for UI thread rendering & layout
    [[nodiscard]] ClipItems GetHistorySnapshot() const;
    [[nodiscard]] ClipItems GetPinnedSnapshot() const;
    [[nodiscard]] ClipItems FilterItems(Tab tab) const;
    [[nodiscard]] std::optional<ClipItem> FindItemById(uint64_t id) const;

    // Mutations (thread-safe; return true when list state changed)
    bool AddCapturedPayload(const RawClipboardPayload& payload);
    bool AddCapturedItem(const RawClipboardPayload& payload) {
        return AddCapturedPayload(payload);
    }
    bool TogglePin(uint64_t id);
    bool SetItemPinned(uint64_t id, bool pinned);
    bool MoveItem(Tab tab, uint64_t id, size_t target_index);
    bool MovePinnedItem(uint64_t id, size_t target_index);
    void UpdateItemSeqNum(uint64_t id, DWORD new_seq_num) noexcept;
    bool DeleteItem(uint64_t id);
    bool ClearAll(Tab tab);
    bool ClearUnpinnedHistory();

    // Persist / restore ONLY Pinned items to pinned_index.dat
    void SavePinnedIndex() const;
    void LoadPinnedIndex();

    // Payload restoration for Paste & OLE Drag-Drop
    [[nodiscard]] bool LoadItemPayload(
        uint64_t id,
        RawClipboardPayload& out_payload,
        bool plain_text_only = false) const;

    [[nodiscard]] static std::wstring MakePreviewText(
        std::wstring_view full_text,
        size_t max_chars = kMaxPreviewChars);

    [[nodiscard]] static std::wstring MakeTabularPreviewText(
        std::wstring_view tabular_text,
        size_t max_rows = 7,
        size_t max_chars_per_row = 80);

private:
    void LoadPinnedIndexLocked();
    void SavePinnedIndexLocked() const;
    void RebuildHistoryIndexLocked();
    void RebuildPinnedIndexLocked();
    void EnforceCapacityLocked();
    void DeleteItemFilesIfUnreferencedLocked(const ClipItem& item) const noexcept;
    void CleanupOrphanFilesLocked() const noexcept;
    void CleanupUnpinnedFilesLocked() const noexcept;
    [[nodiscard]] std::wstring GenerateScreenshotFileNameLocked() const;

    mutable std::mutex mutex_;
    bool initialized_{false};
    std::filesystem::path clips_dir_;
    std::filesystem::path pinned_index_path_;
    uint32_t max_history_items_{0};
    size_t max_asset_bytes_{32ULL * 1024ULL * 1024ULL};
    uint64_t next_id_{1};

    ClipItems history_items_; // Session-only unpinned + pinned items
    ClipItems pinned_items_;  // Persisted across sessions in pinned_index.dat
    std::unordered_map<uint64_t, size_t> history_id_to_index_;
    std::unordered_map<uint64_t, size_t> pinned_id_to_index_;
};

} // namespace liteshell::plugins::clipboard
