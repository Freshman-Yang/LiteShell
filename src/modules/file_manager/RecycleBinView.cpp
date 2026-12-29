#include "os/pch.h"
#include "modules/file_manager/RecycleBinView.h"
#include "modules/file_manager/DualTrackSearchEngine.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "common/ImeCompat.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/PowerAndSession.h"
#include "ui/controls/MessageDialogWindow.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules::file_manager {

namespace {

// Maximum sane $I metadata file size: 28-byte v2 header + 32,768 UTF-16LE WCHARs = 65,564 bytes.
// Rejects corrupted/crafted multi-MB $I files before allocation.
constexpr LONGLONG kMinDollarIFileBytes = 28;
constexpr LONGLONG kMaxDollarIFileBytes = 28 + 32768LL * static_cast<LONGLONG>(sizeof(wchar_t));

// Standard Shell Property Keys for Recycle Bin IShellFolder2::GetDetailsEx fallback
// PSGUID_DISPLACED = {9B174B33-40FF-11D2-A27E-00C04FC30871}
constexpr SHCOLUMNID kScidOriginalLocation = {
    {0x9b174b33, 0x40ff, 0x11d2, {0xa2, 0x7e, 0x00, 0xc0, 0x4f, 0xc3, 0x08, 0x71}},
    2};
constexpr SHCOLUMNID kScidDateDeleted = {
    {0x9b174b33, 0x40ff, 0x11d2, {0xa2, 0x7e, 0x00, 0xc0, 0x4f, 0xc3, 0x08, 0x71}},
    3};
// PKEY_Size = {B725F130-47EF-101A-A5F1-02608C9EEBAC}, 12
constexpr SHCOLUMNID kScidFileSize = {
    {0xb725f130, 0x47ef, 0x101a, {0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac}},
    12};
// PKEY_ItemTypeText = {B725F130-47EF-101A-A5F1-02608C9EEBAC}, 4
constexpr SHCOLUMNID kScidItemTypeText = {
    {0xb725f130, 0x47ef, 0x101a, {0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac}},
    4};

[[nodiscard]] bool IsSafeAbsoluteRestorePath(std::wstring_view raw_path) noexcept {
    if (raw_path.size() < 4) {
        return false;
    }
    const std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    const bool has_drive_root =
        (clean.size() >= 3 &&
         ((clean[0] >= L'A' && clean[0] <= L'Z') || (clean[0] >= L'a' && clean[0] <= L'z')) &&
         clean[1] == L':' && (clean[2] == L'\\' || clean[2] == L'/'));
    const bool has_unc_root = (clean.size() >= 5 && clean[0] == L'\\' && clean[1] == L'\\');
    if (!has_drive_root && !has_unc_root) {
        return false;
    }

    // Reject any ".." parent traversal segment or illegal embedded control chars
    for (wchar_t ch : clean) {
        if (ch > 0 && ch < 0x20) {
            return false;
        }
    }
    const std::filesystem::path p(clean);
    for (const auto& part : p) {
        if (part == L"..") {
            return false;
        }
    }
    return !p.filename().empty();
}

[[nodiscard]] std::wstring ExtractStrRetString(IShellFolder* folder, PCUITEMID_CHILD pidl, SHGDNF flags) {
    if (!folder || !pidl) {
        return {};
    }
    STRRET sr{};
    if (FAILED(folder->GetDisplayNameOf(pidl, flags, &sr))) {
        return {};
    }
    LPWSTR buf = nullptr;
    std::wstring result;
    if (SUCCEEDED(::StrRetToStrW(&sr, pidl, &buf)) && buf) {
        result = buf;
        ::CoTaskMemFree(buf);
    }
    return result;
}
[[nodiscard]] bool SehShellExecRecycleChildProperties(
    HWND valid_owner,
    PIDLIST_ABSOLUTE full_item_pidl) noexcept {
    if (full_item_pidl == nullptr) {
        return false;
    }
    __try {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_IDLIST | SEE_MASK_INVOKEIDLIST | SEE_MASK_ASYNCOK | SEE_MASK_FLAG_NO_UI;
        sei.hwnd = valid_owner;
        sei.lpVerb = L"properties";
        sei.lpIDList = full_item_pidl;
        sei.nShow = SW_SHOWNORMAL;
        return ::ShellExecuteExW(&sei) != FALSE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

[[nodiscard]] bool SehInvokeRecycleContextMenuVerb(
    IContextMenu* cm,
    HWND valid_owner,
    const char* verb_ansi,
    const wchar_t* verb_wide) noexcept {
    if (cm == nullptr) {
        return false;
    }
    __try {
        HMENU hmenu = ::CreatePopupMenu();
        if (hmenu == nullptr) {
            return false;
        }
        (void)cm->QueryContextMenu(hmenu, 0, 1, 0x6FFF, CMF_NORMAL);

        CMINVOKECOMMANDINFOEX cmi{};
        cmi.cbSize = sizeof(cmi);
        cmi.fMask = CMIC_MASK_UNICODE | CMIC_MASK_ASYNCOK;
        cmi.hwnd = valid_owner;
        cmi.lpVerb = verb_ansi;
        cmi.lpVerbW = verb_wide;
        cmi.nShow = SW_SHOWNORMAL;

        const HRESULT inv_hr = cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&cmi));

        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        ::DestroyMenu(hmenu);
        return SUCCEEDED(inv_hr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

[[nodiscard]] bool InvokeRecycleBinChildVerbOnSta(
    std::wstring_view data_r_path,
    const char* verb_ansi,
    const wchar_t* verb_wide,
    HWND owner_hwnd) {
    if (data_r_path.empty()) {
        return false;
    }
    const HWND valid_owner =
        (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    const std::wstring target_clean = os::FileSystemUtils::StripExtendedLengthPrefix(data_r_path);

    PIDLIST_ABSOLUTE rb_pidl = nullptr;
    if (FAILED(::SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &rb_pidl)) || !rb_pidl) {
        return false;
    }

    Microsoft::WRL::ComPtr<IShellFolder2> rb_folder;
    const HRESULT bind_hr = ::SHBindToObject(
        nullptr,
        rb_pidl,
        nullptr,
        IID_PPV_ARGS(&rb_folder));
    if (FAILED(bind_hr) || !rb_folder) {
        ::CoTaskMemFree(rb_pidl);
        return false;
    }

    Microsoft::WRL::ComPtr<IEnumIDList> enum_ids;
    if (FAILED(rb_folder->EnumObjects(
            nullptr,
            SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN,
            &enum_ids)) ||
        !enum_ids) {
        ::CoTaskMemFree(rb_pidl);
        return false;
    }

    PITEMID_CHILD matched_child = nullptr;
    for (;;) {
        PITEMID_CHILD child = nullptr;
        ULONG fetched = 0;
        if (enum_ids->Next(1, &child, &fetched) != S_OK || fetched == 0 || !child) {
            break;
        }
        const std::wstring parse_name = os::FileSystemUtils::StripExtendedLengthPrefix(
            ExtractStrRetString(rb_folder.Get(), child, SHGDN_FORPARSING));
        if (!parse_name.empty() &&
            ::CompareStringOrdinal(
                parse_name.data(),
                static_cast<int>(parse_name.size()),
                target_clean.data(),
                static_cast<int>(target_clean.size()),
                TRUE) == CSTR_EQUAL) {
            matched_child = child;
            break;
        }
        ::CoTaskMemFree(child);
    }

    if (!matched_child) {
        ::CoTaskMemFree(rb_pidl);
        return false;
    }

    // For "properties", invoke via ShellExecuteExW(SEE_MASK_INVOKEIDLIST | SEE_MASK_IDLIST)
    // on the combined full item PIDL so shell32.dll owns CBitBucket's async property-sheet
    // IContextMenu lifetime without premature DestroyMenu / Release heap corruption.
    if (verb_wide != nullptr && ::_wcsicmp(verb_wide, L"properties") == 0) {
        PIDLIST_ABSOLUTE full_item_pidl = ::ILCombine(rb_pidl, matched_child);
        if (full_item_pidl != nullptr) {
            const bool ok = SehShellExecRecycleChildProperties(valid_owner, full_item_pidl);
            ::CoTaskMemFree(full_item_pidl);
            if (ok) {
                ::CoTaskMemFree(matched_child);
                ::CoTaskMemFree(rb_pidl);
                return true;
            }
        }
    }

    PCUITEMID_CHILD child_arr[1] = {matched_child};
    Microsoft::WRL::ComPtr<IContextMenu> cm;
    const HRESULT ui_hr = rb_folder->GetUIObjectOf(
        nullptr,
        1,
        child_arr,
        IID_IContextMenu,
        nullptr,
        reinterpret_cast<void**>(cm.GetAddressOf()));
    ::CoTaskMemFree(matched_child);
    ::CoTaskMemFree(rb_pidl);

    if (FAILED(ui_hr) || !cm) {
        return false;
    }

    return SehInvokeRecycleContextMenuVerb(cm.Get(), valid_owner, verb_ansi, verb_wide);
}

[[nodiscard]] std::wstring ExtractLowercaseExtension(std::wstring_view filename, bool is_dir) {
    if (is_dir) {
        return L"";
    }
    const size_t dot_pos = filename.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0) {
        return L"";
    }
    std::wstring ext(filename.substr(dot_pos));
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return ext;
}

// Generates a non-colliding restoration path if original_full_path already exists on disk.
[[nodiscard]] std::filesystem::path ResolveUniqueRestorePath(const std::filesystem::path& original_path) {
    std::error_code ec;
    if (!std::filesystem::exists(original_path, ec)) {
        return original_path;
    }

    const std::filesystem::path parent = original_path.parent_path();
    const std::wstring stem = original_path.stem().wstring();
    const std::wstring ext = original_path.extension().wstring();

    for (uint32_t idx = 1; idx < 10000; ++idx) {
        const std::wstring candidate_name =
            stem + L" (" + std::to_wstring(idx) + L")" + ext;
        const std::filesystem::path candidate = parent / candidate_name;
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return original_path;
}

} // namespace

class RecycleBinView::RecycleBinInnerViewport final : public ui::VirtualizedViewport {
public:
    explicit RecycleBinInnerViewport(RecycleBinView* owner) noexcept
        : owner_(owner) {}

    void OnMouseMove(ui::MouseEvent& event) override {
        ui::VirtualizedViewport::OnMouseMove(event);
        if (owner_ != nullptr) {
            owner_->UpdateHoveredRowCheckbox(event.local_pos_dip);
        }
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (owner_ != nullptr && owner_->hovered_checkbox_index_.has_value()) {
            owner_->hovered_checkbox_index_.reset();
            owner_->Invalidate();
        }
        ui::VirtualizedViewport::OnMouseLeave(event);
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (owner_ != nullptr &&
            event.button == ui::MouseButton::Left &&
            event.local_pos_dip.y >= GetHeaderHeight()) {
            if (const auto cb_idx = owner_->HitTestRowCheckboxAtViewportPoint(event.local_pos_dip);
                cb_idx.has_value()) {
                owner_->HandleRowCheckboxClick(*cb_idx, event);
                event.handled = true;
                return;
            }
        }
        ui::VirtualizedViewport::OnMouseDown(event);
    }

    void OnMouseDoubleClick(ui::MouseEvent& event) override {
        if (owner_ != nullptr &&
            event.button == ui::MouseButton::Left &&
            event.local_pos_dip.y >= GetHeaderHeight()) {
            if (const auto cb_idx = owner_->HitTestRowCheckboxAtViewportPoint(event.local_pos_dip);
                cb_idx.has_value()) {
                owner_->HandleRowCheckboxClick(*cb_idx, event);
                event.handled = true;
                return;
            }
        }
        ui::VirtualizedViewport::OnMouseDoubleClick(event);
    }

private:
    RecycleBinView* owner_ = nullptr;
};

RecycleBinView::RecycleBinView()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)),
      scan_generation_token_(std::make_shared<std::atomic<uint64_t>>(0)) {
    SetId("recycle_bin_view");
    SetFocusable(true);
    SetClipToBounds(true);

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    btn_empty_recycle_bin_ = std::make_shared<ui::ButtonControl>(
        std::wstring(Tr(StringId::FileMgrEmptyRecycleBin)),
        ui::ButtonVisualStyle::Standard);
    btn_empty_recycle_bin_->SetIconGlyph(FluentIconGlyph::Delete, 14.0f);
    btn_empty_recycle_bin_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_empty_recycle_bin_->SetCornerRadius(6.0f);
    btn_empty_recycle_bin_->SetFocusable(false);
    btn_empty_recycle_bin_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        EmptyRecycleBinAsync();
    });
    AddChild(btn_empty_recycle_bin_);

    btn_restore_selected_ = std::make_shared<ui::ButtonControl>(
        is_en ? L"Restore all items" : ZhUiC(L"还原所有项目"),
        ui::ButtonVisualStyle::Standard);
    btn_restore_selected_->SetIconGlyph(FluentIconGlyph::Revert, 14.0f);
    btn_restore_selected_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_restore_selected_->SetCornerRadius(6.0f);
    btn_restore_selected_->SetFocusable(false);
    btn_restore_selected_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (selected_hashes_.empty()) {
            RestoreAllItemsAsync();
        } else {
            RestoreSelectedItemsAsync();
        }
    });
    AddChild(btn_restore_selected_);

    viewport_ = std::make_shared<RecycleBinInnerViewport>(this);
    viewport_->SetFocusable(false);
    viewport_->SetViewMode(ui::VirtualizedViewMode::List);
    viewport_->SetListRowHeight(kRowHeightDip, 0.0f);
    viewport_->SetHeaderHeight(kHeaderBarHeightDip);

    viewport_->SetItemPaintCallback([this](
                                        const ui::PaintContext& ctx,
                                        size_t item_index,
                                        const RectF& item_rect,
                                        ui::WidgetStateFlags state) {
        PaintRowItem(ctx, item_index, item_rect, state);
    });

    viewport_->SetItemStateQueryCallback([this](size_t item_index) -> ui::WidgetStateFlags {
        if (item_index >= items_.size()) {
            return ui::WidgetStateFlags::None;
        }
        ui::WidgetStateFlags flags = ui::WidgetStateFlags::None;
        if (selected_hashes_.contains(items_[item_index].id_hash)) {
            flags = flags | ui::WidgetStateFlags::Selected;
        }
        if (focused_index_.has_value() && *focused_index_ == item_index &&
            IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
            flags = flags | ui::WidgetStateFlags::Focused;
        }
        return flags;
    });

    viewport_->SetItemClickCallback([this](size_t idx, const ui::MouseEvent& ev) {
        HandleItemClick(idx, ev);
    });
    viewport_->SetItemDoubleClickCallback([this](size_t idx, const ui::MouseEvent&) {
        HandleItemDoubleClick(idx);
    });
    viewport_->SetItemContextMenuCallback([this](std::optional<size_t> idx, const ui::MouseEvent& ev) {
        POINT pt{static_cast<LONG>(ev.window_pos_dip.x), static_cast<LONG>(ev.window_pos_dip.y)};
        if (GetHost() && GetHost()->GetHwnd()) {
            const uint32_t dpi = GetHost()->GetDpi();
            pt.x = DipToPhysical(ev.window_pos_dip.x, dpi);
            pt.y = DipToPhysical(ev.window_pos_dip.y, dpi);
            ::ClientToScreen(GetHost()->GetHwnd(), &pt);
        }
        HandleItemContextMenu(idx, PointI{pt.x, pt.y});
    });
    viewport_->SetMarqueeSelectionCallback([this](const RectF& doc_rc, ui::MarqueeCombineMode mode) {
        HandleMarqueeSelection(doc_rc, mode);
    });
    AddChild(viewport_);

    h_scrollbar_ = std::make_shared<ui::ScrollBarControl>(ui::ScrollOrientation::Horizontal);
    h_scrollbar_->SetDelegateWheelToParent(true);
    h_scrollbar_->SetOnScrollOffsetChanged([this](float new_x) {
        horizontal_scroll_dip_ = new_x;
        h_smooth_scroll_.Cancel(GetHost(), horizontal_scroll_dip_);
        Invalidate();
    });
    AddChild(h_scrollbar_);
}

