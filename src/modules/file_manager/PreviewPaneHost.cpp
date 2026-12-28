#include "os/pch.h"
#include "modules/file_manager/PreviewPaneHost.h"
#include "shell_view/PortableDeviceManager.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"

namespace liteshell::modules::file_manager {

namespace {

constexpr wchar_t kPreviewChildWndClass[] = L"LiteShell_PreviewHandlerHostChild";
constexpr wchar_t kPreviewHandlerShellExSubKey[] =
    L"\\ShellEx\\{8895b1c6-b41f-4c1c-a562-0d564250836f}";

LRESULT CALLBACK PreviewChildWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    if (msg == WM_CLOSE) {
        ::DestroyWindow(hwnd);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void EnsurePreviewChildWindowClassRegistered() noexcept {
    static std::once_flag reg_once;
    std::call_once(reg_once, []() noexcept {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &PreviewChildWndProc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kPreviewChildWndClass;
        ::RegisterClassExW(&wc);
    });
}

[[nodiscard]] bool WaitForHandlePumpingSendMessages(HANDLE handle, uint32_t timeout_ms) noexcept {
    if (!handle) {
        return true;
    }
    if (::WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) {
        return true;
    }
    const uint64_t deadline = ::GetTickCount64() + static_cast<uint64_t>(timeout_ms);
    for (;;) {
        const uint64_t now = ::GetTickCount64();
        if (now >= deadline) {
            return ::WaitForSingleObject(handle, 0) == WAIT_OBJECT_0;
        }
        const DWORD remaining = static_cast<DWORD>(deadline - now);
        const DWORD res = ::MsgWaitForMultipleObjectsEx(
            1,
            &handle,
            remaining,
            QS_SENDMESSAGE,
            MWMO_INPUTAVAILABLE);
        if (res == WAIT_OBJECT_0) {
            return true;
        }
        if (res == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            (void)::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            continue;
        }
        return ::WaitForSingleObject(handle, 0) == WAIT_OBJECT_0;
    }
}

[[nodiscard]] std::wstring ExtractLowercaseExt(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring_view filename =
        (slash != std::wstring_view::npos) ? path.substr(slash + 1) : path;
    const size_t dot = filename.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0) {
        return L"";
    }
    std::wstring ext(filename.substr(dot));
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return ext;
}

[[nodiscard]] bool ReadRegDefaultString(HKEY root, const std::wstring& subkey, std::wstring& out_val) {
    wchar_t buf[256]{};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey.c_str(),
        nullptr,
        RRF_RT_REG_SZ,
        &type,
        buf,
        &cb);
    if (st == ERROR_SUCCESS && buf[0] != L'\0') {
        out_val = buf;
        return true;
    }
    return false;
}

void SplitTextIntoLines(std::wstring_view text, std::vector<std::wstring>& out_lines) {
    out_lines.clear();
    out_lines.reserve(256);

    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n') {
            size_t end = i;
            if (end > start && text[end - 1] == L'\r') {
                --end;
            }
            out_lines.emplace_back(text.substr(start, end - start));
            start = i + 1;
            if (out_lines.size() >= 2000) {
                break;
            }
        }
    }
    if (start <= text.size() && out_lines.size() < 2000) {
        std::wstring_view tail = text.substr(start);
        if (!tail.empty() && tail.back() == L'\r') {
            tail.remove_suffix(1);
        }
        out_lines.emplace_back(tail);
    }
}

} // namespace

PreviewPaneHost::PreviewPaneHost()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)),
      preview_req_token_(std::make_shared<std::atomic<uint64_t>>(0)) {
    SetId("preview_pane_host");
    SetClipToBounds(true);

    v_scrollbar_ = std::make_shared<ui::ScrollBarControl>(ui::ScrollOrientation::Vertical);
    v_scrollbar_->SetDelegateWheelToParent(true);
    v_scrollbar_->SetOnScrollOffsetChanged([this](float new_y) {
        text_scroll_y_dip_ = new_y;
        smooth_scroll_.Cancel(GetHost(), text_scroll_y_dip_);
        Invalidate();
    });
    v_scrollbar_->SetVisible(false);
    AddChild(v_scrollbar_);
}

PreviewPaneHost::~PreviewPaneHost() {
    Shutdown();
}

void PreviewPaneHost::Initialize(
    HWND parent_explorer_hwnd,
    core::RenderEngine* render_engine,
    core::TextureResourcePool* texture_pool,
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus) {
    parent_hwnd_ = parent_explorer_hwnd;
    render_engine_ = render_engine;
    texture_pool_ = texture_pool;
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    if (!alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        alive_token_ = std::make_shared<std::atomic<bool>>(true);
    }
    if (!preview_req_token_) {
        preview_req_token_ = std::make_shared<std::atomic<uint64_t>>(
            preview_request_id_.load(std::memory_order_acquire));
    }
    // Zero-memory contract: STA surrogate thread & child HWND are started
    // lazily on demand only when a native IPreviewHandler is actually opened.
}

void PreviewPaneHost::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    const uint64_t next_id = preview_request_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (preview_req_token_) {
        preview_req_token_->store(next_id, std::memory_order_release);
    }
    preview_bitmap_.Reset();
    type_icon_bitmap_.Reset();
    metadata_rows_.clear();
    text_lines_.clear();
    text_lines_.shrink_to_fit();
    StopDedicatedStaHostThread();
}

bool PreviewPaneHost::IsBuiltInImageExtension(std::wstring_view lowercase_ext) noexcept {
    static constexpr std::wstring_view kImageExts[] = {
        L".png",  L".jpg",  L".jpeg", L".jpe", L".jfif", L".webp",
        L".bmp",  L".dib",  L".gif",  L".ico", L".tiff", L".tif",
        L".wdp",  L".jxr",  L".hdp",  L".heic", L".heif", L".avif",
        L".jxl",  L".jp2",  L".raw",  L".cr2", L".nef",  L".arw",
        L".dng",  L".orf",  L".rw2",
    };
    for (std::wstring_view ext : kImageExts) {
        if (lowercase_ext == ext) {
            return true;
        }
    }
    return false;
}

bool PreviewPaneHost::IsBuiltInVideoExtension(std::wstring_view lowercase_ext) noexcept {
    static constexpr std::wstring_view kVideoExts[] = {
        L".mp4",  L".m4v",  L".mov",  L".avi",  L".mkv",  L".wmv",
        L".webm", L".mpg",  L".mpeg", L".3gp",  L".3g2",  L".flv",
        L".f4v",  L".ts",   L".m2ts", L".mts",  L".asf",  L".ogv",
        L".vob",  L".rmvb", L".mxf",
    };
    for (std::wstring_view ext : kVideoExts) {
        if (lowercase_ext == ext) {
            return true;
        }
    }
    return false;
}

bool PreviewPaneHost::IsBuiltInTextOrCodeExtension(std::wstring_view lowercase_ext) noexcept {
    static constexpr std::wstring_view kTextExts[] = {
        L".txt",   L".md",    L".markdown", L".toml", L".json",  L".jsonc",
        L".xml",   L".yaml",  L".yml",      L".ini",  L".cfg",   L".conf",
        L".log",   L".csv",   L".tsv",      L".cpp",  L".c",     L".cc",
        L".cxx",   L".h",     L".hpp",      L".hxx",  L".inl",   L".cs",
        L".java",  L".go",    L".py",       L".pyw",  L".js",    L".mjs",
        L".cjs",   L".ts",    L".tsx",      L".jsx",  L".rs",    L".bat",
        L".cmd",   L".ps1",   L".psm1",     L".sh",   L".bash",  L".zsh",
        L".sql",   L".html",  L".htm",      L".css",  L".scss",  L".less",
        L".cmake", L".gitignore", L".gitattributes", L".editorconfig", L".env",
        L".reg",   L".manifest", L".props", L".targets", L".sln",
    };
    for (std::wstring_view ext : kTextExts) {
        if (lowercase_ext == ext) {
            return true;
        }
    }
    return false;
}

