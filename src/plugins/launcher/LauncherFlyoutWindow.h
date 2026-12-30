#pragma once

#include "common/I18n.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "os/pch.h"
#include "plugins/launcher/LauncherIconManager.h"
#include "plugins/launcher/SearchManager.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/InlineEditBox.h"
#include <atomic>
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef WM_SINGLE_INSTANCE_WAKEUP
#define WM_SINGLE_INSTANCE_WAKEUP (WM_USER + 100)
#endif
#ifndef WM_SEARCH_REFRESHED
#define WM_SEARCH_REFRESHED (WM_USER + 102)
#endif

namespace liteshell::plugins::launcher {

constexpr wchar_t LAUNCHER_WINDOW_CLASS[] = L"LiteLauncher_MainWindow_Class";

class LauncherFlyoutWindow {
public:
    inline static constexpr int kWindowWidthDip = 700;
    inline static constexpr int kSearchBarHeightDip = 80;
    inline static constexpr int kMaxExpandedHeightDip = 457; // 80 + 1 + 16 + 5 * 72
    inline static constexpr int kMaxVisibleItems = 5;
    inline static constexpr int kItemStepDip = 72; // 64 height + 4 top + 4 bottom

    explicit LauncherFlyoutWindow(const ShellHostContext& ctx);
    ~LauncherFlyoutWindow() noexcept;

    LauncherFlyoutWindow(const LauncherFlyoutWindow&) = delete;
    LauncherFlyoutWindow& operator=(const LauncherFlyoutWindow&) = delete;

    bool Initialize();
    void Shutdown() noexcept;

    void ReloadConfig();
    void OnPinnedConfigChanged();
    void OnThemeChanged();
    void OnDeviceLostRecovered();
    void TrimResources() noexcept;

    void ToggleFlyout(HMONITOR target_monitor = nullptr);
    void ShowFlyout(HMONITOR target_monitor = nullptr, std::wstring_view initial_query = {});
    void HideFlyout(bool notify_bus = true);

    void ShowAndFocus(HMONITOR target_monitor = nullptr, std::wstring_view initial_query = {});
    void HideWindow(
        bool notify_bus = true,
        bool preserve_foreground_for_launch = false,
        bool hide_without_activate = false,
        bool restore_previous_focus = false);

    [[nodiscard]] bool IsVisible() const noexcept {
        return m_hwnd != nullptr && ::IsWindowVisible(m_hwnd) != FALSE;
    }

    [[nodiscard]] HWND GetHwnd() const noexcept {
        return m_hwnd;
    }

    [[nodiscard]] SearchManager& GetSearchManager() noexcept {
        return m_searchManager;
    }
    [[nodiscard]] const SearchManager& GetSearchManager() const noexcept {
        return m_searchManager;
    }

private:
    bool Create(HINSTANCE hInstance);

    // 窗口过程
    static LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    // Direct2D / DirectWrite 资源管理
    void CreateDeviceIndependentResources();
    void DiscardDeviceIndependentResources();
    void CreateDeviceResources();
    void DiscardDeviceResources();
    void UpdateDpiResources();
    void RebuildVisibleItemLayouts();
    void ClearVisibleItemLayouts();
    void OnPaint(const RECT& rcPaint);

    // 主题与视觉更新
    void UpdateTheme();
    void ApplyBackdrop();
    void OnLanguageChanged();
    void UpdateWindowSize();
    void UpdateSearchBoxLayout();
    void UpdateMetricsForWorkArea(const RECT& rcWork) noexcept;
    [[nodiscard]] static POINT ClampPositionToWorkArea(
        const RECT& rcWork,
        int x,
        int y,
        int width,
        int height) noexcept;

    // 核心搜索与交互逻辑
    [[nodiscard]] bool HasAnySearchInput() const noexcept;
    void OnSearchTextChanged();
    void EnsureSelectedVisible();
    void LaunchSelectedItem();
    void ExecuteItem(const SearchItem& item);