RecycleBinView::~RecycleBinView() {
    Shutdown();
}

void RecycleBinView::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    FileManagerStateStore* state_store,
    shell_view::IconExtractionPipeline* icon_pipeline,
    shell_view::FileOperationEngine* file_op_engine,
    shell_view::DesktopNamespaceModel* desktop_model) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    state_store_ = state_store;
    icon_pipeline_ = icon_pipeline;
    file_op_engine_ = file_op_engine;
    desktop_model_ = desktop_model;

    if (!alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        alive_token_ = std::make_shared<std::atomic<bool>>(true);
    }

    if (state_store_) {
        columns_ = state_store_->GetColumnsState();
    }

    show_item_checkboxes_ =
        (config_center_ != nullptr) ? config_center_->GetConfig().file_manager.show_item_checkboxes : false;
    is_tablet_posture_ = ime_compat::IsTabletPosture();

    item_checkboxes_sub_.Reset();
    tablet_posture_sub_.Reset();
    if (event_bus_) {
        const auto alive = alive_token_;
        recycle_state_sub_ = event_bus_->SubscribeScoped<events::RecycleBinStateChangedEvent>(
            [this, alive](const events::RecycleBinStateChangedEvent&) {
                if (alive && alive->load(std::memory_order_acquire) &&
                    GetHost() != nullptr && IsEffectivelyVisible()) {
                    RefreshRecycleBinAsync();
                }
            });
        item_checkboxes_sub_ = event_bus_->SubscribeScoped<events::ItemCheckboxesChangedEvent>(
            [this, alive](const events::ItemCheckboxesChangedEvent& evt) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (show_item_checkboxes_ != evt.showItemCheckboxes) {
                    show_item_checkboxes_ = evt.showItemCheckboxes;
                    hovered_header_checkbox_ = false;
                    hovered_checkbox_index_.reset();
                    Invalidate();
                }
            });
        tablet_posture_sub_ = event_bus_->SubscribeScoped<events::TabletPostureChangedEvent>(
            [this, alive](const events::TabletPostureChangedEvent& evt) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (is_tablet_posture_ != evt.isTabletPosture) {
                    is_tablet_posture_ = evt.isTabletPosture;
                    if (show_item_checkboxes_) {
                        Invalidate();
                    }
                }
            });
    }
}

void RecycleBinView::Shutdown() noexcept {
    h_smooth_scroll_.Cancel(GetHost(), horizontal_scroll_dip_);
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (scan_generation_token_) {
        scan_generation_token_->fetch_add(1, std::memory_order_acq_rel);
    }
    recycle_state_sub_.Reset();
    item_checkboxes_sub_.Reset();
    tablet_posture_sub_.Reset();
}

