#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace liteshell::shell_view {

enum class CatalogAppKind : uint8_t {
    Win32 = 0,
    Uwp = 1,
};

struct CatalogAppEntry {
    std::wstring name;
    std::wstring pinyin;
    std::wstring action_path;     // Win32: .lnk/.exe path, UWP: AUMID
    std::wstring target_exe_path; // Win32: resolved .exe target, UWP: empty
    CatalogAppKind kind = CatalogAppKind::Win32;
};

// Lightweight zero-storage bridge between Launcher's SearchManager (L4) and
// Start Menu's on-demand All Apps view (L4). Holds no cached catalog entries.
class AppCatalogBridge {
public:
    using SnapshotFn = std::function<void(std::vector<CatalogAppEntry>& out_entries, bool& out_indexing)>;
    using LaunchFn = std::function<void(const CatalogAppEntry& entry, bool as_admin)>;
    using RefreshFn = std::function<void()>;
    using UpdatedCallback = std::function<void()>;

    void BindProvider(SnapshotFn snapshot_fn, LaunchFn launch_fn, RefreshFn refresh_fn = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_fn_ = std::move(snapshot_fn);
        launch_fn_ = std::move(launch_fn);
        refresh_fn_ = std::move(refresh_fn);
    }

    void UnbindProvider() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_fn_ = nullptr;
        launch_fn_ = nullptr;
        refresh_fn_ = nullptr;
    }

    bool QueryInstalledApps(std::vector<CatalogAppEntry>& out_entries, bool& out_indexing) const {
        SnapshotFn fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fn = snapshot_fn_;
        }
        if (!fn) {
            out_entries.clear();
            out_indexing = false;
            return false;
        }
        fn(out_entries, out_indexing);
        return true;
    }

    void LaunchApp(const CatalogAppEntry& entry, bool as_admin = false) const {
        LaunchFn fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fn = launch_fn_;
        }
        if (fn) {
            fn(entry, as_admin);
        }
    }

    void RequestRefresh() const {
        RefreshFn fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fn = refresh_fn_;
        }
        if (fn) {
            fn();
        }
    }

    void SetOnCatalogUpdated(UpdatedCallback cb) {
        std::lock_guard<std::mutex> lock(mutex_);
        on_updated_ = std::move(cb);
    }

    void NotifyCatalogUpdated() const {
        UpdatedCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cb = on_updated_;
        }
        if (cb) {
            cb();
        }
    }

private:
    mutable std::mutex mutex_;
    SnapshotFn snapshot_fn_;
    LaunchFn launch_fn_;
    RefreshFn refresh_fn_;
    UpdatedCallback on_updated_;
};

} // namespace liteshell::shell_view