bool PreviewPaneHost::ReadTextFileHead64Kb(
    const std::wstring& file_path,
    std::vector<std::wstring>& out_lines,
    std::wstring& out_encoding_name,
    bool& out_was_truncated,
    uint64_t& out_total_file_bytes) {
    out_lines.clear();
    out_encoding_name = L"UTF-8";
    out_was_truncated = false;
    out_total_file_bytes = 0;

    // Never open file streams on cloud-only placeholders (OneDrive/iCloud)
    // to prevent triggering cldflt.sys background download storms!
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
    WIN32_FILE_ATTRIBUTE_DATA pre_fad{};
    if (!::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &pre_fad)) {
        return false;
    }
    if ((pre_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        DirectoryEnumerator::IsCloudPlaceholderAttributes(pre_fad.dwFileAttributes)) {
        return false;
    }

    // Strictly open in read-only non-locking mode (FILE_SHARE_READ | Write | Delete),
    // read at most the first 64 KB (65536 bytes), and close the handle IMMEDIATELY!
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

    LARGE_INTEGER fsize{};
    if (::GetFileSizeEx(hfile, &fsize) && fsize.QuadPart > 0) {
        out_total_file_bytes = static_cast<uint64_t>(fsize.QuadPart);
    }

    const size_t bytes_to_read = static_cast<size_t>(
        (std::min)(out_total_file_bytes, static_cast<uint64_t>(kMaxTextPreviewHeadBytes)));
    out_was_truncated = (out_total_file_bytes > kMaxTextPreviewHeadBytes);

    std::vector<uint8_t> raw_bytes(bytes_to_read);
    DWORD actual_read = 0;
    const BOOL ok = (bytes_to_read == 0)
                        ? TRUE
                        : ::ReadFile(
                              hfile,
                              raw_bytes.data(),
                              static_cast<DWORD>(bytes_to_read),
                              &actual_read,
                              nullptr);
    // Close file handle immediately so the file is NEVER locked!
    ::CloseHandle(hfile);

    if (!ok) {
        return false;
    }
    raw_bytes.resize(actual_read);
    if (raw_bytes.empty()) {
        out_lines.push_back(L"");
        return true;
    }

    std::wstring decoded_text;

    // 1. Check UTF-8 BOM (EF BB BF)
    if (raw_bytes.size() >= 3 &&
        raw_bytes[0] == 0xEF && raw_bytes[1] == 0xBB && raw_bytes[2] == 0xBF) {
        out_encoding_name = L"UTF-8 BOM";
        decoded_text = os::FileSystemUtils::Utf8ToWide(std::string_view(
            reinterpret_cast<const char*>(raw_bytes.data() + 3),
            raw_bytes.size() - 3));
    }
    // 2. Check UTF-16LE BOM (FF FE)
    else if (raw_bytes.size() >= 2 && raw_bytes[0] == 0xFF && raw_bytes[1] == 0xFE) {
        out_encoding_name = L"UTF-16 LE";
        const size_t wchar_count = (raw_bytes.size() - 2) / sizeof(wchar_t);
        decoded_text.assign(
            reinterpret_cast<const wchar_t*>(raw_bytes.data() + 2),
            wchar_count);
    }
    // 3. Check UTF-16BE BOM (FE FF)
    else if (raw_bytes.size() >= 2 && raw_bytes[0] == 0xFE && raw_bytes[1] == 0xFF) {
        out_encoding_name = L"UTF-16 BE";
        const size_t wchar_count = (raw_bytes.size() - 2) / sizeof(wchar_t);
        decoded_text.resize(wchar_count);
        const uint8_t* p = raw_bytes.data() + 2;
        for (size_t i = 0; i < wchar_count; ++i) {
            decoded_text[i] = static_cast<wchar_t>((static_cast<uint16_t>(p[i * 2]) << 8) | p[i * 2 + 1]);
        }
    } else {
        // Trim any incomplete trailing UTF-8 multi-byte sequence due to 64 KB boundary truncation
        size_t valid_len = raw_bytes.size();
        if (out_was_truncated && valid_len > 0) {
            size_t back = valid_len;
            while (back > 0 && (valid_len - back) < 4 && (raw_bytes[back - 1] & 0xC0) == 0x80) {
                --back;
            }
            if (back > 0 && (raw_bytes[back - 1] & 0x80) != 0) {
                valid_len = back - 1;
            }
        }

        // Try strict UTF-8 conversion first
        const int u8_chars = ::MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            reinterpret_cast<const char*>(raw_bytes.data()),
            static_cast<int>(valid_len),
            nullptr,
            0);
        if (u8_chars > 0) {
            out_encoding_name = L"UTF-8";
            decoded_text.resize(static_cast<size_t>(u8_chars));
            ::MultiByteToWideChar(
                CP_UTF8,
                0,
                reinterpret_cast<const char*>(raw_bytes.data()),
                static_cast<int>(valid_len),
                decoded_text.data(),
                u8_chars);
        } else {
            // Fallback to GBK / CP936 (or system ACP)
            out_encoding_name = L"GBK / ANSI";
            const UINT cp = (::GetACP() == 936) ? 936u : CP_ACP;
            const int acp_chars = ::MultiByteToWideChar(
                cp,
                0,
                reinterpret_cast<const char*>(raw_bytes.data()),
                static_cast<int>(raw_bytes.size()),
                nullptr,
                0);
            if (acp_chars > 0) {
                decoded_text.resize(static_cast<size_t>(acp_chars));
                ::MultiByteToWideChar(
                    cp,
                    0,
                    reinterpret_cast<const char*>(raw_bytes.data()),
                    static_cast<int>(raw_bytes.size()),
                    decoded_text.data(),
                    acp_chars);
            }
        }
    }

    // Trim trailing lone UTF-16 high surrogate if 64 KB boundary split a surrogate pair
    if (out_was_truncated && !decoded_text.empty()) {
        const wchar_t last_ch = decoded_text.back();
        if (last_ch >= 0xD800 && last_ch <= 0xDBFF) {
            decoded_text.pop_back();
        }
    }

    // Replace any embedded NUL characters with spaces so DirectWrite renders cleanly
    for (wchar_t& ch : decoded_text) {
        if (ch == L'\0') {
            ch = L' ';
        }
    }

    SplitTextIntoLines(decoded_text, out_lines);
    return true;
}

std::optional<CLSID> PreviewPaneHost::ResolvePreviewHandlerClsid(
    std::wstring_view lowercase_ext) {
    if (lowercase_ext.empty() || lowercase_ext.front() != L'.') {
        return std::nullopt;
    }

    const std::wstring ext_str(lowercase_ext);
    std::wstring clsid_str;

    // 1. Direct HKCR\<ext>\ShellEx\{8895b1c6-b41f-4c1c-a562-0d564250836f}
    if (!ReadRegDefaultString(HKEY_CLASSES_ROOT, ext_str + kPreviewHandlerShellExSubKey, clsid_str)) {
        // 2. Via ProgID: HKCR\<ext> (Default) -> HKCR\<ProgID>\ShellEx\{8895b1c6...}
        std::wstring prog_id;
        if (ReadRegDefaultString(HKEY_CLASSES_ROOT, ext_str, prog_id) && !prog_id.empty()) {
            (void)ReadRegDefaultString(
                HKEY_CLASSES_ROOT,
                prog_id + kPreviewHandlerShellExSubKey,
                clsid_str);
        }
    }

    // 3. Via SystemFileAssociations\<ext>\ShellEx\{8895b1c6...}
    if (clsid_str.empty()) {
        (void)ReadRegDefaultString(
            HKEY_CLASSES_ROOT,
            L"SystemFileAssociations\\" + ext_str + kPreviewHandlerShellExSubKey,
            clsid_str);
    }

    if (clsid_str.empty()) {
        return std::nullopt;
    }

    CLSID clsid{};
    if (SUCCEEDED(::CLSIDFromString(clsid_str.c_str(), &clsid))) {
        return clsid;
    }
    return std::nullopt;
}

void PreviewPaneHost::UpdatePreviewTarget(const std::wstring& file_path, bool pane_open) {
    const bool was_open = pane_open_;
    pane_open_ = pane_open;

    if (!pane_open_) {
        // Zero memory footprint when closed; immediately unload preview stream!
        if (was_open || content_kind_ != PreviewContentKind::Empty) {
            UnloadCurrentPreview();
        }
        return;
    }

    if (file_path == active_file_path_ && content_kind_ != PreviewContentKind::Empty) {
        return;
    }

    // Immediately unload any previous IPreviewHandler before switching files
    HideAndUnloadNativeHandlerOnSta(false);

    active_file_path_ = file_path;
    preview_bitmap_.Reset();
    type_icon_bitmap_.Reset();
    is_directory_target_ = false;
    metadata_rows_.clear();
    title_trimmed_ = false;
    footer_line1_trimmed_ = false;
    footer_line2_trimmed_ = false;
    text_lines_.clear();
    text_scroll_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    if (v_scrollbar_) {
        v_scrollbar_->SetVisible(false);
    }

    if (file_path.empty() || file_path.starts_with(L"shell:") || file_path.starts_with(L"::{") ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(file_path)) {
        content_kind_ = PreviewContentKind::Empty;
        active_display_name_.clear();
        active_extension_.clear();
        Invalidate();
        return;
    }

    const std::filesystem::path p(file_path);
    active_display_name_ = p.filename().wstring();
    if (active_display_name_.empty()) {
        active_display_name_ = file_path;
    }
    active_extension_ = ExtractLowercaseExt(active_display_name_);
    content_kind_ = PreviewContentKind::Loading;
    Invalidate();

    const uint64_t req_id = preview_request_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!preview_req_token_) {
        preview_req_token_ = std::make_shared<std::atomic<uint64_t>>(req_id);
    } else {
        preview_req_token_->store(req_id, std::memory_order_release);
    }

    // Cloud Placeholder Protection: Never open file streams on unhydrated
    // OneDrive / iCloud placeholder files; query SIIGBF_INCACHEONLY only!
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
    if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
        if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            PopulateMetadataFallback(file_path, false);
            return;
        }
        if (DirectoryEnumerator::IsCloudPlaceholderAttributes(fad.dwFileAttributes)) {
            LoadCloudPlaceholderPreviewAsync(req_id, file_path);
            return;
        }
    }

    // Built-in light previews (Image, Video cover & 64 KB Text) execute immediately;
    // Rich documents (PDF / Office IPreviewHandler) apply the 150ms selection debounce.
    if (IsBuiltInImageExtension(active_extension_)) {
        LoadImageLightPreviewAsync(req_id, file_path);
    } else if (IsBuiltInVideoExtension(active_extension_)) {
        LoadVideoThumbnailPreviewAsync(req_id, file_path);
    } else if (IsBuiltInTextOrCodeExtension(active_extension_)) {
        LoadTextLightPreviewAsync(req_id, file_path);
    } else {
        if (!thread_pool_ || !event_bus_) {
            PopulateMetadataFallback(file_path, false);
            return;
        }
        const auto alive = alive_token_;
        const auto req_token = preview_req_token_;
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        core::EventBus* const ev_bus = event_bus_;
        thread_pool_->SubmitMta([weak_self, alive, req_token, ev_bus, req_id, file_path]() {
            ::Sleep(kPreviewDebounceDelayMs);
            if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
                req_token->load(std::memory_order_acquire) != req_id || !ev_bus) {
                return;
            }
            ev_bus->PostCallbackToMainThread([weak_self, alive, req_token, req_id, file_path]() {
                auto locked = weak_self.lock();
                if (!locked || !alive || !req_token ||
                    !alive->load(std::memory_order_acquire) ||
                    req_token->load(std::memory_order_acquire) != req_id) {
                    return;
                }
                static_cast<PreviewPaneHost*>(locked.get())->DispatchDebouncedPreviewLoad(
                    req_id,
                    file_path);
            });
        });
    }
}