bool RecycleBinView::ParseRecycleBinDollarIFile(
    const std::filesystem::path& dollar_i_path,
    RecycleBinItemEntry& out_entry) {
    const std::wstring i_filename = dollar_i_path.filename().wstring();
    if (i_filename.size() < 3 || i_filename[0] != L'$' ||
        (i_filename[1] != L'I' && i_filename[1] != L'i')) {
        return false;
    }

    // Construct corresponding $R* data path in the same SID directory
    std::wstring r_filename = i_filename;
    r_filename[1] = L'R';
    const std::filesystem::path dollar_r_path = dollar_i_path.parent_path() / r_filename;

    const std::wstring ext_r_path = os::FileSystemUtils::ToExtendedLengthPath(dollar_r_path.wstring());
    const DWORD r_attrs = ::GetFileAttributesW(ext_r_path.c_str());
    if (r_attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    // Open $I* file in non-locking read-only mode and stream its binary header
    const std::wstring ext_i_path = os::FileSystemUtils::ToExtendedLengthPath(dollar_i_path.wstring());
    HANDLE hfile = ::CreateFileW(
        ext_i_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    // Strictly validate actual $I file size on disk before allocating
    // to prevent corrupted/crafted headers from causing huge allocations or out-of-bounds reads,
    // while supporting full 32,767-char longPathAware paths without truncating at 4096 bytes.
    LARGE_INTEGER fsize{};
    if (!::GetFileSizeEx(hfile, &fsize) ||
        fsize.QuadPart < kMinDollarIFileBytes ||
        fsize.QuadPart > kMaxDollarIFileBytes) {
        ::CloseHandle(hfile);
        return false;
    }

    const DWORD exact_bytes = static_cast<DWORD>(fsize.QuadPart);
    std::vector<uint8_t> header_buf(exact_bytes, 0);
    DWORD bytes_read = 0;
    const BOOL read_ok = ::ReadFile(hfile, header_buf.data(), exact_bytes, &bytes_read, nullptr);
    ::CloseHandle(hfile);

    // Minimum header size: 8B version + 8B file size + 8B deleted FILETIME + 4B = 28 bytes
    if (!read_ok || bytes_read < 28 || bytes_read != exact_bytes) {
        return false;
    }

    int64_t version = 0;
    uint64_t orig_size = 0;
    uint64_t del_filetime = 0;
    std::memcpy(&version, header_buf.data() + 0, sizeof(int64_t));
    std::memcpy(&orig_size, header_buf.data() + 8, sizeof(uint64_t));
    std::memcpy(&del_filetime, header_buf.data() + 16, sizeof(uint64_t));

    std::wstring orig_full_path;
    if (version == 1) {
        // Vista / Win7 / Win8 format: fixed 260 WCHAR (520 bytes) starting at offset 24 (544 bytes total)
        if (bytes_read < 26 || bytes_read > 544) {
            return false;
        }
        const size_t avail_chars = (bytes_read - 24) / sizeof(wchar_t);
        if (avail_chars == 0) {
            return false;
        }
        const auto* wstr_ptr = reinterpret_cast<const wchar_t*>(header_buf.data() + 24);
        size_t len = 0;
        while (len < avail_chars && len < MAX_PATH && wstr_ptr[len] != L'\0') {
            ++len;
        }
        orig_full_path.assign(wstr_ptr, len);
    } else if (version == 2) {
        // Win10 / Win11 format: 4-byte uint32_t char count at offset 24, followed by UTF-16LE chars
        uint32_t char_count = 0;
        std::memcpy(&char_count, header_buf.data() + 24, sizeof(uint32_t));
        if (char_count == 0 || char_count > 32768) {
            return false;
        }
        const uint64_t required_bytes =
            28ULL + static_cast<uint64_t>(char_count) * sizeof(wchar_t);
        // Reject truncated/corrupted $I files where actual byte length is shorter than char_count!
        if (bytes_read < required_bytes) {
            return false;
        }
        const auto* wstr_ptr = reinterpret_cast<const wchar_t*>(header_buf.data() + 28);
        size_t len = 0;
        while (len < static_cast<size_t>(char_count) && wstr_ptr[len] != L'\0') {
            ++len;
        }
        orig_full_path.assign(wstr_ptr, len);
    } else {
        return false;
    }

    if (!IsSafeAbsoluteRestorePath(orig_full_path)) {
        return false;
    }

    const std::filesystem::path orig_p(orig_full_path);
    const bool is_dir = (r_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;

    out_entry.meta_i_path = dollar_i_path.wstring();
    out_entry.data_r_path = dollar_r_path.wstring();
    out_entry.id_hash = HashNormalizedPathFnv1a64(out_entry.meta_i_path);
    out_entry.original_full_path = orig_full_path;
    out_entry.original_location = orig_p.parent_path().wstring();
    out_entry.display_name = orig_p.filename().wstring();
    if (out_entry.display_name.empty()) {
        out_entry.display_name = orig_full_path;
    }
    out_entry.is_directory = is_dir;
    out_entry.original_size_bytes = orig_size;
    out_entry.deleted_time_100ns = del_filetime;
    out_entry.extension = ExtractLowercaseExtension(out_entry.display_name, is_dir);
    out_entry.type_name = std::wstring(
        DirectoryEnumerator::GetCachedExtensionTypeName(out_entry.extension, is_dir));
    out_entry.formatted_date_deleted =
        DirectoryEnumerator::FormatFileTimeForDisplay(del_filetime);
    out_entry.formatted_size =
        DirectoryEnumerator::FormatFileSizeForDisplay(orig_size, is_dir);

    return true;
}

void RecycleBinView::RefreshRecycleBinAsync() {
    if (!thread_pool_ || !event_bus_ || !scan_generation_token_) {
        return;
    }

    const auto scan_gen = scan_generation_token_;
    const uint64_t gen = scan_gen->fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    core::ThreadPool* const pool = thread_pool_;

    thread_pool_->SubmitMta([weak_self, alive, scan_gen, ev_bus, pool, gen]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !scan_gen || !ev_bus || !pool) {
            return;
        }
        if (scan_gen->load(std::memory_order_acquire) != gen) {
            return;
        }

        const std::wstring current_sid = os::PowerAndSession::GetCurrentUserSidString();
        const DWORD drive_mask = ::GetLogicalDrives();

        std::vector<RecycleBinItemEntry> parsed_items;
        parsed_items.reserve(256);
        std::unordered_set<uint64_t> parsed_r_path_hashes;

        for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
            if ((drive_mask & (1u << (letter - L'A'))) == 0) {
                continue;
            }
            const std::wstring root = {letter, L':', L'\\'};
            const UINT dtype = ::GetDriveTypeW(root.c_str());
            if (dtype != DRIVE_FIXED && dtype != DRIVE_REMOVABLE) {
                continue;
            }

            const std::wstring recycle_root = root + L"$Recycle.Bin";
            const DWORD rb_attrs = ::GetFileAttributesW(recycle_root.c_str());
            if (rb_attrs == INVALID_FILE_ATTRIBUTES || (rb_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                continue;
            }

            // Collect candidate SID folders under <Drive>:\$Recycle.Bin
            std::vector<std::wstring> sid_dirs;
            if (!current_sid.empty()) {
                const std::wstring user_sid_dir = recycle_root + L"\\" + current_sid;
                if (::GetFileAttributesW(user_sid_dir.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    sid_dirs.push_back(user_sid_dir);
                }
            }

            if (sid_dirs.empty()) {
                WIN32_FIND_DATAW sid_ffd{};
                HANDLE hsid = ::FindFirstFileExW(
                    (recycle_root + L"\\*").c_str(),
                    FindExInfoBasic,
                    &sid_ffd,
                    FindExSearchNameMatch,
                    nullptr,
                    0);
                if (hsid != INVALID_HANDLE_VALUE) {
                    do {
                        const std::wstring_view sname(sid_ffd.cFileName);
                        if (sname != L"." && sname != L".." &&
                            (sid_ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            sid_dirs.push_back(recycle_root + L"\\" + std::wstring(sname));
                        }
                    } while (::FindNextFileW(hsid, &sid_ffd));
                    ::FindClose(hsid);
                }
            }

            // Stream $I* metadata files using FindFirstFileExW(FIND_FIRST_EX_LARGE_FETCH)
            for (const auto& sid_dir : sid_dirs) {
                if (!alive->load(std::memory_order_acquire) ||
                    scan_gen->load(std::memory_order_acquire) != gen) {
                    return;
                }

                WIN32_FIND_DATAW ffd{};
                const std::wstring pattern = sid_dir + L"\\$I*";
                HANDLE hfind = ::FindFirstFileExW(
                    pattern.c_str(),
                    FindExInfoBasic,
                    &ffd,
                    FindExSearchNameMatch,
                    nullptr,
                    FIND_FIRST_EX_LARGE_FETCH);
                if (hfind == INVALID_HANDLE_VALUE) {
                    continue;
                }

                do {
                    if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        continue;
                    }
                    const std::filesystem::path i_path =
                        std::filesystem::path(sid_dir) / ffd.cFileName;
                    RecycleBinItemEntry item;
                    if (ParseRecycleBinDollarIFile(i_path, item)) {
                        parsed_r_path_hashes.insert(HashNormalizedPathFnv1a64(item.data_r_path));
                        parsed_items.push_back(std::move(item));
                    }
                } while (::FindNextFileW(hfind, &ffd));

                ::FindClose(hfind);
            }
        }

        if (!alive->load(std::memory_order_acquire) ||
            scan_gen->load(std::memory_order_acquire) != gen) {
            return;
        }

        // Non-standard Recycle Bin items fallback
        // via IShellFolder2::GetDetailsEx on the STA thread (only queries items not covered by $I*).
        pool->SubmitSta([weak_self,
                         alive,
                         scan_gen,
                         ev_bus,
                         gen,
                         moved_items = std::move(parsed_items),
                         known_r_hashes = std::move(parsed_r_path_hashes)]() mutable {
            if (!alive || !alive->load(std::memory_order_acquire) || !scan_gen || !ev_bus) {
                return;
            }
            if (scan_gen->load(std::memory_order_acquire) != gen) {
                return;
            }

            PIDLIST_ABSOLUTE rb_pidl = nullptr;
            if (SUCCEEDED(::SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &rb_pidl)) &&
                rb_pidl != nullptr) {
                Microsoft::WRL::ComPtr<IShellFolder2> rb_folder;
                if (SUCCEEDED(::SHBindToObject(nullptr, rb_pidl, nullptr, IID_PPV_ARGS(&rb_folder))) &&
                    rb_folder) {
                    Microsoft::WRL::ComPtr<IEnumIDList> enum_ids;
                    if (SUCCEEDED(rb_folder->EnumObjects(
                            nullptr,
                            SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN,
                            &enum_ids)) &&
                        enum_ids) {
                        for (;;) {
                            if (!alive->load(std::memory_order_acquire) ||
                                scan_gen->load(std::memory_order_acquire) != gen) {
                                ::CoTaskMemFree(rb_pidl);
                                return;
                            }
                            PITEMID_CHILD child = nullptr;
                            ULONG fetched = 0;
                            if (enum_ids->Next(1, &child, &fetched) != S_OK || fetched == 0 || !child) {
                                break;
                            }

                            const std::wstring parse_path = os::FileSystemUtils::StripExtendedLengthPrefix(
                                ExtractStrRetString(rb_folder.Get(), child, SHGDN_FORPARSING));
                            const uint64_t r_hash =
                                parse_path.empty() ? 0 : HashNormalizedPathFnv1a64(parse_path);
                            if (r_hash != 0 && !known_r_hashes.contains(r_hash)) {
                                RecycleBinItemEntry fb{};
                                fb.is_shell_fallback_item = true;
                                fb.data_r_path = parse_path;
                                fb.id_hash = r_hash;
                                fb.display_name =
                                    ExtractStrRetString(rb_folder.Get(), child, SHGDN_INFOLDER);
                                if (fb.display_name.empty()) {
                                    fb.display_name = parse_path;
                                }

                                SFGAOF sfgao = SFGAO_FOLDER;
                                PCUITEMID_CHILD child_arr[1] = {child};
                                if (SUCCEEDED(rb_folder->GetAttributesOf(1, child_arr, &sfgao))) {
                                    fb.is_directory = (sfgao & SFGAO_FOLDER) != 0;
                                }

                                VARIANT vt{};
                                ::VariantInit(&vt);
                                if (SUCCEEDED(rb_folder->GetDetailsEx(
                                        child, &kScidOriginalLocation, &vt))) {
                                    if (vt.vt == VT_BSTR && vt.bstrVal != nullptr) {
                                        fb.original_location = vt.bstrVal;
                                    }
                                    ::VariantClear(&vt);
                                }

                                ::VariantInit(&vt);
                                if (SUCCEEDED(rb_folder->GetDetailsEx(
                                        child, &kScidDateDeleted, &vt))) {
                                    if (vt.vt == VT_DATE) {
                                        SYSTEMTIME local_st{};
                                        if (::VariantTimeToSystemTime(vt.date, &local_st)) {
                                            FILETIME local_ft{};
                                            FILETIME utc_ft{};
                                            if (::SystemTimeToFileTime(&local_st, &local_ft) &&
                                                ::LocalFileTimeToFileTime(&local_ft, &utc_ft)) {
                                                fb.deleted_time_100ns =
                                                    (static_cast<uint64_t>(utc_ft.dwHighDateTime) << 32) |
                                                    utc_ft.dwLowDateTime;
                                            }
                                        }
                                    }
                                    ::VariantClear(&vt);
                                }

                                ::VariantInit(&vt);
                                if (SUCCEEDED(rb_folder->GetDetailsEx(
                                        child, &kScidFileSize, &vt))) {
                                    if (vt.vt == VT_UI8) {
                                        fb.original_size_bytes = vt.ullVal;
                                    } else if (vt.vt == VT_I8 && vt.llVal > 0) {
                                        fb.original_size_bytes = static_cast<uint64_t>(vt.llVal);
                                    } else if (vt.vt == VT_UI4) {
                                        fb.original_size_bytes = vt.ulVal;
                                    }
                                    ::VariantClear(&vt);
                                }

                                ::VariantInit(&vt);
                                if (SUCCEEDED(rb_folder->GetDetailsEx(
                                        child, &kScidItemTypeText, &vt))) {
                                    if (vt.vt == VT_BSTR && vt.bstrVal != nullptr) {
                                        fb.type_name = vt.bstrVal;
                                    }
                                    ::VariantClear(&vt);
                                }

                                if (!fb.original_location.empty()) {
                                    fb.original_full_path =
                                        (std::filesystem::path(fb.original_location) / fb.display_name)
                                            .wstring();
                                }
                                fb.extension = ExtractLowercaseExtension(fb.display_name, fb.is_directory);
                                if (fb.type_name.empty()) {
                                    fb.type_name = std::wstring(
                                        DirectoryEnumerator::GetCachedExtensionTypeName(
                                            fb.extension, fb.is_directory));
                                }
                                fb.formatted_date_deleted =
                                    DirectoryEnumerator::FormatFileTimeForDisplay(fb.deleted_time_100ns);
                                fb.formatted_size = DirectoryEnumerator::FormatFileSizeForDisplay(
                                    fb.original_size_bytes, fb.is_directory);

                                known_r_hashes.insert(r_hash);
                                moved_items.push_back(std::move(fb));
                            }

                            ::CoTaskMemFree(child);
                        }
                    }
                }
                ::CoTaskMemFree(rb_pidl);
            }

            if (!alive->load(std::memory_order_acquire) ||
                scan_gen->load(std::memory_order_acquire) != gen) {
                return;
            }

            ev_bus->PostCallbackToMainThread(
                [weak_self, alive, scan_gen, gen, final_items = std::move(moved_items)]() mutable {
                    if (!alive || !alive->load(std::memory_order_acquire) || !scan_gen) {
                        return;
                    }
                    if (scan_gen->load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    auto locked = weak_self.lock();
                    if (!locked) {
                        return;
                    }
                    auto* self = static_cast<RecycleBinView*>(locked.get());
                    self->all_items_ = std::move(final_items);
                    self->RebuildVisibleItems();
                });
        });
    });
}

bool RecycleBinView::HasActiveSearchQuery() const noexcept {
    for (wchar_t ch : search_query_) {
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
            return true;
        }
    }
    return false;
}

void RecycleBinView::SetSearchQuery(std::wstring query) {
    if (search_query_ == query) {
        return;
    }
    search_query_ = std::move(query);
    RebuildVisibleItems();
}

std::wstring RecycleBinView::GetDistinctOriginalDrives() const {
    uint32_t drive_mask = 0;
    for (const auto& entry : all_items_) {
        const std::wstring& loc = entry.original_location;
        if (loc.size() >= 2 && loc[1] == L':') {
            wchar_t ch = loc[0];
            if (ch >= L'a' && ch <= L'z') {
                ch = static_cast<wchar_t>(ch - L'a' + L'A');
            }
            if (ch >= L'A' && ch <= L'Z') {
                drive_mask |= (1u << static_cast<uint32_t>(ch - L'A'));
            }
        }
    }
    std::wstring drives;
    for (uint32_t i = 0; i < 26; ++i) {
        if ((drive_mask & (1u << i)) != 0) {
            drives.push_back(static_cast<wchar_t>(L'A' + i));
        }
    }
    return drives;
}

void RecycleBinView::RebuildVisibleItems() {
    if (!HasActiveSearchQuery()) {
        items_ = all_items_;
    } else {
        const SearchQuerySpec spec = DualTrackSearchEngine::ParseQuery(search_query_);
        items_.clear();
        items_.reserve(all_items_.size());
        for (const auto& entry : all_items_) {
            const SearchHitResult hit = DualTrackSearchEngine::EvaluateQuerySpec(
                spec,
                entry.display_name,
                entry.extension,
                entry.original_location,
                entry.is_directory,
                entry.original_size_bytes,
                entry.deleted_time_100ns);
            if (hit.IsMatched()) {
                RecycleBinItemEntry matched = entry;
                matched.highlight_start = hit.highlight_start;
                matched.highlight_length = hit.highlight_length;
                matched.highlight_start_2 = hit.highlight_start_2;
                matched.highlight_length_2 = hit.highlight_length_2;
                matched.highlight_start_3 = hit.highlight_start_3;
                matched.highlight_length_3 = hit.highlight_length_3;
                items_.push_back(std::move(matched));
            }
        }
    }

    SortEntriesInPlace();

    // Prune stale selection hashes
    std::unordered_set<uint64_t> valid_hashes;
    for (const auto& item : items_) {
        if (selected_hashes_.contains(item.id_hash)) {
            valid_hashes.insert(item.id_hash);
        }
    }
    selected_hashes_ = std::move(valid_hashes);
    if (focused_index_.has_value() && *focused_index_ >= items_.size()) {
        focused_index_.reset();
    }
    if (anchor_index_.has_value() && *anchor_index_ >= items_.size()) {
        anchor_index_.reset();
    }

    if (viewport_) {
        viewport_->SetItemCount(items_.size());
    }
    SyncHorizontalScrollBar();
    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

void RecycleBinView::SortEntriesInPlace() {
    const RecycleBinSortColumn col = sort_column_;
    const bool asc = sort_ascending_;

    std::sort(
        items_.begin(),
        items_.end(),
        [col, asc](const RecycleBinItemEntry& a, const RecycleBinItemEntry& b) {
            if (a.is_directory != b.is_directory) {
                return a.is_directory > b.is_directory;
            }
            int cmp = 0;
            switch (col) {
                case RecycleBinSortColumn::OriginalLocation:
                    cmp = ::StrCmpLogicalW(a.original_location.c_str(), b.original_location.c_str());
                    break;
                case RecycleBinSortColumn::DateDeleted:
                    if (a.deleted_time_100ns != b.deleted_time_100ns) {
                        cmp = (a.deleted_time_100ns < b.deleted_time_100ns) ? -1 : 1;
                    }
                    break;
                case RecycleBinSortColumn::Size:
                    if (a.original_size_bytes != b.original_size_bytes) {
                        cmp = (a.original_size_bytes < b.original_size_bytes) ? -1 : 1;
                    }
                    break;
                case RecycleBinSortColumn::ItemType:
                    cmp = ::StrCmpLogicalW(a.type_name.c_str(), b.type_name.c_str());
                    break;
                case RecycleBinSortColumn::Name:
                default:
                    break;
            }
            if (cmp == 0) {
                cmp = ::StrCmpLogicalW(a.display_name.c_str(), b.display_name.c_str());
            }
            return asc ? (cmp < 0) : (cmp > 0);
        });
}

void RecycleBinView::RestoreSelectedItemsAsync() {
    if (selected_hashes_.empty()) {
        return;
    }
    std::vector<RecycleBinItemEntry> targets;
    targets.reserve(selected_hashes_.size());
    for (const auto& item : items_) {
        if (selected_hashes_.contains(item.id_hash)) {
            targets.push_back(item);
        }
    }
    ExecuteBatchRestoreAsync(std::move(targets));
}

void RecycleBinView::RestoreAllItemsAsync() {
    if (items_.empty()) {
        return;
    }
    ExecuteBatchRestoreAsync(items_);
}

void RecycleBinView::ExecuteBatchRestoreAsync(std::vector<RecycleBinItemEntry> items_to_restore) {
    if (items_to_restore.empty() || !thread_pool_ || !event_bus_) {
        return;
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    shell_view::DesktopNamespaceModel* const desktop_model = desktop_model_;

    thread_pool_->SubmitSta([weak_self, alive, ev_bus, desktop_model, hwnd, batch = std::move(items_to_restore)]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !ev_bus) {
            return;
        }
        bool any_restored = false;
        bool touched_desktop = false;

        for (const auto& entry : batch) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }

            if (entry.is_shell_fallback_item || entry.meta_i_path.empty() ||
                !IsSafeAbsoluteRestorePath(entry.original_full_path)) {
                if (InvokeRecycleBinChildVerbOnSta(
                        entry.data_r_path, "undelete", L"undelete", hwnd)) {
                    any_restored = true;
                    if (desktop_model && !entry.original_location.empty() &&
                        desktop_model->IsDesktopFolderPath(entry.original_location)) {
                        touched_desktop = true;
                    }
                }
                continue;
            }

            const std::filesystem::path orig_path(entry.original_full_path);
            const std::filesystem::path parent_dir = orig_path.parent_path();

            // Auto-recreate parent directory if it was also deleted
            if (!parent_dir.empty()) {
                (void)os::FileSystemUtils::EnsureDirectoryExists(parent_dir);
            }

            const std::filesystem::path dest_path = ResolveUniqueRestorePath(orig_path);
            const std::wstring ext_src = os::FileSystemUtils::ToExtendedLengthPath(entry.data_r_path);
            const std::wstring ext_dst = os::FileSystemUtils::ToExtendedLengthPath(dest_path.wstring());

            if (::MoveFileExW(
                    ext_src.c_str(),
                    ext_dst.c_str(),
                    MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
                // Clean up corresponding $I* metadata header file
                const std::wstring ext_i = os::FileSystemUtils::ToExtendedLengthPath(entry.meta_i_path);
                ::DeleteFileW(ext_i.c_str());
                any_restored = true;

                if (desktop_model && desktop_model->IsDesktopFolderPath(parent_dir.wstring())) {
                    touched_desktop = true;
                    events::DesktopNamespaceChangedEvent ev{};
                    ev.kind = events::DesktopChangeKind::ItemRestored;
                    ev.newName = dest_path.filename().wstring();
                    ev.isPublicDesktop = desktop_model->IsPathUnderPublicDesktop(dest_path.wstring());
                    ev_bus->PostToMainThread(std::move(ev));
                }
            } else if (InvokeRecycleBinChildVerbOnSta(
                           entry.data_r_path, "undelete", L"undelete", hwnd)) {
                any_restored = true;
            }
        }

        if (any_restored && alive->load(std::memory_order_acquire)) {
            if (desktop_model) {
                desktop_model->RefreshRecycleBinState(true);
                if (touched_desktop) {
                    desktop_model->RequestRefreshAsync();
                }
            }
            ev_bus->PostCallbackToMainThread([weak_self, alive]() {
                if (alive && alive->load(std::memory_order_acquire)) {
                    if (auto locked = weak_self.lock()) {
                        static_cast<RecycleBinView*>(locked.get())->RefreshRecycleBinAsync();
                    }
                }
            });
        }
    });
}

