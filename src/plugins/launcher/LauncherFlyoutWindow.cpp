#include "plugins/launcher/LauncherFlyoutWindow.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/Win32Window.h"
#include "plugins/launcher/CalculatorEvaluator.h"
#include "plugins/launcher/ProcessHelper.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/PinnedItemsManager.h"
#include "ui/controls/MessageDialogWindow.h"
#include "ui/controls/PopupMenuWindow.h"
#include "ui/controls/ScrollBarControl.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <imm.h>
#include <knownfolders.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "imm32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif

namespace liteshell::plugins::launcher {

namespace {

enum ACCENT_STATE {
    ACCENT_DISABLED = 0,
    ACCENT_ENABLE_GRADIENT = 1,
    ACCENT_ENABLE_TRANSPARENTGRADIENT = 2,
    ACCENT_ENABLE_BLURBEHIND = 3,
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4,
    ACCENT_INVALID_STATE = 5
};

struct ACCENT_POLICY {
    ACCENT_STATE AccentState;
    DWORD AccentFlags;
    DWORD GradientColor; // AABBGGRR
    DWORD AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    DWORD Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using pfnSetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

// 右键菜单命令 ID
constexpr UINT IDM_OPEN = 1000;
constexpr UINT IDM_RUN_AS_ADMIN = 1001;
constexpr UINT IDM_OPEN_LOCATION = 1002;
constexpr UINT IDM_PIN_START = 1003;
constexpr UINT IDM_PIN_TASKBAR = 1004;
constexpr UINT IDM_PROPERTIES = 1005;
constexpr UINT IDM_APP_SETTINGS = 1006;
constexpr UINT IDM_UNINSTALL = 1007;
constexpr UINT IDM_COPY_RESULT = 1008;

[[nodiscard]] bool QuerySystemAppsDarkMode() noexcept {
    DWORD value = 0;
    DWORD cb = sizeof(value);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb) == ERROR_SUCCESS) {
        return value == 0;
    }
    return true;
}

[[nodiscard]] const wchar_t* GetUiFontNameForLang(Language lang) noexcept {
    if (lang == Language::EnUS) {
        return L"Segoe UI";
    }
    return (lang == Language::ZhTW) ? L"Microsoft JhengHei UI" : L"Microsoft YaHei UI";
}

[[nodiscard]] const wchar_t* GetLocaleNameForLang(Language lang) noexcept {
    return ToWideLocaleName(lang);
}

[[nodiscard]] const wchar_t* MenuOpenText() noexcept {
    return TrZhEnC(L"打开", L"Open");
}

[[nodiscard]] const wchar_t* MenuRunAsAdminText() noexcept {
    return TrZhEnC(L"以管理员身份运行", L"Run as administrator");
}

[[nodiscard]] const wchar_t* MenuOpenLocationText(bool is_folder) noexcept {
    return is_folder
        ? TrZhEnC(L"打开文件夹所在的位置", L"Open folder location")
        : TrZhEnC(L"打开文件所在的位置", L"Open file location");
}

[[nodiscard]] const wchar_t* MenuPinStartText(bool is_pinned) noexcept {
    return is_pinned
        ? TrZhEnC(L"从开始菜单取消固定", L"Unpin from Start")
        : TrZhEnC(L"固定到开始菜单", L"Pin to Start");
}

[[nodiscard]] const wchar_t* MenuPinTaskbarText(bool is_pinned) noexcept {
    return is_pinned
        ? TrZhEnC(L"从任务栏取消固定", L"Unpin from taskbar")
        : TrZhEnC(L"固定到任务栏", L"Pin to taskbar");
}

[[nodiscard]] const wchar_t* MenuPropertiesText() noexcept {
    return TrZhEnC(L"属性", L"Properties");
}

[[nodiscard]] const wchar_t* MenuAppSettingsText() noexcept {
    return TrZhEnC(L"应用设置", L"App settings");
}

[[nodiscard]] const wchar_t* MenuUninstallText() noexcept {
    return TrZhEnC(L"卸载", L"Uninstall");
}

[[nodiscard]] const wchar_t* MenuCopyResultText() noexcept {
    return TrZhEnC(L"复制结果", L"Copy result");
}

[[nodiscard]] bool IsDriveLetterPath(std::wstring_view target) noexcept {
    return target.size() >= 3 && std::iswalpha(target[0]) != 0 &&
           target[1] == L':' && (target[2] == L'\\' || target[2] == L'/');
}

[[nodiscard]] std::wstring NormalizePathWithoutTrailingSlash(std::wstring_view path) {
    std::wstring result(path);
    while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/')) {
        result.pop_back();
    }
    return result;
}

void CopyTextToClipboard(HWND owner_hwnd, std::wstring_view text) noexcept {
    if (text.empty()) {
        return;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if ((owner_hwnd != nullptr && ::OpenClipboard(owner_hwnd) != FALSE) ||
            ::OpenClipboard(nullptr) != FALSE) {
            opened = true;
            break;
        }
        ::Sleep(5);
    }
    if (!opened) {
        return;
    }

    ::EmptyClipboard();
    const size_t byte_len = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h_mem = ::GlobalAlloc(GMEM_MOVEABLE, byte_len);
    if (h_mem != nullptr) {
        void* dst = ::GlobalLock(h_mem);
        if (dst != nullptr) {
            std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(dst)[text.size()] = L'\0';
            ::GlobalUnlock(h_mem);
            if (::SetClipboardData(CF_UNICODETEXT, h_mem) != nullptr) {
                h_mem = nullptr; // Ownership transferred to system clipboard
            }
        }
        if (h_mem != nullptr) {
            ::GlobalFree(h_mem);
        }
    }
    ::CloseClipboard();
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool StartsWithIgnoreCaseWide(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCaseWide(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool EndsWithIgnoreCaseWide(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) {
        return false;
    }
    return EqualsIgnoreCaseWide(s.substr(s.size() - suffix.size()), suffix);
}

[[nodiscard]] std::wstring TrimQuotesAndSpaces(std::wstring_view s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'"')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'"')) {
        s.remove_suffix(1);
    }
    return std::wstring(s);
}

[[nodiscard]] std::wstring TryResolveKnownShellFolderPath(std::wstring_view target) noexcept {
    const KNOWNFOLDERID* rfid = nullptr;
    const KNOWNFOLDERID* fallback_rfid = nullptr;
    if (EqualsIgnoreCaseWide(target, L"shell:Desktop")) {
        rfid = &FOLDERID_Desktop;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Downloads")) {
        rfid = &FOLDERID_Downloads;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Personal") ||
               EqualsIgnoreCaseWide(target, L"shell:Documents")) {
        rfid = &FOLDERID_Documents;
    } else if (EqualsIgnoreCaseWide(target, L"shell:My Pictures") ||
               EqualsIgnoreCaseWide(target, L"shell:Pictures")) {
        rfid = &FOLDERID_Pictures;
    } else if (EqualsIgnoreCaseWide(target, L"shell:My Music") ||
               EqualsIgnoreCaseWide(target, L"shell:Music")) {
        rfid = &FOLDERID_Music;
    } else if (EqualsIgnoreCaseWide(target, L"shell:My Video") ||
               EqualsIgnoreCaseWide(target, L"shell:Video")) {
        rfid = &FOLDERID_Videos;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Startup")) {
        rfid = &FOLDERID_Startup;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Common Startup")) {
        rfid = &FOLDERID_CommonStartup;
    } else if (EqualsIgnoreCaseWide(target, L"shell:UsersFilesFolder")) {
        rfid = &FOLDERID_Profile;
    } else if (EqualsIgnoreCaseWide(target, L"admintools") ||
               EqualsIgnoreCaseWide(target, L"shell:Common Administrative Tools") ||
               EqualsIgnoreCaseWide(target, L"shell:Administrative Tools") ||
               EqualsIgnoreCaseWide(target, L"/name Microsoft.AdministrativeTools")) {
        rfid = &FOLDERID_CommonAdminTools;
        fallback_rfid = &FOLDERID_AdminTools;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Programs")) {
        rfid = &FOLDERID_Programs;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Common Programs")) {
        rfid = &FOLDERID_CommonPrograms;
    } else if (EqualsIgnoreCaseWide(target, L"shell:Fonts") ||
               EqualsIgnoreCaseWide(target, L"fonts") ||
               StartsWithIgnoreCaseWide(target, L"/name Microsoft.Fonts")) {
        rfid = &FOLDERID_Fonts;
    }
    if (rfid == nullptr) {
        return {};
    }
    PWSTR pszPath = nullptr;
    std::wstring resolved;
    if (SUCCEEDED(::SHGetKnownFolderPath(*rfid, 0, nullptr, &pszPath)) && pszPath != nullptr) {
        resolved = pszPath;
    }
    if (pszPath != nullptr) {
        ::CoTaskMemFree(pszPath);
        pszPath = nullptr;
    }
    if (resolved.empty() && fallback_rfid != nullptr) {
        if (SUCCEEDED(::SHGetKnownFolderPath(*fallback_rfid, 0, nullptr, &pszPath)) &&
            pszPath != nullptr) {
            resolved = pszPath;
        }
        if (pszPath != nullptr) {
            ::CoTaskMemFree(pszPath);
        }
    }
    if (resolved.empty() && rfid == &FOLDERID_Fonts) {
        WCHAR win_dir[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            resolved.assign(win_dir, len);
            if (resolved.back() != L'\\' && resolved.back() != L'/') {
                resolved.push_back(L'\\');
            }
            resolved.append(L"Fonts");
        }
    }
    return resolved;
}

} // namespace

LauncherFlyoutWindow::LauncherFlyoutWindow(const ShellHostContext& ctx)
    : ctx_(ctx),
      m_aliveToken(std::make_shared<AliveToken>()) {}

LauncherFlyoutWindow::~LauncherFlyoutWindow() noexcept {
    Shutdown();
}

void LauncherFlyoutWindow::CreateDeviceIndependentResources() {
    if (!m_d2dFactory) {
        if (ctx_.renderEngine != nullptr && ctx_.renderEngine->GetD2DFactory() != nullptr) {
            m_d2dFactory.copy_from(ctx_.renderEngine->GetD2DFactory());
        } else {
            ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.put());
        }
    }
    if (!m_dwriteFactory) {
        if (ctx_.renderEngine != nullptr && ctx_.renderEngine->GetDWriteFactoryBase() != nullptr) {
            m_dwriteFactory.copy_from(ctx_.renderEngine->GetDWriteFactoryBase());
        } else {
            ::DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_ISOLATED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(m_dwriteFactory.put()));
        }
    }
}

void LauncherFlyoutWindow::DiscardDeviceIndependentResources() {
    ClearVisibleItemLayouts();
    m_pathEllipsis = nullptr;
    m_itemNameFormat = nullptr;
    m_itemPathFormat = nullptr;
    m_itemGlyphFormat = nullptr;
    m_dwriteFactory = nullptr;
    m_d2dFactory = nullptr;
}

bool LauncherFlyoutWindow::Initialize() {
    if (ctx_.renderEngine == nullptr) {
        return false;
    }

    m_searchRoot = std::make_shared<ui::Widget>();
    m_searchRoot->SetFocusable(false);
    m_searchRoot->SetBounds(RectF::FromXYWH(
        0.0f,
        0.0f,
        static_cast<float>(kWindowWidthDip),
        static_cast<float>(kSearchBarHeightDip)));

    m_searchEdit = std::make_shared<ui::InlineEditBox>(L"", L"");
    m_searchEdit->SetChromeless(true);
    m_searchEdit->SetCustomFontSizeDip(28.0f);
    m_searchEdit->SetShowClearButton(true);
    m_searchEdit->MutableLayoutConstraint().padding = ThicknessF{0.0f, 0.0f, 0.0f, 0.0f};
    m_searchEdit->SetCommitOnFocusLost(false);
    m_searchEdit->SetCancelOnFocusLost(false);
    m_searchEdit->SetBounds(RectF::FromXYWH(
        72.0f,
        0.0f,
        static_cast<float>(kWindowWidthDip) - 72.0f - 20.0f,
        static_cast<float>(kSearchBarHeightDip)));
    m_searchEdit->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (IsVisible()) {
            OnSearchTextChanged();
        }
    });
    m_searchEdit->SetOnCompositionChanged([this](ui::InlineEditBox*) {
        if (IsVisible()) {
            OnSearchTextChanged();
        }
    });
    m_searchEdit->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        LaunchSelectedItem();
    });
    m_searchEdit->SetOnCancel([this](ui::InlineEditBox*) {
        HideWindow(true, false, false, true);
    });
    m_searchRoot->AddChild(m_searchEdit);

    m_widgetHost.SetInternalTooltipEnabled(false);
    m_widgetHost.SetRootWidget(m_searchRoot);
    m_widgetHost.SetInvalidateCallback([this](const RectF&) {
        if (m_hwnd != nullptr && ::IsWindowVisible(m_hwnd)) {
            const RECT rcTop = {
                0,
                0,
                static_cast<LONG>(m_windowWidthDip * m_dpiScale),
                static_cast<LONG>(kSearchBarHeightDip * m_dpiScale),
            };
            ::InvalidateRect(m_hwnd, &rcTop, FALSE);
        }
    });

    if (!m_aliveToken) {
        m_aliveToken = std::make_shared<AliveToken>();
    }
    m_aliveToken->alive.store(true, std::memory_order_release);

    std::vector<std::wstring> custom_paths;
    if (ctx_.configCenter != nullptr) {
        const auto cfg = ctx_.configCenter->GetConfig();
        m_enabled = cfg.launcher_plugin.enabled;
        custom_paths = cfg.launcher_plugin.custom_paths;
    }

    m_iconManager.Initialize(
        ctx_.threadPool,
        ctx_.renderEngine,
        ctx_.texturePool,
        ctx_.iconPipeline,
        kDefaultAppIconResourceId);

    if (!Create(::GetModuleHandleW(nullptr))) {
        return false;
    }

    const HWND target_hwnd = m_hwnd;
    const auto alive_weak = std::weak_ptr<AliveToken>(m_aliveToken);
    auto* app_catalog = ctx_.appCatalog;
    if (app_catalog != nullptr) {
        app_catalog->BindProvider(
            [this, alive_weak](std::vector<shell_view::CatalogAppEntry>& out_entries, bool& out_indexing) {
                if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                    m_searchManager.ExportInstalledApps(out_entries, out_indexing);
                } else {
                    out_entries.clear();
                    out_indexing = false;
                }
            },
            [](const shell_view::CatalogAppEntry& entry, bool as_admin) {
                SearchManager::LaunchCatalogEntry(entry, as_admin);
            },
            [this, alive_weak]() {
                if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                    m_searchManager.RebuildIndexAsync();
                }
            });
    }

    m_searchManager.Initialize(
        ctx_.threadPool,
        std::move(custom_paths),
        [target_hwnd, alive_weak, app_catalog]() {
            if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
                    ::PostMessageW(target_hwnd, WM_SEARCH_REFRESHED, 0, 0);
                }
                if (app_catalog != nullptr) {
                    app_catalog->NotifyCatalogUpdated();
                }
            }
        },
        ctx_.configCenter);

    return true;
}

void LauncherFlyoutWindow::Shutdown() noexcept {
    if (m_aliveToken) {
        m_aliveToken->alive.store(false, std::memory_order_release);
    }
    if (ctx_.appCatalog != nullptr) {
        ctx_.appCatalog->UnbindProvider();
    }

    m_smoothScroll.Cancel(&m_widgetHost, 0.0f);
    m_scrollOffsetDip = 0.0f;
    m_scrollOffset = 0;
    m_widgetHost.SetFocusedWidget(nullptr);
    m_widgetHost.SuspendAnimationTimer();
    m_widgetHost.SetInvalidateCallback(nullptr);
    m_widgetHost.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    if (m_hwnd != nullptr) {
        ::UnregisterHotKey(m_hwnd, 1);
    }

    CloseContextMenu();
    m_searchManager.Shutdown();
    m_iconManager.Shutdown();

    DiscardDeviceResources();
    DiscardDeviceIndependentResources();

    if (m_hwnd != nullptr && ::IsWindow(m_hwnd)) {
        ::DestroyWindow(m_hwnd);
    }
    m_hwnd = nullptr;
}