void PreviewPaneHost::UnloadCurrentPreview() noexcept {
    UnloadCurrentPreviewSync(0);
}

void PreviewPaneHost::UnloadCurrentPreviewSync(uint32_t timeout_ms) noexcept {
    const uint64_t next_id = preview_request_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (preview_req_token_) {
        preview_req_token_->store(next_id, std::memory_order_release);
    }
    active_file_path_.clear();
    active_display_name_.clear();
    active_extension_.clear();
    content_kind_ = PreviewContentKind::Empty;

    preview_bitmap_.Reset();
    type_icon_bitmap_.Reset();
    is_directory_target_ = false;
    metadata_rows_.clear();
    title_trimmed_ = false;
    footer_line1_trimmed_ = false;
    footer_line2_trimmed_ = false;
    text_lines_.clear();
    text_lines_.shrink_to_fit();
    footer_meta_line1_.clear();
    footer_meta_line2_.clear();
    if (v_scrollbar_) {
        v_scrollbar_->SetVisible(false);
    }

    HideAndUnloadNativeHandlerOnSta(timeout_ms > 0, timeout_ms);
    Invalidate();
}

void PreviewPaneHost::UnloadIfMatchingPath(std::wstring_view target_path) noexcept {
    if (active_file_path_.empty() || target_path.empty()) {
        return;
    }
    const std::wstring clean_active = os::FileSystemUtils::StripExtendedLengthPrefix(active_file_path_);
    const std::wstring clean_target = os::FileSystemUtils::StripExtendedLengthPrefix(target_path);
    if (shell_view::ArePathsEqualCaseAware(clean_active, clean_target)) {
        UnloadCurrentPreviewSync(400);
    }
}

void PreviewPaneHost::UnloadIfMatchingAnyPath(std::span<const std::wstring> target_paths) noexcept {
    if (active_file_path_.empty() || target_paths.empty()) {
        return;
    }
    const std::wstring clean_active = os::FileSystemUtils::StripExtendedLengthPrefix(active_file_path_);
    for (const auto& p : target_paths) {
        if (p.empty()) {
            continue;
        }
        const std::wstring clean_p = os::FileSystemUtils::StripExtendedLengthPrefix(p);
        if (shell_view::IsPathEqualOrDescendantCaseAware(clean_active, clean_p)) {
            UnloadCurrentPreviewSync(400);
            return;
        }
    }
}

void PreviewPaneHost::UnloadIfUnderDrive(wchar_t drive_letter) noexcept {
    const std::wstring clean_active = os::FileSystemUtils::StripExtendedLengthPrefix(active_file_path_);
    if (clean_active.size() >= 2 && clean_active[1] == L':') {
        const wchar_t active_drv = static_cast<wchar_t>(::towupper(clean_active[0]));
        const wchar_t target_drv = static_cast<wchar_t>(::towupper(drive_letter));
        if (active_drv == target_drv) {
            UnloadCurrentPreviewSync(400);
        }
    }
}

void PreviewPaneHost::DispatchDebouncedPreviewLoad(uint64_t request_id, std::wstring file_path) {
    const DWORD attrs = ::GetFileAttributesW(
        os::FileSystemUtils::ToExtendedLengthPath(file_path).c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if (DirectoryEnumerator::IsCloudPlaceholderAttributes(attrs)) {
            LoadCloudPlaceholderPreviewAsync(request_id, file_path);
            return;
        }
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (const auto clsid_opt = ResolvePreviewHandlerClsid(active_extension_)) {
                LoadNativePreviewHandlerOnSta(request_id, file_path, *clsid_opt);
                return;
            }
        }
    }
    PopulateMetadataFallback(file_path, false);
}

void PreviewPaneHost::LoadCloudPlaceholderPreviewAsync(
    uint64_t request_id,
    const std::wstring& file_path) {
    if (!thread_pool_ || !event_bus_ || !render_engine_) {
        PopulateMetadataFallback(file_path, true);
        return;
    }

    const auto alive = alive_token_;
    const auto req_token = preview_req_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    thread_pool_->SubmitSta([weak_self, alive, req_token, ev_bus, request_id, file_path]() {
        if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id || !ev_bus) {
            return;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        uint64_t fsize = 0;
        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
        if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
            fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }

        // Strictly query SIIGBF_INCACHEONLY so unhydrated cloud files NEVER download!
        core::CpuBitmapData cached_img{};
        bool has_cached_img = false;

        Microsoft::WRL::ComPtr<IShellItemImageFactory> img_factory;
        const std::wstring clean_path = os::FileSystemUtils::StripExtendedLengthPrefix(file_path);
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                clean_path.c_str(),
                nullptr,
                IID_PPV_ARGS(&img_factory))) &&
            img_factory) {
            HBITMAP hbmp = nullptr;
            const SIZE req_sz{512, 512};
            if (SUCCEEDED(img_factory->GetImage(
                    req_sz,
                    SIIGBF_INCACHEONLY | SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK,
                    &hbmp)) &&
                hbmp != nullptr) {
                if (auto conv_res = shell_view::IconExtractionPipeline::ConvertHBitmapToCpuPixels(hbmp, 0);
                    conv_res.IsOk() && conv_res.Value().IsValid() &&
                    conv_res.Value().width <= 4096u && conv_res.Value().height <= 4096u) {
                    cached_img = std::move(conv_res.Value());
                    has_cached_img = true;
                }
                ::DeleteObject(hbmp);
            }
        }

        if (!alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            return;
        }

        ev_bus->PostCallbackToMainThread(
            [weak_self,
             alive,
             req_token,
             request_id,
             file_path,
             fsize,
             has_cached_img,
             img = std::move(cached_img)]() {
                auto locked = weak_self.lock();
                if (!locked || !alive || !req_token ||
                    !alive->load(std::memory_order_acquire) ||
                    req_token->load(std::memory_order_acquire) != request_id) {
                    return;
                }
                auto* self = static_cast<PreviewPaneHost*>(locked.get());
                if (has_cached_img && img.IsValid() && self->render_engine_) {
                    auto bmp_res = self->render_engine_->CreateBitmapFromMemory(
                        img.width,
                        img.height,
                        img.stride,
                        img.pixels_pbgra.data());
                    if (bmp_res.IsOk()) {
                        self->preview_bitmap_ = bmp_res.Value();
                        self->image_width_px_ = img.width;
                        self->image_height_px_ = img.height;
                        self->file_size_bytes_ = fsize;
                        self->content_kind_ = PreviewContentKind::ImageLightPreview;

                        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                        self->footer_meta_line1_ = self->active_display_name_;
                        self->footer_meta_line2_ =
                            DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false) +
                            (is_en ? L"   •   Cloud placeholder (cached thumbnail)"
                                   : ZhUiC(L"   •   云端未落盘（仅展示本地缓存）"));
                        self->PopulateStructuredMetadataRows(file_path, true);
                        self->Invalidate();
                        return;
                    }
                }
                self->PopulateMetadataFallback(file_path, true);
            });
    });
}

void PreviewPaneHost::LoadImageLightPreviewAsync(
    uint64_t request_id,
    const std::wstring& file_path) {
    if (!thread_pool_ || !event_bus_ || !render_engine_) {
        PopulateMetadataFallback(file_path, false);
        return;
    }

    const auto alive = alive_token_;
    const auto req_token = preview_req_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    thread_pool_->SubmitMta([weak_self, alive, req_token, ev_bus, request_id, file_path]() {
        if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id || !ev_bus) {
            return;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        uint64_t fsize = 0;
        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
        if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
            if (DirectoryEnumerator::IsCloudPlaceholderAttributes(fad.dwFileAttributes)) {
                return;
            }
            fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }

        // Decode original dimensions + scaled preview bitmap via WIC
        uint32_t orig_w = 0;
        uint32_t orig_h = 0;
        auto factory_res = core::RenderEngine::CreateWorkerWicFactory();
        if (factory_res.IsOk()) {
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (SUCCEEDED(factory_res.Value()->CreateDecoderFromFilename(
                    ext_path.c_str(),
                    nullptr,
                    GENERIC_READ,
                    WICDecodeMetadataCacheOnDemand,
                    &decoder))) {
                Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
                if (SUCCEEDED(decoder->GetFrame(0, &frame))) {
                    frame->GetSize(&orig_w, &orig_h);
                }
            }
        }

        auto decode_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
            file_path,
            1024,
            1024,
            factory_res.IsOk() ? factory_res.Value().Get() : nullptr);

        if (!alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            return;
        }

        ev_bus->PostCallbackToMainThread(
            [weak_self,
             alive,
             req_token,
             request_id,
             file_path,
             orig_w,
             orig_h,
             fsize,
             dec = std::move(decode_res)]() {
                auto locked = weak_self.lock();
                if (!locked || !alive || !req_token ||
                    !alive->load(std::memory_order_acquire) ||
                    req_token->load(std::memory_order_acquire) != request_id) {
                    return;
                }
                auto* self = static_cast<PreviewPaneHost*>(locked.get());
                if (!dec.IsOk() || !dec.Value().IsValid() || !self->render_engine_) {
                    self->PopulateMetadataFallback(file_path, false);
                    return;
                }

                const auto& cpu = dec.Value();
                auto bmp_res = self->render_engine_->CreateBitmapFromMemory(
                    cpu.width,
                    cpu.height,
                    cpu.stride,
                    cpu.pixels_pbgra.data());
                if (!bmp_res.IsOk()) {
                    self->PopulateMetadataFallback(file_path, false);
                    return;
                }

                self->preview_bitmap_ = bmp_res.Value();
                self->image_width_px_ = (orig_w > 0) ? orig_w : cpu.width;
                self->image_height_px_ = (orig_h > 0) ? orig_h : cpu.height;
                self->file_size_bytes_ = fsize;
                self->content_kind_ = PreviewContentKind::ImageLightPreview;

                self->footer_meta_line1_ = self->active_display_name_;
                self->footer_meta_line2_ =
                    std::to_wstring(self->image_width_px_) + L" × " +
                    std::to_wstring(self->image_height_px_) + L" px   •   " +
                    DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false);
                self->PopulateStructuredMetadataRows(file_path, false);
                self->Invalidate();
            });
    });
}