void RecycleBinView::CutSelectedItemsToClipboard() {
    if (selected_hashes_.empty() || !file_op_engine_) {
        return;
    }
    std::vector<std::wstring> r_paths;
    r_paths.reserve(selected_hashes_.size());
    for (const auto& item : items_) {
        if (selected_hashes_.contains(item.id_hash) && !item.data_r_path.empty()) {
            r_paths.push_back(item.data_r_path);
        }
    }
    if (!r_paths.empty()) {
        HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        (void)file_op_engine_->WriteFilesToClipboard(r_paths, true, hwnd);
    }
}

void RecycleBinView::DeleteSelectedPermanentlyAsync() {
    if (selected_hashes_.empty() || !thread_pool_ || !event_bus_) {
        return;
    }

    std::vector<RecycleBinItemEntry> targets;
    for (const auto& item : items_) {
        if (selected_hashes_.contains(item.id_hash)) {
            targets.push_back(item);
        }
    }
    if (targets.empty()) {
        return;
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = hwnd;
    dlg.tone = ui::MessageDialogTone::Danger;
    dlg.custom_icon = core::FluentIconGlyph::Delete;
    dlg.title = is_en ? L"Delete Permanently" : std::wstring(ZhUiC(L"永久删除项目"));
    dlg.message = is_en
        ? L"Are you sure you want to permanently delete the selected items? This action cannot be undone."
        : std::wstring(ZhUiC(L"确定要永久删除这些选定项目吗？此操作无法撤销。"));
    dlg.buttons = {
        {IDYES, is_en ? L"Delete" : std::wstring(ZhUiC(L"永久删除")), ui::MessageDialogButtonStyle::Danger},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
    };
    dlg.default_button_id = IDCANCEL;
    dlg.cancel_button_id = IDCANCEL;

    if (ui::MessageDialogWindow::ShowModal(dlg).button_id != IDYES) {
        return;
    }

    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    shell_view::FileOperationEngine* const file_op = file_op_engine_;
    shell_view::DesktopNamespaceModel* const desktop_model = desktop_model_;

    thread_pool_->SubmitSta([weak_self, alive, file_op, desktop_model, batch = std::move(targets), hwnd]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        std::vector<std::wstring> r_paths;
        r_paths.reserve(batch.size());
        for (const auto& entry : batch) {
            r_paths.push_back(entry.data_r_path);
            if (!entry.meta_i_path.empty()) {
                const std::wstring ext_i =
                    os::FileSystemUtils::ToExtendedLengthPath(entry.meta_i_path);
                ::DeleteFileW(ext_i.c_str());
            }
        }

        if (file_op != nullptr) {
            const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
            file_op->DeleteItemsAsync(
                std::move(r_paths),
                true,
                valid_owner,
                [weak_self, alive, desktop_model](const Result<shell_view::FileOperationOutcome>&) {
                    if (!alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    if (desktop_model != nullptr) {
                        desktop_model->RefreshRecycleBinState(true);
                    }
                    if (auto locked = weak_self.lock()) {
                        static_cast<RecycleBinView*>(locked.get())->RefreshRecycleBinAsync();
                    }
                },
                false);
        }
    });
}

void RecycleBinView::EmptyRecycleBinAsync() {
    if (!file_op_engine_ || items_.empty()) {
        return;
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    file_op_engine_->EmptyRecycleBinAsync(
        hwnd,
        true,
        [weak_self, alive](const Result<shell_view::FileOperationOutcome>& res) {
            if (alive && alive->load(std::memory_order_acquire) &&
                res.IsOk() && res.Value().succeeded) {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->RefreshRecycleBinAsync();
                }
            }
        });
}

void RecycleBinView::SelectAll() {
    selected_hashes_.clear();
    for (const auto& item : items_) {
        selected_hashes_.insert(item.id_hash);
    }
    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

void RecycleBinView::ClearSelection() {
    type_ahead_buf_.clear();
    const bool had_state =
        !selected_hashes_.empty() || focused_index_.has_value() || anchor_index_.has_value();
    selected_hashes_.clear();
    focused_index_.reset();
    anchor_index_.reset();
    if (had_state) {
        UpdateToolbarButtonsState();
        NotifySelectionSummary();
        Invalidate();
    }
}

void RecycleBinView::InvertSelection() {
    if (items_.empty()) {
        return;
    }
    std::unordered_set<uint64_t> next_selected;
    next_selected.reserve(items_.size() > selected_hashes_.size() ? (items_.size() - selected_hashes_.size()) : 0);
    for (const auto& item : items_) {
        if (!selected_hashes_.contains(item.id_hash)) {
            next_selected.insert(item.id_hash);
        }
    }
    selected_hashes_ = std::move(next_selected);
    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

ViewportSelectionSummary RecycleBinView::ComputeSelectionSummary() const {
    ViewportSelectionSummary summary;
    summary.total_items = items_.size();
    summary.selected_count = selected_hashes_.size();
    for (const auto& item : items_) {
        if (selected_hashes_.contains(item.id_hash)) {
            if (!item.is_directory) {
                summary.selected_files_bytes += item.original_size_bytes;
            }
            if (summary.single_selected_path.empty()) {
                summary.single_selected_path = item.data_r_path;
            } else {
                summary.single_selected_path.clear();
            }
        }
    }
    return summary;
}

void RecycleBinView::UpdateToolbarButtonsState() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    if (btn_empty_recycle_bin_) {
        btn_empty_recycle_bin_->SetEnabled(!all_items_.empty());
    }
    if (btn_restore_selected_) {
        btn_restore_selected_->SetEnabled(!items_.empty());
        if (selected_hashes_.empty()) {
            btn_restore_selected_->SetText(is_en ? L"Restore all items" : ZhUiC(L"还原所有项目"));
        } else {
            btn_restore_selected_->SetText(std::wstring(Tr(StringId::FileMgrRestoreSelected)));
        }
    }
}

std::array<float, 5> RecycleBinView::GetColumnWidthsArray() const noexcept {
    return {
        columns_.col_name_width_dip,
        columns_.recycle_orig_loc_width_dip,
        columns_.recycle_date_del_width_dip,
        columns_.col_size_width_dip,
        columns_.col_type_width_dip,
    };
}

float RecycleBinView::GetTotalColumnsWidthDip() const noexcept {
    const auto arr = GetColumnWidthsArray();
    return arr[0] + arr[1] + arr[2] + arr[3] + arr[4];
}

void RecycleBinView::SetColumnWidthByIndex(size_t col_index, float width_dip) {
    const float clamped = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, width_dip);
    switch (col_index) {
        case 0: columns_.col_name_width_dip = clamped; break;
        case 1: columns_.recycle_orig_loc_width_dip = clamped; break;
        case 2: columns_.recycle_date_del_width_dip = clamped; break;
        case 3: columns_.col_size_width_dip = clamped; break;
        case 4: columns_.col_type_width_dip = clamped; break;
        default: break;
    }
    if (state_store_) {
        state_store_->UpdateColumnsState(columns_);
    }
    SyncHorizontalScrollBar();
    Invalidate();
}

void RecycleBinView::SyncHorizontalScrollBar() {
    LayoutViewportAndScrollBars();
}

void RecycleBinView::LayoutViewportAndScrollBars() {
    const RectF local = GetLocalBounds();
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    auto get_v_sb_reserve = [this]() -> float {
        if (viewport_) {
            if (auto* v_sb = viewport_->GetVerticalScrollBar(); v_sb && v_sb->IsScrollable()) {
                return ui::ScrollBarControl::kTrackSlotThicknessDip;
            }
        }
        return 0.0f;
    };
    auto sync_h_sb_for_width = [this](float avail_w) -> bool {
        if (!h_scrollbar_) {
            return false;
        }
        const float total_w = GetTotalColumnsWidthDip();
        h_scrollbar_->SetMetrics(total_w, (std::max)(0.0f, avail_w), horizontal_scroll_dip_);
        horizontal_scroll_dip_ = h_scrollbar_->GetScrollOffset();
        h_smooth_scroll_.UpdateBounds(GetHost(), horizontal_scroll_dip_, h_scrollbar_->GetMaxScrollOffset());
        const bool scrollable = h_scrollbar_->IsScrollable();
        h_scrollbar_->SetVisible(scrollable);
        return scrollable;
    };

    if (local.IsEmpty()) {
        (void)sync_h_sb_for_width(0.0f);
        return;
    }

    float v_sb_w = get_v_sb_reserve();
    bool h_visible = sync_h_sb_for_width(local.Width() - v_sb_w);
    float h_sb_height = h_visible ? ui::ScrollBarControl::kTrackSlotThicknessDip : 0.0f;

    if (viewport_) {
        viewport_->Arrange(RectF::FromXYWH(
            0.0f,
            toolbar_h,
            local.Width(),
            (std::max)(0.0f, local.Height() - toolbar_h - h_sb_height)));
    }

    const float updated_v_sb_w = get_v_sb_reserve();
    const bool updated_h_visible = sync_h_sb_for_width(local.Width() - updated_v_sb_w);
    if (updated_h_visible != h_visible) {
        h_visible = updated_h_visible;
        h_sb_height = h_visible ? ui::ScrollBarControl::kTrackSlotThicknessDip : 0.0f;
        if (viewport_) {
            viewport_->Arrange(RectF::FromXYWH(
                0.0f,
                toolbar_h,
                local.Width(),
                (std::max)(0.0f, local.Height() - toolbar_h - h_sb_height)));
        }
        v_sb_w = get_v_sb_reserve();
        (void)sync_h_sb_for_width(local.Width() - v_sb_w);
    } else {
        v_sb_w = updated_v_sb_w;
    }

    if (h_scrollbar_) {
        h_scrollbar_->Arrange(RectF::FromXYWH(
            0.0f,
            (std::max)(0.0f, local.Height() - h_sb_height),
            (std::max)(0.0f, local.Width() - v_sb_w),
            h_sb_height));
    }
}

void RecycleBinView::SetEmbeddedActionToolbarVisible(bool visible) {
    if (embedded_toolbar_visible_ == visible) {
        return;
    }
    embedded_toolbar_visible_ = visible;
    if (btn_empty_recycle_bin_) {
        btn_empty_recycle_bin_->SetVisible(visible);
    }
    if (btn_restore_selected_) {
        btn_restore_selected_->SetVisible(visible);
    }
    if (!GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void RecycleBinView::SetSortOrder(RecycleBinSortColumn column, bool ascending) {
    sort_column_ = column;
    sort_ascending_ = ascending;
    SortEntriesInPlace();
    if (on_sort_changed_) {
        on_sort_changed_(sort_column_, sort_ascending_);
    }
    Invalidate();
}

void RecycleBinView::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);

    if (embedded_toolbar_visible_) {
        if (btn_empty_recycle_bin_) {
            btn_empty_recycle_bin_->Arrange(RectF::FromXYWH(12.0f, 5.0f, 128.0f, 30.0f));
        }
        if (btn_restore_selected_) {
            btn_restore_selected_->Arrange(RectF::FromXYWH(148.0f, 5.0f, 144.0f, 30.0f));
        }
    }

    LayoutViewportAndScrollBars();
}

void RecycleBinView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    const RectF local_rc = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    const float content_top = embedded_toolbar_visible_ ? kActionToolbarHeightDip : local_rc.top;
    if (local_rc.bottom > content_top) {
        if (auto* bg = ctx.brushes->GetOrCreateSolidBrush(surf_pal.content_canvas)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(local_rc.left, content_top, local_rc.right, local_rc.bottom),
                bg);
        }
    }
    if (embedded_toolbar_visible_) {
        PaintActionToolbar(ctx);
    }
}