bool LauncherFlyoutWindow::Create(HINSTANCE hInstance) {
    if (m_hwnd != nullptr && ::IsWindow(m_hwnd)) {
        return true;
    }

    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)};
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = LauncherFlyoutWindow::WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = nullptr;
    wc.hbrBackground = nullptr;
    wc.lpszClassName = LAUNCHER_WINDOW_CLASS;

    wc.hIcon = static_cast<HICON>(::LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(kDefaultAppIconResourceId),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXICON),
        ::GetSystemMetrics(SM_CYICON),
        LR_SHARED));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(kDefaultAppIconResourceId),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXSMICON),
        ::GetSystemMetrics(SM_CYSMICON),
        LR_SHARED));

    ::RegisterClassExW(&wc);

    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    const DWORD style = WS_OVERLAPPED | WS_THICKFRAME | WS_CAPTION;

    POINT ptCursor = {0, 0};
    ::GetCursorPos(&ptCursor);
    const HMONITOR hMonitor = ::MonitorFromPoint(ptCursor, MONITOR_DEFAULTTOPRIMARY);

    UINT dpiX = 96;
    UINT dpiY = 96;
    if (FAILED(::GetDpiForMonitor(hMonitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
        dpiX = 96;
    }
    m_currentDpi = dpiX;
    m_dpiScale = m_currentDpi / 96.0f;

    MONITORINFO monitorInfo = {sizeof(MONITORINFO)};
    const bool hasMonInfo = (::GetMonitorInfoW(hMonitor, &monitorInfo) != FALSE);
    if (hasMonInfo) {
        UpdateMetricsForWorkArea(monitorInfo.rcWork);
    }

    const int width = static_cast<int>(m_windowWidthDip * m_dpiScale);
    const int initialHeight = static_cast<int>(kSearchBarHeightDip * m_dpiScale);
    const int maxExpandedHeightDip = 80 + 1 + 16 + (kItemStepDip * m_maxVisibleItems);
    const int maxExpandedHeight = static_cast<int>(maxExpandedHeightDip * m_dpiScale);

    const int screenWidth = monitorInfo.rcWork.right - monitorInfo.rcWork.left;
    const int screenHeight = monitorInfo.rcWork.bottom - monitorInfo.rcWork.top;

    int posX = monitorInfo.rcWork.left + (screenWidth - width) / 2;
    int posY = monitorInfo.rcWork.top + (screenHeight - maxExpandedHeight) / 2;
    if (hasMonInfo) {
        const POINT clamped = ClampPositionToWorkArea(
            monitorInfo.rcWork, posX, posY, width, maxExpandedHeight);
        posX = clamped.x;
        posY = clamped.y;
    }

    m_hwnd = ::CreateWindowExW(
        exStyle,
        LAUNCHER_WINDOW_CLASS,
        L"LiteShell Search",
        style,
        posX,
        posY,
        width,
        initialHeight,
        nullptr,
        nullptr,
        hInstance,
        this);

    if (!m_hwnd) {
        return false;
    }

    // 强制应用 Windows 11 标准 8px 圆角
    const DWORD cornerPref = 2; // DWMWCP_ROUND
    ::DwmSetWindowAttribute(
        m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

    // 触发一次 SWP_FRAMECHANGED 使 WM_NCCALCSIZE 无边框客户区立即生效
    ::SetWindowPos(
        m_hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    m_widgetHost.BindWindowAndSurface(
        m_hwnd,
        nullptr,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    m_widgetHost.SetDpi(m_currentDpi);

    // 延迟 DWrite 字体集枚举、TextFormat 创建及 SwapChain 激活至窗口实际显示 (ShowAndFocus)
    ApplyBackdrop();
    UpdateTheme();
    UpdateSearchBoxLayout();

    ::UnregisterHotKey(m_hwnd, 1);
    if (m_enabled) {
        ::RegisterHotKey(m_hwnd, 1, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
    }

    return true;
}

void LauncherFlyoutWindow::ReloadConfig() {
    if (ctx_.configCenter != nullptr) {
        const auto cfg = ctx_.configCenter->GetConfig();
        m_enabled = cfg.launcher_plugin.enabled;
        m_searchManager.SetScanRoots(
            core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin));
    }

    if (m_hwnd != nullptr) {
        ::UnregisterHotKey(m_hwnd, 1);
        if (m_enabled) {
            ::RegisterHotKey(m_hwnd, 1, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
        }
    }

    if (!m_enabled && IsVisible()) {
        HideWindow(true);
    }

    OnLanguageChanged();
}

void LauncherFlyoutWindow::OnPinnedConfigChanged() {
    m_searchManager.RebuildDomainsAsync(SearchManager::kIndexDomainPinned);
}

void LauncherFlyoutWindow::OnThemeChanged() {
    ApplyBackdrop();
    UpdateTheme();
}

void LauncherFlyoutWindow::OnDeviceLostRecovered() {
    m_iconManager.OnDeviceLostRecovered();
    DiscardDeviceResources();
    if (IsVisible()) {
        ::InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void LauncherFlyoutWindow::TrimResources() noexcept {
    if (IsVisible()) {
        HideWindow(true);
        return;
    }

    const bool hadResources =
        LauncherIconManager::HasCachedResources() ||
        m_surface.GetDeviceContext() != nullptr ||
        m_surface.GetSwapChain() != nullptr ||
        m_windowBgBrush != nullptr ||
        m_dwriteFactory != nullptr ||
        m_d2dFactory != nullptr;
    if (!hadResources) {
        return;
    }

    DiscardDeviceResources();
    DiscardDeviceIndependentResources();
    winrt::clear_factory_cache();
    ::CoFreeUnusedLibrariesEx(0, 0);
}

void LauncherFlyoutWindow::ToggleFlyout(HMONITOR target_monitor) {
    if (IsVisible()) {
        HideWindow(true, false, false, true);
    } else {
        ShowAndFocus(target_monitor, {});
    }
}

void LauncherFlyoutWindow::ShowFlyout(
    HMONITOR target_monitor, std::wstring_view initial_query) {
    ShowAndFocus(target_monitor, initial_query);
}

void LauncherFlyoutWindow::HideFlyout(bool notify_bus) {
    HideWindow(notify_bus);
}

void LauncherFlyoutWindow::UpdateDpiResources() {
    if (!m_hwnd) {
        return;
    }
    if (m_currentDpi == 0) {
        m_currentDpi = ::GetDpiForWindow(m_hwnd);
    }
    m_dpiScale = m_currentDpi / 96.0f;
    m_widgetHost.SetDpi(m_currentDpi);

    const Language currentLang = I18n::GetLanguage();
    m_fontLang = currentLang;
    const wchar_t* uiFontName = GetUiFontNameForLang(currentLang);
    const wchar_t* localeName = GetLocaleNameForLang(currentLang);

    CreateDeviceIndependentResources();
    if (!m_dwriteFactory) {
        return;
    }

    ClearVisibleItemLayouts();
    m_itemNameFormat = nullptr;
    m_itemPathFormat = nullptr;
    m_pathEllipsis = nullptr;

    m_dwriteFactory->CreateTextFormat(
        uiFontName,
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        16.0f * m_dpiScale,
        localeName,
        m_itemNameFormat.put());
    if (m_itemNameFormat) {
        m_itemNameFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        m_itemNameFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        DWRITE_TRIMMING trimming = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        winrt::com_ptr<IDWriteInlineObject> nameEllipsis;
        if (SUCCEEDED(m_dwriteFactory->CreateEllipsisTrimmingSign(
                m_itemNameFormat.get(), nameEllipsis.put())) &&
            nameEllipsis) {
            m_itemNameFormat->SetTrimming(&trimming, nameEllipsis.get());
        }
    }

    m_dwriteFactory->CreateTextFormat(
        uiFontName,
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        12.0f * m_dpiScale,
        localeName,
        m_itemPathFormat.put());
    if (m_itemPathFormat) {
        m_itemPathFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        m_itemPathFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        DWRITE_TRIMMING trimming = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        m_dwriteFactory->CreateEllipsisTrimmingSign(
            m_itemPathFormat.get(), m_pathEllipsis.put());
        m_itemPathFormat->SetTrimming(&trimming, m_pathEllipsis.get());
    }

    // 重建图标字体格式 (自动检测 Win11 Segoe Fluent Icons / Win10 Segoe MDL2 Assets)
    m_itemGlyphFormat = nullptr;

    const wchar_t* iconFontName = L"Segoe MDL2 Assets";
    winrt::com_ptr<IDWriteFontCollection> fontCollection;
    if (SUCCEEDED(m_dwriteFactory->GetSystemFontCollection(fontCollection.put()))) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        if (SUCCEEDED(fontCollection->FindFamilyName(
                L"Segoe Fluent Icons", &index, &exists)) &&
            exists) {
            iconFontName = L"Segoe Fluent Icons";
        }
    }

    // 列表项图标字体 (24 DIP，水平+垂直居中对齐)
    m_dwriteFactory->CreateTextFormat(
        iconFontName,
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        24.0f * m_dpiScale,
        localeName,
        m_itemGlyphFormat.put());
    if (m_itemGlyphFormat) {
        m_itemGlyphFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_itemGlyphFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    RebuildVisibleItemLayouts();
}

void LauncherFlyoutWindow::ClearVisibleItemLayouts() {
    for (auto& slot : m_visibleLayouts) {
        slot.nameLayout = nullptr;
        slot.pathLayout = nullptr;
    }
    m_visibleLayoutStartIdx = -1;
}

void LauncherFlyoutWindow::RebuildVisibleItemLayouts() {
    ClearVisibleItemLayouts();
    if (!m_dwriteFactory || !m_itemNameFormat || !m_itemPathFormat) {
        return;
    }
    if (m_results.empty() || !HasAnySearchInput()) {
        return;
    }

    const float s = m_dpiScale;
    const float winW = m_windowWidthDip * s;
    const float itemRight = winW - 12.0f * s;
    const float textLeft = 76.0f * s;
    const float textRight = itemRight - 12.0f * s;
    const float maxTextW = (std::max)(10.0f, textRight - textLeft);
    const float nameH = 26.0f * s;
    const float pathH = 20.0f * s;

    const int totalCount = static_cast<int>(m_results.size());
    const int firstIdx = std::clamp(m_scrollOffset, 0, (std::max)(0, totalCount - 1));
    const int slotLimit = (std::min)(m_maxVisibleItems + 1, kMaxVisibleItems + 1);
    const int visibleCount = (std::min)(totalCount - firstIdx, slotLimit);
    m_visibleLayoutStartIdx = firstIdx;

    for (int i = 0; i < visibleCount; ++i) {
        const int itemIdx = firstIdx + i;
        if (itemIdx < 0 || itemIdx >= totalCount) {
            break;
        }

        const auto& item = m_results[itemIdx];
        if (!item.name.empty()) {
            m_dwriteFactory->CreateTextLayout(
                item.name.c_str(),
                static_cast<UINT32>(item.name.length()),
                m_itemNameFormat.get(),
                maxTextW,
                nameH,
                m_visibleLayouts[i].nameLayout.put());
            if (item.type == AppItemType::Calculator && m_visibleLayouts[i].nameLayout) {
                const DWRITE_TEXT_RANGE fullRange{0, static_cast<UINT32>(item.name.length())};
                (void)m_visibleLayouts[i].nameLayout->SetFontWeight(
                    DWRITE_FONT_WEIGHT_SEMI_BOLD, fullRange);
            }
        }
        if (!item.action_path.empty()) {
            m_dwriteFactory->CreateTextLayout(
                item.action_path.c_str(),
                static_cast<UINT32>(item.action_path.length()),
                m_itemPathFormat.get(),
                maxTextW,
                pathH,
                m_visibleLayouts[i].pathLayout.put());
        }
    }
}

bool LauncherFlyoutWindow::HasAnySearchInput() const noexcept {
    if (!m_currentQuery.empty()) {
        return true;
    }
    return m_searchEdit != nullptr && !m_searchEdit->GetImeCompositionText().empty();
}

void LauncherFlyoutWindow::UpdateSearchBoxLayout() {
    m_widgetHost.SetDpi((m_currentDpi > 0) ? m_currentDpi : 96u);
    const float winW = static_cast<float>(m_windowWidthDip);
    if (m_searchRoot) {
        m_searchRoot->SetBounds(RectF::FromXYWH(
            0.0f,
            0.0f,
            winW,
            static_cast<float>(kSearchBarHeightDip)));
    }
    if (m_searchEdit) {
        m_searchEdit->SetBounds(RectF::FromXYWH(
            72.0f,
            0.0f,
            (std::max)(40.0f, winW - 72.0f - 20.0f),
            static_cast<float>(kSearchBarHeightDip)));
        m_searchEdit->Invalidate();
    }
}

void LauncherFlyoutWindow::UpdateMetricsForWorkArea(const RECT& rcWork) noexcept {
    const float scale = (m_dpiScale > 0.0f) ? m_dpiScale : 1.0f;
    const int workWidthDip = static_cast<int>(std::floor((rcWork.right - rcWork.left) / scale));
    const int workHeightDip = static_cast<int>(std::floor((rcWork.bottom - rcWork.top) / scale));

    int nextWidthDip = kWindowWidthDip;
    if (workWidthDip > 0 && workWidthDip < kWindowWidthDip) {
        nextWidthDip = (std::max)(240, (std::min)(workWidthDip, (std::max)(320, workWidthDip - 16)));
    }
    const int availListDip = workHeightDip - (kSearchBarHeightDip + 1 + 16);
    const int nextMaxVisible = (workHeightDip > 0)
        ? std::clamp(availListDip / kItemStepDip, 1, kMaxVisibleItems)
        : kMaxVisibleItems;

    const bool changed =
        (nextWidthDip != m_windowWidthDip) || (nextMaxVisible != m_maxVisibleItems);
    m_windowWidthDip = nextWidthDip;
    m_maxVisibleItems = nextMaxVisible;

    if (changed) {
        const float maxScrollDip = GetMaxScrollOffsetDip();
        m_scrollOffsetDip = std::clamp(m_scrollOffsetDip, 0.0f, maxScrollDip);
        m_scrollOffset = static_cast<int>(std::floor(m_scrollOffsetDip / static_cast<float>(kItemStepDip)));
        m_smoothScroll.UpdateBounds(&m_widgetHost, m_scrollOffsetDip, maxScrollDip);
    }
}

POINT LauncherFlyoutWindow::ClampPositionToWorkArea(
    const RECT& rcWork,
    int x,
    int y,
    int width,
    int height) noexcept {
    const int maxX = (std::max)(static_cast<int>(rcWork.left), static_cast<int>(rcWork.right) - width);
    const int maxY = (std::max)(static_cast<int>(rcWork.top), static_cast<int>(rcWork.bottom) - height);
    return POINT{
        std::clamp(x, static_cast<int>(rcWork.left), maxX),
        std::clamp(y, static_cast<int>(rcWork.top), maxY),
    };
}

void LauncherFlyoutWindow::UpdateTheme() {
    const bool prev_dark_mode = m_isDarkMode;
    ColorRgba accentCol{0.38f, 0.80f, 1.0f, 1.0f};
    if (ctx_.themeManager != nullptr) {
        const auto resolved = ctx_.themeManager->GetResolvedTheme();
        m_isDarkMode = resolved.is_dark_mode;
        accentCol = resolved.accent_color;
    } else {
        m_isDarkMode = QuerySystemAppsDarkMode();
        if (!m_isDarkMode) {
            accentCol = ColorRgba{0.0f, 0.40f, 0.75f, 1.0f};
        }
    }
    if (m_isDarkMode != prev_dark_mode) {
        LauncherIconManager::ClearCache(false);
    }

    if (m_hwnd) {
        const BOOL useDarkMode = m_isDarkMode ? TRUE : FALSE;
        ::DwmSetWindowAttribute(
            m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDarkMode, sizeof(useDarkMode));
    }

    if (m_isDarkMode) {
        if (m_windowBgBrush) {
            if (ctx_.themeManager != nullptr) {
                const auto resolved = ctx_.themeManager->GetResolvedTheme();
                const auto tint = core::ThemeManager::ResolveWindowSurfaceTint(
                    resolved,
                    core::ShellSurfaceKind::Plugin,
                    m_backdropActive,
                    /*elevated_flyout=*/false);
                m_windowBgBrush->SetColor(D2D1::ColorF(tint.r, tint.g, tint.b, tint.a));
            } else {
                m_windowBgBrush->SetColor(D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.56f));
            }
        }
        if (m_windowBorderBrush) {
            m_windowBorderBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f));
        }
        if (m_textPrimaryBrush) {
            m_textPrimaryBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (m_textSecondaryBrush) {
            m_textSecondaryBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f));
        }
        if (m_separatorBrush) {
            m_separatorBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
        }
        if (m_itemSelectedBrush) {
            m_itemSelectedBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f));
        }
        if (m_itemHoverBrush) {
            m_itemHoverBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f));
        }
    } else {
        if (m_windowBgBrush) {
            if (ctx_.themeManager != nullptr) {
                const auto resolved = ctx_.themeManager->GetResolvedTheme();
                const auto tint = core::ThemeManager::ResolveWindowSurfaceTint(
                    resolved,
                    core::ShellSurfaceKind::Plugin,
                    m_backdropActive,
                    /*elevated_flyout=*/false);
                m_windowBgBrush->SetColor(D2D1::ColorF(tint.r, tint.g, tint.b, tint.a));
            } else {
                m_windowBgBrush->SetColor(D2D1::ColorF(0.96f, 0.96f, 0.98f, 0.68f));
            }
        }
        if (m_windowBorderBrush) {
            m_windowBorderBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f));
        }
        if (m_textPrimaryBrush) {
            m_textPrimaryBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.90f));
        }
        if (m_textSecondaryBrush) {
            m_textSecondaryBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f));
        }
        if (m_separatorBrush) {
            m_separatorBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f));
        }
        if (m_itemSelectedBrush) {
            m_itemSelectedBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f));
        }
        if (m_itemHoverBrush) {
            m_itemHoverBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.03f));
        }
    }

    if (m_accentBrush) {
        m_accentBrush->SetColor(D2D1::ColorF(accentCol.r, accentCol.g, accentCol.b, accentCol.a));
    }

    if (m_searchEdit) {
        m_searchEdit->Invalidate();
    }
    if (m_hwnd) {
        ::InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void LauncherFlyoutWindow::ApplyBackdrop() {
    if (!m_hwnd) {
        return;
    }

    const MARGINS margins = {-1, -1, -1, -1};
    ::DwmExtendFrameIntoClientArea(m_hwnd, &margins);

    m_backdropActive = false;
    if (ctx_.themeManager != nullptr) {
        m_backdropActive =
            ctx_.themeManager->ApplyWindowMaterial(m_hwnd, core::ShellSurfaceKind::Plugin, true);
    } else {
        HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
        auto setWca = reinterpret_cast<pfnSetWindowCompositionAttribute>(
            hUser32 ? ::GetProcAddress(hUser32, "SetWindowCompositionAttribute") : nullptr);

        const int backdropNone = 1; // DWMSBT_NONE
        ::DwmSetWindowAttribute(
            m_hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdropNone, sizeof(backdropNone));

        HRGN hRgn = ::CreateRectRgn(0, 0, -1, -1);
        DWM_BLURBEHIND bb = {};
        bb.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
        bb.fEnable = TRUE;
        bb.hRgnBlur = hRgn;
        ::DwmEnableBlurBehindWindow(m_hwnd, &bb);
        ::DeleteObject(hRgn);

        if (setWca) {
            ACCENT_POLICY policy = {};
            policy.AccentState = ACCENT_ENABLE_BLURBEHIND;
            policy.AccentFlags = 0;
            policy.GradientColor = 0x00000000;
            WINDOWCOMPOSITIONATTRIBDATA data = {19, &policy, sizeof(policy)};
            m_backdropActive = (setWca(m_hwnd, &data) != FALSE);
        }
    }

    ::InvalidateRect(m_hwnd, nullptr, FALSE);
}

void LauncherFlyoutWindow::OnLanguageChanged() {
    if (!m_hwnd) {
        return;
    }

    CloseContextMenu();
    m_searchManager.RebuildIndexAsync();

    if (IsVisible()) {
        UpdateDpiResources();
        UpdateSearchBoxLayout();
        ::InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void LauncherFlyoutWindow::CreateDeviceResources() {
    if (!m_hwnd || !IsVisible() || ctx_.renderEngine == nullptr ||
        !ctx_.renderEngine->IsInitialized()) {
        return;
    }

    CreateDeviceIndependentResources();
    if (!m_d2dFactory) {
        return;
    }

    if (!m_itemNameFormat) {
        UpdateDpiResources();
    }

    RECT rc{};
    ::GetClientRect(m_hwnd, &rc);
    const int32_t width = static_cast<int32_t>((std::max)(1L, rc.right - rc.left));
    const int32_t height = static_cast<int32_t>((std::max)(1L, rc.bottom - rc.top));

    if (m_surface.GetHwnd() == nullptr) {
        if (!m_surface.Initialize(ctx_.renderEngine, m_hwnd, width, height, 96u)) {
            return;
        }
    } else if (m_surface.IsSuspended() || m_surface.GetSizePx().width != width ||
               m_surface.GetSizePx().height != height) {
        if (!m_surface.Resize(width, height, 96u)) {
            return;
        }
    }

    if (m_windowBgBrush && m_textPrimaryBrush) {
        return;
    }

    ID2D1DeviceContext* dc = m_surface.GetDeviceContext();
    if (!dc) {
        return;
    }

    dc->CreateSolidColorBrush(
        D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.78f), m_windowBgBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), m_windowBorderBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), m_textPrimaryBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f), m_textSecondaryBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), m_separatorBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f), m_itemSelectedBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f), m_itemHoverBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(0.38f, 0.80f, 1.0f, 1.0f), m_accentBrush.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), m_scrollbarBrush.put());

    UpdateTheme();
    RebuildVisibleItemLayouts();
}