void PreviewPaneHost::LoadVideoThumbnailPreviewAsync(
    uint64_t request_id,
    const std::wstring& file_path) {
    if (!thread_pool_ || !event_bus_ || !render_engine_) {
        PopulateMetadataFallback(file_path, false);
        return;
    }

    const auto alive = alive_token_;
    const auto req_token = preview_req_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    thread_pool_->SubmitSta([weak_self, alive, req_token, ev_bus, request_id, file_path]() {
        if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id || !ev_bus) {
            return;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        uint64_t fsize = 0;
        bool is_cloud = false;
        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
        if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
            is_cloud = DirectoryEnumerator::IsCloudPlaceholderAttributes(fad.dwFileAttributes);
            fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }

        core::CpuBitmapData thumb_img{};
        bool has_thumb = false;

        Microsoft::WRL::ComPtr<IShellItemImageFactory> img_factory;
        const std::wstring clean_path = os::FileSystemUtils::StripExtendedLengthPrefix(file_path);
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                clean_path.c_str(),
                nullptr,
                IID_PPV_ARGS(&img_factory))) &&
            img_factory) {
            SIIGBF flags = SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK;
            if (is_cloud) {
                flags |= SIIGBF_INCACHEONLY;
            }
            HBITMAP hbmp = nullptr;
            HRESULT hr = img_factory->GetImage(SIZE{1024, 1024}, flags, &hbmp);
            if (FAILED(hr) || hbmp == nullptr) {
                if (hbmp != nullptr) {
                    ::DeleteObject(hbmp);
                    hbmp = nullptr;
                }
                hr = img_factory->GetImage(SIZE{256, 256}, flags, &hbmp);
            }
            if (SUCCEEDED(hr) && hbmp != nullptr) {
                if (auto conv_res = shell_view::IconExtractionPipeline::ConvertHBitmapToCpuPixels(hbmp, 0);
                    conv_res.IsOk() && conv_res.Value().IsValid() &&
                    conv_res.Value().width <= 4096u && conv_res.Value().height <= 4096u) {
                    thumb_img = std::move(conv_res.Value());
                    has_thumb = true;
                }
                ::DeleteObject(hbmp);
            }
        }

        if (!alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            return;
        }

        ev_bus->PostCallbackToMainThread(
            [weak_self,
             alive,
             req_token,
             request_id,
             file_path,
             fsize,
             is_cloud,
             has_thumb,
             img = std::move(thumb_img)]() {
                auto locked = weak_self.lock();
                if (!locked || !alive || !req_token ||
                    !alive->load(std::memory_order_acquire) ||
                    req_token->load(std::memory_order_acquire) != request_id) {
                    return;
                }
                auto* self = static_cast<PreviewPaneHost*>(locked.get());
                if (has_thumb && img.IsValid() && self->render_engine_) {
                    auto bmp_res = self->render_engine_->CreateBitmapFromMemory(
                        img.width,
                        img.height,
                        img.stride,
                        img.pixels_pbgra.data());
                    if (bmp_res.IsOk()) {
                        self->preview_bitmap_ = bmp_res.Value();
                        self->image_width_px_ = img.width;
                        self->image_height_px_ = img.height;
                        self->file_size_bytes_ = fsize;
                        self->content_kind_ = PreviewContentKind::ImageLightPreview;

                        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                        self->footer_meta_line1_ = self->active_display_name_;
                        self->footer_meta_line2_ =
                            DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false) +
                            (is_cloud
                                 ? (is_en ? L"   •   Cloud placeholder (cached cover)"
                                          : ZhUiC(L"   •   云端未落盘（仅展示本地缓存）"))
                                 : (is_en ? L"   •   Video cover"
                                          : ZhUiC(L"   •   视频封面")));
                        self->PopulateStructuredMetadataRows(file_path, is_cloud);
                        self->Invalidate();
                        return;
                    }
                }
                self->PopulateMetadataFallback(file_path, is_cloud);
            });
    });
}

void PreviewPaneHost::LoadTextLightPreviewAsync(
    uint64_t request_id,
    const std::wstring& file_path) {
    if (!thread_pool_ || !event_bus_) {
        PopulateMetadataFallback(file_path, false);
        return;
    }

    const auto alive = alive_token_;
    const auto req_token = preview_req_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    thread_pool_->SubmitMta([weak_self, alive, req_token, ev_bus, request_id, file_path]() {
        if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id || !ev_bus) {
            return;
        }

        std::vector<std::wstring> lines;
        std::wstring encoding;
        bool truncated = false;
        uint64_t total_bytes = 0;
        const bool ok = ReadTextFileHead64Kb(file_path, lines, encoding, truncated, total_bytes);

        if (!alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            return;
        }

        ev_bus->PostCallbackToMainThread(
            [weak_self,
             alive,
             req_token,
             request_id,
             file_path,
             ok,
             moved_lines = std::move(lines),
             encoding,
             truncated,
             total_bytes]() mutable {
                auto locked = weak_self.lock();
                if (!locked || !alive || !req_token ||
                    !alive->load(std::memory_order_acquire) ||
                    req_token->load(std::memory_order_acquire) != request_id) {
                    return;
                }
                auto* self = static_cast<PreviewPaneHost*>(locked.get());
                if (!ok) {
                    self->PopulateMetadataFallback(file_path, false);
                    return;
                }

                self->text_lines_ = std::move(moved_lines);
                self->detected_encoding_ = encoding;
                self->text_truncated_at_64kb_ = truncated;
                self->file_size_bytes_ = total_bytes;
                self->text_scroll_y_dip_ = 0.0f;
                self->smooth_scroll_.Cancel(self->GetHost(), 0.0f);
                self->content_kind_ = PreviewContentKind::TextCodeLightPreview;

                const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                self->footer_meta_line1_ = self->active_display_name_;
                self->footer_meta_line2_ =
                    encoding + L"   •   " +
                    DirectoryEnumerator::FormatFileSizeForDisplay(total_bytes, false);
                if (truncated) {
                    self->footer_meta_line2_ += is_en ? L" (First 64 KB preview)" : ZhUiC(L" (仅预览前 64 KB)");
                }
                self->PopulateStructuredMetadataRows(file_path, false);

                if (self->v_scrollbar_) {
                    const float details_h = self->ComputeDetailsZoneHeightDip();
                    const float content_h =
                        static_cast<float>(self->text_lines_.size()) * kTextLineHeightDip + 16.0f;
                    const float view_h = (std::max)(0.0f, self->GetBounds().Height() - details_h);
                    self->v_scrollbar_->SetMetrics(content_h, view_h, 0.0f);
                    self->v_scrollbar_->SetVisible(self->v_scrollbar_->IsScrollable());
                }
                self->Invalidate();
            });
    });
}

float PreviewPaneHost::ComputeDetailsZoneHeightDip() const noexcept {
    if (metadata_rows_.empty()) {
        return kFooterHeightDip;
    }
    return 16.0f + static_cast<float>(metadata_rows_.size()) * 22.0f;
}