void RecycleBinView::OnPaintOverlay(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    PaintColumnHeaderBar(ctx);

    if (items_.empty()) {
        const RectF local = GetLocalBounds();
        if (local.Width() > 64.0f && local.Height() > 96.0f) {
            const float body_top = GetEffectiveToolbarHeightDip() + kHeaderBarHeightDip;
            const float center_y = body_top + (local.Height() - body_top) * 0.5f;
            const RectF glyph_rc = RectF::FromXYWH(
                local.Center().x - 24.0f,
                center_y - 44.0f,
                48.0f,
                40.0f);
            const bool has_search = HasActiveSearchQuery();
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                has_search ? FluentIconGlyph::Search : FluentIconGlyph::RecycleBinEmpty,
                glyph_rc,
                ThemeBrushRole::TextDisabled,
                34.0f);

            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            const std::wstring hint = has_search
                ? (is_en ? L"No items match your search." : ZhUiC(L"没有找到与搜索条件匹配的项目"))
                : (is_en ? L"Recycle Bin is empty." : ZhUiC(L"回收站为空"));
            const float box_w = (std::min)(360.0f, local.Width() - 32.0f);
            auto* body_base = ctx.brushes->GetTextFormat(TextFormatRole::Body);
            auto* empty_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                body_base ? body_base->GetFontSize() : 14.0f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                    hint, empty_fmt, box_w, 32.0f, true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F((local.Width() - box_w) * 0.5f, center_y + 2.0f),
                    layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }
}

void RecycleBinView::PaintActionToolbar(const ui::PaintContext& ctx) {
    const RectF bar_rc = RectF::FromXYWH(0.0f, 0.0f, GetBounds().Width(), kActionToolbarHeightDip);
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (surf_pal.toolbar_deck.a > 0.001f) {
        if (auto* surf_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(bar_rc.left, bar_rc.top, bar_rc.right, bar_rc.bottom),
                surf_br);
        }
    }
    ctx.dc->DrawLine(
        D2D1::Point2F(0.0f, bar_rc.bottom - 0.5f),
        D2D1::Point2F(bar_rc.right, bar_rc.bottom - 0.5f),
        ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
        1.0f);
}

void RecycleBinView::PaintColumnHeaderBar(const ui::PaintContext& ctx) {
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    const RectF header_rc = RectF::FromXYWH(
        0.0f,
        toolbar_h,
        GetBounds().Width(),
        kHeaderBarHeightDip);

    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (auto* surf_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.details_header)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(header_rc.left, header_rc.top, header_rc.right, header_rc.bottom),
            surf_br);
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const std::array<std::wstring_view, 5> titles = {
        Tr(StringId::FileMgrColName),
        is_en ? L"Original Location" : ZhUiC(L"原位置"),
        is_en ? L"Date Deleted" : ZhUiC(L"删除日期"),
        Tr(StringId::FileMgrColSize),
        is_en ? L"Item Type" : ZhUiC(L"项目类型"),
    };

    const auto widths = GetColumnWidthsArray();
    float cur_x = -horizontal_scroll_dip_;

    for (size_t i = 0; i < 5; ++i) {
        const RectF col_rc = RectF::FromXYWH(cur_x, header_rc.top, widths[i], kHeaderBarHeightDip);
        cur_x += widths[i];

        if (col_rc.right < 0.0f || col_rc.left > header_rc.right) {
            continue;
        }

        if (hovered_header_col_.has_value() && *hovered_header_col_ == i) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(col_rc.left + 2.0f, col_rc.top + 3.0f, col_rc.right - 2.0f, col_rc.bottom - 3.0f),
                    4.0f,
                    4.0f),
                ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay));
        }

        const bool is_sorted = (static_cast<size_t>(sort_column_) == i);
        const float left_pad = (i == 0)
            ? (show_item_checkboxes_
                   ? (ui::kDetailsHeaderCheckBoxLeftDip + ui::kDetailsItemCheckBoxSizeDip + 6.0f)
                   : 26.0f)
            : 10.0f;
        const RectF text_rc = col_rc.Deflate(ThicknessF{left_pad, 0.0f, 20.0f, 0.0f});

        if (i == 0 && show_item_checkboxes_ && widths[0] >= 36.0f) {
            ui::ItemCheckBoxState hdr_cb_state = ui::ItemCheckBoxState::Unchecked;
            if (!items_.empty() && !selected_hashes_.empty()) {
                hdr_cb_state = (selected_hashes_.size() >= items_.size())
                    ? ui::ItemCheckBoxState::Checked
                    : ui::ItemCheckBoxState::Indeterminate;
            }
            ui::DrawItemCheckBox(
                ctx,
                GetHeaderSelectAllCheckboxRectDip(),
                hdr_cb_state,
                hovered_header_checkbox_,
                !items_.empty() ? 1.0f : 0.45f);
        }
        if (text_rc.Width() > 4.0f) {
            if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                    titles[i], TextFormatRole::Caption, text_rc.Width(), text_rc.Height(), true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_rc.left, text_rc.top),
                    layout.Get(),
                    ctx.brushes->GetBrush(is_sorted ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }

        if (is_sorted) {
            const FluentIconGlyph arrow = sort_ascending_
                                              ? FluentIconGlyph::ChevronUp
                                              : FluentIconGlyph::ChevronDown;
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                arrow,
                RectF::FromXYWH(col_rc.right - 20.0f, col_rc.top + 8.0f, 16.0f, 16.0f),
                ThemeBrushRole::AccentTextFill,
                10.5f);
        }

        // Subtle 14 DIP column divider tick
        const float tick_top = col_rc.top + (kHeaderBarHeightDip - 14.0f) * 0.5f;
        ctx.dc->DrawLine(
            D2D1::Point2F(col_rc.right, tick_top),
            D2D1::Point2F(col_rc.right, tick_top + 14.0f),
            ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
            1.0f);
    }

    ctx.dc->DrawLine(
        D2D1::Point2F(header_rc.left, header_rc.bottom - 0.5f),
        D2D1::Point2F(header_rc.right, header_rc.bottom - 0.5f),
        ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
        1.0f);
}

void RecycleBinView::PaintRowItem(
    const ui::PaintContext& ctx,
    size_t display_index,
    const RectF& item_local_rect_dip,
    ui::WidgetStateFlags item_state) {
    if (display_index >= items_.size()) {
        return;
    }

    const auto& entry = items_[display_index];
    const bool is_sel = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Selected);
    const bool is_hov = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Hovered);
    const bool is_foc = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Focused);

    const float cols_right_dip =
        item_local_rect_dip.left + (std::max)(0.0f, GetTotalColumnsWidthDip() - horizontal_scroll_dip_);
    RectF bounded_row_rc = item_local_rect_dip;
    bounded_row_rc.right = (std::min)(bounded_row_rc.right, cols_right_dip);
    const RectF highlight_rc = bounded_row_rc.Deflate(ThicknessF{4.0f, 1.0f, 4.0f, 1.0f});
    if ((is_sel || is_hov) && highlight_rc.Width() > 2.0f) {
        const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
            D2D1::RectF(highlight_rc.left, highlight_rc.top, highlight_rc.right, highlight_rc.bottom),
            5.0f,
            5.0f);
        if (is_sel) {
            const bool pane_focused = IsFocused();
            const ColorRgba txt_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
            const bool is_dark = (txt_pri.r > 0.5f);
            if (pane_focused) {
                const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                const float fill_alpha = is_hov
                    ? (is_dark ? 0.30f : 0.22f)
                    : (is_dark ? 0.24f : 0.16f);
                if (auto* sel_b = ctx.brushes->GetOrCreateSolidBrush(accent_col.WithAlpha(fill_alpha))) {
                    ctx.dc->FillRoundedRectangle(rrect, sel_b);
                }
                if (!is_foc && selected_hashes_.size() <= 1) {
                    if (auto* sel_border = ctx.brushes->GetOrCreateSolidBrush(
                            accent_col.WithAlpha(is_dark ? 0.42f : 0.34f))) {
                        const D2D1_ROUNDED_RECT rr_s = D2D1::RoundedRect(
                            D2D1::RectF(highlight_rc.left + 0.5f, highlight_rc.top + 0.5f, highlight_rc.right - 0.5f, highlight_rc.bottom - 0.5f),
                            4.5f,
                            4.5f);
                        ctx.dc->DrawRoundedRectangle(rr_s, sel_border, 1.0f);
                    }
                }
            } else {
                const ColorRgba inactive_col = ui::Widget::ResolveInactiveSelectionFill(ctx.brushes, is_hov);
                if (auto* sel_b = ctx.brushes->GetOrCreateSolidBrush(inactive_col)) {
                    ctx.dc->FillRoundedRectangle(rrect, sel_b);
                }
            }
        } else {
            ctx.dc->FillRoundedRectangle(rrect, ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay));
        }
    }
    if (is_foc) {
        const D2D1_ROUNDED_RECT rr_f = D2D1::RoundedRect(
            D2D1::RectF(highlight_rc.left + 0.5f, highlight_rc.top + 0.5f, highlight_rc.right - 0.5f, highlight_rc.bottom - 0.5f),
            4.5f,
            4.5f);
        ctx.dc->DrawRoundedRectangle(rr_f, ctx.brushes->GetBrush(ThemeBrushRole::BorderFocus), 1.0f);
    }

    const auto widths = GetColumnWidthsArray();
    float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;

    // Column 0: [Optional Checkbox] + Icon + Original File Name
    {
        const RectF col0_rc = RectF::FromXYWH(col_x, item_local_rect_dip.top, widths[0], item_local_rect_dip.Height());
        col_x += widths[0];

        if (show_item_checkboxes_ && widths[0] >= 24.0f &&
            (is_sel || is_hov || is_tablet_posture_)) {
            const bool cb_hov =
                hovered_checkbox_index_.has_value() && *hovered_checkbox_index_ == display_index;
            ui::DrawItemCheckBox(
                ctx,
                GetRowCheckboxVisualRectDip(item_local_rect_dip),
                is_sel ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                cb_hov,
                1.0f);
        }

        const RectF icon_rc = RectF::FromXYWH(
            col0_rc.left + (show_item_checkboxes_ ? (8.0f + GetCheckboxSlotWidthDip()) : 10.0f),
            col0_rc.top + 5.0f,
            20.0f,
            20.0f);
        const FluentIconGlyph glyph = entry.is_directory ? FluentIconGlyph::Folder : FluentIconGlyph::Document;
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            glyph,
            icon_rc,
            entry.is_directory ? ThemeBrushRole::AccentTextFill : ThemeBrushRole::TextSecondary,
            16.0f);

        const RectF name_rc = RectF::FromXYWH(
            icon_rc.right + 8.0f,
            col0_rc.top,
            (std::max)(10.0f, col0_rc.right - (icon_rc.right + 12.0f)),
            col0_rc.Height());
        const size_t name_len = entry.display_name.size();
        const bool has_highlight =
            (entry.highlight_length > 0 && static_cast<size_t>(entry.highlight_start) < name_len) ||
            (entry.highlight_length_2 > 0 && static_cast<size_t>(entry.highlight_start_2) < name_len) ||
            (entry.highlight_length_3 > 0 && static_cast<size_t>(entry.highlight_start_3) < name_len);
        auto layout = has_highlight
            ? ctx.brushes->CreateTextLayout(
                  entry.display_name,
                  TextFormatRole::Body,
                  name_rc.Width(),
                  name_rc.Height(),
                  true)
            : ctx.brushes->GetOrCreateTextLayout(
                  entry.display_name,
                  TextFormatRole::Body,
                  name_rc.Width(),
                  name_rc.Height(),
                  true);
        if (layout) {
            if (has_highlight) {
                ID2D1SolidColorBrush* accent_brush = ctx.brushes->GetBrush(ThemeBrushRole::Accent);
                auto apply_span = [&](uint16_t start, uint16_t length) {
                    if (length == 0 || static_cast<size_t>(start) >= name_len) {
                        return;
                    }
                    const size_t clamped_len =
                        (std::min)(static_cast<size_t>(length), name_len - static_cast<size_t>(start));
                    if (clamped_len == 0) {
                        return;
                    }
                    const DWRITE_TEXT_RANGE range{
                        static_cast<UINT32>(start),
                        static_cast<UINT32>(clamped_len)};
                    (void)layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
                    if (accent_brush != nullptr) {
                        (void)layout->SetDrawingEffect(accent_brush, range);
                    }
                };
                apply_span(entry.highlight_start, entry.highlight_length);
                apply_span(entry.highlight_start_2, entry.highlight_length_2);
                apply_span(entry.highlight_start_3, entry.highlight_length_3);
            }
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(name_rc.left, name_rc.top),
                layout.Get(),
                ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    // Columns 1..4: Original Location, Date Deleted, Size, Item Type
    const std::array<std::wstring_view, 4> sub_texts = {
        entry.original_location,
        entry.formatted_date_deleted,
        entry.formatted_size,
        entry.type_name,
    };

    auto* cap_base = ctx.brushes->GetTextFormat(TextFormatRole::Caption);
    IDWriteTextFormat* trailing_caption_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        cap_base ? cap_base->GetFontSize() : 12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    for (size_t c = 0; c < 4; ++c) {
        const float w = widths[c + 1];
        const bool is_size_col = (c == 2);
        const RectF cell_rc = RectF::FromXYWH(
            col_x + 10.0f,
            item_local_rect_dip.top,
            (std::max)(8.0f, w - (is_size_col ? 20.0f : 16.0f)),
            item_local_rect_dip.Height());
        col_x += w;

        if (sub_texts[c].empty()) {
            continue;
        }
        auto layout = (is_size_col && trailing_caption_fmt != nullptr)
            ? ctx.brushes->GetOrCreateTextLayout(
                  sub_texts[c],
                  trailing_caption_fmt,
                  cell_rc.Width(),
                  cell_rc.Height(),
                  true)
            : ctx.brushes->GetOrCreateTextLayout(
                  sub_texts[c],
                  TextFormatRole::Caption,
                  cell_rc.Width(),
                  cell_rc.Height(),
                  true);
        if (layout) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(cell_rc.left, cell_rc.top),
                layout.Get(),
                ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }
}