    // 右键菜单控制
    void ShowContextMenu(int index, POINT ptClient);
    void CloseContextMenu() noexcept;
    void ExecuteContextMenuCommand(int index, UINT cmdId);
    [[nodiscard]] bool IsOwnedContextMenuOpen() const noexcept;

    int HitTestItem(POINT ptClient) const;
    [[nodiscard]] bool HasScrollbar() const noexcept;
    [[nodiscard]] bool HitTestScrollbarTrack(POINT ptClient) const noexcept;
    [[nodiscard]] float GetMaxScrollOffsetDip() const noexcept;
    void SetScrollOffsetDipImmediate(float newOffsetDip, bool rebuildLayouts = true);
    void ApplyScrollOffsetDip(float newOffsetDip);

private:
    ShellHostContext ctx_{};
    SearchManager m_searchManager;
    LauncherIconManager m_iconManager;
    bool m_enabled = true;

    HWND m_hwnd = nullptr;
    ui::WidgetHost m_widgetHost;
    ui::Widget::Ptr m_searchRoot;
    std::shared_ptr<ui::InlineEditBox> m_searchEdit;

    float m_dpiScale = 1.0f;
    UINT m_currentDpi = 0;
    int m_windowWidthDip = 700;
    int m_maxVisibleItems = 5;
    Language m_fontLang = Language::ZhCN;
    bool m_isDarkMode = true;
    bool m_backdropActive = false;

    // 搜索数据与列表状态
    std::wstring m_currentQuery;
    std::vector<SearchItem> m_results;
    void ClearPressedItemAndReleaseCapture() noexcept;

    int m_selectedIndex = -1;
    int m_hoveredIndex = -1;
    int m_pressedIndex = -1;
    int m_scrollOffset = 0; // 滚动偏移项数 (floor(m_scrollOffsetDip / kItemStepDip))
    float m_scrollOffsetDip = 0.0f; // 像素级平滑滚动偏移 (DIP)
    ui::SmoothScrollController m_smoothScroll;
    bool m_isScrollbarHovered = false;
    bool m_isDraggingScrollbar = false;
    float m_scrollbarGrabOffsetPx = 0.0f;
    bool m_isTrackingMouse = false;
    bool m_isShowing = false;
    bool m_isHiding = false;
    bool m_isDraggingWindow = false;
    HWND m_previousForegroundHwnd = nullptr;

    // Direct2D / DirectWrite 核心接口（优先借用 RenderEngine 共享工厂）
    winrt::com_ptr<ID2D1Factory> m_d2dFactory;
    winrt::com_ptr<IDWriteFactory> m_dwriteFactory;

    core::SwapChainSurface m_surface;

    // 画刷缓存
    winrt::com_ptr<ID2D1SolidColorBrush> m_windowBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_windowBorderBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_textPrimaryBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_textSecondaryBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_separatorBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_itemSelectedBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_itemHoverBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_accentBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> m_scrollbarBrush;

    // 列表文本格式 (随 DPI 缩放或唤醒按需重建)
    winrt::com_ptr<IDWriteTextFormat> m_itemNameFormat;
    winrt::com_ptr<IDWriteTextFormat> m_itemPathFormat;
    winrt::com_ptr<IDWriteTextFormat> m_itemGlyphFormat;
    winrt::com_ptr<IDWriteInlineObject> m_pathEllipsis;

    // 可见列表项 (最多 kMaxVisibleItems + 1 项，支持平滑滚动过渡) 的预排版 TextLayout 缓存
    struct VisibleItemLayout {
        winrt::com_ptr<IDWriteTextLayout> nameLayout;
        winrt::com_ptr<IDWriteTextLayout> pathLayout;
    };
    VisibleItemLayout m_visibleLayouts[kMaxVisibleItems + 1];
    int m_visibleLayoutStartIdx = -1;

    struct AliveToken {
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<AliveToken> m_aliveToken;
};

} // namespace liteshell::plugins::launcher