void PreviewPaneHost::PopulateStructuredMetadataRows(
    const std::wstring& file_path,
    bool is_cloud_placeholder) {
    metadata_rows_.clear();

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
    const BOOL got_attr = ::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad);

    const bool is_dir = got_attr && ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    is_directory_target_ = is_dir;
    const uint64_t fsize = got_attr
                               ? ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow)
                               : file_size_bytes_;
    const uint64_t mtime = got_attr
                               ? ((static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                  fad.ftLastWriteTime.dwLowDateTime)
                               : 0;
    const uint64_t ctime = got_attr
                               ? ((static_cast<uint64_t>(fad.ftCreationTime.dwHighDateTime) << 32) |
                                  fad.ftCreationTime.dwLowDateTime)
                               : 0;

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool is_remote_path =
        shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(file_path).is_remote;
    shell_view::ReparseLinkSnapshot reparse_snap{};
    const bool has_reparse_link =
        got_attr &&
        ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) &&
        !is_remote_path &&
        shell_view::FileOperationEngine::TryInspectReparseLink(file_path, reparse_snap);

    const auto sync_root = shell_view::CloudSyncRootManager::MatchSyncRoot(file_path);
    const shell_view::CloudSyncState cloud_state = sync_root.has_value()
        ? shell_view::CloudSyncRootManager::QueryPathCloudSyncState(file_path, true)
        : (is_cloud_placeholder ? shell_view::CloudSyncState::OnlineOnly : shell_view::CloudSyncState::None);
    const std::wstring cloud_state_label =
        shell_view::CloudSyncRootManager::GetCloudSyncStateLabel(cloud_state);

    if (is_dir) {
        std::wstring dir_type_label = is_en ? L"Folder" : ZhUiC(L"文件夹");
        if (has_reparse_link) {
            if (reparse_snap.reparse_tag == IO_REPARSE_TAG_SYMLINK) {
                dir_type_label = is_en ? L"Symbolic Link (Folder)" : ZhUiC(L"符号链接 (文件夹)");
            } else if (reparse_snap.is_volume_mount_point) {
                dir_type_label = is_en ? L"Volume Mount Point" : ZhUiC(L"卷装入点");
            } else {
                dir_type_label = is_en ? L"Directory Junction" : ZhUiC(L"目录联接");
            }
        }
        metadata_rows_.push_back({
            is_en ? L"Type" : ZhUiC(L"类型"),
            std::move(dir_type_label)});

        if (has_reparse_link && !reparse_snap.target_print_or_subst.empty()) {
            metadata_rows_.push_back({
                is_en ? L"Target" : ZhUiC(L"链接目标"),
                reparse_snap.target_print_or_subst});
        }

        if (sync_root.has_value()) {
            metadata_rows_.push_back({
                is_en ? L"Cloud" : ZhUiC(L"云盘"),
                sync_root->display_name});
            if (!cloud_state_label.empty()) {
                metadata_rows_.push_back({
                    is_en ? L"Status" : ZhUiC(L"状态"),
                    cloud_state_label});
            }
        }

        const bool is_unhydrated_cloud_dir =
            got_attr &&
            shell_view::CloudSyncRootManager::IsUnhydratedCloudDirectoryAttributes(fad.dwFileAttributes);
        const bool reparse_points_to_remote =
            has_reparse_link &&
            !reparse_snap.is_volume_mount_point &&
            shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(
                reparse_snap.target_print_or_subst)
                .is_remote;

        uint32_t sub_dirs = 0;
        uint32_t sub_files = 0;
        bool capped = false;
        bool contents_enumerated = false;
        if (!is_unhydrated_cloud_dir && !is_remote_path && !reparse_points_to_remote) {
            std::wstring pattern = ext_path;
            if (!pattern.empty() && pattern.back() != L'\\') {
                pattern.push_back(L'\\');
            }
            pattern.push_back(L'*');
            WIN32_FIND_DATAW fd{};
            HANDLE hfind = ::FindFirstFileExW(
                pattern.c_str(),
                FindExInfoBasic,
                &fd,
                FindExSearchNameMatch,
                nullptr,
                FIND_FIRST_EX_LARGE_FETCH);
            if (hfind != INVALID_HANDLE_VALUE) {
                contents_enumerated = true;
                uint32_t total = 0;
                do {
                    if (fd.cFileName[0] == L'.' &&
                        (fd.cFileName[1] == L'\0' ||
                         (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                        continue;
                    }
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        ++sub_dirs;
                    } else {
                        ++sub_files;
                    }
                    if (++total >= 5000) {
                        capped = true;
                        break;
                    }
                } while (::FindNextFileW(hfind, &fd));
                ::FindClose(hfind);
            }
        }

        if (!is_unhydrated_cloud_dir && contents_enumerated) {
            wchar_t cnt_buf[128]{};
            if (is_en) {
                std::swprintf(
                    cnt_buf,
                    std::size(cnt_buf),
                    capped ? L"%u+ folders, %u+ files" : L"%u folder(s), %u file(s)",
                    sub_dirs,
                    sub_files);
            } else {
                std::swprintf(
                    cnt_buf,
                    std::size(cnt_buf),
                    capped ? ZhUiC(L"%u+ 个文件夹, %u+ 个文件") : ZhUiC(L"%u 个文件夹, %u 个文件"),
                    sub_dirs,
                    sub_files);
            }
            metadata_rows_.push_back({is_en ? L"Contents" : ZhUiC(L"包含内容"), cnt_buf});
        }

        if (mtime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Modified" : ZhUiC(L"修改日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(mtime)});
        }
        if (ctime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Created" : ZhUiC(L"创建日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(ctime)});
        }

        const std::wstring clean_path = os::FileSystemUtils::StripExtendedLengthPrefix(file_path);
        const std::filesystem::path parent_p = std::filesystem::path(clean_path).parent_path();
        if (!parent_p.empty()) {
            metadata_rows_.push_back({
                is_en ? L"Location" : ZhUiC(L"位置"),
                parent_p.wstring()});
        }
        return;
    }

    // Non-directory files
    metadata_rows_.push_back({
        is_en ? L"Name" : ZhUiC(L"文件名"),
        active_display_name_});

    if (has_reparse_link && !reparse_snap.target_print_or_subst.empty()) {
        metadata_rows_.push_back({
            is_en ? L"Link" : ZhUiC(L"链接类型"),
            is_en ? L"Symbolic Link" : ZhUiC(L"符号链接")});
        metadata_rows_.push_back({
            is_en ? L"Target" : ZhUiC(L"链接目标"),
            reparse_snap.target_print_or_subst});
    }

    if (sync_root.has_value()) {
        metadata_rows_.push_back({
            is_en ? L"Cloud" : ZhUiC(L"云盘"),
            sync_root->display_name});
    }
    if (!cloud_state_label.empty()) {
        metadata_rows_.push_back({
            is_en ? L"Status" : ZhUiC(L"状态"),
            cloud_state_label});
    }

    if (content_kind_ == PreviewContentKind::ImageLightPreview) {
        if (image_width_px_ > 0 && image_height_px_ > 0) {
            metadata_rows_.push_back({
                is_en ? L"Dimensions" : ZhUiC(L"尺寸"),
                std::to_wstring(image_width_px_) + L" × " + std::to_wstring(image_height_px_) + L" px"});
        }
        metadata_rows_.push_back({
            is_en ? L"Size" : ZhUiC(L"大小"),
            DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false)});
        metadata_rows_.push_back({
            is_en ? L"Type" : ZhUiC(L"类型"),
            std::wstring(DirectoryEnumerator::GetCachedExtensionTypeName(active_extension_, false))});
        if (mtime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Modified" : ZhUiC(L"修改日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(mtime)});
        }
    } else if (content_kind_ == PreviewContentKind::TextCodeLightPreview) {
        std::wstring enc_str = detected_encoding_;
        if (text_truncated_at_64kb_) {
            enc_str += is_en ? L" (First 64 KB)" : ZhUiC(L" (前 64 KB)");
        }
        metadata_rows_.push_back({
            is_en ? L"Encoding" : ZhUiC(L"编码"),
            std::move(enc_str)});
        metadata_rows_.push_back({
            is_en ? L"Size" : ZhUiC(L"大小"),
            DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false)});
        if (mtime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Modified" : ZhUiC(L"修改日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(mtime)});
        }
    } else {
        std::wstring type_str(
            DirectoryEnumerator::GetCachedExtensionTypeName(active_extension_, false));
        if (is_cloud_placeholder && cloud_state_label.empty()) {
            type_str += is_en ? L" (Cloud-only)" : ZhUiC(L" (云端未落盘)");
        }
        metadata_rows_.push_back({
            is_en ? L"Type" : ZhUiC(L"类型"),
            std::move(type_str)});
        metadata_rows_.push_back({
            is_en ? L"Size" : ZhUiC(L"大小"),
            DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false)});
        if (mtime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Modified" : ZhUiC(L"修改日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(mtime)});
        }
        if (ctime > 0) {
            metadata_rows_.push_back({
                is_en ? L"Created" : ZhUiC(L"创建日期"),
                DirectoryEnumerator::FormatFileTimeForDisplay(ctime)});
        }
    }
}

void PreviewPaneHost::PopulateMetadataFallback(
    const std::wstring& file_path,
    bool is_cloud_placeholder) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(file_path);
    const BOOL got_attr = ::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad);

    const bool is_dir = got_attr && ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    is_directory_target_ = is_dir;
    const uint64_t fsize = got_attr
                               ? ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow)
                               : 0;
    const uint64_t mtime = got_attr
                               ? ((static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                  fad.ftLastWriteTime.dwLowDateTime)
                               : 0;

    type_icon_bitmap_.Reset();
    if (render_engine_) {
        const uint32_t dpi = GetHost() ? GetHost()->GetDpi() : kDefaultSystemDpi;
        const uint32_t icon_px = static_cast<uint32_t>((std::max)(64, DipToPhysical(64.0f, dpi)));
        const std::wstring query_token =
            is_dir ? L"folder"
                   : (active_extension_.empty() ? L"file.bin" : (L"file" + active_extension_));
        auto icon_res = shell_view::IconExtractionPipeline::ExtractCachedTypeIconByAttributes(
            query_token,
            is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL,
            icon_px);
        if (icon_res.IsOk() && icon_res.Value().IsValid()) {
            const auto& cpu = icon_res.Value();
            auto bmp_res = render_engine_->CreateBitmapFromMemory(
                cpu.width,
                cpu.height,
                cpu.stride,
                cpu.pixels_pbgra.data());
            if (bmp_res.IsOk()) {
                type_icon_bitmap_ = bmp_res.Value();
            }
        }
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    content_kind_ = PreviewContentKind::MetadataSummaryFallback;
    footer_meta_line1_ = active_display_name_;
    footer_meta_line2_ = std::wstring(
        DirectoryEnumerator::GetCachedExtensionTypeName(active_extension_, is_dir));
    if (!is_dir && got_attr) {
        footer_meta_line2_ += L"   •   " + DirectoryEnumerator::FormatFileSizeForDisplay(fsize, false);
    }
    if (is_cloud_placeholder) {
        footer_meta_line2_ += is_en ? L"   •   Cloud-only (stream skipped)"
                                    : ZhUiC(L"   •   云端未落盘（已跳过流读取）");
    } else if (mtime > 0) {
        footer_meta_line2_ += L"\n" + DirectoryEnumerator::FormatFileTimeForDisplay(mtime);
    }
    PopulateStructuredMetadataRows(file_path, is_cloud_placeholder);
    Invalidate();
}

struct PreviewPaneHost::StaHostState {
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> has_active_native_lock{false};
    std::atomic<bool> destroy_child_on_exit{false};
    HANDLE wake_event = nullptr;
    HANDLE exit_event = nullptr;
    std::mutex queue_mutex;
    std::deque<std::function<void()>> commands;

    // Guarded by post_mutex so a detached STA thread can never UAF EventBus on shutdown.
    std::mutex post_mutex;
    core::EventBus* event_bus = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_token;

    // Owned by main UI thread (WS_CHILD of parent_hwnd_); read on STA thread for SetWindow.
    std::atomic<HWND> child_hwnd{nullptr};

    // Accessed exclusively on the dedicated STA thread and released before CoUninitialize().
    Microsoft::WRL::ComPtr<IPreviewHandler> active_preview_handler;
    Microsoft::WRL::ComPtr<IStream> active_preview_stream;

    ~StaHostState() noexcept {
        if (wake_event) {
            ::CloseHandle(wake_event);
            wake_event = nullptr;
        }
        if (exit_event) {
            ::CloseHandle(exit_event);
            exit_event = nullptr;
        }
    }

    void PostToMainThread(std::function<void()> fn) noexcept {
        std::lock_guard<std::mutex> lock(post_mutex);
        if (event_bus && alive_token && alive_token->load(std::memory_order_acquire)) {
            event_bus->PostCallbackToMainThread(std::move(fn));
        }
    }
};

void PreviewPaneHost::StartDedicatedStaHostThread() {
    if (!preview_child_hwnd_ && parent_hwnd_ && ::IsWindow(parent_hwnd_)) {
        EnsurePreviewChildWindowClassRegistered();
        preview_child_hwnd_ = ::CreateWindowExW(
            0,
            kPreviewChildWndClass,
            L"",
            WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0,
            0,
            1,
            1,
            parent_hwnd_,
            nullptr,
            ::GetModuleHandleW(nullptr),
            nullptr);
    }

    if (preview_sta_thread_.joinable() && sta_state_) {
        return;
    }

    auto state = std::make_shared<StaHostState>();
    state->wake_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    state->exit_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    state->event_bus = event_bus_;
    state->alive_token = alive_token_;
    state->child_hwnd.store(preview_child_hwnd_, std::memory_order_release);

    sta_state_ = state;
    preview_sta_thread_ = std::thread(&PreviewPaneHost::DedicatedStaThreadLoop, std::move(state));
}

void PreviewPaneHost::StopDedicatedStaHostThread() noexcept {
    auto state = std::move(sta_state_);
    if (state) {
        {
            std::lock_guard<std::mutex> lock(state->post_mutex);
            state->event_bus = nullptr;
        }
        state->stop_requested.store(true, std::memory_order_release);
        if (state->wake_event) {
            ::SetEvent(state->wake_event);
        }
    }

    bool joined = true;
    if (preview_sta_thread_.joinable()) {
        if (state && state->exit_event) {
            if (WaitForHandlePumpingSendMessages(state->exit_event, 1500)) {
                preview_sta_thread_.join();
            } else {
                preview_sta_thread_.detach();
                joined = false;
            }
        } else {
            preview_sta_thread_.join();
        }
    }

    HWND child = preview_child_hwnd_;
    preview_child_hwnd_ = nullptr;
    if (child && ::IsWindow(child)) {
        if (joined) {
            ::DestroyWindow(child);
        } else {
            // Park off parent_hwnd_ on the main UI thread so DestroyWindow(parent_hwnd_)
            // cannot touch a hung out-of-process previewer.
            ::ShowWindow(child, SW_HIDE);
            ::SetParent(child, HWND_MESSAGE);
            if (state) {
                state->destroy_child_on_exit.store(true, std::memory_order_seq_cst);
                if (state->exit_event &&
                    ::WaitForSingleObject(state->exit_event, 0) == WAIT_OBJECT_0) {
                    ::PostMessageW(child, WM_CLOSE, 0, 0);
                }
            }
        }
    }
}

void PreviewPaneHost::EnqueueStaCommand(std::function<void()> cmd, bool high_priority) {
    auto state = sta_state_;
    if (!preview_sta_thread_.joinable() || !state) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->queue_mutex);
        if (high_priority) {
            state->commands.push_front(std::move(cmd));
        } else {
            state->commands.push_back(std::move(cmd));
        }
    }
    if (state->wake_event) {
        ::SetEvent(state->wake_event);
    }
}