ui::Widget* RecycleBinView::HitTest(PointF window_pos_dip) {
    if (!IsVisible() || !IsEnabled()) {
        return nullptr;
    }
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!ContainsLocalPoint(local_pt)) {
        return nullptr;
    }
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    if (local_pt.y >= toolbar_h && local_pt.y <= toolbar_h + kHeaderBarHeightDip) {
        return this;
    }
    return Widget::HitTest(window_pos_dip);
}

ui::CursorType RecycleBinView::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (dragging_divider_col_.has_value() || HitTestHeaderDividerIndex(local_pos_dip).has_value()) {
        return ui::CursorType::SizeWE;
    }
    return Widget::GetCursorAt(local_pos_dip);
}

float RecycleBinView::GetCheckboxSlotWidthDip() const noexcept {
    return show_item_checkboxes_ ? ui::kDetailsCheckBoxSlotWidthDip : 0.0f;
}

RectF RecycleBinView::GetHeaderSelectAllCheckboxRectDip() const noexcept {
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    const float left = -horizontal_scroll_dip_ + ui::kDetailsHeaderCheckBoxLeftDip;
    const float top = toolbar_h + (kHeaderBarHeightDip - ui::kDetailsItemCheckBoxSizeDip) * 0.5f;
    return RectF::FromXYWH(left, top, ui::kDetailsItemCheckBoxSizeDip, ui::kDetailsItemCheckBoxSizeDip);
}

bool RecycleBinView::HitTestHeaderSelectAllCheckbox(PointF local_pos_dip) const noexcept {
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    if (!show_item_checkboxes_ ||
        local_pos_dip.y < toolbar_h ||
        local_pos_dip.y > toolbar_h + kHeaderBarHeightDip) {
        return false;
    }
    const float col_x = -horizontal_scroll_dip_;
    const float col0_right = col_x + GetColumnWidthsArray()[0];
    const float hit_left = col_x + ui::kDetailsHeaderCheckBoxHitLeftDip;
    const float hit_right = (std::min)(col0_right - 2.0f, col_x + ui::kDetailsHeaderCheckBoxHitRightDip);
    return hit_right > hit_left && local_pos_dip.x >= hit_left && local_pos_dip.x <= hit_right;
}

RectF RecycleBinView::GetRowCheckboxVisualRectDip(const RectF& item_local_rect_dip) const noexcept {
    const float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;
    return RectF::FromXYWH(
        col_x + ui::kDetailsCheckBoxLeftDip,
        item_local_rect_dip.top + (item_local_rect_dip.Height() - ui::kDetailsItemCheckBoxSizeDip) * 0.5f,
        ui::kDetailsItemCheckBoxSizeDip,
        ui::kDetailsItemCheckBoxSizeDip);
}

RectF RecycleBinView::GetRowCheckboxHitRectDip(const RectF& item_local_rect_dip) const noexcept {
    const float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;
    const float col0_right = col_x + GetColumnWidthsArray()[0];
    const float hit_left = col_x + ui::kDetailsCheckBoxHitLeftDip;
    const float hit_right = (std::min)(col0_right - 2.0f, col_x + ui::kDetailsCheckBoxHitRightDip);
    if (hit_right <= hit_left) {
        return {};
    }
    return RectF{hit_left, item_local_rect_dip.top, hit_right, item_local_rect_dip.bottom};
}

std::optional<size_t> RecycleBinView::HitTestRowCheckboxAtViewportPoint(
    PointF viewport_local_pos_dip) const noexcept {
    if (!show_item_checkboxes_ || !viewport_ || items_.empty()) {
        return std::nullopt;
    }
    if (viewport_local_pos_dip.y < viewport_->GetHeaderHeight()) {
        return std::nullopt;
    }
    const auto hit_idx = viewport_->HitTestItemAtViewportLocalPoint(viewport_local_pos_dip);
    if (!hit_idx.has_value() || *hit_idx >= items_.size()) {
        return std::nullopt;
    }
    const RectF item_rc = viewport_->GetItemViewportLocalRect(*hit_idx);
    if (item_rc.IsEmpty()) {
        return std::nullopt;
    }
    if (GetRowCheckboxHitRectDip(item_rc).Contains(viewport_local_pos_dip)) {
        return hit_idx;
    }
    return std::nullopt;
}

void RecycleBinView::HandleRowCheckboxClick(size_t display_index, const ui::MouseEvent& event) {
    if (display_index >= items_.size()) {
        return;
    }
    RequestFocus();
    marquee_base_captured_ = false;

    const uint64_t hash = items_[display_index].id_hash;
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);

    if (has_shift && anchor_index_.has_value()) {
        const size_t lo = (std::min)(*anchor_index_, display_index);
        const size_t hi = (std::max)(*anchor_index_, display_index);
        for (size_t i = lo; i <= hi && i < items_.size(); ++i) {
            selected_hashes_.insert(items_[i].id_hash);
        }
    } else {
        if (selected_hashes_.contains(hash)) {
            selected_hashes_.erase(hash);
        } else {
            selected_hashes_.insert(hash);
        }
        anchor_index_ = display_index;
    }

    focused_index_ = display_index;
    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

void RecycleBinView::ToggleSelectAllFromHeader() {
    if (items_.empty()) {
        return;
    }
    if (selected_hashes_.size() >= items_.size()) {
        ClearSelection();
    } else {
        SelectAll();
    }
}

void RecycleBinView::UpdateHoveredRowCheckbox(PointF viewport_local_pos_dip) {
    std::optional<size_t> next_cb;
    if (show_item_checkboxes_) {
        next_cb = HitTestRowCheckboxAtViewportPoint(viewport_local_pos_dip);
    }
    if (next_cb != hovered_checkbox_index_) {
        hovered_checkbox_index_ = next_cb;
        Invalidate();
    }
}

std::optional<size_t> RecycleBinView::HitTestHeaderDividerIndex(PointF local_pos_dip) const noexcept {
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    if (local_pos_dip.y < toolbar_h ||
        local_pos_dip.y > toolbar_h + kHeaderBarHeightDip) {
        return std::nullopt;
    }
    const auto widths = GetColumnWidthsArray();
    float edge_x = -horizontal_scroll_dip_;
    for (size_t i = 0; i < 5; ++i) {
        edge_x += widths[i];
        if (std::abs(local_pos_dip.x - edge_x) <= kColumnDividerHitRadiusDip) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<size_t> RecycleBinView::HitTestHeaderColumnIndex(PointF local_pos_dip) const noexcept {
    const float toolbar_h = GetEffectiveToolbarHeightDip();
    if (local_pos_dip.y < toolbar_h ||
        local_pos_dip.y > toolbar_h + kHeaderBarHeightDip) {
        return std::nullopt;
    }
    const auto widths = GetColumnWidthsArray();
    float cur_x = -horizontal_scroll_dip_;
    for (size_t i = 0; i < 5; ++i) {
        if (local_pos_dip.x >= cur_x && local_pos_dip.x < cur_x + widths[i]) {
            return i;
        }
        cur_x += widths[i];
    }
    return std::nullopt;
}

void RecycleBinView::OnMouseMove(ui::MouseEvent& event) {
    if (dragging_divider_col_.has_value()) {
        const float delta = event.local_pos_dip.x - divider_drag_start_x_dip_;
        SetColumnWidthByIndex(*dragging_divider_col_, divider_drag_start_width_dip_ + delta);
        SetCursor(ui::CursorType::SizeWE);
        event.handled = true;
        return;
    }

    if (HitTestHeaderDividerIndex(event.local_pos_dip).has_value()) {
        SetCursor(ui::CursorType::SizeWE);
        if (hovered_header_col_.has_value() || hovered_header_checkbox_) {
            hovered_header_col_.reset();
            hovered_header_checkbox_ = false;
            Invalidate();
        }
        return;
    }

    SetCursor(ui::CursorType::Arrow);

    if (HitTestHeaderSelectAllCheckbox(event.local_pos_dip)) {
        if (!hovered_header_checkbox_ || hovered_header_col_.has_value()) {
            hovered_header_checkbox_ = true;
            hovered_header_col_.reset();
            Invalidate();
        }
        return;
    }

    const auto col_hit = HitTestHeaderColumnIndex(event.local_pos_dip);
    if (col_hit != hovered_header_col_ || hovered_header_checkbox_) {
        hovered_header_checkbox_ = false;
        hovered_header_col_ = col_hit;
        Invalidate();
    }
}

void RecycleBinView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_header_col_.has_value() || hovered_header_checkbox_ || hovered_checkbox_index_.has_value()) {
        hovered_header_col_.reset();
        hovered_header_checkbox_ = false;
        hovered_checkbox_index_.reset();
        Invalidate();
    }
}

void RecycleBinView::OnMouseDown(ui::MouseEvent& event) {
    RequestFocus();
    if (event.button == ui::MouseButton::Left) {
        if (const auto div_idx = HitTestHeaderDividerIndex(event.local_pos_dip)) {
            dragging_divider_col_ = *div_idx;
            divider_drag_start_x_dip_ = event.local_pos_dip.x;
            divider_drag_start_width_dip_ = GetColumnWidthsArray()[*div_idx];
            CaptureMouse();
            event.handled = true;
            return;
        }
        if (HitTestHeaderSelectAllCheckbox(event.local_pos_dip)) {
            ToggleSelectAllFromHeader();
            event.handled = true;
            return;
        }
        if (const auto col_idx = HitTestHeaderColumnIndex(event.local_pos_dip)) {
            const auto target_col = static_cast<RecycleBinSortColumn>(*col_idx);
            const bool next_asc = (sort_column_ == target_col) ? !sort_ascending_ : true;
            SetSortOrder(target_col, next_asc);
            event.handled = true;
            return;
        }
    }
}

void RecycleBinView::OnMouseUp(ui::MouseEvent& event) {
    if (dragging_divider_col_.has_value()) {
        dragging_divider_col_.reset();
        ReleaseMouseCapture();
        SetCursor(ui::CursorType::Arrow);
        event.handled = true;
    }
    marquee_base_captured_ = false;
}

void RecycleBinView::OnMouseDoubleClick(ui::MouseEvent& event) {
    if (event.button == ui::MouseButton::Left) {
        if (const auto div_idx = HitTestHeaderDividerIndex(event.local_pos_dip)) {
            SetColumnWidthByIndex(*div_idx, 240.0f);
            event.handled = true;
            return;
        }
        if (HitTestHeaderSelectAllCheckbox(event.local_pos_dip)) {
            ToggleSelectAllFromHeader();
            event.handled = true;
        }
    }
}