void LauncherFlyoutWindow::DiscardDeviceResources() {
    LauncherIconManager::OnRenderTargetDestroyed();
    ClearVisibleItemLayouts();
    m_windowBgBrush = nullptr;
    m_windowBorderBrush = nullptr;
    m_textPrimaryBrush = nullptr;
    m_textSecondaryBrush = nullptr;
    m_separatorBrush = nullptr;
    m_itemSelectedBrush = nullptr;
    m_itemHoverBrush = nullptr;
    m_accentBrush = nullptr;
    m_scrollbarBrush = nullptr;
    m_surface.SuspendSurfaceResources();
}

void LauncherFlyoutWindow::OnPaint(const RECT& /*rcPaint*/) {
    if (!m_hwnd || !::IsWindowVisible(m_hwnd) || ctx_.renderEngine == nullptr) {
        return;
    }

    RECT rc{};
    ::GetClientRect(m_hwnd, &rc);
    const int32_t width_px = static_cast<int32_t>((std::max)(1L, rc.right - rc.left));
    const int32_t height_px = static_cast<int32_t>((std::max)(1L, rc.bottom - rc.top));

    CreateDeviceResources();
    if (!m_windowBgBrush || !m_textPrimaryBrush) {
        return;
    }

    m_surface.Invalidate();
    if (!m_surface.BeginDraw()) {
        return;
    }
    ID2D1DeviceContext* dc = m_surface.GetDeviceContext();
    if (!dc) {
        m_surface.EndDrawAndPresent(false);
        return;
    }

    dc->SetDpi(96.0f, 96.0f);

    const float s = m_dpiScale;
    const float winW = static_cast<float>(width_px);
    const float winH = static_cast<float>(height_px);
    const float searchBarH = kSearchBarHeightDip * s;

    // 填充半透明窗口底色以配合 DWM 毛玻璃/亚克力/云母背景，确保浅色/深色模式下文字清晰可读
    dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, winW, winH), m_windowBgBrush.get());

    // 绘制顶部左侧 32x32 主题色矢量放大镜图标 (Margin: 24, 0, 16, 0)
    {
        const D2D1_RECT_F appIconRect = D2D1::RectF(
            24.0f * s,
            (searchBarH - 32.0f * s) * 0.5f,
            (24.0f + 32.0f) * s,
            (searchBarH + 32.0f * s) * 0.5f);
        if (ctx_.brushFontCache != nullptr) {
            ctx_.brushFontCache->DrawLauncherSearchLogo(
                dc,
                RectF{
                    appIconRect.left,
                    appIconRect.top,
                    appIconRect.right,
                    appIconRect.bottom,
                },
                32.0f * s);
        } else if (m_itemGlyphFormat && m_accentBrush) {
            const wchar_t searchGlyph = static_cast<wchar_t>(core::FluentIconGlyph::Search);
            dc->DrawText(
                &searchGlyph,
                1,
                m_itemGlyphFormat.get(),
                appIconRect,
                m_accentBrush.get());
        }

        // 使用统一的 LiteUI InlineEditBox 绘制搜索栏文本、行内预测词、主题色选区、锐利闪烁光标及清空按钮
        if (ctx_.brushFontCache != nullptr) {
            const uint32_t effDpi = (m_currentDpi > 0) ? m_currentDpi : 96u;
            const float dpiF = static_cast<float>(effDpi);
            dc->SetDpi(dpiF, dpiF);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());

            ui::PaintContext uiCtx{};
            uiCtx.dc = dc;
            uiCtx.brushes = ctx_.brushFontCache;
            uiCtx.textures = ctx_.texturePool;
            uiCtx.engine = ctx_.renderEngine;
            uiCtx.dpi = effDpi;
            uiCtx.scale_factor = s;
            uiCtx.clip_rect_dip = RectF::FromXYWH(
                0.0f,
                0.0f,
                static_cast<float>(m_windowWidthDip),
                static_cast<float>(kSearchBarHeightDip));
            uiCtx.accumulated_opacity = 1.0f;

            m_widgetHost.PaintTree(uiCtx);

            dc->SetDpi(96.0f, 96.0f);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        }
    }

    // 绘制分割线与搜索结果列表
    if (!m_results.empty() && HasAnySearchInput()) {
        // 1px 分割线 (Margin: 24, 0, 24, 0)
        const D2D1_RECT_F sepRect =
            D2D1::RectF(24.0f * s, searchBarH, winW - 24.0f * s, searchBarH + 1.0f * s);
        dc->FillRectangle(sepRect, m_separatorBrush.get());

        // 列表起始 Y 坐标: 80(搜索栏) + 1(分割线) + 4(ListView Top Margin) = 85 DIP
        const float listStartY = 85.0f * s;
        const int totalCount = static_cast<int>(m_results.size());
        const int visibleCap = (std::min)(totalCount, m_maxVisibleItems);
        const float listViewportH = visibleCap * kItemStepDip * s;
        const float maxScrollDip = GetMaxScrollOffsetDip();
        const float clampedScrollDip = std::clamp(m_scrollOffsetDip, 0.0f, maxScrollDip);
        const int firstIdx = static_cast<int>(std::floor(clampedScrollDip / static_cast<float>(kItemStepDip)));
        const float fracOffsetDip = clampedScrollDip - static_cast<float>(firstIdx) * static_cast<float>(kItemStepDip);
        const int slotLimit = (std::min)(m_maxVisibleItems + 1, kMaxVisibleItems + 1);
        const int renderSlots = (std::min)((std::max)(0, totalCount - firstIdx), slotLimit);

        if (m_visibleLayoutStartIdx != firstIdx) {
            m_scrollOffset = firstIdx;
            RebuildVisibleItemLayouts();
        }

        core::PushPixelSnappedClip(
            dc,
            D2D1::RectF(0.0f, listStartY, winW, listStartY + listViewportH));

        for (int i = 0; i < renderSlots; ++i) {
            const int itemIdx = firstIdx + i;
            if (itemIdx >= totalCount) {
                break;
            }

            const auto& item = m_results[itemIdx];

            // 每项步进 72 DIP (上下外边距各 4 DIP，实际高亮框高 64 DIP，左右外边距 12 DIP)
            const float slotTop = listStartY + (i * kItemStepDip - fracOffsetDip) * s;
            if (slotTop >= listStartY + listViewportH || slotTop + kItemStepDip * s <= listStartY) {
                continue;
            }
            const float itemTop = slotTop + 4.0f * s;
            const float itemBottom = itemTop + 64.0f * s;
            const float itemLeft = 12.0f * s;
            const float itemRight = winW - 12.0f * s;

            const D2D1_RECT_F itemRect =
                D2D1::RectF(itemLeft, itemTop, itemRight, itemBottom);
            const D2D1_ROUNDED_RECT roundedItem =
                D2D1::RoundedRect(itemRect, 6.0f * s, 6.0f * s);

            // 绘制选中态 / 悬停态背景圆角矩形
            if (itemIdx == m_selectedIndex) {
                dc->FillRoundedRectangle(roundedItem, m_itemSelectedBrush.get());

                // 绘制 Win11 风格左侧 3px 垂直高亮指示条
                const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                    D2D1::RectF(
                        itemLeft,
                        itemTop + 18.0f * s,
                        itemLeft + 3.0f * s,
                        itemBottom - 18.0f * s),
                    1.5f * s,
                    1.5f * s);
                dc->FillRoundedRectangle(pill, m_accentBrush.get());
            } else if (itemIdx == m_hoveredIndex) {
                dc->FillRoundedRectangle(roundedItem, m_itemHoverBrush.get());
            }

            // 绘制左侧 36x36 应用图标 (ItemLeft 12 + PaddingLeft 8 + IconMarginLeft 4 = 24 DIP)
            const float iconSizePx = (std::max)(1.0f, std::round(36.0f * s));
            const float iconLeft = std::round(24.0f * s);
            const float iconTop = std::round(itemTop + (64.0f - 36.0f) * 0.5f * s);
            const D2D1_RECT_F iconRect = D2D1::RectF(
                iconLeft, iconTop, iconLeft + iconSizePx, iconTop + iconSizePx);

            if (ID2D1Bitmap* pIcon =
                    LauncherIconManager::GetIcon(item, dc, m_hwnd)) {
                const D2D1_SIZE_U bmpPx = pIcon->GetPixelSize();
                const uint32_t destPx = static_cast<uint32_t>(iconSizePx);
                const bool exact1to1 = (bmpPx.width == destPx && bmpPx.height == destPx);
                dc->DrawBitmap(
                    pIcon,
                    iconRect,
                    1.0f,
                    exact1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                              : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else if (ctx_.brushFontCache != nullptr || m_itemGlyphFormat) {
                wchar_t glyph = 0;
                if (item.type == AppItemType::Calculator) {
                    glyph = (item.icon_id != 0)
                        ? static_cast<wchar_t>(item.icon_id)
                        : static_cast<wchar_t>(core::FluentIconGlyph::Calculator);
                } else if (item.type == AppItemType::Command) {
                    glyph = (item.icon_id != 0)
                        ? static_cast<wchar_t>(item.icon_id)
                        : static_cast<wchar_t>(core::FluentIconGlyph::Refresh);
                } else if (item.type == AppItemType::Win32) {
                    glyph = static_cast<wchar_t>(core::FluentIconGlyph::AppWindow);
                } else if (item.type == AppItemType::UWP) {
                    glyph = static_cast<wchar_t>(core::FluentIconGlyph::AllApps);
                } else if (item.type == AppItemType::Settings) {
                    glyph = (!item.icon_path || item.icon_path[0] == L'\0')
                        ? static_cast<wchar_t>(item.icon_id)
                        : static_cast<wchar_t>(core::FluentIconGlyph::Settings);
                    if (glyph == 0) {
                        glyph = static_cast<wchar_t>(core::FluentIconGlyph::Settings);
                    }
                }

                if (glyph != 0) {
                    ID2D1SolidColorBrush* glyphBrush =
                        (item.type == AppItemType::Calculator && m_accentBrush)
                            ? m_accentBrush.get()
                            : m_textPrimaryBrush.get();
                    if (ctx_.brushFontCache != nullptr && glyphBrush != nullptr) {
                        ctx_.brushFontCache->DrawIconGlyph(
                            dc,
                            glyph,
                            RectF{iconRect.left, iconRect.top, iconRect.right, iconRect.bottom},
                            glyphBrush,
                            24.0f * s);
                    } else if (m_itemGlyphFormat && glyphBrush != nullptr) {
                        dc->DrawText(
                            &glyph,
                            1,
                            m_itemGlyphFormat.get(),
                            iconRect,
                            glyphBrush);
                    }
                }
            }

            // 绘制右侧两行文本 (IconRight 60 + IconMarginRight 16 = 76 DIP)
            const float textLeft = 76.0f * s;
            if (!m_visibleLayouts[i].nameLayout && !item.name.empty()) {
                RebuildVisibleItemLayouts();
            }
            if (m_visibleLayouts[i].nameLayout) {
                dc->DrawTextLayout(
                    D2D1::Point2F(textLeft, itemTop + 10.0f * s),
                    m_visibleLayouts[i].nameLayout.get(),
                    m_textPrimaryBrush.get(),
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
            if (m_visibleLayouts[i].pathLayout) {
                dc->DrawTextLayout(
                    D2D1::Point2F(textLeft, itemTop + 36.0f * s),
                    m_visibleLayouts[i].pathLayout.get(),
                    m_textSecondaryBrush.get(),
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }

        dc->PopAxisAlignedClip();

        // 若总结果数超过可见项数，在右侧边缘绘制统一现代风格滚动条
        if (totalCount > m_maxVisibleItems && m_scrollbarBrush) {
            const float trackTop = listStartY + 4.0f * s;
            const float trackHeight = (m_maxVisibleItems * kItemStepDip - 8.0f) * s;
            const float minThumb = (std::min)(ui::ScrollbarStyle::kMinThumbLengthDip * s, trackHeight);
            const float thumbHeight = std::clamp(
                trackHeight * (static_cast<float>(m_maxVisibleItems) / totalCount),
                minThumb,
                trackHeight);
            const float scrollRatio = (maxScrollDip > 0.0f)
                ? std::clamp(clampedScrollDip / maxScrollDip, 0.0f, 1.0f)
                : 0.0f;
            const float thumbTop = trackTop + (trackHeight - thumbHeight) * scrollRatio;

            const ui::ScrollbarVisualState visState = m_isDraggingScrollbar
                ? ui::ScrollbarVisualState::Dragging
                : (m_isScrollbarHovered ? ui::ScrollbarVisualState::Hovered : ui::ScrollbarVisualState::Idle);
            const float w = ui::ScrollbarStyle::ResolveThicknessDip(visState) * s;
            const float right = (m_windowWidthDip - ui::ScrollbarStyle::kFlyoutRightInsetDip) * s;
            const ColorRgba sbCol = ui::ScrollbarStyle::ResolveThumbColor(m_isDarkMode, visState);
            m_scrollbarBrush->SetColor(D2D1::ColorF(sbCol.r, sbCol.g, sbCol.b, sbCol.a));

            const D2D1_ROUNDED_RECT scrollThumb = D2D1::RoundedRect(
                D2D1::RectF(right - w, thumbTop, right, thumbTop + thumbHeight),
                w * 0.5f,
                w * 0.5f);
            dc->FillRoundedRectangle(scrollThumb, m_scrollbarBrush.get());
        }
    }

    // 绘制 1 DIP 窗口内边框以勾勒 Win11 圆角轮廓
    if (m_windowBorderBrush) {
        const float halfStroke = 0.5f * s;
        const D2D1_ROUNDED_RECT borderRect = D2D1::RoundedRect(
            D2D1::RectF(halfStroke, halfStroke, winW - halfStroke, winH - halfStroke),
            8.0f * s,
            8.0f * s);
        dc->DrawRoundedRectangle(borderRect, m_windowBorderBrush.get(), 1.0f * s);
    }

    if (!m_surface.EndDrawAndPresent(false)) {
        DiscardDeviceResources();
    }
    ::ValidateRect(m_hwnd, nullptr);
}

bool LauncherFlyoutWindow::IsOwnedContextMenuOpen() const noexcept {
    if (m_hwnd == nullptr) {
        return false;
    }
    const auto& popup = ui::PopupMenuWindow::Shared();
    return popup.IsMenuOpen() && popup.GetOwnerMenuHwnd() == m_hwnd;
}

void LauncherFlyoutWindow::ShowContextMenu(int index, POINT ptClient) {
    if (!m_hwnd || index < 0 || index >= static_cast<int>(m_results.size())) {
        return;
    }

    if (m_searchEdit) {
        m_searchEdit->CancelActiveImeComposition();
    }

    const SearchItem& menuTarget = m_results[index];
    const AppItemType itemType = menuTarget.type;
    const auto alive_weak = std::weak_ptr<AliveToken>(m_aliveToken);

    std::vector<ui::PopupMenuItem> items;
    auto addItem = [&](UINT cmdId, core::FluentIconGlyph glyph, const wchar_t* label) {
        ui::PopupMenuItem item{};
        item.label = label;
        item.icon = glyph;
        item.on_invoke = [this, alive_weak, index, cmdId]() {
            if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                ExecuteContextMenuCommand(index, cmdId);
            }
        };
        items.push_back(std::move(item));
    };

    if (itemType == AppItemType::Win32) {
        const bool isClsid =
            menuTarget.target_exe_path.starts_with(L"::{") ||
            menuTarget.action_path.starts_with(L"::{") ||
            StartsWithIgnoreCaseWide(menuTarget.action_path, L"shell:::{");

        std::wstring locTarget = menuTarget.action_path;
        if (!isClsid && !menuTarget.target_exe_path.empty() &&
            !menuTarget.target_exe_path.starts_with(L"::{") &&
            ::GetFileAttributesW(menuTarget.target_exe_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            locTarget = menuTarget.target_exe_path;
        }
        const std::wstring expandedLocTarget = os::ProcessLauncher::ExpandEnvStrings(locTarget);
        const bool hasFsPath =
            !isClsid &&
            (IsDriveLetterPath(expandedLocTarget) || expandedLocTarget.starts_with(L"\\\\"));
        const std::wstring expandedActionPath =
            isClsid ? std::wstring{} : os::ProcessLauncher::ExpandEnvStrings(menuTarget.action_path);
        const bool actionIsExistingFsPath =
            !isClsid &&
            (IsDriveLetterPath(expandedActionPath) || expandedActionPath.starts_with(L"\\\\")) &&
            ::GetFileAttributesW(expandedActionPath.c_str()) != INVALID_FILE_ATTRIBUTES;
        const std::wstring& expandedEntryPath =
            actionIsExistingFsPath ? expandedActionPath : expandedLocTarget;
        const bool hasEntryFsPath =
            !isClsid &&
            (IsDriveLetterPath(expandedEntryPath) || expandedEntryPath.starts_with(L"\\\\"));

        bool isFolderTarget = false;
        if (hasFsPath) {
            const DWORD attr = ::GetFileAttributesW(expandedLocTarget.c_str());
            isFolderTarget = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        }
        bool isEntryFolder = false;
        if (hasEntryFsPath) {
            const DWORD entryAttr = ::GetFileAttributesW(expandedEntryPath.c_str());
            isEntryFolder =
                (entryAttr != INVALID_FILE_ATTRIBUTES && (entryAttr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        }

        const bool isExeTarget =
            hasFsPath && !isFolderTarget && EndsWithIgnoreCaseWide(expandedLocTarget, L".exe");
        const bool isElevatable =
            !isClsid && !isFolderTarget &&
            (!hasFsPath || isExeTarget ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".lnk") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".msi") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".bat") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".cmd") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".ps1") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".msc") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".com") ||
             EndsWithIgnoreCaseWide(expandedLocTarget, L".cpl"));

        const std::wstring pinSource =
            (!isClsid && (IsDriveLetterPath(menuTarget.action_path) || menuTarget.action_path.starts_with(L"\\\\")) &&
             (EndsWithIgnoreCaseWide(menuTarget.action_path, L".lnk") ||
              ::GetFileAttributesW(menuTarget.action_path.c_str()) != INVALID_FILE_ATTRIBUTES))
                ? menuTarget.action_path
                : expandedLocTarget;
        const bool canPinStart = (ctx_.pinnedMgr != nullptr) && !isClsid && !pinSource.empty() &&
                                 (IsDriveLetterPath(pinSource) || pinSource.starts_with(L"\\\\"));
        const bool isPinnedStart =
            canPinStart &&
            (ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, pinSource) ||
             (!expandedLocTarget.empty() &&
              ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, expandedLocTarget)));
        const bool isPinnedTaskbar =
            canPinStart &&
            (ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, pinSource) ||
             (!expandedLocTarget.empty() &&
              ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, expandedLocTarget)));
        const bool canPinTaskbar = canPinStart && (isPinnedTaskbar || isExeTarget);
        const bool hasProperties = hasEntryFsPath;
        std::wstring_view launchArgs{};
        if (!menuTarget.target_exe_path.empty() &&
            menuTarget.action_path.size() > menuTarget.target_exe_path.size() + 1 &&
            menuTarget.action_path[menuTarget.target_exe_path.size()] == L' ' &&
            StartsWithIgnoreCaseWide(menuTarget.action_path, menuTarget.target_exe_path)) {
            launchArgs = std::wstring_view(menuTarget.action_path)
                             .substr(menuTarget.target_exe_path.size() + 1);
        }
        const os::Win32UninstallInfo win32Uninstall =
            isExeTarget
                ? os::ProcessLauncher::ResolveWin32AppUninstall(
                      expandedLocTarget, menuTarget.action_path, launchArgs)
                : os::Win32UninstallInfo{};
        const bool canUninstall = (win32Uninstall.action != os::Win32UninstallAction::None);

        addItem(
            IDM_OPEN,
            isFolderTarget ? core::FluentIconGlyph::FolderOpen : core::FluentIconGlyph::OpenInNewWindow,
            MenuOpenText());
        if (isElevatable) {
            addItem(IDM_RUN_AS_ADMIN, core::FluentIconGlyph::ShieldAdmin, MenuRunAsAdminText());
        }
        if (hasEntryFsPath) {
            addItem(IDM_OPEN_LOCATION, core::FluentIconGlyph::Folder, MenuOpenLocationText(isEntryFolder));
        }
        if (canPinStart || canPinTaskbar) {
            items.push_back(ui::PopupMenuItem::Separator());
            if (canPinStart) {
                addItem(
                    IDM_PIN_START,
                    isPinnedStart ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                    MenuPinStartText(isPinnedStart));
            }
            if (canPinTaskbar) {
                addItem(
                    IDM_PIN_TASKBAR,
                    isPinnedTaskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                    MenuPinTaskbarText(isPinnedTaskbar));
            }
        }
        if (hasProperties || canUninstall) {
            items.push_back(ui::PopupMenuItem::Separator());
            if (canUninstall) {
                addItem(IDM_UNINSTALL, core::FluentIconGlyph::Delete, MenuUninstallText());
            }
            if (hasProperties) {
                addItem(IDM_PROPERTIES, core::FluentIconGlyph::Properties, MenuPropertiesText());
            }
        }
    } else if (itemType == AppItemType::UWP) {
        const bool hasPinnedMgr = (ctx_.pinnedMgr != nullptr) && !menuTarget.action_path.empty();
        const bool isPinnedStart =
            hasPinnedMgr &&
            ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, menuTarget.action_path);
        const bool isPinnedTaskbar =
            hasPinnedMgr &&
            ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, menuTarget.action_path);
        const bool canUninstall =
            os::ProcessLauncher::IsUwpAppUninstallable(menuTarget.action_path);

        addItem(IDM_OPEN, core::FluentIconGlyph::OpenInNewWindow, MenuOpenText());
        if (hasPinnedMgr) {
            items.push_back(ui::PopupMenuItem::Separator());
            addItem(
                IDM_PIN_START,
                isPinnedStart ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                MenuPinStartText(isPinnedStart));
            addItem(
                IDM_PIN_TASKBAR,
                isPinnedTaskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                MenuPinTaskbarText(isPinnedTaskbar));
        }
        items.push_back(ui::PopupMenuItem::Separator());
        if (canUninstall) {
            addItem(IDM_UNINSTALL, core::FluentIconGlyph::Delete, MenuUninstallText());
        }
        addItem(IDM_APP_SETTINGS, core::FluentIconGlyph::Settings, MenuAppSettingsText());
    } else if (itemType == AppItemType::Settings || itemType == AppItemType::Command) {
        addItem(IDM_OPEN, core::FluentIconGlyph::OpenInNewWindow, MenuOpenText());
        if (ctx_.pinnedMgr != nullptr &&
            EqualsCaseInsensitiveAsciiW(menuTarget.action_path, kSettingsTargetUri)) {
            const bool isPinnedStart =
                ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, kSettingsTargetUri);
            const bool isPinnedTaskbar =
                ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, kSettingsTargetUri);
            items.push_back(ui::PopupMenuItem::Separator());
            addItem(
                IDM_PIN_START,
                isPinnedStart ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                MenuPinStartText(isPinnedStart));
            addItem(
                IDM_PIN_TASKBAR,
                isPinnedTaskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                MenuPinTaskbarText(isPinnedTaskbar));
        }
    } else if (itemType == AppItemType::Calculator) {
        addItem(IDM_COPY_RESULT, core::FluentIconGlyph::Copy, MenuCopyResultText());
    } else {
        CloseContextMenu();
        return;
    }

    if (items.empty()) {
        CloseContextMenu();
        return;
    }

    POINT ptScreen = ptClient;
    ::ClientToScreen(m_hwnd, &ptScreen);

    RECT rcWin{};
    ::GetWindowRect(m_hwnd, &rcWin);
    const int32_t searchBarHeightPx = static_cast<int32_t>(kSearchBarHeightDip * m_dpiScale);

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{ptScreen.x, ptScreen.y};
    placement.exclude_rect = RectI{
        rcWin.left,
        rcWin.top + searchBarHeightPx,
        rcWin.right,
        rcWin.bottom,
    };
    placement.monitor = ::MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    placement.h_align = ui::PopupMenuAlignHorizontal::LeftAlign;
    placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
    placement.min_width_dip = 160.0f;
    placement.dismiss_other_flyouts = false;

    ::InvalidateRect(m_hwnd, nullptr, FALSE);

    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        m_hwnd,
        placement,
        std::move(items),
        [this, alive_weak]() {
            if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                if (IsVisible()) {
                    if (m_hwnd && ::GetFocus() != m_hwnd) {
                        ::SetFocus(m_hwnd);
                    }
                    if (m_searchEdit) {
                        m_widgetHost.SetFocusedWidget(m_searchEdit.get());
                    }
                    POINT curPt{};
                    if (::GetCursorPos(&curPt) && ::ScreenToClient(m_hwnd, &curPt)) {
                        m_hoveredIndex = HitTestItem(curPt);
                    }
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
            }
        });
}