void PreviewPaneHost::DedicatedStaThreadLoop(std::shared_ptr<StaHostState> state) {
    if (!state) {
        return;
    }
    const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    while (!state->stop_requested.load(std::memory_order_acquire)) {
        // Pump STA Win32 messages required by out-of-process COM IPreviewHandler (prevhost.exe)
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                break;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }

        // Drain queued preview commands
        for (;;) {
            std::function<void()> cmd;
            {
                std::lock_guard<std::mutex> lock(state->queue_mutex);
                if (state->commands.empty()) {
                    break;
                }
                cmd = std::move(state->commands.front());
                state->commands.pop_front();
            }
            if (cmd) {
                cmd();
            }
        }

        if (state->stop_requested.load(std::memory_order_acquire)) {
            break;
        }

        HANDLE handles[1] = {state->wake_event};
        ::MsgWaitForMultipleObjectsEx(
            state->wake_event ? 1 : 0,
            handles,
            INFINITE,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);
    }

    // Safely unload any active preview handler before exiting the STA thread
    if (state->active_preview_handler) {
        (void)state->active_preview_handler->Unload();
        state->active_preview_handler.Reset();
    }
    state->active_preview_stream.Reset();
    state->has_active_native_lock.store(false, std::memory_order_release);

    if (SUCCEEDED(co_hr)) {
        ::CoUninitialize();
    }

    if (state->exit_event) {
        ::SetEvent(state->exit_event);
    }
    if (state->destroy_child_on_exit.load(std::memory_order_seq_cst)) {
        HWND child = state->child_hwnd.load(std::memory_order_acquire);
        if (child && ::IsWindow(child)) {
            ::PostMessageW(child, WM_CLOSE, 0, 0);
        }
    }
}

void PreviewPaneHost::HideAndUnloadNativeHandlerOnSta(
    bool wait_for_release,
    uint32_t timeout_ms) noexcept {
    // Hide main-thread-owned child HWND directly without cross-thread messaging.
    if (preview_child_hwnd_ && ::IsWindow(preview_child_hwnd_)) {
        ::ShowWindow(preview_child_hwnd_, SW_HIDE);
    }

    auto state = sta_state_;
    if (!preview_sta_thread_.joinable() || !state) {
        return;
    }

    const bool should_wait =
        wait_for_release &&
        state->has_active_native_lock.load(std::memory_order_acquire) &&
        (std::this_thread::get_id() != preview_sta_thread_.get_id());

    if (!should_wait) {
        EnqueueStaCommand(
            [state]() {
                if (state->active_preview_handler) {
                    (void)state->active_preview_handler->Unload();
                    state->active_preview_handler.Reset();
                }
                state->active_preview_stream.Reset();
                state->has_active_native_lock.store(false, std::memory_order_release);
            },
            true);
        return;
    }

    auto done_ev = std::shared_ptr<void>(
        ::CreateEventW(nullptr, TRUE, FALSE, nullptr),
        [](HANDLE h) noexcept {
            if (h) {
                ::CloseHandle(h);
            }
        });

    EnqueueStaCommand(
        [state, done_ev]() {
            if (state->active_preview_handler) {
                (void)state->active_preview_handler->Unload();
                state->active_preview_handler.Reset();
            }
            state->active_preview_stream.Reset();
            state->has_active_native_lock.store(false, std::memory_order_release);
            if (done_ev) {
                ::SetEvent(done_ev.get());
            }
        },
        true);

    if (done_ev) {
        (void)WaitForHandlePumpingSendMessages(done_ev.get(), timeout_ms);
    }
}