void RecycleBinView::OnMouseWheel(ui::MouseEvent& event) {
    if ((ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) || event.is_horizontal_wheel) &&
        h_scrollbar_ && h_scrollbar_->IsVisible()) {
        const float max_x = h_scrollbar_->GetMaxScrollOffset();
        if (max_x > 0.5f) {
            h_smooth_scroll_.HandleWheel(
                this,
                horizontal_scroll_dip_,
                max_x,
                event.wheel_delta,
                64.0f,
                [this](float new_x) {
                    if (std::abs(new_x - horizontal_scroll_dip_) > 0.05f) {
                        horizontal_scroll_dip_ = new_x;
                        if (h_scrollbar_) {
                            h_scrollbar_->SetScrollOffset(horizontal_scroll_dip_);
                        }
                        Invalidate();
                    }
                },
                event.raw_wheel_delta);
        }
        event.handled = true;
        return;
    }
    if (viewport_) {
        viewport_->OnMouseWheel(event);
    }
}

void RecycleBinView::OnKeyDown(ui::KeyEvent& event) {
    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    if (event.virtual_key == VK_F5) {
        RefreshRecycleBinAsync();
        event.handled = true;
        return;
    }
    if (event.virtual_key == 'A' && ctrl && !alt) {
        SelectAll();
        event.handled = true;
        return;
    }
    if (event.virtual_key == 'X' && ctrl && !alt) {
        CutSelectedItemsToClipboard();
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_DELETE) {
        DeleteSelectedPermanentlyAsync();
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_RETURN && alt && !ctrl && !shift) {
        OpenPropertiesForSelectionOrBin();
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift && !ctrl && !alt)) {
        if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
            const uint32_t dpi = GetHost()->GetDpi();
            const PointF win_pt = LocalToWindow(
                PointF{36.0f, GetEffectiveToolbarHeightDip() + kHeaderBarHeightDip + 12.0f});
            POINT pt{DipToPhysical(win_pt.x, dpi), DipToPhysical(win_pt.y, dpi)};
            ::ClientToScreen(GetHost()->GetHwnd(), &pt);
            std::optional<size_t> target_idx;
            if (!selected_hashes_.empty()) {
                if (focused_index_.has_value() && *focused_index_ < items_.size() &&
                    selected_hashes_.contains(items_[*focused_index_].id_hash)) {
                    target_idx = *focused_index_;
                } else {
                    for (size_t i = 0; i < items_.size(); ++i) {
                        if (selected_hashes_.contains(items_[i].id_hash)) {
                            target_idx = i;
                            break;
                        }
                    }
                }
            }
            HandleItemContextMenu(target_idx, PointI{pt.x, pt.y}, nullptr);
            event.handled = true;
        }
        return;
    }
    if (!alt && event.virtual_key == VK_SPACE && !items_.empty()) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const size_t idx = (focused_index_.has_value() && *focused_index_ < items_.size())
            ? *focused_index_
            : 0;
        const uint64_t hash = items_[idx].id_hash;
        if (selected_hashes_.contains(hash)) {
            selected_hashes_.erase(hash);
        } else {
            selected_hashes_.insert(hash);
        }
        focused_index_ = idx;
        anchor_index_ = idx;
        if (viewport_) {
            viewport_->EnsureItemVisible(idx, false);
        }
        UpdateToolbarButtonsState();
        NotifySelectionSummary();
        Invalidate();
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_RETURN && focused_index_.has_value() &&
        *focused_index_ < items_.size()) {
        // Enter/Double-click in Recycle Bin strictly opens properties, never executes!
        OpenRecycleItemPropertiesSafeAsync(items_[*focused_index_]);
        event.handled = true;
        return;
    }

    if (!alt && !ctrl && !shift &&
        (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) &&
        h_scrollbar_ && h_scrollbar_->IsVisible()) {
        const float max_h = h_scrollbar_->GetMaxScrollOffset();
        if (max_h > 0.5f) {
            const float delta = (event.virtual_key == VK_RIGHT) ? 48.0f : -48.0f;
            horizontal_scroll_dip_ = std::clamp(horizontal_scroll_dip_ + delta, 0.0f, max_h);
            h_smooth_scroll_.Cancel(GetHost(), horizontal_scroll_dip_);
            h_scrollbar_->SetScrollOffset(horizontal_scroll_dip_);
            Invalidate();
            event.handled = true;
            return;
        }
    }

    if (!alt && !items_.empty() &&
        (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
         event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
         event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT)) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const size_t count = items_.size();
        const bool had_focus = focused_index_.has_value() && *focused_index_ < count;
        const size_t cur = had_focus ? *focused_index_ : 0;
        size_t next = cur;

        if (!had_focus) {
            next = (event.virtual_key == VK_END) ? (count - 1) : 0;
        } else if (event.virtual_key == VK_UP) {
            next = (cur > 0) ? (cur - 1) : 0;
        } else if (event.virtual_key == VK_DOWN) {
            next = (cur + 1 < count) ? (cur + 1) : (count - 1);
        } else if (event.virtual_key == VK_HOME) {
            next = 0;
        } else if (event.virtual_key == VK_END) {
            next = count - 1;
        } else if (event.virtual_key == VK_PRIOR) {
            next = (cur > 10) ? (cur - 10) : 0;
        } else if (event.virtual_key == VK_NEXT) {
            next = (std::min)(count - 1, cur + 10);
        }

        focused_index_ = next;
        if (ctrl && !shift) {
            // Ctrl+Arrow moves focus cursor without altering selection
        } else if (!shift) {
            anchor_index_ = next;
            selected_hashes_.clear();
            selected_hashes_.insert(items_[next].id_hash);
        } else {
            const size_t anchor =
                (anchor_index_.has_value() && *anchor_index_ < count) ? *anchor_index_ : cur;
            const size_t lo = (std::min)(anchor, next);
            const size_t hi = (std::max)(anchor, next);
            if (!ctrl) {
                selected_hashes_.clear();
            }
            for (size_t i = lo; i <= hi; ++i) {
                selected_hashes_.insert(items_[i].id_hash);
            }
        }

        if (viewport_) {
            viewport_->EnsureItemVisible(next, false);
        }
        UpdateToolbarButtonsState();
        NotifySelectionSummary();
        Invalidate();
        event.handled = true;
    }
}

void RecycleBinView::OnFocusGained() {
    if (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
        !items_.empty() && !focused_index_.has_value()) {
        focused_index_ = 0;
        if (viewport_) {
            viewport_->EnsureItemVisible(0, false);
        }
    }
    Invalidate();
}

void RecycleBinView::OnFocusLost() {
    type_ahead_buf_.clear();
    Invalidate();
}

void RecycleBinView::OnChar(ui::CharEvent& event) {
    if (items_.empty()) {
        return;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return;
    }
    const wchar_t ch = event.ch;
    if (ch < 0x20 || (ch == L' ' && type_ahead_buf_.empty())) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms - type_ahead_last_tick_ms_ > 700ULL) {
        type_ahead_buf_.clear();
    }
    type_ahead_last_tick_ms_ = now_ms;

    const wchar_t low_ch = static_cast<wchar_t>(::towlower(ch));
    const bool single_repeat = (type_ahead_buf_.size() == 1 && type_ahead_buf_[0] == low_ch);
    if (!single_repeat) {
        type_ahead_buf_.push_back(low_ch);
    }

    const size_t count = items_.size();
    const size_t cur = (focused_index_.has_value() && *focused_index_ < count) ? *focused_index_ : 0;
    const size_t start = single_repeat ? ((cur + 1) % count) : cur;

    auto matches = [](const std::wstring& name, const std::wstring& prefix) -> bool {
        if (name.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (static_cast<wchar_t>(::towlower(name[i])) != prefix[i]) {
                return false;
            }
        }
        return true;
    };

    for (size_t offset = 0; offset < count; ++offset) {
        const size_t idx = (start + offset) % count;
        if (matches(items_[idx].display_name, type_ahead_buf_)) {
            if (auto* h = GetHost()) {
                h->SetFocusFromKeyboard(true);
            }
            focused_index_ = idx;
            anchor_index_ = idx;
            selected_hashes_.clear();
            selected_hashes_.insert(items_[idx].id_hash);
            if (viewport_) {
                viewport_->EnsureItemVisible(idx, false);
            }
            UpdateToolbarButtonsState();
            NotifySelectionSummary();
            Invalidate();
            event.handled = true;
            return;
        }
    }
}

void RecycleBinView::HandleItemClick(size_t display_index, const ui::MouseEvent& event) {
    if (display_index >= items_.size()) {
        return;
    }
    RequestFocus();
    const uint64_t hash = items_[display_index].id_hash;

    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
        if (selected_hashes_.contains(hash)) {
            selected_hashes_.erase(hash);
        } else {
            selected_hashes_.insert(hash);
        }
        anchor_index_ = display_index;
    } else if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) && anchor_index_.has_value()) {
        selected_hashes_.clear();
        const size_t lo = (std::min)(*anchor_index_, display_index);
        const size_t hi = (std::max)(*anchor_index_, display_index);
        for (size_t i = lo; i <= hi && i < items_.size(); ++i) {
            selected_hashes_.insert(items_[i].id_hash);
        }
    } else {
        selected_hashes_.clear();
        selected_hashes_.insert(hash);
        anchor_index_ = display_index;
    }

    focused_index_ = display_index;
    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

void RecycleBinView::HandleItemDoubleClick(size_t display_index) {
    if (display_index >= items_.size()) {
        return;
    }
    // Anti-Accidental-Execution Guard!
    // Never execute or open a deleted file inside the Recycle Bin; instead invoke its native
    // Recycle Bin item Properties sheet (with Origin, Date Deleted, and Restore button),
    // falling back to ShowSafeRecycleItemPropertiesDialog if PIDL binding fails.
    OpenRecycleItemPropertiesSafeAsync(items_[display_index]);
}

void RecycleBinView::OpenRecycleItemPropertiesSafeAsync(const RecycleBinItemEntry& entry) {
    if (!thread_pool_ || !event_bus_ || entry.data_r_path.empty()) {
        ShowSafeRecycleItemPropertiesDialog(entry);
        return;
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    shell_view::DesktopNamespaceModel* const desktop_model = desktop_model_;

    thread_pool_->SubmitSta([weak_self, alive, ev_bus, desktop_model, hwnd, copy_entry = entry]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !ev_bus) {
            return;
        }
        const bool opened_native = InvokeRecycleBinChildVerbOnSta(
            copy_entry.data_r_path, "properties", L"properties", hwnd);
        if (!opened_native && alive->load(std::memory_order_acquire)) {
            ev_bus->PostCallbackToMainThread([weak_self, alive, copy_entry]() {
                if (alive && alive->load(std::memory_order_acquire)) {
                    if (auto locked = weak_self.lock()) {
                        static_cast<RecycleBinView*>(locked.get())
                            ->ShowSafeRecycleItemPropertiesDialog(copy_entry);
                    }
                }
            });
        } else if (opened_native && alive->load(std::memory_order_acquire)) {
            if (desktop_model != nullptr) {
                desktop_model->RefreshRecycleBinState(false);
            }
        }
    });
}

void RecycleBinView::OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement) {
    std::optional<size_t> target_idx;
    if (!selected_hashes_.empty()) {
        if (focused_index_.has_value() && *focused_index_ < items_.size() &&
            selected_hashes_.contains(items_[*focused_index_].id_hash)) {
            target_idx = *focused_index_;
        } else {
            for (size_t i = 0; i < items_.size(); ++i) {
                if (selected_hashes_.contains(items_[i].id_hash)) {
                    target_idx = i;
                    break;
                }
            }
        }
    }
    HandleItemContextMenu(target_idx, placement.anchor_pt, &placement);
}

void RecycleBinView::OpenPropertiesForSelectionOrBin() {
    if (!selected_hashes_.empty()) {
        if (focused_index_.has_value() && *focused_index_ < items_.size() &&
            selected_hashes_.contains(items_[*focused_index_].id_hash)) {
            OpenRecycleItemPropertiesSafeAsync(items_[*focused_index_]);
            return;
        }
        for (const auto& item : items_) {
            if (selected_hashes_.contains(item.id_hash)) {
                OpenRecycleItemPropertiesSafeAsync(item);
                return;
            }
        }
    }
    if (file_op_engine_ != nullptr) {
        const HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        file_op_engine_->ShowNativePropertiesDialogAsync(
            {std::wstring(shell_view::kClsidRecycleBin)}, hwnd);
    }
}

void RecycleBinView::ShowSafeRecycleItemPropertiesDialog(const RecycleBinItemEntry& entry) {
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    std::wstring details =
        (is_en ? L"Name: " : ZhUiC(L"名称: ")) + entry.display_name + L"\n" +
        (is_en ? L"Original Location: " : ZhUiC(L"原位置: ")) + entry.original_location + L"\n" +
        (is_en ? L"Date Deleted: " : ZhUiC(L"删除日期: ")) + entry.formatted_date_deleted + L"\n" +
        (is_en ? L"Type: " : ZhUiC(L"项目类型: ")) + entry.type_name;
    if (!entry.is_directory) {
        details += L"\n" + std::wstring(is_en ? L"Size: " : ZhUiC(L"大小: ")) + entry.formatted_size;
    }

    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = hwnd;
    dlg.tone = ui::MessageDialogTone::Info;
    dlg.custom_icon = core::FluentIconGlyph::Properties;
    dlg.title = entry.display_name + (is_en ? L" - Properties" : ZhUiC(L" - 回收站属性"));
    dlg.message = is_en
        ? L"To prevent accidental execution, items cannot be opened directly inside the Recycle Bin. Restore this item to its original location now?"
        : std::wstring(ZhUiC(L"为防止误运行已删除文件，回收站内禁止直接打开项目。是否立即将该项还原至原位置？"));
    dlg.detail_box = std::move(details);
    dlg.detail_monospace = false;
    dlg.buttons = {
        {IDYES, is_en ? L"Restore" : std::wstring(ZhUiC(L"立即还原")), ui::MessageDialogButtonStyle::Primary},
        {IDCANCEL, is_en ? L"Close" : std::wstring(ZhUiC(L"关闭")), ui::MessageDialogButtonStyle::Secondary},
    };
    dlg.default_button_id = IDYES;
    dlg.cancel_button_id = IDCANCEL;

    if (ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES) {
        ExecuteBatchRestoreAsync({entry});
    }
}