void LauncherFlyoutWindow::CloseContextMenu() noexcept {
    if (m_hwnd != nullptr) {
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(m_hwnd);
    }
}

void LauncherFlyoutWindow::ExecuteContextMenuCommand(int index, UINT cmdId) {
    CloseContextMenu();

    if (index < 0 || index >= static_cast<int>(m_results.size())) {
        return;
    }

    const SearchItem targetItem = m_results[index];
    const std::wstring& actionPath = targetItem.action_path;

    auto resolveFsTarget = [&]() -> std::wstring {
        std::wstring locTarget = actionPath;
        if (!targetItem.target_exe_path.empty() &&
            !targetItem.target_exe_path.starts_with(L"::{") &&
            ::GetFileAttributesW(targetItem.target_exe_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            locTarget = targetItem.target_exe_path;
        }
        return os::ProcessLauncher::ExpandEnvStrings(locTarget);
    };

    auto resolveEntryFsTarget = [&]() -> std::wstring {
        const std::wstring expandedAction = os::ProcessLauncher::ExpandEnvStrings(actionPath);
        if ((IsDriveLetterPath(expandedAction) || expandedAction.starts_with(L"\\\\")) &&
            ::GetFileAttributesW(expandedAction.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return expandedAction;
        }
        return resolveFsTarget();
    };

    auto resolvePinSource = [&](const std::wstring& expandedFsTarget) -> std::wstring {
        if (targetItem.type == AppItemType::UWP ||
            EqualsCaseInsensitiveAsciiW(actionPath, kSettingsTargetUri)) {
            return actionPath;
        }
        if ((IsDriveLetterPath(actionPath) || actionPath.starts_with(L"\\\\")) &&
            (EndsWithIgnoreCaseWide(actionPath, L".lnk") ||
             ::GetFileAttributesW(actionPath.c_str()) != INVALID_FILE_ATTRIBUTES)) {
            return actionPath;
        }
        return expandedFsTarget;
    };

    if (cmdId == IDM_OPEN || cmdId == IDM_COPY_RESULT) {
        ExecuteItem(targetItem);
    } else if (cmdId == IDM_RUN_AS_ADMIN) {
        HideWindow(true, true);
        if (!targetItem.target_exe_path.empty() &&
            !EndsWithIgnoreCaseWide(actionPath, L".lnk") &&
            actionPath.size() > targetItem.target_exe_path.size() + 1 &&
            actionPath[targetItem.target_exe_path.size()] == L' ' &&
            StartsWithIgnoreCaseWide(actionPath, targetItem.target_exe_path)) {
            os::ProcessLauncher::RunAsAdminAsync(
                targetItem.target_exe_path,
                actionPath.substr(targetItem.target_exe_path.size() + 1));
        } else {
            os::ProcessLauncher::RunAsAdminAsync(actionPath);
        }
    } else if (cmdId == IDM_OPEN_LOCATION) {
        HideWindow(true);
        const std::wstring normalized = NormalizePathWithoutTrailingSlash(resolveEntryFsTarget());
        if (ctx_.eventBus != nullptr && !normalized.empty()) {
            const bool isDriveRoot =
                (normalized.size() == 3 && std::iswalpha(normalized[0]) != 0 &&
                 normalized[1] == L':' && (normalized[2] == L'\\' || normalized[2] == L'/'));
            const std::wstring parentDir = isDriveRoot
                ? L"shell:MyComputerFolder"
                : std::filesystem::path(normalized).parent_path().wstring();
            if (!parentDir.empty()) {
                events::RequestNavigateAndSelectEvent nav{};
                nav.folderOrVirtualPath = parentDir;
                nav.selectItemPaths = {normalized};
                nav.forceNewWindow = false;
                nav.openInNewTab = true;
                ctx_.eventBus->Publish(nav);
            } else {
                ProcessHelper::OpenFileLocation(normalized);
            }
        } else if (!normalized.empty()) {
            ProcessHelper::OpenFileLocation(normalized);
        }
    } else if (cmdId == IDM_PIN_START || cmdId == IDM_PIN_TASKBAR) {
        if (ctx_.pinnedMgr == nullptr) {
            return;
        }
        const events::PinTargetArea area =
            (cmdId == IDM_PIN_TASKBAR) ? events::PinTargetArea::Taskbar
                                       : events::PinTargetArea::StartMenu;
        const std::wstring expandedFsTarget =
            (targetItem.type == AppItemType::UWP ||
             EqualsCaseInsensitiveAsciiW(actionPath, kSettingsTargetUri))
                ? std::wstring{}
                : resolveFsTarget();
        const std::wstring pinSource = resolvePinSource(expandedFsTarget);
        if (pinSource.empty()) {
            return;
        }
        const bool currentlyPinned =
            ctx_.pinnedMgr->IsPinned(area, pinSource) ||
            (!expandedFsTarget.empty() && ctx_.pinnedMgr->IsPinned(area, expandedFsTarget));
        if (currentlyPinned) {
            if (!ctx_.pinnedMgr->UnpinItem(area, pinSource) && !expandedFsTarget.empty()) {
                (void)ctx_.pinnedMgr->UnpinItem(area, expandedFsTarget);
            }
        } else {
            (void)ctx_.pinnedMgr->PinItem(area, pinSource, targetItem.name);
        }
    } else if (cmdId == IDM_PROPERTIES) {
        HideWindow(true, true);
        const std::wstring propTarget = resolveEntryFsTarget();
        if (!propTarget.empty()) {
            if (ctx_.fileOpEngine != nullptr) {
                ctx_.fileOpEngine->ShowNativePropertiesDialogAsync({propTarget}, nullptr);
            } else if (ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning()) {
                ctx_.threadPool->SubmitSta([propTarget]() {
                    ::SHObjectProperties(nullptr, SHOP_FILEPATH, propTarget.c_str(), nullptr);
                });
            }
        }
    } else if (cmdId == IDM_APP_SETTINGS) {
        HideWindow(true, true);
        os::ProcessLauncher::OpenUriAsync(L"ms-settings:appsfeatures");
    } else if (cmdId == IDM_UNINSTALL) {
        HideWindow(true, true);
        if (targetItem.type == AppItemType::UWP && !actionPath.empty()) {
            const bool isEn = (I18n::GetLanguage() == Language::EnUS);
            const std::wstring appName = targetItem.name.empty() ? actionPath : targetItem.name;
            ui::MessageDialogRequest dlg{};
            dlg.tone = ui::MessageDialogTone::Warning;
            dlg.custom_icon = core::FluentIconGlyph::Delete;
            dlg.title = isEn ? L"Uninstall App" : std::wstring(ZhUiC(L"卸载应用"));
            dlg.message = isEn
                ? (L"Uninstall \"" + appName + L"\" and its related info?")
                : (std::wstring(ZhUiC(L"确定要卸载 \"")) + appName + std::wstring(ZhUiC(L"\" 及其相关信息吗？")));
            dlg.buttons = {
                {IDYES, isEn ? L"Uninstall" : std::wstring(ZhUiC(L"卸载")), ui::MessageDialogButtonStyle::Danger},
                {IDCANCEL, isEn ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
            };
            dlg.default_button_id = IDCANCEL;
            dlg.cancel_button_id = IDCANCEL;
            if (ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES) {
                const auto alive_weak = std::weak_ptr<AliveToken>(m_aliveToken);
                auto* eventBus = ctx_.eventBus;
                auto* pinnedMgr = ctx_.pinnedMgr;
                const std::wstring aumidCopy = actionPath;
                ProcessHelper::UninstallUwpByAumid(actionPath, [this, alive_weak, eventBus, pinnedMgr, aumidCopy]() {
                    if (auto tok = alive_weak.lock(); tok && tok->alive.load(std::memory_order_acquire)) {
                        if (eventBus != nullptr && pinnedMgr != nullptr) {
                            eventBus->PostCallbackToMainThread([alive_weak, pinnedMgr, aumidCopy]() {
                                if (auto inner = alive_weak.lock();
                                    inner && inner->alive.load(std::memory_order_acquire)) {
                                    (void)pinnedMgr->UnpinItem(events::PinTargetArea::StartMenu, aumidCopy);
                                    (void)pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, aumidCopy);
                                }
                            });
                        }
                        m_searchManager.RebuildIndexAsync();
                    }
                });
            }
        } else {
            const std::wstring expandedFsTarget = resolveFsTarget();
            std::wstring_view launchArgs{};
            if (!targetItem.target_exe_path.empty() &&
                actionPath.size() > targetItem.target_exe_path.size() + 1 &&
                actionPath[targetItem.target_exe_path.size()] == L' ' &&
                StartsWithIgnoreCaseWide(actionPath, targetItem.target_exe_path)) {
                launchArgs =
                    std::wstring_view(actionPath).substr(targetItem.target_exe_path.size() + 1);
            }
            const os::Win32UninstallInfo win32Uninstall =
                os::ProcessLauncher::ResolveWin32AppUninstall(
                    expandedFsTarget, actionPath, launchArgs);
            if (win32Uninstall.action == os::Win32UninstallAction::DirectCommand) {
                const auto alive_weak = std::weak_ptr<AliveToken>(m_aliveToken);
                os::ProcessLauncher::RunWin32UninstallCommandAsync(
                    win32Uninstall.uninstall_command,
                    [this, alive_weak]() {
                        if (auto tok = alive_weak.lock();
                            tok && tok->alive.load(std::memory_order_acquire)) {
                            m_searchManager.RebuildIndexAsync();
                        }
                    });
            } else if (win32Uninstall.action == os::Win32UninstallAction::ControlPanel) {
                os::ProcessLauncher::OpenProgramsAndFeaturesAsync();
            }
        }
    }
}

void LauncherFlyoutWindow::OnSearchTextChanged() {
    CloseContextMenu();

    if (!m_searchEdit) {
        return;
    }

    LauncherIconManager::CancelPendingTasks();

    m_currentQuery = m_searchEdit->GetText();
    const std::wstring& imeComp = m_searchEdit->GetImeCompositionText();

    if (m_currentQuery.empty() && imeComp.empty()) {
        m_currentQuery.shrink_to_fit();
        m_results.clear();
        m_results.shrink_to_fit();
        m_searchEdit->SetPredictionSuffix(L"");
        ClearVisibleItemLayouts();
        m_selectedIndex = -1;
        m_hoveredIndex = -1;
        ClearPressedItemAndReleaseCapture();
        SetScrollOffsetDipImmediate(0.0f, false);

        LauncherIconManager::ClearResultCache();
    } else {
        std::wstring effectiveQuery = m_currentQuery;
        if (!imeComp.empty()) {
            std::wstring cleanedComp;
            cleanedComp.reserve(imeComp.size());
            for (wchar_t ch : imeComp) {
                if (ch != L'\'' && ch != L'`' && ch != L' ' && ch != L'\t' && ch != L'\x200B') {
                    cleanedComp.push_back(ch);
                }
            }
            const auto [selStart, selEnd] = m_searchEdit->GetOrderedSelectionRange();
            const size_t safeStart = (std::min)(selStart, effectiveQuery.size());
            const size_t safeEnd = (std::min)(selEnd, effectiveQuery.size());
            effectiveQuery.replace(safeStart, safeEnd - safeStart, cleanedComp);
        }

        if (effectiveQuery.empty()) {
            m_results.clear();
            m_results.shrink_to_fit();
            m_searchEdit->SetPredictionSuffix(L"");
            m_selectedIndex = -1;
            m_hoveredIndex = -1;
            ClearPressedItemAndReleaseCapture();
            SetScrollOffsetDipImmediate(0.0f, false);
            ClearVisibleItemLayouts();
            LauncherIconManager::ClearResultCache();
        } else if (CalculatorEvaluator::IsCalculatorQuery(effectiveQuery)) {
            if (!m_results.empty() && m_results[0].type != AppItemType::Calculator) {
                LauncherIconManager::ClearResultCache();
            }
            m_results.clear();
            m_searchEdit->SetPredictionSuffix(L"");
            m_hoveredIndex = -1;
            ClearPressedItemAndReleaseCapture();
            SetScrollOffsetDipImmediate(0.0f, false);

            if (auto calcRes = CalculatorEvaluator::TryEvaluate(effectiveQuery)) {
                SearchItem calcItem{};
                calcItem.name = std::move(calcRes->formatted_value);
                calcItem.target_exe_path = calcItem.name;
                calcItem.action_path = std::move(calcRes->normalized_expr);
                calcItem.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::Calculator);
                calcItem.type = AppItemType::Calculator;
                m_results.push_back(std::move(calcItem));
                m_selectedIndex = 0;
            } else {
                m_results.shrink_to_fit();
                m_selectedIndex = -1;
            }
            RebuildVisibleItemLayouts();
        } else {
            m_searchManager.Search(effectiveQuery, m_results);
            std::wstring nextPrediction;
            m_hoveredIndex = -1;
            ClearPressedItemAndReleaseCapture();

            if (!m_results.empty()) {
                m_selectedIndex = 0;
                SetScrollOffsetDipImmediate(0.0f, false);

                if (imeComp.empty() && !m_currentQuery.empty()) {
                    const std::wstring& topMatch = m_results[0].name;
                    const int queryLen = static_cast<int>(m_currentQuery.length());

                    if (topMatch.length() > m_currentQuery.length() &&
                        ::CompareStringOrdinal(
                            topMatch.data(),
                            queryLen,
                            m_currentQuery.data(),
                            queryLen,
                            TRUE) == CSTR_EQUAL) {
                        nextPrediction.assign(
                            topMatch.data() + queryLen, topMatch.length() - queryLen);
                    }
                }
            } else {
                m_results.shrink_to_fit();
                m_selectedIndex = -1;
                SetScrollOffsetDipImmediate(0.0f, false);
            }
            m_searchEdit->SetPredictionSuffix(std::move(nextPrediction));
            RebuildVisibleItemLayouts();
        }
    }

    UpdateWindowSize();
    ::InvalidateRect(m_hwnd, nullptr, FALSE);
}

void LauncherFlyoutWindow::UpdateWindowSize() {
    if (!m_hwnd) {
        return;
    }

    MONITORINFO mi{sizeof(mi)};
    bool hasWorkArea = false;
    if (HMONITOR hMon = ::MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
        hMon != nullptr && ::GetMonitorInfoW(hMon, &mi) != FALSE) {
        hasWorkArea = true;
        const int prevWidthDip = m_windowWidthDip;
        const int prevMaxVisible = m_maxVisibleItems;
        UpdateMetricsForWorkArea(mi.rcWork);
        if (prevWidthDip != m_windowWidthDip) {
            UpdateSearchBoxLayout();
        }
        if (prevWidthDip != m_windowWidthDip || prevMaxVisible != m_maxVisibleItems) {
            RebuildVisibleItemLayouts();
        }
    }

    const int width = static_cast<int>(m_windowWidthDip * m_dpiScale);
    int targetHeightDip = kSearchBarHeightDip;

    const int count = static_cast<int>(m_results.size());
    if (count > 0 && HasAnySearchInput()) {
        const int visibleCount = (std::min)(count, m_maxVisibleItems);
        // 80(搜索栏) + 1(分割线) + 16(列表上下边距 4+12) + 72 * visibleCount
        targetHeightDip = 80 + 1 + 16 + (kItemStepDip * visibleCount);
    }

    const int targetHeight = static_cast<int>(targetHeightDip * m_dpiScale);

    RECT rcWindow{};
    ::GetWindowRect(m_hwnd, &rcWindow);
    int targetX = rcWindow.left;
    int targetY = rcWindow.top;
    if (hasWorkArea) {
        const POINT clamped = ClampPositionToWorkArea(
            mi.rcWork, targetX, targetY, width, targetHeight);
        targetX = clamped.x;
        targetY = clamped.y;
    }

    const bool posChanged = (targetX != rcWindow.left || targetY != rcWindow.top);
    const bool sizeChanged =
        ((rcWindow.right - rcWindow.left) != width ||
         (rcWindow.bottom - rcWindow.top) != targetHeight);
    if (posChanged || sizeChanged) {
        ::SetWindowPos(
            m_hwnd,
            nullptr,
            targetX,
            targetY,
            width,
            targetHeight,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

float LauncherFlyoutWindow::GetMaxScrollOffsetDip() const noexcept {
    const int totalCount = static_cast<int>(m_results.size());
    return static_cast<float>((std::max)(0, totalCount - m_maxVisibleItems)) *
           static_cast<float>(kItemStepDip);
}

void LauncherFlyoutWindow::SetScrollOffsetDipImmediate(float newOffsetDip, bool rebuildLayouts) {
    const float clamped = std::clamp(newOffsetDip, 0.0f, GetMaxScrollOffsetDip());
    m_smoothScroll.Cancel(&m_widgetHost, clamped);
    m_scrollOffsetDip = clamped;
    const int nextFirstIdx =
        static_cast<int>(std::floor(m_scrollOffsetDip / static_cast<float>(kItemStepDip)));
    const bool firstIdxChanged = (nextFirstIdx != m_scrollOffset || m_visibleLayoutStartIdx != nextFirstIdx);
    m_scrollOffset = nextFirstIdx;
    if (rebuildLayouts && firstIdxChanged) {
        RebuildVisibleItemLayouts();
    }
}

void LauncherFlyoutWindow::ApplyScrollOffsetDip(float newOffsetDip) {
    const float clamped = std::clamp(newOffsetDip, 0.0f, GetMaxScrollOffsetDip());
    if (std::abs(clamped - m_scrollOffsetDip) <= 0.05f) {
        return;
    }
    m_scrollOffsetDip = clamped;
    const int nextFirstIdx =
        static_cast<int>(std::floor(m_scrollOffsetDip / static_cast<float>(kItemStepDip)));
    if (nextFirstIdx != m_scrollOffset || m_visibleLayoutStartIdx != nextFirstIdx) {
        m_scrollOffset = nextFirstIdx;
        RebuildVisibleItemLayouts();
    }
    if (m_hwnd != nullptr && ::IsWindowVisible(m_hwnd)) {
        POINT ptClient = {0, 0};
        if (::GetCursorPos(&ptClient) && ::ScreenToClient(m_hwnd, &ptClient)) {
            m_hoveredIndex = HitTestItem(ptClient);
        }
        ::InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void LauncherFlyoutWindow::EnsureSelectedVisible() {
    if (m_selectedIndex < 0) {
        return;
    }
    const float itemTopDip = static_cast<float>(m_selectedIndex * kItemStepDip);
    const float itemBottomDip = static_cast<float>((m_selectedIndex + 1) * kItemStepDip);
    const float viewportDip = static_cast<float>(m_maxVisibleItems * kItemStepDip);

    if (itemTopDip < m_scrollOffsetDip) {
        SetScrollOffsetDipImmediate(itemTopDip, true);
    } else if (itemBottomDip > m_scrollOffsetDip + viewportDip) {
        SetScrollOffsetDipImmediate(itemBottomDip - viewportDip, true);
    }
}

int LauncherFlyoutWindow::HitTestItem(POINT ptClient) const {
    if (m_results.empty() || !HasAnySearchInput()) {
        return -1;
    }

    const float s = m_dpiScale;
    const float listStartY = 85.0f * s;
    const float itemLeft = 12.0f * s;
    const float itemRight = (m_windowWidthDip - 12.0f) * s;
    const int visibleCap = (std::min)(static_cast<int>(m_results.size()), m_maxVisibleItems);
    const float listViewportH = visibleCap * kItemStepDip * s;

    if (ptClient.x < itemLeft || ptClient.x > itemRight ||
        ptClient.y < listStartY || ptClient.y >= listStartY + listViewportH) {
        return -1;
    }

    const float contentY = (ptClient.y - listStartY) + m_scrollOffsetDip * s;
    const float stepPx = kItemStepDip * s;
    const int actualIndex = static_cast<int>(contentY / stepPx);
    if (actualIndex < 0 || actualIndex >= static_cast<int>(m_results.size())) {
        return -1;
    }

    const float offsetInSlot = contentY - actualIndex * stepPx;
    if (offsetInSlot < 4.0f * s || offsetInSlot > (kItemStepDip - 4.0f) * s) {
        return -1;
    }

    return actualIndex;
}

bool LauncherFlyoutWindow::HasScrollbar() const noexcept {
    return HasAnySearchInput() &&
           static_cast<int>(m_results.size()) > m_maxVisibleItems;
}

bool LauncherFlyoutWindow::HitTestScrollbarTrack(POINT ptClient) const noexcept {
    if (!HasScrollbar()) {
        return false;
    }
    const float s = m_dpiScale;
    const float trackLeft = (m_windowWidthDip - ui::ScrollbarStyle::kHitTrackWidthDip) * s;
    const float trackRight = m_windowWidthDip * s;
    const float trackTop = 89.0f * s;
    const float trackBottom = trackTop + (m_maxVisibleItems * kItemStepDip - 8.0f) * s;
    return ptClient.x >= trackLeft && ptClient.x <= trackRight &&
           ptClient.y >= trackTop && ptClient.y <= trackBottom;
}

void LauncherFlyoutWindow::LaunchSelectedItem() {
    if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_results.size())) {
        const SearchItem selected = m_results[m_selectedIndex];
        ExecuteItem(selected);
    }
}

void LauncherFlyoutWindow::ExecuteItem(const SearchItem& item) {
    if (item.type == AppItemType::Calculator) {
        const std::wstring_view resultText =
            !item.target_exe_path.empty() ? std::wstring_view(item.target_exe_path)
                                          : std::wstring_view(item.name);
        CopyTextToClipboard(m_hwnd, resultText);
        HideWindow(true);
        return;
    }

    if (item.type == AppItemType::Command) {
        if (item.action_path == L"internal://calculator") {
            if (m_searchEdit) {
                m_searchEdit->CancelActiveImeComposition();
                m_searchEdit->SetText(L"=", false);
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            if (m_hwnd) {
                ::SetFocus(m_hwnd);
            }
            OnSearchTextChanged();
            return;
        }
        if (item.action_path == L"internal://refresh") {
            HideWindow(true);
            m_searchManager.RebuildIndexAsync();
            return;
        }
        if (item.action_path == L"internal://restart") {
            HideWindow(true);
            if (ctx_.eventBus != nullptr) {
                ctx_.eventBus->Publish(events::RequestHostExitEvent{HostExitCode::RestartRequested});
            }
            return;
        }
        if (item.action_path == L"internal://exit") {
            HideWindow(true, true);
            const bool isEn = (I18n::GetLanguage() == Language::EnUS);
            ui::MessageDialogRequest dlg{};
            dlg.tone = ui::MessageDialogTone::Warning;
            dlg.custom_icon = core::FluentIconGlyph::SignOut;
            dlg.title = isEn ? L"Exit LiteShell?" : std::wstring(ZhUiC(L"确认退出 LiteShell？"));
            dlg.message = isEn
                ? L"Exit LiteShell and restore the default Windows desktop and taskbar. Your installation and settings stay intact, with a shortcut on the desktop to switch back."
                : std::wstring(ZhUiC(L"将退出 LiteShell 并恢复 Windows 默认桌面与任务栏，不会卸载程序或清除配置；桌面将保留切回快捷方式。"));
            dlg.buttons = {
                {IDYES, isEn ? L"Exit" : std::wstring(ZhUiC(L"确认退出")), ui::MessageDialogButtonStyle::Secondary},
                {IDCANCEL, isEn ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
            };
            dlg.default_button_id = IDCANCEL;
            dlg.cancel_button_id = IDCANCEL;
            if (ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES && ctx_.eventBus != nullptr) {
                ctx_.eventBus->Publish(events::RequestHostExitEvent{HostExitCode::FallbackToExplorer});
            }
            return;
        }
        if (item.action_path == L"internal://uninstall") {
            const HMONITOR mon =
                (m_hwnd != nullptr) ? ::MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
            HideWindow(true);
            if (ctx_.eventBus != nullptr) {
                events::RequestShellUninstallEvent ev{};
                ev.preferredMonitor = mon;
                ctx_.eventBus->Publish(ev);
            }
            return;
        }
    }

    if (item.type == AppItemType::Settings || item.type == AppItemType::Command) {
        std::wstring base_action = item.action_path;
        std::string anchor_key;
        if (const size_t hash_pos = base_action.find(L'#'); hash_pos != std::wstring::npos) {
            const std::wstring w_anchor = base_action.substr(hash_pos + 1);
            base_action.resize(hash_pos);
            anchor_key.reserve(w_anchor.size());
            for (const wchar_t ch : w_anchor) {
                if (ch >= 0x20 && ch < 0x7F) {
                    anchor_key.push_back(static_cast<char>(ch));
                }
            }
        }

        std::optional<events::SettingsTargetTab> target_tab;
        if (EqualsIgnoreCaseWide(base_action, L"internal://settings") ||
            EqualsIgnoreCaseWide(base_action, L"internal://settings/personalization")) {
            target_tab = events::SettingsTargetTab::Personalization;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/taskbar")) {
            target_tab = events::SettingsTargetTab::TaskbarAndPanels;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/display")) {
            target_tab = events::SettingsTargetTab::Display;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/devices")) {
            target_tab = events::SettingsTargetTab::Devices;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/network")) {
            target_tab = events::SettingsTargetTab::Network;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/time-language")) {
            target_tab = events::SettingsTargetTab::TimeAndLanguage;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/security")) {
            target_tab = events::SettingsTargetTab::Security;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/windows-update")) {
            target_tab = events::SettingsTargetTab::WindowsUpdate;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/about")) {
            target_tab = events::SettingsTargetTab::About;
        } else if (EqualsIgnoreCaseWide(base_action, L"internal://settings/liteshell") ||
                   EqualsIgnoreCaseWide(base_action, L"internal://settings/launcher")) {
            target_tab = events::SettingsTargetTab::LiteShell;
        }

        if (target_tab.has_value()) {
            const HMONITOR mon =
                (m_hwnd != nullptr) ? ::MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
            HideWindow(true);
            if (ctx_.eventBus != nullptr) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = mon;
                ev.settingsTab = *target_tab;
                ev.settingsAnchorKey = std::move(anchor_key);
                ctx_.eventBus->Publish(ev);
            }
            return;
        }
    }

    auto OpenInLiteShellFileManager = [this](const std::wstring& path) {
        const HMONITOR launch_mon = (GetHwnd() != nullptr)
            ? ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST)
            : nullptr;
        HideWindow(true);
        if (ctx_.eventBus != nullptr) {
            events::RequestNavigateAndSelectEvent nav{};
            nav.folderOrVirtualPath = path;
            nav.forceNewWindow = false;
            nav.preferredMonitor = launch_mon;
            ctx_.eventBus->Publish(nav);
        } else {
            os::LaunchRequest req{};
            req.target = path;
            req.kind = os::LaunchTargetKind::FolderPath;
            req.target_monitor = launch_mon;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        }
    };

    if (StartsWithIgnoreCaseWide(item.action_path, L"ms-settings:") ||
        StartsWithIgnoreCaseWide(item.action_path, L"ms-settings-") ||
        StartsWithIgnoreCaseWide(item.action_path, L"ms-availablenetworks:") ||
        StartsWithIgnoreCaseWide(item.target_exe_path, L"ms-settings") ||
        StartsWithIgnoreCaseWide(item.target_exe_path, L"ms-availablenetworks:") ||
        EqualsIgnoreCaseWide(
            item.action_path,
            L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel")) {
        HideWindow(true);
        if (EqualsIgnoreCaseWide(
                item.action_path,
                L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel")) {
            os::ProcessLauncher::OpenUriAsync(L"ms-settings:");
        } else {
            os::ProcessLauncher::OpenUriAsync(
                item.target_exe_path.empty() ? item.action_path : item.target_exe_path);
        }
        return;
    }

    const std::wstring_view action_args_view =
        (item.action_args != nullptr) ? std::wstring_view(item.action_args) : std::wstring_view{};

    if ((EqualsIgnoreCaseWide(item.target_exe_path, L"control.exe") ||
         EqualsIgnoreCaseWide(item.target_exe_path, L"control")) &&
        (EqualsIgnoreCaseWide(action_args_view, L"admintools") ||
         EqualsIgnoreCaseWide(action_args_view, L"/name Microsoft.AdministrativeTools") ||
         EqualsIgnoreCaseWide(action_args_view, L"fonts") ||
         StartsWithIgnoreCaseWide(action_args_view, L"/name Microsoft.Fonts"))) {
        const std::wstring folder_path = TryResolveKnownShellFolderPath(action_args_view);
        OpenInLiteShellFileManager(
            folder_path.empty() ? L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}" : folder_path);
        return;
    }

    const bool is_explorer_exe =
        EqualsIgnoreCaseWide(item.target_exe_path, L"explorer.exe") ||
        EqualsIgnoreCaseWide(item.target_exe_path, L"explorer") ||
        EndsWithIgnoreCaseWide(item.target_exe_path, L"\\explorer.exe") ||
        EndsWithIgnoreCaseWide(item.target_exe_path, L"/explorer.exe") ||
        EqualsIgnoreCaseWide(item.action_path, L"explorer.exe") ||
        EqualsIgnoreCaseWide(item.action_path, L"explorer") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\explorer.exe") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/explorer.exe") ||
        StartsWithIgnoreCaseWide(item.action_path, L"explorer.exe ") ||
        StartsWithIgnoreCaseWide(item.action_path, L"explorer ");

    std::wstring shell_arg;
    if (!action_args_view.empty()) {
        shell_arg = TrimQuotesAndSpaces(action_args_view);
    } else if (StartsWithIgnoreCaseWide(item.action_path, L"explorer.exe ")) {
        shell_arg = TrimQuotesAndSpaces(std::wstring_view(item.action_path).substr(13));
    } else if (StartsWithIgnoreCaseWide(item.action_path, L"explorer ")) {
        shell_arg = TrimQuotesAndSpaces(std::wstring_view(item.action_path).substr(9));
    } else {
        shell_arg = TrimQuotesAndSpaces(item.action_path);
    }

    if (EqualsIgnoreCaseWide(shell_arg, L"shell:MyComputerFolder") ||
        EqualsIgnoreCaseWide(shell_arg, L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") ||
        EqualsIgnoreCaseWide(shell_arg, L"shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") ||
        (is_explorer_exe &&
         (shell_arg.empty() || shell_arg == item.action_path ||
          EqualsIgnoreCaseWide(shell_arg, L"/e") ||
          EqualsIgnoreCaseWide(shell_arg, L"/n") ||
          EqualsIgnoreCaseWide(shell_arg, L","))) ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\File Explorer.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/File Explorer.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\文件资源管理器.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/文件资源管理器.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\檔案總管.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/檔案總管.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\此电脑.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/此电脑.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\本機.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/本機.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\This PC.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/This PC.lnk")) {
        OpenInLiteShellFileManager(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
        return;
    }

    if (EqualsIgnoreCaseWide(shell_arg, L"shell:RecycleBinFolder") ||
        EqualsIgnoreCaseWide(shell_arg, L"::{645FF040-5081-101B-9F08-00AA002F954E}") ||
        EqualsIgnoreCaseWide(shell_arg, L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\Recycle Bin.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/Recycle Bin.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\回收站.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/回收站.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"\\資源回收筒.lnk") ||
        EndsWithIgnoreCaseWide(item.action_path, L"/資源回收筒.lnk")) {
        OpenInLiteShellFileManager(L"::{645FF040-5081-101B-9F08-00AA002F954E}");
        return;
    }

    if (EqualsIgnoreCaseWide(shell_arg, L"shell:NetworkPlacesFolder") ||
        EqualsIgnoreCaseWide(shell_arg, L"shell:::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}") ||
        EqualsIgnoreCaseWide(shell_arg, L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}")) {
        OpenInLiteShellFileManager(L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}");
        return;
    }

    const std::wstring known_folder_path = TryResolveKnownShellFolderPath(shell_arg);
    if (!known_folder_path.empty()) {
        OpenInLiteShellFileManager(known_folder_path);
        return;
    }

    if (is_explorer_exe) {
        if (StartsWithIgnoreCaseWide(shell_arg, L"shell:::{") ||
            shell_arg.starts_with(L"::{")) {
            const HMONITOR launch_mon = (GetHwnd() != nullptr)
                ? ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST)
                : nullptr;
            HideWindow(true, true);
            os::LaunchRequest req{};
            req.target = L"explorer.exe";
            req.arguments = shell_arg;
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = launch_mon;
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        if (!shell_arg.empty() &&
            !StartsWithIgnoreCaseWide(shell_arg, L"shell:")) {
            const DWORD attr = ::GetFileAttributesW(shell_arg.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                OpenInLiteShellFileManager(shell_arg);
                return;
            }
        }
        OpenInLiteShellFileManager(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
        return;
    }

    if (!item.target_exe_path.empty() &&
        !StartsWithIgnoreCaseWide(item.target_exe_path, L"shell:") &&
        !item.target_exe_path.starts_with(L"::{")) {
        const DWORD attr = ::GetFileAttributesW(item.target_exe_path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            OpenInLiteShellFileManager(item.target_exe_path);
            return;
        }
    }

    if (!item.action_path.empty() &&
        !StartsWithIgnoreCaseWide(item.action_path, L"shell:") &&
        !item.action_path.starts_with(L"::{")) {
        const DWORD attr = ::GetFileAttributesW(item.action_path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            OpenInLiteShellFileManager(item.action_path);
            return;
        }
    }

    const SearchItem item_copy = item;
    HideWindow(true, true);
    SearchManager::LaunchItem(item_copy);
}

void LauncherFlyoutWindow::ShowAndFocus(
    HMONITOR target_monitor, std::wstring_view initial_query) {
    if (!m_enabled) {
        return;
    }
    if (!m_hwnd && !Create(::GetModuleHandleW(nullptr))) {
        return;
    }

    struct ScopedShowingGuard {
        bool& flag;
        explicit ScopedShowingGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedShowingGuard() noexcept { flag = false; }
    } showingGuard(m_isShowing);
    m_isDraggingWindow = false;

    const HWND fgBeforeShow = ::GetForegroundWindow();
    if (fgBeforeShow != nullptr && fgBeforeShow != m_hwnd && ::IsWindow(fgBeforeShow) != FALSE) {
        m_previousForegroundHwnd = fgBeforeShow;
    } else if (!::IsWindowVisible(m_hwnd)) {
        m_previousForegroundHwnd = nullptr;
    }

    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{
            events::FlyoutKind::Launcher,
        });
    }

    if (m_searchEdit) {
        m_searchEdit->CancelActiveImeComposition();
        m_searchEdit->SetPredictionSuffix(L"");
        m_searchEdit->SetText(L"", false);
    }
    m_currentQuery.clear();
    m_currentQuery.shrink_to_fit();
    m_results.clear();
    m_results.shrink_to_fit();
    ClearVisibleItemLayouts();
    m_selectedIndex = -1;
    m_hoveredIndex = -1;
    ClearPressedItemAndReleaseCapture();
    SetScrollOffsetDipImmediate(0.0f, false);
    CloseContextMenu();
    LauncherIconManager::ClearResultCache();

    HMONITOR hMonitor = target_monitor;
    if (hMonitor == nullptr) {
        POINT ptCursor = {0, 0};
        ::GetCursorPos(&ptCursor);
        hMonitor = ::MonitorFromPoint(ptCursor, MONITOR_DEFAULTTOPRIMARY);
    }

    MONITORINFO monitorInfo = {sizeof(MONITORINFO)};
    if (::GetMonitorInfoW(hMonitor, &monitorInfo)) {
        UINT dpiX = 96;
        UINT dpiY = 96;
        if (FAILED(::GetDpiForMonitor(hMonitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
            dpiX = ::GetDpiForWindow(m_hwnd);
        }

        if (dpiX != m_currentDpi || !m_itemNameFormat || m_fontLang != I18n::GetLanguage()) {
            m_currentDpi = dpiX;
            UpdateDpiResources();
        }
        UpdateMetricsForWorkArea(monitorInfo.rcWork);
        UpdateSearchBoxLayout();

        const int width = static_cast<int>(m_windowWidthDip * m_dpiScale);
        const int initialHeight = static_cast<int>(kSearchBarHeightDip * m_dpiScale);
        const int maxExpandedHeightDip = 80 + 1 + 16 + (kItemStepDip * m_maxVisibleItems);
        const int maxExpandedHeight = static_cast<int>(maxExpandedHeightDip * m_dpiScale);

        const int screenWidth = monitorInfo.rcWork.right - monitorInfo.rcWork.left;
        const int screenHeight = monitorInfo.rcWork.bottom - monitorInfo.rcWork.top;

        const POINT clampedPos = ClampPositionToWorkArea(
            monitorInfo.rcWork,
            monitorInfo.rcWork.left + (screenWidth - width) / 2,
            monitorInfo.rcWork.top + (screenHeight - maxExpandedHeight) / 2,
            width,
            maxExpandedHeight);

        ::SetWindowPos(
            m_hwnd,
            HWND_TOPMOST,
            clampedPos.x,
            clampedPos.y,
            width,
            initialHeight,
            SWP_NOACTIVATE);
    } else {
        UpdateSearchBoxLayout();
        UpdateWindowSize();
    }

    ::ShowWindow(m_hwnd, SW_SHOW);
    (void)os::Win32Window::ForceActivateWindow(m_hwnd);
    ::SetFocus(m_hwnd);
    if (m_searchEdit) {
        if (!initial_query.empty()) {
            m_searchEdit->SetText(std::wstring(initial_query), false);
            OnSearchTextChanged();
        }
        m_widgetHost.SetFocusedWidget(m_searchEdit.get());
        m_widgetHost.RestartCaretBlinkTimer();
    }

    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
            events::FlyoutKind::Launcher,
            true,
        });
    }

    ::InvalidateRect(m_hwnd, nullptr, FALSE);
}

void LauncherFlyoutWindow::ClearPressedItemAndReleaseCapture() noexcept {
    if (m_pressedIndex >= 0) {
        m_pressedIndex = -1;
        if (!m_isDraggingScrollbar &&
            m_widgetHost.GetCapturedWidget() == nullptr &&
            m_hwnd != nullptr &&
            ::GetCapture() == m_hwnd) {
            ::ReleaseCapture();
        }
    }
}

void LauncherFlyoutWindow::HideWindow(
    bool notify_bus,
    bool preserve_foreground_for_launch,
    bool hide_without_activate,
    bool restore_previous_focus) {
    if (m_isHiding || !m_hwnd || !::IsWindowVisible(m_hwnd)) {
        return;
    }

    struct ScopedHidingGuard {
        bool& flag;
        explicit ScopedHidingGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedHidingGuard() noexcept { flag = false; }
    } hidingGuard(m_isHiding);

    const bool ownedForeground = (::GetForegroundWindow() == m_hwnd);

    m_isDraggingWindow = false;
    CloseContextMenu();

    if (m_searchEdit) {
        m_searchEdit->CancelActiveImeComposition();
    }
    m_smoothScroll.Cancel(&m_widgetHost, 0.0f);
    m_scrollOffsetDip = 0.0f;
    m_scrollOffset = 0;
    m_widgetHost.SetFocusedWidget(nullptr);
    m_widgetHost.SuspendAnimationTimer();

    if (preserve_foreground_for_launch && ownedForeground) {
        // Transfer foreground to LiteShell's own HWND_BOTTOM shell window before hiding so
        // ShowWindow(SW_HIDE) does not trigger ActivateOtherWindow onto an external app.
        const HWND shellWnd = ::GetShellWindow();
        if (shellWnd != nullptr && shellWnd != m_hwnd &&
            ::IsWindow(shellWnd) != FALSE && ::IsWindowVisible(shellWnd) != FALSE) {
            DWORD shellPid = 0;
            (void)::GetWindowThreadProcessId(shellWnd, &shellPid);
            if (shellPid == ::GetCurrentProcessId()) {
                (void)::SetForegroundWindow(shellWnd);
            }
        }
    }

    if (hide_without_activate) {
        // Inside WM_ACTIVATE(WA_INACTIVE), m_hwnd is still pq->spwndActive. Calling
        // ShowWindow(SW_HIDE) would run ActivateOtherWindow() and hijack activation away from
        // the clicked same-thread window (e.g. a secondary monitor's DesktopHostWindow).
        ::SetWindowPos(
            m_hwnd,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE |
                SWP_NOZORDER | SWP_NOOWNERZORDER);
    } else {
        ::ShowWindow(m_hwnd, SW_HIDE);
    }
    if (preserve_foreground_for_launch) {
        (void)::AllowSetForegroundWindow(ASFW_ANY);
    }

    const HWND prevFg = m_previousForegroundHwnd;
    m_previousForegroundHwnd = nullptr;
    if (restore_previous_focus && !hide_without_activate && !preserve_foreground_for_launch &&
        ownedForeground && prevFg != nullptr && prevFg != m_hwnd &&
        ::IsWindow(prevFg) != FALSE && ::IsWindowVisible(prevFg) != FALSE &&
        !::IsIconic(prevFg)) {
        (void)::SetForegroundWindow(prevFg);
    }

    if (m_searchEdit) {
        m_searchEdit->SetPredictionSuffix(L"");
        m_searchEdit->SetText(L"", false);
    }
    m_currentQuery.clear();
    m_currentQuery.shrink_to_fit();
    ClearVisibleItemLayouts();
    m_results.clear();
    m_results.shrink_to_fit();
    m_selectedIndex = -1;
    m_hoveredIndex = -1;
    const bool had_pressed_item = (m_pressedIndex >= 0);
    m_pressedIndex = -1;
    SetScrollOffsetDipImmediate(0.0f, false);
    m_isTrackingMouse = false;
    m_isScrollbarHovered = false;
    if (m_isDraggingScrollbar || had_pressed_item) {
        m_isDraggingScrollbar = false;
        if (::GetCapture() == m_hwnd) {
            ::ReleaseCapture();
        }
    }

    DiscardDeviceResources();
    DiscardDeviceIndependentResources();
    UpdateWindowSize();

    MSG msg{};
    while (::PeekMessageW(&msg, m_hwnd, WM_ICON_LOADED, WM_ICON_LOADED, PM_REMOVE)) {
    }

    winrt::clear_factory_cache();
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (notify_bus && ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
            events::FlyoutKind::Launcher,
            false,
        });
    }
}

LRESULT CALLBACK LauncherFlyoutWindow::WndProc(
    HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    LauncherFlyoutWindow* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<LauncherFlyoutWindow*>(createStruct->lpCreateParams);
        ::SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hWnd;
    } else {
        self = reinterpret_cast<LauncherFlyoutWindow*>(
            ::GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(message, wParam, lParam);
    }
    return ::DefWindowProcW(hWnd, message, wParam, lParam);
}

LRESULT LauncherFlyoutWindow::HandleMessage(
    UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_TIMER || message == WM_SHOWWINDOW || message == WM_WINDOWPOSCHANGED) {
        if (auto res = m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam)) {
            return *res;
        }
    }

    switch (message) {
        case WM_NCCALCSIZE: {
            if (wParam == TRUE) {
                return 0;
            }
            break;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_SETCURSOR: {
            if (reinterpret_cast<HWND>(wParam) == m_hwnd &&
                LOWORD(lParam) == HTCLIENT) {
                if (m_widgetHost.GetCapturedWidget() != nullptr ||
                    m_widgetHost.GetHoveredWidget() != nullptr) {
                    if (auto res = m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam)) {
                        return *res;
                    }
                }
                return TRUE;
            }
            break;
        }

        case WM_SETFOCUS: {
            if (IsVisible() && m_searchEdit) {
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            return 0;
        }

        case WM_KILLFOCUS: {
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(m_hwnd, &ps);
            OnPaint(ps.rcPaint);
            ::EndPaint(m_hwnd, &ps);
            return 0;
        }

        case WM_SIZE: {
            const int32_t width = static_cast<int32_t>(LOWORD(lParam));
            const int32_t height = static_cast<int32_t>(HIWORD(lParam));
            if (m_surface.GetHwnd() != nullptr && !m_surface.IsSuspended() && width > 0 &&
                height > 0) {
                m_surface.Resize(width, height, 96u);
            }
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            return 0;
        }

        case WM_KEYDOWN: {
            if (IsOwnedContextMenuOpen() &&
                ui::PopupMenuWindow::Shared().HandleOwnerWindowKeyboardMessage(
                    message, wParam, lParam)) {
                return 0;
            }
            if (wParam == VK_RETURN) {
                LaunchSelectedItem();
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                HideWindow(true, false, false, true);
                return 0;
            }
            if (wParam == VK_UP) {
                if (!m_results.empty() && m_selectedIndex > 0) {
                    m_selectedIndex--;
                    EnsureSelectedVisible();
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (wParam == VK_DOWN) {
                if (!m_results.empty() &&
                    m_selectedIndex < static_cast<int>(m_results.size()) - 1) {
                    m_selectedIndex++;
                    EnsureSelectedVisible();
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (m_searchEdit && m_widgetHost.GetFocusedWidget() != m_searchEdit.get()) {
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            if (auto res = m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam)) {
                return *res;
            }
            return 0;
        }

        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION: {
            if (IsOwnedContextMenuOpen() &&
                ui::PopupMenuWindow::Shared().HandleOwnerWindowKeyboardMessage(
                    message, wParam, lParam)) {
                return 0;
            }
            if (m_searchEdit && m_widgetHost.GetFocusedWidget() != m_searchEdit.get()) {
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            if (auto res = m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam)) {
                return *res;
            }
            break;
        }

        case WM_SYSCHAR: {
            if (IsOwnedContextMenuOpen() &&
                ui::PopupMenuWindow::Shared().HandleOwnerWindowKeyboardMessage(
                    message, wParam, lParam)) {
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            if (IsOwnedContextMenuOpen() &&
                ui::PopupMenuWindow::Shared().HandleOwnerWindowKeyboardMessage(
                    message, wParam, lParam)) {
                return 0;
            }
            if (wParam == VK_RETURN || wParam == VK_ESCAPE) {
                return 0;
            }
            if (m_searchEdit && m_widgetHost.GetFocusedWidget() != m_searchEdit.get()) {
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            if (auto res = m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam)) {
                return *res;
            }
            return 0;
        }

        case WM_ICON_LOADED: {
            ID2D1DeviceContext* dc = m_surface.GetDeviceContext();
            if (::IsWindowVisible(m_hwnd) && dc != nullptr && HasAnySearchInput()) {
                LauncherIconManager::ProcessPendingIcons(dc, m_hwnd);
            } else {
                LauncherIconManager::CancelPendingTasks();
            }
            return 0;
        }

        case WM_SEARCH_REFRESHED: {
            if (::IsWindowVisible(m_hwnd) && HasAnySearchInput()) {
                OnSearchTextChanged();
            }
            return 0;
        }

        case WM_HOTKEY: {
            if (wParam == 1) {
                if (!m_enabled) {
                    return 0;
                }
                if (::IsWindowVisible(m_hwnd) && ::GetForegroundWindow() == m_hwnd) {
                    HideWindow(true, false, false, true);
                } else {
                    ShowAndFocus();
                }
                return 0;
            }
            break;
        }

        case WM_SINGLE_INSTANCE_WAKEUP: {
            if (::IsWindowVisible(m_hwnd) && ::GetForegroundWindow() == m_hwnd) {
                HideWindow(true, false, false, true);
            } else {
                ShowAndFocus();
            }
            return 0;
        }

        case WM_ENTERSIZEMOVE: {
            m_isDraggingWindow = true;
            return 0;
        }

        case WM_EXITSIZEMOVE: {
            m_isDraggingWindow = false;
            if (::IsWindowVisible(m_hwnd)) {
                const HWND fgHwnd = ::GetForegroundWindow();
                if (fgHwnd != m_hwnd &&
                    (fgHwnd == nullptr || !::IsChild(m_hwnd, fgHwnd))) {
                    HideWindow(true);
                } else {
                    UpdateWindowSize();
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE) {
                if (m_isShowing || m_isHiding || m_isDraggingWindow) {
                    return 0;
                }
                const HWND activatedHwnd = reinterpret_cast<HWND>(lParam);
                const HWND popupHwnd = ui::PopupMenuWindow::Shared().GetHwnd();
                const auto isSelfOrChild = [this, popupHwnd](HWND h) noexcept {
                    return h != nullptr &&
                           (h == m_hwnd || ::IsChild(m_hwnd, h) ||
                            (popupHwnd != nullptr && h == popupHwnd));
                };
                if (activatedHwnd != nullptr) {
                    if (!isSelfOrChild(activatedHwnd)) {
                        HideWindow(true, false, true);
                    }
                } else {
                    const HWND fgHwnd = ::GetForegroundWindow();
                    if (!isSelfOrChild(fgHwnd)) {
                        HideWindow(true, false, true);
                    }
                }
            }
            return 0;
        }

        case WM_SYSCOMMAND: {
            if ((wParam & 0xFFF0) == SC_MINIMIZE) {
                HideWindow(true);
                return 0;
            }
            break;
        }

        case WM_CLOSE: {
            HideWindow(true);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!m_isTrackingMouse) {
                TRACKMOUSEEVENT tme = {sizeof(TRACKMOUSEEVENT), TME_LEAVE, m_hwnd, 0};
                ::TrackMouseEvent(&tme);
                m_isTrackingMouse = true;
            }
            const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};

            if (IsOwnedContextMenuOpen()) {
                ::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
                return 0;
            }

            if (m_widgetHost.GetCapturedWidget() != nullptr) {
                (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
                return 0;
            }

            if (m_isDraggingScrollbar) {
                if (HasScrollbar()) {
                    const float s = m_dpiScale;
                    const int totalCount = static_cast<int>(m_results.size());
                    const float maxScrollDip = GetMaxScrollOffsetDip();
                    const float trackTop = 89.0f * s;
                    const float trackHeight = (m_maxVisibleItems * kItemStepDip - 8.0f) * s;
                    const float minThumb = (std::min)(ui::ScrollbarStyle::kMinThumbLengthDip * s, trackHeight);
                    const float thumbHeight = std::clamp(
                        trackHeight * (static_cast<float>(m_maxVisibleItems) / totalCount),
                        minThumb,
                        trackHeight);
                    const float travel = (std::max)(1.0f, trackHeight - thumbHeight);

                    const float relY = std::clamp(
                        static_cast<float>(pt.y) - m_scrollbarGrabOffsetPx - trackTop,
                        0.0f,
                        travel);
                    const float nextOffsetDip = std::clamp((relY / travel) * maxScrollDip, 0.0f, maxScrollDip);
                    if (std::abs(nextOffsetDip - m_scrollOffsetDip) > 0.05f) {
                        SetScrollOffsetDipImmediate(nextOffsetDip, true);
                        ::InvalidateRect(m_hwnd, nullptr, FALSE);
                    }
                }
                ::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
                return 0;
            }

            const float searchBarH = kSearchBarHeightDip * m_dpiScale;
            const float editLeftPx = 72.0f * m_dpiScale;
            const float editRightPx = (m_windowWidthDip - 20.0f) * m_dpiScale;
            const bool inEditZone =
                (pt.y >= 0 && pt.y < searchBarH && pt.x >= editLeftPx && pt.x < editRightPx);

            if (inEditZone || m_widgetHost.GetHoveredWidget() != nullptr) {
                (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            }

            const bool sbHover = inEditZone ? false : HitTestScrollbarTrack(pt);
            const int itemHover = (inEditZone || sbHover) ? -1 : HitTestItem(pt);
            const bool sbChanged = (sbHover != m_isScrollbarHovered);
            const bool itemChanged = (itemHover != m_hoveredIndex);

            if (sbChanged || itemChanged) {
                m_isScrollbarHovered = sbHover;
                m_hoveredIndex = itemHover;
                const RECT rcList = {
                    0,
                    static_cast<LONG>(searchBarH),
                    static_cast<LONG>(m_windowWidthDip * m_dpiScale),
                    static_cast<LONG>((80 + 1 + 16 + kItemStepDip * m_maxVisibleItems) * m_dpiScale),
                };
                ::InvalidateRect(m_hwnd, &rcList, FALSE);
            }

            if (inEditZone && m_widgetHost.GetHoveredWidget() == m_searchEdit.get()) {
                return 0;
            }
            if (itemHover >= 0) {
                ::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
            } else if (pt.y >= 0 && pt.y < searchBarH && pt.x >= editLeftPx) {
                ::SetCursor(::LoadCursor(nullptr, IDC_IBEAM));
            } else {
                ::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            m_isTrackingMouse = false;
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            if (m_isScrollbarHovered || m_hoveredIndex != -1) {
                m_isScrollbarHovered = false;
                m_hoveredIndex = -1;
                ::InvalidateRect(m_hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};

            if (IsOwnedContextMenuOpen()) {
                CloseContextMenu();
                return 0;
            }

            if (HitTestScrollbarTrack(pt)) {
                const float s = m_dpiScale;
                const int totalCount = static_cast<int>(m_results.size());
                const float maxScrollDip = GetMaxScrollOffsetDip();
                const float trackTop = 89.0f * s;
                const float trackHeight = (m_maxVisibleItems * kItemStepDip - 8.0f) * s;
                const float minThumb = (std::min)(ui::ScrollbarStyle::kMinThumbLengthDip * s, trackHeight);
                const float thumbHeight = std::clamp(
                    trackHeight * (static_cast<float>(m_maxVisibleItems) / totalCount),
                    minThumb,
                    trackHeight);
                const float travel = (std::max)(1.0f, trackHeight - thumbHeight);
                const float scrollRatio = (maxScrollDip > 0.0f)
                    ? std::clamp(m_scrollOffsetDip / maxScrollDip, 0.0f, 1.0f)
                    : 0.0f;
                const float thumbTop = trackTop + travel * scrollRatio;

                m_smoothScroll.Cancel(&m_widgetHost, m_scrollOffsetDip);
                m_isDraggingScrollbar = true;
                m_isScrollbarHovered = true;
                m_hoveredIndex = -1;

                if (pt.y >= thumbTop && pt.y <= thumbTop + thumbHeight) {
                    m_scrollbarGrabOffsetPx = static_cast<float>(pt.y) - thumbTop;
                } else {
                    const float centeredTop = std::clamp(
                        static_cast<float>(pt.y) - thumbHeight * 0.5f - trackTop,
                        0.0f,
                        travel);
                    const float nextOffsetDip = std::clamp(
                        (centeredTop / travel) * maxScrollDip,
                        0.0f,
                        maxScrollDip);
                    SetScrollOffsetDipImmediate(nextOffsetDip, true);
                    const float updatedRatio = (maxScrollDip > 0.0f)
                        ? std::clamp(m_scrollOffsetDip / maxScrollDip, 0.0f, 1.0f)
                        : 0.0f;
                    const float updatedThumbTop = trackTop + travel * updatedRatio;
                    m_scrollbarGrabOffsetPx = static_cast<float>(pt.y) - updatedThumbTop;
                }

                ::SetCapture(m_hwnd);
                ::InvalidateRect(m_hwnd, nullptr, FALSE);
                return 0;
            }

            const float searchBarH = kSearchBarHeightDip * m_dpiScale;
            const float editLeftPx = 72.0f * m_dpiScale;
            const float editRightPx = (m_windowWidthDip - 20.0f) * m_dpiScale;

            // 点击顶部搜索栏左侧图标区域时，允许按住拖拽移动窗口
            if (pt.y < searchBarH && pt.x < editLeftPx) {
                ::ReleaseCapture();
                ::SendMessageW(m_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }

            // 点击输入框区域：交由统一的 InlineEditBox 处理精确字符定位、拖拽选区、双击全选与清空按钮
            if (pt.y < searchBarH && pt.x >= editLeftPx && pt.x < editRightPx) {
                ::SetFocus(m_hwnd);
                (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
                if (m_searchEdit && m_widgetHost.GetFocusedWidget() != m_searchEdit.get()) {
                    m_widgetHost.SetFocusedWidget(m_searchEdit.get());
                }
                return 0;
            }

            // 点击顶部搜索栏最右侧留白区域时，聚焦输入框并将光标移至末尾
            if (pt.y < searchBarH && m_searchEdit) {
                ::SetFocus(m_hwnd);
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
                const size_t endIdx = m_searchEdit->GetText().size();
                m_searchEdit->SetSelection(endIdx, endIdx);
                return 0;
            }

            // 点击列表项：按下时记录并捕获，在 WM_LBUTTONUP 松开于同一项时执行启动，避免隐窗后 MouseUp 穿透到底层窗口
            const int hitIdx = HitTestItem(pt);
            if (hitIdx >= 0) {
                m_selectedIndex = hitIdx;
                m_pressedIndex = hitIdx;
                ::SetCapture(m_hwnd);
                ::InvalidateRect(m_hwnd, nullptr, FALSE);
                return 0;
            }
            m_pressedIndex = -1;

            // 点击窗口其余空白处时保持搜索输入框焦点不丢失
            if (m_searchEdit) {
                ::SetFocus(m_hwnd);
                m_widgetHost.SetFocusedWidget(m_searchEdit.get());
            }
            break;
        }

        case WM_LBUTTONUP: {
            if (m_widgetHost.GetCapturedWidget() != nullptr) {
                (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
                return 0;
            }
            if (m_pressedIndex >= 0) {
                const int pressedIdx = m_pressedIndex;
                m_pressedIndex = -1;
                if (::GetCapture() == m_hwnd) {
                    ::ReleaseCapture();
                }
                const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const int hitIdx = HitTestItem(pt);
                if (hitIdx == pressedIdx && hitIdx >= 0 && hitIdx < static_cast<int>(m_results.size())) {
                    m_selectedIndex = hitIdx;
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                    LaunchSelectedItem();
                } else {
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (m_isDraggingScrollbar) {
                m_isDraggingScrollbar = false;
                if (::GetCapture() == m_hwnd) {
                    ::ReleaseCapture();
                }
                const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                m_isScrollbarHovered = HitTestScrollbarTrack(pt);
                if (m_searchEdit) {
                    ::SetFocus(m_hwnd);
                    m_widgetHost.SetFocusedWidget(m_searchEdit.get());
                }
                ::InvalidateRect(m_hwnd, nullptr, FALSE);
                return 0;
            }
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            break;
        }

        case WM_CAPTURECHANGED: {
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            if (reinterpret_cast<HWND>(lParam) != m_hwnd) {
                m_pressedIndex = -1;
                if (m_isDraggingScrollbar) {
                    m_isDraggingScrollbar = false;
                    m_isScrollbarHovered = false;
                    ::InvalidateRect(m_hwnd, nullptr, FALSE);
                }
            }
            break;
        }

        case WM_RBUTTONUP: {
            const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int hitIdx = HitTestItem(pt);
            if (hitIdx >= 0) {
                m_selectedIndex = hitIdx;
                ShowContextMenu(hitIdx, pt);
                return 0;
            } else if (IsOwnedContextMenuOpen()) {
                CloseContextMenu();
                return 0;
            }
            break;
        }

        case WM_CONTEXTMENU: {
            if (IsOwnedContextMenuOpen() &&
                ui::PopupMenuWindow::Shared().HandleOwnerWindowKeyboardMessage(
                    message, wParam, lParam)) {
                return 0;
            }
            const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (pt.x == -1 && pt.y == -1 && m_selectedIndex >= 0) {
                const float s = m_dpiScale;
                const float itemCenterYDip =
                    85.0f + static_cast<float>(m_selectedIndex * kItemStepDip) - m_scrollOffsetDip + 32.0f;
                const POINT clientPt = {
                    static_cast<LONG>(100.0f * s),
                    static_cast<LONG>(itemCenterYDip * s),
                };
                ShowContextMenu(m_selectedIndex, clientPt);
                return 0;
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            if (IsOwnedContextMenuOpen()) {
                return 0;
            }
            const int totalCount = static_cast<int>(m_results.size());
            if (totalCount > m_maxVisibleItems) {
                const int16_t rawDelta = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                const float wheelDelta = static_cast<float>(rawDelta) / static_cast<float>(WHEEL_DELTA);
                const float maxScrollDip = GetMaxScrollOffsetDip();
                const float notchDistDip = static_cast<float>(kItemStepDip);
                m_smoothScroll.HandleWheel(
                    m_searchRoot.get(),
                    m_scrollOffsetDip,
                    maxScrollDip,
                    wheelDelta,
                    notchDistDip,
                    [this](float newOffsetDip) {
                        ApplyScrollOffsetDip(newOffsetDip);
                    },
                    rawDelta);
            }
            return 0;
        }

        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wParam);
            if (newDpi != m_currentDpi) {
                m_currentDpi = newDpi;
                UpdateDpiResources();
            }
            if (m_isShowing) {
                return 0;
            }
            const RECT* prcNewWindow = reinterpret_cast<const RECT*>(lParam);

            MONITORINFO mi{sizeof(mi)};
            bool hasWorkArea = false;
            if (prcNewWindow != nullptr) {
                if (HMONITOR hMon = ::MonitorFromRect(prcNewWindow, MONITOR_DEFAULTTONEAREST);
                    hMon != nullptr && ::GetMonitorInfoW(hMon, &mi) != FALSE) {
                    hasWorkArea = true;
                    UpdateMetricsForWorkArea(mi.rcWork);
                }
            }

            const int width = static_cast<int>(m_windowWidthDip * m_dpiScale);
            int targetHeightDip = kSearchBarHeightDip;
            const int count = static_cast<int>(m_results.size());
            if (count > 0 && HasAnySearchInput()) {
                const int visibleCount = (std::min)(count, m_maxVisibleItems);
                targetHeightDip = 80 + 1 + 16 + (kItemStepDip * visibleCount);
            }
            const int targetHeight = static_cast<int>(targetHeightDip * m_dpiScale);

            int targetX = (prcNewWindow != nullptr) ? prcNewWindow->left : 0;
            int targetY = (prcNewWindow != nullptr) ? prcNewWindow->top : 0;
            if (hasWorkArea) {
                const POINT clamped = ClampPositionToWorkArea(
                    mi.rcWork, targetX, targetY, width, targetHeight);
                targetX = clamped.x;
                targetY = clamped.y;
            }

            ::SetWindowPos(
                m_hwnd,
                nullptr,
                targetX,
                targetY,
                width,
                targetHeight,
                SWP_NOZORDER | SWP_NOACTIVATE);
            UpdateSearchBoxLayout();
            RebuildVisibleItemLayouts();
            ::InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_SETTINGCHANGE: {
            if (lParam && !IS_INTRESOURCE(lParam) &&
                std::wcsncmp(
                    reinterpret_cast<LPCWSTR>(lParam),
                    L"ImmersiveColorSet",
                    _countof(L"ImmersiveColorSet")) == 0) {
                ApplyBackdrop();
                UpdateTheme();
            }
            break;
        }

        case WM_DESTROY: {
            ::UnregisterHotKey(m_hwnd, 1);
            (void)m_widgetHost.HandleWin32Message(m_hwnd, message, wParam, lParam);
            DiscardDeviceResources();
            DiscardDeviceIndependentResources();
            return 0;
        }
    }

    return ::DefWindowProcW(m_hwnd, message, wParam, lParam);
}

} // namespace liteshell::plugins::launcher