void PreviewPaneHost::LoadNativePreviewHandlerOnSta(
    uint64_t request_id,
    const std::wstring& file_path,
    const CLSID& handler_clsid) {
    StartDedicatedStaHostThread();

    auto state = sta_state_;
    if (!state || !preview_child_hwnd_ || !::IsWindow(preview_child_hwnd_)) {
        PopulateMetadataFallback(file_path, false);
        return;
    }

    const RectF win_rc_dip = GetWindowBounds();
    const uint32_t dpi = GetHost() ? GetHost()->GetDpi() : kDefaultSystemDpi;
    const float details_h = 16.0f + 5.0f * 22.0f;
    const RECT child_px_rc{
        DipToPhysical(win_rc_dip.left + 4.0f, dpi),
        DipToPhysical(win_rc_dip.top + 4.0f, dpi),
        DipToPhysical((std::max)(win_rc_dip.left + 8.0f, win_rc_dip.right - 4.0f), dpi),
        DipToPhysical((std::max)(win_rc_dip.top + 8.0f, win_rc_dip.bottom - details_h), dpi),
    };
    const int init_w = (std::max)(1, static_cast<int>(child_px_rc.right - child_px_rc.left));
    const int init_h = (std::max)(1, static_cast<int>(child_px_rc.bottom - child_px_rc.top));
    ::SetWindowPos(
        preview_child_hwnd_,
        HWND_TOP,
        child_px_rc.left,
        child_px_rc.top,
        init_w,
        init_h,
        SWP_NOACTIVATE);

    const auto alive = alive_token_;
    const auto req_token = preview_req_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    EnqueueStaCommand([state, weak_self, alive, req_token, request_id, file_path, handler_clsid, init_w, init_h]() {
        if (!alive || !req_token || !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            return;
        }

        if (state->active_preview_handler) {
            (void)state->active_preview_handler->Unload();
            state->active_preview_handler.Reset();
        }
        state->active_preview_stream.Reset();
        state->has_active_native_lock.store(false, std::memory_order_release);

        const HWND child_hwnd = state->child_hwnd.load(std::memory_order_acquire);
        if (!child_hwnd || !::IsWindow(child_hwnd)) {
            return;
        }

        // Prefer out-of-process surrogate (prevhost.exe / local server) so preview handler
        // crashes or hangs stay isolated from LiteShell.Host.exe; fall back to in-proc only
        // when no out-of-process class registration exists.
        Microsoft::WRL::ComPtr<IPreviewHandler> handler;
        HRESULT hr = ::CoCreateInstance(
            handler_clsid,
            nullptr,
            CLSCTX_LOCAL_SERVER,
            IID_PPV_ARGS(&handler));
        if ((hr == REGDB_E_CLASSNOTREG || hr == CLASS_E_CLASSNOTAVAILABLE) && !handler) {
            hr = ::CoCreateInstance(
                handler_clsid,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&handler));
        }
        if (FAILED(hr) || !handler) {
            state->PostToMainThread([weak_self, alive, req_token, request_id, file_path]() {
                auto locked = weak_self.lock();
                if (locked && alive && req_token &&
                    alive->load(std::memory_order_acquire) &&
                    req_token->load(std::memory_order_acquire) == request_id) {
                    static_cast<PreviewPaneHost*>(locked.get())->PopulateMetadataFallback(
                        file_path,
                        false);
                }
            });
            return;
        }

        state->has_active_native_lock.store(true, std::memory_order_release);
        bool initialized_source = false;

        // 1. Prefer IInitializeWithStream with STGM_READ | STGM_SHARE_DENY_NONE
        Microsoft::WRL::ComPtr<IInitializeWithStream> init_stream;
        if (SUCCEEDED(handler.As(&init_stream)) && init_stream) {
            Microsoft::WRL::ComPtr<IStream> file_stream;
            if (SUCCEEDED(::SHCreateStreamOnFileEx(
                    file_path.c_str(),
                    STGM_READ | STGM_SHARE_DENY_NONE,
                    FILE_ATTRIBUTE_NORMAL,
                    FALSE,
                    nullptr,
                    &file_stream)) &&
                file_stream) {
                if (SUCCEEDED(init_stream->Initialize(file_stream.Get(), STGM_READ))) {
                    state->active_preview_stream = file_stream;
                    initialized_source = true;
                }
            }
        }

        // 2. Fallback to IInitializeWithFile
        if (!initialized_source) {
            Microsoft::WRL::ComPtr<IInitializeWithFile> init_file;
            if (SUCCEEDED(handler.As(&init_file)) && init_file) {
                if (SUCCEEDED(init_file->Initialize(file_path.c_str(), STGM_READ))) {
                    initialized_source = true;
                }
            }
        }

        // 3. Fallback to IInitializeWithItem
        if (!initialized_source) {
            Microsoft::WRL::ComPtr<IInitializeWithItem> init_item;
            if (SUCCEEDED(handler.As(&init_item)) && init_item) {
                Microsoft::WRL::ComPtr<IShellItem> shell_item;
                if (SUCCEEDED(::SHCreateItemFromParsingName(
                        file_path.c_str(),
                        nullptr,
                        IID_PPV_ARGS(&shell_item))) &&
                    shell_item) {
                    if (SUCCEEDED(init_item->Initialize(shell_item.Get(), STGM_READ))) {
                        initialized_source = true;
                    }
                }
            }
        }

        if (!initialized_source ||
            !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            (void)handler->Unload();
            state->active_preview_stream.Reset();
            state->has_active_native_lock.store(false, std::memory_order_release);
            state->PostToMainThread([weak_self, alive, req_token, request_id, file_path]() {
                auto locked = weak_self.lock();
                if (locked && alive && req_token &&
                    alive->load(std::memory_order_acquire) &&
                    req_token->load(std::memory_order_acquire) == request_id) {
                    static_cast<PreviewPaneHost*>(locked.get())->PopulateMetadataFallback(
                        file_path,
                        false);
                }
            });
            return;
        }

        ::ShowWindowAsync(child_hwnd, SW_SHOWNOACTIVATE);

        RECT local_rc{0, 0, init_w, init_h};
        hr = handler->SetWindow(child_hwnd, &local_rc);
        if (SUCCEEDED(hr)) {
            hr = handler->DoPreview();
        }

        if (FAILED(hr) ||
            !alive->load(std::memory_order_acquire) ||
            req_token->load(std::memory_order_acquire) != request_id) {
            (void)handler->Unload();
            state->active_preview_stream.Reset();
            state->has_active_native_lock.store(false, std::memory_order_release);
            ::ShowWindowAsync(child_hwnd, SW_HIDE);
            state->PostToMainThread([weak_self, alive, req_token, request_id, file_path]() {
                auto locked = weak_self.lock();
                if (locked && alive && req_token &&
                    alive->load(std::memory_order_acquire) &&
                    req_token->load(std::memory_order_acquire) == request_id) {
                    static_cast<PreviewPaneHost*>(locked.get())->PopulateMetadataFallback(
                        file_path,
                        false);
                }
            });
            return;
        }

        state->active_preview_handler = handler;
        state->PostToMainThread([weak_self, alive, req_token, request_id, file_path]() {
            auto locked = weak_self.lock();
            if (locked && alive && req_token &&
                alive->load(std::memory_order_acquire) &&
                req_token->load(std::memory_order_acquire) == request_id) {
                auto* self = static_cast<PreviewPaneHost*>(locked.get());
                self->content_kind_ = PreviewContentKind::NativeComPreviewHandler;
                self->footer_meta_line1_ = self->active_display_name_;
                self->footer_meta_line2_ = std::wstring(
                    DirectoryEnumerator::GetCachedExtensionTypeName(self->active_extension_, false));
                self->PopulateStructuredMetadataRows(file_path, false);
                self->SyncNativeChildWindowBounds();
                self->Invalidate();
            }
        });
    });
}

void PreviewPaneHost::SyncNativeChildWindowBounds() {
    if (content_kind_ != PreviewContentKind::NativeComPreviewHandler || !pane_open_) {
        return;
    }
    if (!preview_child_hwnd_ || !::IsWindow(preview_child_hwnd_)) {
        return;
    }
    if (!IsEffectivelyVisible()) {
        ::ShowWindow(preview_child_hwnd_, SW_HIDE);
        return;
    }
    const RectF win_rc_dip = GetWindowBounds();
    const uint32_t dpi = GetHost() ? GetHost()->GetDpi() : kDefaultSystemDpi;
    const float details_h = ComputeDetailsZoneHeightDip();
    const RECT child_px_rc{
        DipToPhysical(win_rc_dip.left + 4.0f, dpi),
        DipToPhysical(win_rc_dip.top + 4.0f, dpi),
        DipToPhysical((std::max)(win_rc_dip.left + 8.0f, win_rc_dip.right - 4.0f), dpi),
        DipToPhysical((std::max)(win_rc_dip.top + 8.0f, win_rc_dip.bottom - details_h), dpi),
    };
    const int w = (std::max)(1, static_cast<int>(child_px_rc.right - child_px_rc.left));
    const int h = (std::max)(1, static_cast<int>(child_px_rc.bottom - child_px_rc.top));
    ::SetWindowPos(
        preview_child_hwnd_,
        HWND_TOP,
        child_px_rc.left,
        child_px_rc.top,
        w,
        h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);

    auto state = sta_state_;
    if (!state) {
        return;
    }
    const auto alive = alive_token_;
    EnqueueStaCommand([state, alive, w, h]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !state->active_preview_handler) {
            return;
        }
        RECT local_rc{0, 0, w, h};
        (void)state->active_preview_handler->SetRect(&local_rc);
    });
}

void PreviewPaneHost::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);

    if (v_scrollbar_) {
        const float sb_w = ui::ScrollBarControl::kTrackSlotThicknessDip;
        const float details_h = ComputeDetailsZoneHeightDip();
        const float view_h = (std::max)(0.0f, final_rect_dip.Height() - details_h);
        v_scrollbar_->Arrange(RectF::FromXYWH(
            (std::max)(0.0f, final_rect_dip.Width() - sb_w),
            0.0f,
            sb_w,
            view_h));
        if (content_kind_ == PreviewContentKind::TextCodeLightPreview) {
            const float content_h =
                static_cast<float>(text_lines_.size()) * kTextLineHeightDip + 16.0f;
            v_scrollbar_->SetMetrics(content_h, view_h, text_scroll_y_dip_);
            text_scroll_y_dip_ = v_scrollbar_->GetScrollOffset();
            v_scrollbar_->SetVisible(v_scrollbar_->IsScrollable());
            smooth_scroll_.UpdateBounds(GetHost(), text_scroll_y_dip_, v_scrollbar_->GetMaxScrollOffset());
        }
    }

    SyncNativeChildWindowBounds();
}