void RecycleBinView::HandleItemContextMenu(
    std::optional<size_t> display_index,
    PointI screen_pt,
    const ui::PopupMenuPlacement* custom_placement) {
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }
    if (custom_placement == nullptr) {
        RequestFocus();
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const HWND hwnd = GetHost()->GetHwnd();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::ConfigCenter* config_center = config_center_;
    shell_view::FileOperationEngine* file_op = file_op_engine_;

    std::vector<ui::PopupMenuItem> menu_items;

    if (display_index.has_value() && *display_index < items_.size()) {
        const uint64_t hash = items_[*display_index].id_hash;
        if (!selected_hashes_.contains(hash)) {
            selected_hashes_.clear();
            selected_hashes_.insert(hash);
            focused_index_ = *display_index;
            UpdateToolbarButtonsState();
            NotifySelectionSummary();
            Invalidate();
        }

        const RecycleBinItemEntry clicked_entry = items_[*display_index];
        const bool single_sel = (selected_hashes_.size() == 1);

        {
            ui::PopupMenuItem restore_it{};
            restore_it.label = is_en ? L"Restore" : ZhUiC(L"还原");
            restore_it.icon = core::FluentIconGlyph::Revert;
            restore_it.is_default = false;
            restore_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->RestoreSelectedItemsAsync();
                }
            };
            menu_items.push_back(std::move(restore_it));
        }

        menu_items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem cut_it{};
            cut_it.label = is_en ? L"Cut" : ZhUiC(L"剪切");
            cut_it.shortcut_hint = L"Ctrl+X";
            cut_it.icon = core::FluentIconGlyph::Cut;
            cut_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->CutSelectedItemsToClipboard();
                }
            };
            menu_items.push_back(std::move(cut_it));
        }
        {
            ui::PopupMenuItem del_it{};
            del_it.label = is_en ? L"Delete permanently" : ZhUiC(L"永久删除");
            del_it.shortcut_hint = L"Del";
            del_it.icon = core::FluentIconGlyph::Delete;
            del_it.is_danger = false;
            del_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->DeleteSelectedPermanentlyAsync();
                }
            };
            menu_items.push_back(std::move(del_it));
        }

        menu_items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.is_enabled = single_sel;
            prop_it.on_invoke = [weak_self, entry_copy = clicked_entry]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())
                        ->OpenRecycleItemPropertiesSafeAsync(entry_copy);
                }
            };
            menu_items.push_back(std::move(prop_it));
        }
    } else {
        ClearSelection();

        bool show_ext = true;
        bool show_hid = false;
        bool show_cb = false;
        if (config_center != nullptr) {
            const auto& fm_opts = config_center->GetConfig().file_manager;
            show_ext = fm_opts.show_file_extensions;
            show_hid = fm_opts.show_hidden_files;
            show_cb = fm_opts.show_item_checkboxes;
        }

        // 1. View submenu
        {
            ui::PopupMenuItem view_sub{};
            view_sub.label = is_en ? L"View" : ZhUiC(L"查看");
            view_sub.icon = core::FluentIconGlyph::ViewList;

            ui::PopupMenuItem details_it{};
            details_it.label = is_en ? L"Details" : ZhUiC(L"详细信息");
            details_it.is_checked = true;
            details_it.is_radio_check = true;
            details_it.is_enabled = false;
            view_sub.submenu_items.push_back(std::move(details_it));

            if (on_toggle_nav_pane_ || on_toggle_command_bar_) {
                view_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());
                if (on_toggle_nav_pane_) {
                    const bool cur_nav = is_nav_pane_visible_ ? is_nav_pane_visible_() : true;
                    ui::PopupMenuItem nav_it{};
                    nav_it.label = is_en ? L"Navigation pane" : ZhUiC(L"导航窗格");
                    nav_it.is_checked = cur_nav;
                    auto cb = on_toggle_nav_pane_;
                    nav_it.on_invoke = [cb, next = !cur_nav]() { cb(next); };
                    view_sub.submenu_items.push_back(std::move(nav_it));
                }
                if (on_toggle_command_bar_) {
                    const bool cur_cmd = is_command_bar_visible_ ? is_command_bar_visible_() : true;
                    ui::PopupMenuItem cmd_it{};
                    cmd_it.label = is_en ? L"Command bar" : ZhUiC(L"命令栏");
                    cmd_it.is_checked = cur_cmd;
                    auto cb = on_toggle_command_bar_;
                    cmd_it.on_invoke = [cb, next = !cur_cmd]() { cb(next); };
                    view_sub.submenu_items.push_back(std::move(cmd_it));
                }
            }

            view_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());

            ui::PopupMenuItem cb_it{};
            cb_it.label = is_en ? L"Item check boxes" : ZhUiC(L"项目复选框");
            cb_it.is_checked = show_cb;
            cb_it.on_invoke = [config_center]() {
                if (config_center != nullptr) {
                    const auto fm = config_center->GetConfig().file_manager;
                    (void)config_center->UpdateShowItemCheckboxes(!fm.show_item_checkboxes);
                }
            };
            view_sub.submenu_items.push_back(std::move(cb_it));

            ui::PopupMenuItem ext_it{};
            ext_it.label = is_en ? L"File name extensions" : ZhUiC(L"文件扩展名");
            ext_it.is_checked = show_ext;
            ext_it.on_invoke = [config_center]() {
                if (config_center != nullptr) {
                    const auto fm = config_center->GetConfig().file_manager;
                    (void)config_center->UpdateShellViewOptions(
                        !fm.show_file_extensions, fm.show_hidden_files, fm.show_super_hidden_files);
                }
            };
            view_sub.submenu_items.push_back(std::move(ext_it));

            ui::PopupMenuItem hid_it{};
            hid_it.label = is_en ? L"Hidden items" : ZhUiC(L"隐藏的项目");
            hid_it.is_checked = show_hid;
            hid_it.on_invoke = [config_center]() {
                if (config_center != nullptr) {
                    const auto fm = config_center->GetConfig().file_manager;
                    (void)config_center->UpdateShellViewOptions(
                        fm.show_file_extensions, !fm.show_hidden_files, fm.show_super_hidden_files);
                }
            };
            view_sub.submenu_items.push_back(std::move(hid_it));

            menu_items.push_back(std::move(view_sub));
        }

        // 2. Sort by submenu
        {
            ui::PopupMenuItem sort_sub{};
            sort_sub.label = is_en ? L"Sort by" : ZhUiC(L"排序方式");
            sort_sub.icon = core::FluentIconGlyph::Sort;

            const RecycleBinSortColumn cur_col = sort_column_;
            const bool cur_asc = sort_ascending_;

            auto add_sort_col = [&](std::wstring label, RecycleBinSortColumn col) {
                ui::PopupMenuItem it{};
                it.label = std::move(label);
                it.is_checked = (cur_col == col);
                it.is_radio_check = true;
                it.on_invoke = [weak_self, col]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<RecycleBinView*>(locked.get());
                        if (self->sort_column_ == col) {
                            self->sort_ascending_ = !self->sort_ascending_;
                        } else {
                            self->sort_column_ = col;
                            self->sort_ascending_ = (col != RecycleBinSortColumn::DateDeleted &&
                                                     col != RecycleBinSortColumn::Size);
                        }
                        self->SortEntriesInPlace();
                        self->Invalidate();
                    }
                };
                sort_sub.submenu_items.push_back(std::move(it));
            };

            add_sort_col(is_en ? L"Name" : ZhUiC(L"名称"), RecycleBinSortColumn::Name);
            add_sort_col(is_en ? L"Original location" : ZhUiC(L"原位置"), RecycleBinSortColumn::OriginalLocation);
            add_sort_col(is_en ? L"Date deleted" : ZhUiC(L"删除日期"), RecycleBinSortColumn::DateDeleted);
            add_sort_col(is_en ? L"Size" : ZhUiC(L"大小"), RecycleBinSortColumn::Size);
            add_sort_col(is_en ? L"Item type" : ZhUiC(L"项目类型"), RecycleBinSortColumn::ItemType);

            sort_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());

            ui::PopupMenuItem asc_it{};
            asc_it.label = is_en ? L"Ascending" : ZhUiC(L"递增");
            asc_it.is_checked = cur_asc;
            asc_it.is_radio_check = true;
            asc_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<RecycleBinView*>(locked.get());
                    self->sort_ascending_ = true;
                    self->SortEntriesInPlace();
                    self->Invalidate();
                }
            };
            sort_sub.submenu_items.push_back(std::move(asc_it));

            ui::PopupMenuItem desc_it{};
            desc_it.label = is_en ? L"Descending" : ZhUiC(L"递减");
            desc_it.is_checked = !cur_asc;
            desc_it.is_radio_check = true;
            desc_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<RecycleBinView*>(locked.get());
                    self->sort_ascending_ = false;
                    self->SortEntriesInPlace();
                    self->Invalidate();
                }
            };
            sort_sub.submenu_items.push_back(std::move(desc_it));

            menu_items.push_back(std::move(sort_sub));
        }

        // 3. Refresh
        {
            ui::PopupMenuItem ref_it{};
            ref_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
            ref_it.shortcut_hint = L"F5";
            ref_it.icon = core::FluentIconGlyph::Refresh;
            ref_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->RefreshRecycleBinAsync();
                }
            };
            menu_items.push_back(std::move(ref_it));
        }

        menu_items.push_back(ui::PopupMenuItem::Separator());

        // 4. Empty Recycle Bin & Restore all items
        const bool bin_non_empty = !all_items_.empty();
        const bool has_visible_items = !items_.empty();
        {
            ui::PopupMenuItem empty_it{};
            empty_it.label = is_en ? L"Empty Recycle Bin" : ZhUiC(L"清空回收站");
            empty_it.icon = core::FluentIconGlyph::Delete;
            empty_it.is_enabled = bin_non_empty;
            empty_it.is_danger = false;
            empty_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->EmptyRecycleBinAsync();
                }
            };
            menu_items.push_back(std::move(empty_it));
        }
        {
            ui::PopupMenuItem restore_all{};
            restore_all.label = is_en ? L"Restore all items" : ZhUiC(L"还原所有项目");
            restore_all.icon = core::FluentIconGlyph::Revert;
            restore_all.is_enabled = has_visible_items;
            restore_all.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<RecycleBinView*>(locked.get())->RestoreAllItemsAsync();
                }
            };
            menu_items.push_back(std::move(restore_all));
        }

        menu_items.push_back(ui::PopupMenuItem::Separator());

        // 5. Recycle Bin Properties
        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync(
                        {std::wstring(shell_view::kClsidRecycleBin)}, hwnd);
                }
            };
            menu_items.push_back(std::move(prop_it));
        }
    }

    if (custom_placement != nullptr) {
        (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(menu_items));
    } else {
        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(menu_items));
    }
}

void RecycleBinView::HandleMarqueeSelection(
    const RectF& document_rect_dip,
    ui::MarqueeCombineMode mode) {
    if (!viewport_) {
        return;
    }
    if (!marquee_base_captured_) {
        marquee_base_hashes_ = selected_hashes_;
        marquee_base_captured_ = true;
    }

    std::vector<size_t> hit_indices;
    viewport_->QueryItemsIntersectingDocumentRect(document_rect_dip, hit_indices);

    if (mode == ui::MarqueeCombineMode::Replace) {
        selected_hashes_.clear();
        for (size_t idx : hit_indices) {
            if (idx < items_.size()) {
                selected_hashes_.insert(items_[idx].id_hash);
            }
        }
    } else if (mode == ui::MarqueeCombineMode::Append) {
        selected_hashes_ = marquee_base_hashes_;
        for (size_t idx : hit_indices) {
            if (idx < items_.size()) {
                selected_hashes_.insert(items_[idx].id_hash);
            }
        }
    } else if (mode == ui::MarqueeCombineMode::Invert) {
        selected_hashes_ = marquee_base_hashes_;
        for (size_t idx : hit_indices) {
            if (idx < items_.size()) {
                const uint64_t h = items_[idx].id_hash;
                if (selected_hashes_.contains(h)) {
                    selected_hashes_.erase(h);
                } else {
                    selected_hashes_.insert(h);
                }
            }
        }
    }

    UpdateToolbarButtonsState();
    NotifySelectionSummary();
    Invalidate();
}

void RecycleBinView::NotifySelectionSummary() {
    if (on_selection_summary_) {
        on_selection_summary_(ComputeSelectionSummary());
    }
}

} // namespace liteshell::modules::file_manager