void PreviewPaneHost::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    auto is_layout_trimmed = [](IDWriteTextLayout* layout) noexcept -> bool {
        if (layout == nullptr) {
            return false;
        }
        DWRITE_LINE_METRICS line_metrics{};
        UINT32 actual_lines = 0;
        const HRESULT hr = layout->GetLineMetrics(&line_metrics, 1, &actual_lines);
        return (SUCCEEDED(hr) || hr == E_NOT_SUFFICIENT_BUFFER) &&
               actual_lines >= 1 &&
               (line_metrics.isTrimmed != FALSE || actual_lines > 1);
    };

    title_rect_dip_ = {};
    title_trimmed_ = false;
    footer_line1_rect_dip_ = {};
    footer_line1_trimmed_ = false;
    footer_line2_rect_dip_ = {};
    footer_line2_trimmed_ = false;
    for (auto& row : metadata_rows_) {
        row.hit_rect_dip = {};
        row.value_trimmed = false;
    }

    const RectF local_rc = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    const bool is_glass_mode = surf_pal.is_glass_mode;
    if (auto* surf_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.preview_canvas)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(local_rc.left, local_rc.top, local_rc.right, local_rc.bottom),
            surf_br);
    }

    // Left vertical divider border
    ctx.dc->DrawLine(
        D2D1::Point2F(0.5f, 0.0f),
        D2D1::Point2F(0.5f, local_rc.bottom),
        ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
        1.0f);

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    if (content_kind_ == PreviewContentKind::Empty) {
        const RectF icon_rc = RectF::FromXYWH(
            local_rc.Center().x - 24.0f,
            local_rc.Center().y - 44.0f,
            48.0f,
            48.0f);
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            FluentIconGlyph::PreviewPane,
            icon_rc,
            ThemeBrushRole::TextDisabled,
            32.0f);

        const std::wstring hint = is_en ? L"Select an item to preview" : ZhUiC(L"选择一个项目以查看预览或详细信息");
        auto* cap_base = ctx.brushes->GetTextFormat(TextFormatRole::Caption);
        auto* hint_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            cap_base ? cap_base->GetFontSize() : 12.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                hint,
                hint_fmt,
                (std::max)(60.0f, local_rc.Width() - 24.0f),
                24.0f,
                true)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(12.0f, local_rc.Center().y + 8.0f),
                layout.Get(),
                ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        return;
    }

    const float details_h = ComputeDetailsZoneHeightDip();
    const RectF body_rc = RectF::FromXYWH(
        0.0f,
        0.0f,
        local_rc.Width(),
        (std::max)(0.0f, local_rc.Height() - details_h));

    if (content_kind_ == PreviewContentKind::ImageLightPreview && preview_bitmap_) {
        // Aspect-fit scaling inside body_rc
        const D2D1_SIZE_F bmp_size = preview_bitmap_->GetSize();
        if (bmp_size.width > 0.0f && bmp_size.height > 0.0f) {
            const float avail_w = (std::max)(16.0f, body_rc.Width() - 24.0f);
            const float avail_h = (std::max)(16.0f, body_rc.Height() - 24.0f);
            const float scale = (std::min)(
                1.0f,
                (std::min)(avail_w / bmp_size.width, avail_h / bmp_size.height));
            const float draw_w = bmp_size.width * scale;
            const float draw_h = bmp_size.height * scale;
            const float draw_x = body_rc.left + (body_rc.Width() - draw_w) * 0.5f;
            const float draw_y = body_rc.top + (body_rc.Height() - draw_h) * 0.5f;

            ctx.dc->DrawBitmap(
                preview_bitmap_.Get(),
                D2D1::RectF(draw_x, draw_y, draw_x + draw_w, draw_y + draw_h),
                1.0f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
    } else if (content_kind_ == PreviewContentKind::TextCodeLightPreview) {
        // Render line-numbered read-only code/text preview
        ctx.dc->PushAxisAlignedClip(
            D2D1::RectF(body_rc.left, body_rc.top, body_rc.right, body_rc.bottom),
            D2D1_ANTIALIAS_MODE_ALIASED);

        const float gutter_w = 44.0f;
        if (!is_glass_mode) {
            if (auto* gutter_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.content_canvas)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(0.0f, 0.0f, gutter_w, body_rc.bottom),
                    gutter_br);
            }
        }
        ctx.dc->DrawLine(
            D2D1::Point2F(gutter_w, 0.0f),
            D2D1::Point2F(gutter_w, body_rc.bottom),
            ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
            1.0f);

        const size_t first_line = static_cast<size_t>(
            (std::max)(0.0f, std::floor(text_scroll_y_dip_ / kTextLineHeightDip)));
        const size_t visible_lines = static_cast<size_t>(
            std::ceil(body_rc.Height() / kTextLineHeightDip)) + 2;
        const size_t end_line = (std::min)(text_lines_.size(), first_line + visible_lines);
        const float text_w = (std::max)(20.0f, body_rc.Width() - gutter_w - 18.0f);

        for (size_t line_idx = first_line; line_idx < end_line; ++line_idx) {
            const float y = 8.0f + static_cast<float>(line_idx) * kTextLineHeightDip - text_scroll_y_dip_;

            // Line number
            const std::wstring line_num_str = std::to_wstring(line_idx + 1);
            if (auto num_layout = ctx.brushes->CreateTextLayout(
                    line_num_str,
                    TextFormatRole::Monospace,
                    gutter_w - 6.0f,
                    kTextLineHeightDip,
                    false)) {
                num_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(2.0f, y),
                    num_layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextDisabled),
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }

            // Line content
            if (!text_lines_[line_idx].empty()) {
                if (auto code_layout = ctx.brushes->CreateTextLayout(
                        text_lines_[line_idx],
                        TextFormatRole::Monospace,
                        text_w,
                        kTextLineHeightDip,
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(gutter_w + 8.0f, y),
                        code_layout.Get(),
                        ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        ctx.dc->PopAxisAlignedClip();
    } else if (content_kind_ == PreviewContentKind::MetadataSummaryFallback) {
        const RectF icon_rc = RectF::FromXYWH(
            body_rc.Center().x - 32.0f,
            (std::max)(16.0f, body_rc.Center().y - 44.0f),
            64.0f,
            64.0f);
        if (type_icon_bitmap_) {
            const D2D1_SIZE_F bmp_sz = type_icon_bitmap_->GetSize();
            const RectF draw_rc = ui::LayoutEngine::FitBitmapRectInSlot(
                icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
            ctx.dc->DrawBitmap(
                type_icon_bitmap_.Get(),
                D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom),
                1.0f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                is_directory_target_ ? FluentIconGlyph::Folder : FluentIconGlyph::Document,
                icon_rc,
                ThemeBrushRole::AccentTextFill,
                48.0f);
        }

        if (!active_display_name_.empty()) {
            const float title_w = (std::max)(48.0f, body_rc.Width() - 24.0f);
            auto* strong_base = ctx.brushes->GetTextFormat(TextFormatRole::BodyStrong);
            auto* title_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                strong_base ? strong_base->GetFontSize() : 14.0f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            if (auto title_layout = ctx.brushes->GetOrCreateTextLayout(
                    active_display_name_,
                    title_fmt,
                    title_w,
                    24.0f,
                    true)) {
                title_rect_dip_ = RectF::FromXYWH(12.0f, icon_rc.bottom + 10.0f, title_w, 24.0f);
                title_trimmed_ = is_layout_trimmed(title_layout.Get());
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(12.0f, icon_rc.bottom + 10.0f),
                    title_layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }

    // Bottom Structured Metadata Details Zone
    const RectF footer_rc = RectF::FromXYWH(
        0.0f,
        body_rc.bottom,
        local_rc.Width(),
        details_h);
    if (surf_pal.preview_meta_footer.a > 0.001f) {
        if (auto* meta_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.preview_meta_footer)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(footer_rc.left, footer_rc.top, footer_rc.right, footer_rc.bottom),
                meta_br);
        }
    }
    ctx.dc->DrawLine(
        D2D1::Point2F(footer_rc.left, footer_rc.top),
        D2D1::Point2F(footer_rc.right, footer_rc.top),
        ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle),
        1.0f);

    if (!metadata_rows_.empty()) {
        const float label_w = 72.0f;
        const float val_x = 12.0f + label_w + 8.0f;
        const float val_w = (std::max)(32.0f, footer_rc.Width() - val_x - 12.0f);
        const float row_hit_w = (std::max)(32.0f, footer_rc.Width() - 24.0f);
        float row_y = footer_rc.top + 8.0f;

        for (auto& row : metadata_rows_) {
            row.hit_rect_dip = RectF::FromXYWH(12.0f, row_y, row_hit_w, 22.0f);
            if (auto lbl_layout = ctx.brushes->GetOrCreateTextLayout(
                    row.label,
                    TextFormatRole::Caption,
                    label_w,
                    20.0f,
                    true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(12.0f, row_y),
                    lbl_layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
            if (auto val_layout = ctx.brushes->GetOrCreateTextLayout(
                    row.value,
                    TextFormatRole::Caption,
                    val_w,
                    20.0f,
                    true)) {
                row.value_trimmed = is_layout_trimmed(val_layout.Get());
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(val_x, row_y),
                    val_layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
            row_y += 22.0f;
        }
    } else {
        const float meta_w = (std::max)(40.0f, footer_rc.Width() - 24.0f);
        if (!footer_meta_line1_.empty()) {
            if (auto l1 = ctx.brushes->GetOrCreateTextLayout(
                    footer_meta_line1_,
                    TextFormatRole::BodyStrong,
                    meta_w,
                    20.0f,
                    true)) {
                footer_line1_rect_dip_ = RectF::FromXYWH(12.0f, footer_rc.top + 6.0f, meta_w, 20.0f);
                footer_line1_trimmed_ = is_layout_trimmed(l1.Get());
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(12.0f, footer_rc.top + 6.0f),
                    l1.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
        if (!footer_meta_line2_.empty()) {
            if (auto l2 = ctx.brushes->GetOrCreateTextLayout(
                    footer_meta_line2_,
                    TextFormatRole::Caption,
                    meta_w,
                    20.0f,
                    true)) {
                footer_line2_rect_dip_ = RectF::FromXYWH(12.0f, footer_rc.top + 26.0f, meta_w, 20.0f);
                footer_line2_trimmed_ = is_layout_trimmed(l2.Get());
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(12.0f, footer_rc.top + 26.0f),
                    l2.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }
}

std::wstring PreviewPaneHost::GetTooltipTextAt(PointF local_pos_dip) const {
    if (content_kind_ == PreviewContentKind::Empty) {
        return {};
    }
    for (const auto& row : metadata_rows_) {
        if (row.value_trimmed && row.hit_rect_dip.Contains(local_pos_dip)) {
            return row.value;
        }
    }
    if (title_trimmed_ && title_rect_dip_.Contains(local_pos_dip)) {
        return active_display_name_;
    }
    if (footer_line1_trimmed_ && footer_line1_rect_dip_.Contains(local_pos_dip)) {
        return footer_meta_line1_;
    }
    if (footer_line2_trimmed_ && footer_line2_rect_dip_.Contains(local_pos_dip)) {
        return footer_meta_line2_;
    }
    return {};
}

void PreviewPaneHost::OnMouseWheel(ui::MouseEvent& event) {
    if (content_kind_ != PreviewContentKind::TextCodeLightPreview ||
        !v_scrollbar_ || !v_scrollbar_->IsScrollable()) {
        return;
    }
    const float view_h = (std::max)(0.0f, GetLocalBounds().Height() - ComputeDetailsZoneHeightDip());
    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
        kTextLineHeightDip, view_h);
    smooth_scroll_.HandleWheel(
        this,
        text_scroll_y_dip_,
        v_scrollbar_->GetMaxScrollOffset(),
        event.wheel_delta,
        notch_dist,
        [this](float new_y) {
            if (std::abs(new_y - text_scroll_y_dip_) > 0.05f) {
                text_scroll_y_dip_ = new_y;
                if (v_scrollbar_) {
                    v_scrollbar_->SetScrollOffset(text_scroll_y_dip_);
                }
                Invalidate();
            }
        },
        event.raw_wheel_delta);
    event.handled = true;
}

} // namespace liteshell::modules::file_manager
