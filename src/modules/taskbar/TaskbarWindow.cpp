#include "TaskbarWindow.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "os/input/InputHookThread.h"
#include "os/system/GlobalMemoryGuard.h"
#include "os/system/PowerAndSession.h"
#include "os/system/UiAccessClient.h"
#include "ui/controls/TooltipOverlay.h"

namespace liteshell::modules::taskbar {

namespace {

constexpr UINT_PTR kTimerIdFrameTick = 0x3001;
constexpr UINT_PTR kTimerIdCollapseDelay = 0x3002;
constexpr UINT_PTR kTimerIdClockMinuteAlign = 0x3003;
constexpr UINT_PTR kTimerIdImeProbeStage1 = 0x3004;
constexpr UINT_PTR kTimerIdImeProbeStage2 = 0x3005;
constexpr UINT_PTR kTimerIdAutoHideEdgePoll = 0x3006;
constexpr UINT_PTR kTimerIdTrayYieldWatch = 0x3007;
constexpr UINT kImeProbeDelayStage1Ms = 60;
constexpr UINT kImeProbeDelayStage2Ms = 180;
constexpr UINT kAutoHideEdgePollIntervalMs = 65;
constexpr UINT kTrayYieldWatchIntervalMs = 60;
constexpr UINT kFrameTickNormalMs = 16;
constexpr UINT kFrameTickPowerSaverIndeterminateMs = 100;
constexpr uint64_t kTaskbarExpandAnimTag = 0x7A5BB001ULL;

#ifndef MSGFLT_ALLOW
#define MSGFLT_ALLOW 1
#endif

[[nodiscard]] os::TaskbarVisibilityMode ToOsVisibilityMode(
    std::string_view mode_str) noexcept {
    return os::ParseTaskbarVisibilityMode(mode_str);
}

[[nodiscard]] bool IsPointInsideWindow(HWND hwnd, POINT screen_pt) noexcept {
    if (hwnd == nullptr || !::IsWindowVisible(hwnd)) {
        return false;
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc)) {
        return false;
    }
    return ::PtInRect(&rc, screen_pt) != FALSE;
}

} // namespace

// ============================================================================
// TaskbarWindow::TaskbarRootWidget (Custom Root Container)
// ============================================================================

class TaskbarWindow::TaskbarRootWidget : public ui::Widget {
public:
    explicit TaskbarRootWidget(TaskbarWindow* owner) : owner_(owner) {
        SetId("taskbar.root");
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || !owner_) {
            return;
        }

        const RectF local = GetLocalBounds();
        // Crisp 1 physical pixel subtle hairline across the top of the taskbar
        if (auto* border_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            const float px_stroke = 1.0f / ctx.scale_factor;
            const float y_hairline = 0.5f * px_stroke;
            ctx.dc->DrawLine(
                D2D1::Point2F(0.0f, y_hairline),
                D2D1::Point2F(local.Width(), y_hairline),
                border_br,
                px_stroke);
        }

        if (owner_->visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden &&
            !owner_->is_expanded_) {
            owner_->PaintHalfHiddenCollapsedContent(ctx, local.Size());
        } else if (!owner_->status_area_widget_) {
            owner_->PaintBuiltInStatusFallback(ctx, local.Size());
        }
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }

        const RectF local = GetLocalBounds();
        if (owner_->visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden &&
            !owner_->is_expanded_) {
            const float center_x = local.Width() * 0.5f;
            const RectF pill_hit_rc = RectF::FromXYWH(
                center_x - 36.0f, 0.0f, 72.0f, local.Height());
            const bool on_pill = pill_hit_rc.Contains(event.local_pos_dip);
            if (on_pill != owner_->pill_handle_hovered_) {
                owner_->pill_handle_hovered_ = on_pill;
                owner_->pill_handle_width_dip_ =
                    on_pill ? kPillHandleWidthHoverDip : kPillHandleWidthNormalDip;
                InvalidateLocalRect(pill_hit_rc);
            }
            // Hovering the half-hidden bar wakes the full taskbar overlay
            owner_->ExpandTaskbarOverlay();
            event.handled = true;
            return;
        }
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (owner_->pill_handle_hovered_ || owner_->show_desktop_slice_hovered_) {
            const bool was_pill = owner_->pill_handle_hovered_;
            owner_->pill_handle_hovered_ = false;
            owner_->pill_handle_width_dip_ = kPillHandleWidthNormalDip;
            owner_->show_desktop_slice_hovered_ = false;
            if (was_pill) {
                const RectF local = GetLocalBounds();
                const float center_x = local.Width() * 0.5f;
                InvalidateLocalRect(RectF::FromXYWH(center_x - 36.0f, 0.0f, 72.0f, local.Height()));
            } else {
                Invalidate();
            }
        }
        event.handled = true;
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (owner_->non_tray_interaction_cb_) {
            owner_->non_tray_interaction_cb_();
        }
        if (owner_->ctx_.eventBus) {
            owner_->ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
        }
        if (owner_->visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden &&
            !owner_->is_expanded_) {
            owner_->pill_handle_pressed_ = true;
            owner_->ExpandTaskbarOverlay();
            event.handled = true;
            return;
        }
        if (event.button == ui::MouseButton::Right) {
            right_pressed_ = true;
            CaptureMouse();
        }
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        owner_->pill_handle_pressed_ = false;

        if (event.button == ui::MouseButton::Right) {
            const bool was_right_pressed = right_pressed_;
            right_pressed_ = false;
            if (!was_right_pressed) {
                return;
            }
            ReleaseMouseCapture();
            if (!ContainsLocalPoint(event.local_pos_dip)) {
                event.handled = true;
                return;
            }
            if (owner_->ctx_.eventBus) {
                owner_->ctx_.eventBus->Publish(
                    events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
            }
            POINT cursor_pt{};
            ::GetCursorPos(&cursor_pt);
            if (owner_->blank_context_menu_cb_) {
                owner_->blank_context_menu_cb_(
                    owner_->monitor_info_.handle,
                    PointI{cursor_pt.x, cursor_pt.y});
            }
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        right_pressed_ = false;
    }

    [[nodiscard]] std::wstring GetTooltipTextAt(PointF /*local_pos_dip*/) const override {
        return {};
    }

private:
    TaskbarWindow* owner_ = nullptr;
    bool right_pressed_ = false;
};

// ============================================================================
// TaskbarWindow::TaskbarDropTarget (OLE Drag-Hover 400ms / 500ms & Drop to Pin)
// ============================================================================

class TaskbarWindow::TaskbarDropTarget final : public IDropTarget {
public:
    explicit TaskbarDropTarget(TaskbarWindow* owner) noexcept : owner_(owner) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(
        IDataObject* data_obj,
        DWORD /*key_state*/,
        POINTL pt,
        DWORD* effect) noexcept override {
        has_hdrop_ = HasHDropFormat(data_obj);
        if (owner_) {
            owner_->HandleOleDragEnterOrOver(pt);
        }
        if (effect) {
            const DWORD allowed = *effect;
            DWORD chosen = DROPEFFECT_NONE;
            if (has_hdrop_) {
                if (allowed & DROPEFFECT_LINK) chosen = DROPEFFECT_LINK;
                else if (allowed & DROPEFFECT_COPY) chosen = DROPEFFECT_COPY;
                else if (allowed & DROPEFFECT_MOVE) chosen = DROPEFFECT_MOVE;
            }
            *effect = chosen;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(
        DWORD /*key_state*/,
        POINTL pt,
        DWORD* effect) noexcept override {
        if (owner_) {
            owner_->HandleOleDragEnterOrOver(pt);
        }
        if (effect) {
            const DWORD allowed = *effect;
            DWORD chosen = DROPEFFECT_NONE;
            if (has_hdrop_) {
                if (allowed & DROPEFFECT_LINK) chosen = DROPEFFECT_LINK;
                else if (allowed & DROPEFFECT_COPY) chosen = DROPEFFECT_COPY;
                else if (allowed & DROPEFFECT_MOVE) chosen = DROPEFFECT_MOVE;
            }
            *effect = chosen;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() noexcept override {
        has_hdrop_ = false;
        if (owner_) {
            owner_->HandleOleDragLeave();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(
        IDataObject* data_obj,
        DWORD /*key_state*/,
        POINTL pt,
        DWORD* effect) noexcept override {
        std::vector<std::wstring> files = ExtractHDropFiles(data_obj);
        has_hdrop_ = false;
        if (owner_) {
            owner_->HandleOleDropFiles(files, pt);
            owner_->HandleOleDragLeave();
        }
        if (effect) {
            const DWORD allowed = *effect;
            DWORD chosen = DROPEFFECT_NONE;
            if (!files.empty()) {
                if (allowed & DROPEFFECT_LINK) chosen = DROPEFFECT_LINK;
                else if (allowed & DROPEFFECT_COPY) chosen = DROPEFFECT_COPY;
                else if (allowed & DROPEFFECT_MOVE) chosen = DROPEFFECT_MOVE;
            }
            *effect = chosen;
        }
        return S_OK;
    }

    void DetachOwner() noexcept { owner_ = nullptr; }

private:
    [[nodiscard]] static bool HasHDropFormat(IDataObject* data_obj) noexcept {
        if (!data_obj) {
            return false;
        }
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return SUCCEEDED(data_obj->QueryGetData(&fmt));
    }

    [[nodiscard]] static std::vector<std::wstring> ExtractHDropFiles(IDataObject* data_obj) {
        std::vector<std::wstring> result;
        if (!data_obj) {
            return result;
        }
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (FAILED(data_obj->GetData(&fmt, &stg))) {
            return result;
        }
        if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
            HDROP hdrop = static_cast<HDROP>(::GlobalLock(stg.hGlobal));
            if (hdrop != nullptr) {
                const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
                result.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    const UINT len = ::DragQueryFileW(hdrop, i, nullptr, 0);
                    if (len > 0) {
                        std::wstring path(len, L'\0');
                        ::DragQueryFileW(hdrop, i, path.data(), len + 1);
                        result.push_back(std::move(path));
                    }
                }
                ::GlobalUnlock(stg.hGlobal);
            }
        }
        ::ReleaseStgMedium(&stg);
        return result;
    }

    ULONG ref_count_ = 1;
    TaskbarWindow* owner_ = nullptr;
    bool has_hdrop_ = false;
};

// ============================================================================
// TaskbarWindow::HalfHiddenStripWindow (Display-Only Collapsed Status Strip)
// Keeps Shell_TrayWnd hidden while HalfHidden is collapsed so foreign WS_CHILD
// taskbar embeds (e.g. BatteryHub) are never visible or fighting expand/collapse.
// ============================================================================

class TaskbarWindow::HalfHiddenStripWindow final : public os::Win32Window {
public:
    static constexpr const wchar_t* kWindowClass = kHalfHiddenStripWindowClass;

    explicit HalfHiddenStripWindow(TaskbarWindow* owner) noexcept : owner_(owner) {}
    ~HalfHiddenStripWindow() noexcept override { Shutdown(); }

    bool Initialize(const ShellHostContext& ctx, const RectI& bounds_px, uint32_t dpi) {
        ctx_ = ctx;
        os::WindowCreateParams params{};
        params.class_name = kWindowClass;
        params.window_name = L"LiteShell HalfHidden Strip";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        params.bounds = bounds_px;
        params.accept_drop_files = true;

        if (!Create(params)) {
            return false;
        }

        surface_.SetDirtyRectEnabled(false);
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, bounds_px.Width()),
                (std::max)(1, bounds_px.Height()),
                dpi)) {
            Destroy();
            return false;
        }

        ApplyMaterial();

        ole_drop_target_.Attach(new (std::nothrow) TaskbarDropTarget(owner_));
        if (ole_drop_target_) {
            (void)::RegisterDragDrop(GetHwnd(), ole_drop_target_.Get());
        }
        return true;
    }

    void Shutdown() noexcept {
        if (IsValid()) {
            ::RevokeDragDrop(GetHwnd());
        }
        if (ole_drop_target_) {
            static_cast<TaskbarDropTarget*>(ole_drop_target_.Get())->DetachOwner();
            ole_drop_target_.Reset();
        }
        surface_.Shutdown();
        Destroy();
    }

    void ApplyMaterial() {
        if (!IsValid()) {
            return;
        }
        if (ctx_.themeManager) {
            backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
                GetHwnd(),
                core::ShellSurfaceKind::Taskbar,
                false);
        } else {
            backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
            SetCornerPreference(os::WindowCornerMode::DoNotRound);
        }
    }

    [[nodiscard]] bool IsBackdropActive() const noexcept { return backdrop_active_; }
    [[nodiscard]] core::SwapChainSurface& Surface() noexcept { return surface_; }
    [[nodiscard]] const core::SwapChainSurface& Surface() const noexcept { return surface_; }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        if (msg == WM_ERASEBKGND) {
            return 1;
        }
        if (msg == WM_MOUSEMOVE ||
            msg == WM_LBUTTONDOWN ||
            msg == WM_RBUTTONDOWN ||
            msg == WM_MBUTTONDOWN) {
            if (owner_) {
                owner_->OnHalfHiddenStripWake();
            }
            return 0;
        }
        if (msg == WM_POINTERDOWN || msg == WM_POINTERUPDATE || msg == WM_POINTERUP) {
            const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
            POINTER_INFO pi{};
            if (::GetPointerInfo(pointer_id, &pi) && pi.pointerType == PT_TOUCH) {
                if (owner_) {
                    owner_->OnHalfHiddenStripWake();
                }
                return 0;
            }
        }
        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) override {
        // Do NOT let Win32Window::OnDpiChanged apply Windows' linearly scaled suggested_rect:
        // TaskbarWindow strictly owns exact monitor-edge bounds and swapchain resizing.
        if (owner_) {
            owner_->OnHalfHiddenStripDpiChanged(new_dpi);
        }
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        if (owner_) {
            owner_->PaintHalfHiddenStripFrame();
        }
        ::EndPaint(GetHwnd(), &ps);
    }

private:
    TaskbarWindow* owner_ = nullptr;
    ShellHostContext ctx_{};
    core::SwapChainSurface surface_;
    Microsoft::WRL::ComPtr<IDropTarget> ole_drop_target_;
    bool backdrop_active_ = false;
};

// ============================================================================
// TaskbarWindow Implementation
// ============================================================================

TaskbarWindow::TaskbarWindow() = default;

TaskbarWindow::~TaskbarWindow() noexcept {
    Shutdown();
}

bool TaskbarWindow::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker,
    const os::MonitorInfo& monitor_info,
    const core::TaskbarConfig& config,
    ExternalMessageHandler primary_msg_handler) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    monitor_info_ = monitor_info;
    primary_msg_handler_ = std::move(primary_msg_handler);

    visibility_mode_ = ToOsVisibilityMode(config.visibility_mode);
    center_aligned_ = (config.alignment != "left");
    show_task_view_button_ = config.show_task_view_button;
    show_clock_seconds_ = config.show_clock_seconds;
    clock_date_format_ = config.clock_date_format;
    clock_date_pad_zero_ = config.clock_date_pad_zero;
    filter_current_monitor_only_ = (config.multi_monitor_filter == "current_monitor_only");
    full_height_dip_ = static_cast<float>((std::max)(36, config.height_dip));
    half_height_dip_ = static_cast<float>((std::max)(20, config.half_hidden_height_dip));
    auto_hide_delay_ms_ = (std::max)(100u, config.auto_hide_delay_ms);

    os::WindowCreateParams create_params{};
    if (monitor_info_.is_primary) {
        create_params.class_name = kSystemTrayWindowClass;
        create_params.window_name = L"LiteShell Taskbar";
    } else {
        create_params.class_name = kSecondaryTaskbarWindowClass;
        create_params.window_name = L"LiteShell Secondary Taskbar";
    }

    // Enforce WS_EX_NOACTIVATE so clicking IME/volume/tray never steals focus!
    create_params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    create_params.ex_style =
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    create_params.bounds = monitor_info_.taskbar_full_rect;
    create_params.accept_drop_files = true;

    if (!Create(create_params)) {
        return false;
    }

    if (monitor_info_.is_primary) {
        ConfigureUipiMessageFilters();
    }

    const SizeI initial_size_px = GetClientSizePx();
    surface_.SetDirtyRectEnabled(true);
    if (!surface_.Initialize(
            ctx_.renderEngine,
            GetHwnd(),
            (std::max)(1, initial_size_px.width),
            (std::max)(1, initial_size_px.height),
            monitor_info_.dpi)) {
        Destroy();
        return false;
    }

    widget_host_.SetInternalTooltipEnabled(false);
    widget_host_.SetExternalFrameDriver(true);
    widget_host_.BindWindowAndSurface(
        GetHwnd(),
        &surface_,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    widget_host_.SetDpi(monitor_info_.dpi);
    widget_host_.SetInvalidateCallback([this](const RectF&) {
        StartOrStopFrameTimer();
        if (IsUsingHalfHiddenStrip() && half_strip_ && half_strip_->IsValid()) {
            ::InvalidateRect(half_strip_->GetHwnd(), nullptr, FALSE);
        } else {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });

    root_widget_ = std::make_shared<TaskbarRootWidget>(this);
    app_strip_ = std::make_shared<AppButtonsStripView>();
    app_strip_->Initialize(ctx_, window_tracker_, monitor_info_.handle, monitor_info_.is_primary);
    app_strip_->SetCenterAligned(center_aligned_);
    app_strip_->SetShowTaskViewButton(show_task_view_button_);
    root_widget_->AddChild(app_strip_);

    status_strip_ = std::make_shared<StatusAreaStripView>();
    status_strip_->Initialize(
        ctx_,
        window_tracker_,
        GetHwnd(),
        monitor_info_.handle,
        monitor_info_.is_primary);
    status_strip_->SetClockDisplayOptions(
        show_clock_seconds_,
        clock_date_format_,
        clock_date_pad_zero_,
        false);
    status_strip_->SetPreferredWidthChangedCallback([this]() {
        if (IsValid() && !is_fullscreen_retreated_) {
            UpdateWindowBoundsForState(false);
            PaintTaskbarFrame();
        }
    });
    status_area_widget_ = status_strip_;
    root_widget_->AddChild(status_area_widget_);

    widget_host_.SetRootWidget(root_widget_);

    // Register OLE IDropTarget for 400ms Start Menu wake & 500ms App Window restore
    auto* raw_drop_target = new TaskbarDropTarget(this);
    ole_drop_target_.Attach(raw_drop_target);
    ::RegisterDragDrop(GetHwnd(), ole_drop_target_.Get());

    // Subscribe to per-session display power state (works on both local Console and RDP /
    // Hyper-V Enhanced Session, unlike GUID_CONSOLE_DISPLAY_STATE which reports 0 on remote sessions).
    // OS Energy Saver / Power Saving / Battery % / AC-DC notifications are centrally owned by
    // ThemeManager & ShellHostApp and fanned out via SystemStatusChangedEvent in deterministic order.
    power_notify_handle_ = ::RegisterPowerSettingNotification(
        GetHwnd(),
        &GUID_SESSION_DISPLAY_STATUS,
        DEVICE_NOTIFY_WINDOW_HANDLE);

    if (monitor_info_.is_primary && ctx_.inputHook) {
        ctx_.inputHook->SetImeToggleObserverWindow(
            GetHwnd(),
            os::InputHookThread::kDefaultImeToggleCandidateMessage);
    }

    is_mouse_inside_ = IsCursorPhysicallyInsideTaskbar();
    is_expanded_ =
        (visibility_mode_ == os::TaskbarVisibilityMode::AlwaysVisible) || ShouldPinOpen();

    ApplyThemeAndMaterial();
    RefreshAppGroups();
    EvaluatePinOpenStateMachine();
    UpdateWindowBoundsForState(false);

    if (!IsUsingHalfHiddenStrip()) {
        Show(SW_SHOWNOACTIVATE);
    }
    ArmMinuteAlignedClockTimer();
    PaintTaskbarFrame();
    return true;
}

void TaskbarWindow::Shutdown() noexcept {
    uia_provider_.Shutdown();
    DestroyHalfHiddenStrip();

    primary_msg_handler_ = nullptr;
    blank_context_menu_cb_ = nullptr;
    geometry_changed_cb_ = nullptr;
    hover_tooltip_cb_ = nullptr;
    tray_popup_active_query_cb_ = nullptr;
    tray_yield_tick_cb_ = nullptr;
    non_tray_interaction_cb_ = nullptr;

    if (ctx_.inputHook && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearImeToggleObserverWindow(GetHwnd());
    }

    if (power_notify_handle_ != nullptr) {
        ::UnregisterPowerSettingNotification(power_notify_handle_);
        power_notify_handle_ = nullptr;
    }

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdFrameTick);
        ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
        ::KillTimer(GetHwnd(), kTimerIdClockMinuteAlign);
        ::KillTimer(GetHwnd(), kTimerIdImeProbeStage1);
        ::KillTimer(GetHwnd(), kTimerIdImeProbeStage2);
        ::KillTimer(GetHwnd(), kTimerIdAutoHideEdgePoll);
        ::KillTimer(GetHwnd(), kTimerIdTrayYieldWatch);
        ::RevokeDragDrop(GetHwnd());
    }
    frame_timer_running_ = false;
    frame_timer_interval_ms_ = 0u;
    edge_poll_timer_running_ = false;
    tray_z_order_yielded_ = false;
    tray_yield_timer_running_ = false;

    if (ole_drop_target_) {
        static_cast<TaskbarDropTarget*>(ole_drop_target_.Get())->DetachOwner();
        ole_drop_target_.Reset();
    }

    widget_host_.SetRootWidget(nullptr);
    app_strip_.reset();
    status_strip_.reset();
    status_area_widget_.reset();
    root_widget_.reset();
    surface_.Shutdown();

    Destroy();
}

void TaskbarWindow::ConfigureUipiMessageFilters() noexcept {
    const HWND hwnd = GetHwnd();
    if (!hwnd) {
        return;
    }

    // Explicitly allow cross-privilege UIPI messages on Shell_TrayWnd,
    // including Win10/11 ExplorerFrame.dll TaskbandHWND messages (WM_USER+64..87 / 0x0440..0x0457).
    ::ChangeWindowMessageFilterEx(hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ::ChangeWindowMessageFilterEx(hwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ::ChangeWindowMessageFilterEx(hwnd, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
    for (UINT taskband_msg = WM_USER + 64; taskband_msg <= WM_USER + 87; ++taskband_msg) {
        ::ChangeWindowMessageFilterEx(hwnd, taskband_msg, MSGFLT_ALLOW, nullptr);
    }

    const UINT tb_created_msg = ::RegisterWindowMessageW(L"TaskbarCreated");
    const UINT tb_btn_created_msg = ::RegisterWindowMessageW(L"TaskbarButtonCreated");
    const UINT shellhook_msg = ::RegisterWindowMessageW(L"SHELLHOOK");

    if (tb_created_msg != 0) {
        ::ChangeWindowMessageFilterEx(hwnd, tb_created_msg, MSGFLT_ALLOW, nullptr);
    }
    if (tb_btn_created_msg != 0) {
        ::ChangeWindowMessageFilterEx(hwnd, tb_btn_created_msg, MSGFLT_ALLOW, nullptr);
    }
    if (shellhook_msg != 0) {
        ::ChangeWindowMessageFilterEx(hwnd, shellhook_msg, MSGFLT_ALLOW, nullptr);
    }
}

// ============================================================================
// Geometry, Config & Theme Updates
// ============================================================================

void TaskbarWindow::UpdateMonitorGeometry(const os::MonitorInfo& monitor_info) {
    const bool was_primary = monitor_info_.is_primary;
    monitor_info_ = monitor_info;
    if (GetHwnd() != nullptr && was_primary != monitor_info_.is_primary) {
        if (ctx_.inputHook) {
            if (monitor_info_.is_primary) {
                ctx_.inputHook->SetImeToggleObserverWindow(
                    GetHwnd(),
                    os::InputHookThread::kDefaultImeToggleCandidateMessage);
            } else {
                ctx_.inputHook->ClearImeToggleObserverWindow(GetHwnd());
            }
        }
    }
    if (app_strip_) {
        app_strip_->SetMonitor(monitor_info_.handle, monitor_info_.is_primary);
    }
    if (status_strip_) {
        status_strip_->SetMonitor(monitor_info_.handle, monitor_info_.is_primary);
    }
    widget_host_.SetDpi(monitor_info_.dpi);
    UpdateWindowBoundsForState(false);
    RefreshAppGroups();
}

void TaskbarWindow::ApplyTaskbarConfig(const core::TaskbarConfig& config) {
    const os::TaskbarVisibilityMode prev_mode = visibility_mode_;
    visibility_mode_ = ToOsVisibilityMode(config.visibility_mode);
    center_aligned_ = (config.alignment != "left");
    show_task_view_button_ = config.show_task_view_button;
    show_clock_seconds_ = config.show_clock_seconds;
    clock_date_format_ = config.clock_date_format;
    clock_date_pad_zero_ = config.clock_date_pad_zero;
    filter_current_monitor_only_ = (config.multi_monitor_filter == "current_monitor_only");
    full_height_dip_ = static_cast<float>((std::max)(36, config.height_dip));
    half_height_dip_ = static_cast<float>((std::max)(20, config.half_hidden_height_dip));
    auto_hide_delay_ms_ = (std::max)(100u, config.auto_hide_delay_ms);

    if (app_strip_) {
        app_strip_->SetCenterAligned(center_aligned_);
        app_strip_->SetShowTaskViewButton(show_task_view_button_);
    }
    if (status_strip_) {
        status_strip_->SetClockDisplayOptions(
        show_clock_seconds_,
        clock_date_format_,
        clock_date_pad_zero_,
        false);
        (void)status_strip_->RefreshClockText(false);
        (void)status_strip_->RefreshImeState(false);
    }

    is_mouse_inside_ = IsCursorPhysicallyInsideTaskbar();
    if (prev_mode != visibility_mode_) {
        if (is_collapse_timer_armed_ && IsValid()) {
            ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
            is_collapse_timer_armed_ = false;
        }
        is_expanded_ =
            (visibility_mode_ == os::TaskbarVisibilityMode::AlwaysVisible) || ShouldPinOpen();
        if (!is_expanded_) {
            pill_handle_hovered_ = false;
            pill_handle_pressed_ = false;
            pill_handle_width_dip_ = kPillHandleWidthNormalDip;
        }
    }

    RefreshAppGroups();
    EvaluatePinOpenStateMachine();
    UpdateWindowBoundsForState(false);
    ArmMinuteAlignedClockTimer();
    PaintTaskbarFrame();
}

void TaskbarWindow::SyncBackdropMaterialForCollapseState() {
    if (!IsValid()) {
        return;
    }

    const bool suppress_backdrop =
        (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide && !is_expanded_);
    if (suppress_backdrop == backdrop_suppressed_for_autohide_) {
        return;
    }
    backdrop_suppressed_for_autohide_ = suppress_backdrop;

    if (suppress_backdrop) {
        backdrop_active_ = false;
        ApplyBackdropMaterial(os::WindowBackdropMode::Opaque);
        SetCornerPreference(os::WindowCornerMode::DoNotRound);
    } else if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Taskbar,
            false /* Docked bottom edge: do not round outer window corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::DoNotRound);
    }
}

void TaskbarWindow::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    backdrop_suppressed_for_autohide_ = false;
    if (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide && !is_expanded_) {
        SyncBackdropMaterialForCollapseState();
    } else if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Taskbar,
            false /* Docked bottom edge: do not round outer window corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::DoNotRound);
    }

    if (status_strip_ && status_strip_->RefreshClockMetrics(false)) {
        (void)SyncHorizontalStripBudgets();
    }
    if (half_strip_ && half_strip_->IsValid()) {
        half_strip_->ApplyMaterial();
    }
    widget_host_.InvalidateAll();
    StartOrStopFrameTimer();
    PaintTaskbarFrame();
}

void TaskbarWindow::OnDeviceLostRecovered() {
    bool recovered = false;
    if (surface_.RecreateSurfaceResources()) {
        recovered = true;
    }
    if (half_strip_ && half_strip_->IsValid() &&
        half_strip_->Surface().RecreateSurfaceResources()) {
        recovered = true;
    }
    if (recovered) {
        widget_host_.InvalidateAll();
        PaintTaskbarFrame();
    }
}

void TaskbarWindow::RefreshAppGroups() {
    if (!window_tracker_ || !app_strip_) {
        return;
    }

    auto groups = window_tracker_->GetGroupsForMonitor(
        monitor_info_.handle,
        monitor_info_.is_primary,
        filter_current_monitor_only_);
    app_strip_->UpdateGroups(std::move(groups));
    (void)SyncHorizontalStripBudgets();

    EvaluatePinOpenStateMachine();
    StartOrStopFrameTimer();
    if (!IsUsingHalfHiddenStrip() && surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::AttachStatusAreaWidget(const ui::Widget::Ptr& status_widget) {
    if (status_area_widget_ && root_widget_) {
        root_widget_->RemoveChild(status_area_widget_);
    }
    status_area_widget_ = status_widget;
    status_strip_ = std::dynamic_pointer_cast<StatusAreaStripView>(status_widget);
    if (status_strip_) {
        status_strip_->SetPreferredWidthChangedCallback([this]() {
            if (IsValid() && !is_fullscreen_retreated_) {
                UpdateWindowBoundsForState(false);
                PaintTaskbarFrame();
            }
        });
    }
    if (status_area_widget_ && root_widget_) {
        root_widget_->AddChild(status_area_widget_);
    }
    UpdateWindowBoundsForState(false);
    PaintTaskbarFrame();
}

bool TaskbarWindow::IsPerSecondClockActive() const noexcept {
    if (!show_clock_seconds_ || is_fullscreen_retreated_ || is_display_off_) {
        return false;
    }
    if (!is_expanded_ &&
        (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide ||
         visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden)) {
        return false;
    }
    return true;
}

void TaskbarWindow::ArmMinuteAlignedClockTimer() noexcept {
    if (!IsValid() || is_fullscreen_retreated_ || is_display_off_) {
        return;
    }
    const uint32_t delay_ms =
        StatusAreaStripView::ComputeMsUntilNextClockTick(IsPerSecondClockActive());
    ::SetTimer(GetHwnd(), kTimerIdClockMinuteAlign, delay_ms, nullptr);
}

void TaskbarWindow::ScheduleDebouncedImeProbes() noexcept {
    if (!IsValid() || !monitor_info_.is_primary || is_display_off_) {
        return;
    }
    if (is_fullscreen_retreated_ &&
        !(active_secondary_query_cb_ && active_secondary_query_cb_())) {
        return;
    }
    // Two-stage one-shot confirmation (60ms fast response + 180ms laggy-app confirmation);
    // each timer kills itself immediately on fire so idle overhead remains strictly zero.
    ::SetTimer(GetHwnd(), kTimerIdImeProbeStage1, kImeProbeDelayStage1Ms, nullptr);
    ::SetTimer(GetHwnd(), kTimerIdImeProbeStage2, kImeProbeDelayStage2Ms, nullptr);
}

void TaskbarWindow::SetAssociatedFlyoutHovered(bool hovered) {
    const bool changed = (is_associated_flyout_hovered_ != hovered);
    is_associated_flyout_hovered_ = hovered;
    if (changed || !hovered) {
        EvaluatePinOpenStateMachine();
    }
}

void TaskbarWindow::SetTrayDragActive(bool active) {
    if (is_tray_dragging_ == active) {
        return;
    }
    is_tray_dragging_ = active;
    if (active && hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }
    EvaluatePinOpenStateMachine();
}

void TaskbarWindow::SetHoverTooltipCallback(HoverTooltipCallback cb) {
    hover_tooltip_cb_ = cb;
    if (app_strip_) {
        app_strip_->SetHoverTooltipCallback(cb);
    }
    if (status_strip_) {
        status_strip_->SetHoverTooltipCallback(cb);
    }
}

int32_t TaskbarWindow::GetExpandedTopScreenY() const noexcept {
    const int32_t full_h_px =
        (std::max)(1, DipToPhysical(full_height_dip_, monitor_info_.dpi));
    return monitor_info_.monitor_rect.bottom - full_h_px;
}

float TaskbarWindow::ComputeStatusMaxWidthBudgetDip(float taskbar_width_dip) const noexcept {
    if (!monitor_info_.is_primary || taskbar_width_dip <= 0.0f) {
        return 0.0f;
    }
    const float base_w =
        status_strip_ ? status_strip_->GetBaseWidthWithoutPinnedTrayDip() : kPrimaryStatusReservedDip;
    const float hard_max_for_pinned = (std::min)(
        (std::max)(0.0f, taskbar_width_dip - kMinAppStripWidthForPinnedTrayDip),
        taskbar_width_dip * kMaxStatusAreaWidthRatio);

    // Bidirectional floor + elastic pool:
    // 1. AppStrip floor: hard_max_for_pinned guarantees >= max(200 DIP, 55% * W) even with 0 open apps.
    // 2. PinnedTray floor: keep budget for at least kMinGuaranteedInlinePinnedSlots (2) core pinned tray
    //    slots when the display fits, so heavy app counts never wipe pinned tray to 0 or block drag-to-pin.
    // 3. Elastic pool: surplus width beyond AppStrip's desired standard (40 DIP unscrolled) width flows
    //    dynamically to additional inline pinned tray slots; extra apps reclaim slots #3+ before compacting.
    const float guaranteed_tray_w = StatusAreaStripView::ComputePinnedTrayWidthForSlotsDip(
        StatusAreaStripView::kMinGuaranteedInlinePinnedSlots);
    const float floor_for_pinned = (std::min)(base_w + guaranteed_tray_w, hard_max_for_pinned);

    float elastic_for_pinned = hard_max_for_pinned;
    if (app_strip_) {
        // +1.0 DIP absorbs physical-pixel ceiling in GetStatusReservedWidthDip().
        const float app_demand_w = (std::max)(
            kMinAppStripWidthForPinnedTrayDip,
            app_strip_->GetDesiredStandardWidthDip() + 1.0f);
        elastic_for_pinned = (std::min)(
            (std::max)(0.0f, taskbar_width_dip - app_demand_w),
            hard_max_for_pinned);
    }

    const float max_for_pinned = (std::max)(floor_for_pinned, elastic_for_pinned);
    const float abs_max = (taskbar_width_dip > kAbsoluteMinAppStripWidthDip)
                              ? (taskbar_width_dip - kAbsoluteMinAppStripWidthDip)
                              : taskbar_width_dip;
    return std::clamp((std::max)(base_w, max_for_pinned), 0.0f, abs_max);
}

bool TaskbarWindow::SyncHorizontalStripBudgets() {
    if (!IsValid() || !status_strip_ || !app_strip_ || is_fullscreen_retreated_) {
        return false;
    }
    if (IsUsingHalfHiddenStrip()) {
        if (!half_strip_ || !half_strip_->IsValid()) {
            return false;
        }
        const SizeF size_dip = half_strip_->Surface().GetSizeDip();
        if (size_dip.width <= 0.0f || size_dip.height <= 0.0f) {
            return false;
        }
        const float prev_status_w =
            status_area_widget_ ? status_area_widget_->GetBounds().Width() : 0.0f;
        status_strip_->SetMaxWidthBudgetDip(ComputeStatusMaxWidthBudgetDip(size_dip.width));
        const float reserved_right_dip = GetStatusReservedWidthDip();
        if (std::abs(reserved_right_dip - prev_status_w) <= 0.5f) {
            return false;
        }
        if (status_area_widget_) {
            status_area_widget_->SetBounds(RectF{
                (std::max)(0.0f, size_dip.width - reserved_right_dip),
                0.0f,
                size_dip.width,
                size_dip.height,
            });
            status_area_widget_->Arrange(status_area_widget_->GetBounds());
        }
        PaintHalfHiddenStripFrame();
        return true;
    }
    if (visibility_mode_ != os::TaskbarVisibilityMode::AlwaysVisible && !is_expanded_) {
        return false;
    }
    const SizeF size_dip = surface_.GetSizeDip();
    if (size_dip.width <= 0.0f || size_dip.height <= 0.0f) {
        return false;
    }

    const float prev_status_w = status_area_widget_ ? status_area_widget_->GetBounds().Width() : 0.0f;

    status_strip_->SetMaxWidthBudgetDip(ComputeStatusMaxWidthBudgetDip(size_dip.width));
    const float reserved_right_dip = GetStatusReservedWidthDip();
    if (std::abs(reserved_right_dip - prev_status_w) <= 0.5f) {
        return false;
    }

    app_strip_->SetTaskbarLayoutMetrics(size_dip.width, reserved_right_dip);
    app_strip_->SetBounds(RectF{
        0.0f,
        0.0f,
        (std::max)(0.0f, size_dip.width - reserved_right_dip),
        size_dip.height,
    });
    if (status_area_widget_) {
        status_area_widget_->SetBounds(RectF{
            (std::max)(0.0f, size_dip.width - reserved_right_dip),
            0.0f,
            size_dip.width,
            size_dip.height,
        });
    }
    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();

    if (geometry_changed_cb_) {
        geometry_changed_cb_();
    }
    return true;
}

float TaskbarWindow::GetStatusReservedWidthDip() const noexcept {
    const float raw_w =
        status_strip_ ? status_strip_->GetPreferredWidthDip()
                      : (monitor_info_.is_primary ? kPrimaryStatusReservedDip
                                                  : kSecondaryStatusReservedDip);
    const float scale = GetDpiScaleFactor(monitor_info_.dpi);
    const float snapped_w =
        (scale > 0.0f && raw_w > 0.0f) ? (std::ceil(raw_w * scale - 1e-3f) / scale) : raw_w;
    const float taskbar_w_dip =
        PhysicalToDip((std::max)(1, monitor_info_.monitor_rect.Width()), monitor_info_.dpi);
    const float abs_max = (taskbar_w_dip > kAbsoluteMinAppStripWidthDip)
                              ? (taskbar_w_dip - kAbsoluteMinAppStripWidthDip)
                              : taskbar_w_dip;
    return std::clamp(snapped_w, 0.0f, abs_max);
}

RectI TaskbarWindow::GetNotificationAreaClientRectPx() const noexcept {
    const SizeI client_px = GetClientSizePx();
    const float reserved_dip = GetStatusReservedWidthDip();
    const int32_t reserved_px = DipToPhysical(reserved_dip, monitor_info_.dpi);
    const int32_t left_px = (std::max)(0, client_px.width - reserved_px);
    return RectI{left_px, 0, client_px.width, client_px.height};
}

// ============================================================================
// Three-State & Pin-Open Locking State Machine
// ============================================================================

void TaskbarWindow::OnNotificationCenterStateChanged(
    bool do_not_disturb,
    uint32_t unread_count,
    uint32_t total_count,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    const auto res = status_strip_->SetNotificationState(
        do_not_disturb,
        unread_count,
        total_count,
        /*notify_width_change=*/allow_repaint);
    if (!allow_repaint || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (res.width_changed) {
        return;
    }
    if (res.visual_changed) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::OnPrivacyUsageChanged(
    const os::PrivacyUsageSnapshot& snapshot,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    const bool width_changed =
        status_strip_->SetPrivacyUsageSnapshot(snapshot, /*notify_width_change=*/allow_repaint);
    if (!allow_repaint || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (width_changed) {
        return;
    }
    if (surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::ApplySystemStatusSnapshots(
    const StatusAreaStripView::SystemStatusSnapshots& snapshots,
    bool include_ime,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    status_strip_->ApplySystemStatusSnapshots(
        snapshots.net,
        snapshots.audio,
        &snapshots.battery,
        /*notify_width_change=*/allow_repaint);
    if (include_ime) {
        (void)status_strip_->ApplyImeSnapshot(
            snapshots.ime,
            /*notify_width_change=*/allow_repaint);
    }
    if (!allow_repaint || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::ApplyAudioSnapshot(
    const os::AudioEndpointSnapshot& audio,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    status_strip_->ApplyAudioSnapshot(audio);
    if (!allow_repaint || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::ApplyBatterySnapshot(
    const os::BatteryStatusSnapshot& battery,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    const bool changed = status_strip_->ApplyBatterySnapshot(
        battery,
        /*notify_width_change=*/allow_repaint);
    if (!allow_repaint || !changed || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::ApplyImeSnapshot(
    const StatusAreaStripView::ImeStateSnapshot& ime,
    bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    const bool changed = status_strip_->ApplyImeSnapshot(
        ime,
        /*notify_width_change=*/allow_repaint);
    if (!allow_repaint || !changed || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    if (surface_.HasDirtyRegion()) {
        RequestCoalescedPaint();
    }
}

void TaskbarWindow::SetShowUnreadNotificationDot(bool show, bool allow_repaint) {
    if (!status_strip_) {
        return;
    }
    const bool visual_changed = status_strip_->SetShowUnreadNotificationDot(show);
    if (!allow_repaint || !visual_changed || !IsValid() || is_fullscreen_retreated_) {
        return;
    }
    RequestCoalescedPaint();
}

void TaskbarWindow::OnFlyoutVisibilityChanged(const events::FlyoutVisibilityChangedEvent& ev) {
    const bool matches_monitor = (ev.monitor == nullptr || ev.monitor == monitor_info_.handle);

    if (app_strip_) {
        if (!ev.isVisible || matches_monitor) {
            app_strip_->NotifyFlyoutVisibilityChanged(ev.source, ev.isVisible, ev.timestampMs);
        }
    }
    if (status_strip_) {
        status_strip_->NotifyFlyoutVisibilityChanged(ev.source, ev.isVisible && matches_monitor);
    }

    if (ev.isVisible && ev.source != events::FlyoutKind::TrayOverflow && non_tray_interaction_cb_) {
        non_tray_interaction_cb_();
    }

    if (!ShouldFlyoutPinOpenTaskbar(ev.source)) {
        return;
    }

    const uint32_t bit = (1u << static_cast<uint8_t>(ev.source));
    if (ev.isVisible) {
        if (matches_monitor) {
            active_flyout_mask_ |= bit;
        } else {
            active_flyout_mask_ &= ~bit;
        }
    } else {
        active_flyout_mask_ &= ~bit;
    }

    EvaluatePinOpenStateMachine();
}

void TaskbarWindow::OnMonitorOcclusionChanged(events::OcclusionState state) {
    if (occlusion_state_ == state) {
        return;
    }
    occlusion_state_ = state;

    // Automatically retreat and suspend clock timer when running fullscreen exclusive game/video or RDP/VM
    const bool should_retreat =
        (state == events::OcclusionState::FullscreenExclusiveGame ||
         state == events::OcclusionState::FullscreenRemoteOrVm);
    if (is_fullscreen_retreated_ != should_retreat) {
        is_fullscreen_retreated_ = should_retreat;
        if (is_fullscreen_retreated_) {
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
            if (is_collapse_timer_armed_) {
                ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
                is_collapse_timer_armed_ = false;
            }
            is_mouse_inside_ = false;
            widget_host_.GetAnimations().CancelByOwnerTag(kTaskbarExpandAnimTag, false);
            ::KillTimer(GetHwnd(), kTimerIdClockMinuteAlign);
            if (!(active_secondary_query_cb_ && active_secondary_query_cb_())) {
                ::KillTimer(GetHwnd(), kTimerIdImeProbeStage1);
                ::KillTimer(GetHwnd(), kTimerIdImeProbeStage2);
            }
            if (tray_z_order_yielded_ || tray_yield_timer_running_) {
                if (non_tray_interaction_cb_) {
                    non_tray_interaction_cb_();
                }
                if (tray_z_order_yielded_ || tray_yield_timer_running_) {
                    SetTrayZOrderYielded(false);
                }
            }
            SyncAutoHideEdgePollTimer();
            StartOrStopFrameTimer();
            Hide();
            if (half_strip_ && half_strip_->IsValid()) {
                half_strip_->Hide();
            }
        } else {
            if (status_strip_) {
                (void)status_strip_->RefreshClockText(false);
                status_strip_->RefreshBatteryState();
                (void)status_strip_->RefreshImeState();
            }
            ArmMinuteAlignedClockTimer();
            EvaluatePinOpenStateMachine();
            UpdateWindowBoundsForState(false);
            if (!IsUsingHalfHiddenStrip() && !tray_z_order_yielded_ && IsValid() &&
                (::GetWindowLongPtrW(GetHwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
                SetZOrder(
                    HWND_TOPMOST,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            }
            SyncAutoHideEdgePollTimer();
            StartOrStopFrameTimer();
            PaintTaskbarFrame();
        }
    }
}

void TaskbarWindow::SyncAutoHideEdgePollTimer() noexcept {
    if (!IsValid()) {
        edge_poll_timer_running_ = false;
        return;
    }

    const bool need_poll =
        (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide) &&
        !is_expanded_ &&
        !is_fullscreen_retreated_ &&
        !is_display_off_;

    if (need_poll && !edge_poll_timer_running_) {
        ::SetTimer(GetHwnd(), kTimerIdAutoHideEdgePoll, kAutoHideEdgePollIntervalMs, nullptr);
        edge_poll_timer_running_ = true;
    } else if (!need_poll && edge_poll_timer_running_) {
        ::KillTimer(GetHwnd(), kTimerIdAutoHideEdgePoll);
        edge_poll_timer_running_ = false;
    }
}

void TaskbarWindow::OnAutoHideEdgePollTick() {
    if (!IsValid() || visibility_mode_ != os::TaskbarVisibilityMode::AutoHide ||
        is_expanded_ || is_fullscreen_retreated_ || is_display_off_) {
        SyncAutoHideEdgePollTimer();
        return;
    }

    POINT pt{};
    if (!::GetCursorPos(&pt)) {
        return;
    }

    const RectI& mon_rc = monitor_info_.monitor_rect;
    const bool at_bottom_edge =
        (pt.x >= mon_rc.left && pt.x < mon_rc.right &&
         pt.y >= mon_rc.bottom - kAutoHideWakeStripHeightPx &&
         pt.y <= mon_rc.bottom);

    if (at_bottom_edge) {
        const bool lbutton_down = os::uiaccess::IsAsyncKeyDownWithFallback(VK_LBUTTON);
        if (!lbutton_down || is_ole_dragging_ || is_tray_dragging_) {
            if (!tray_z_order_yielded_) {
                SetZOrder(HWND_TOPMOST);
            }
            is_mouse_inside_ = true;
            if (status_strip_) {
                if (monitor_info_.is_primary) {
                    (void)status_strip_->RefreshImeState();
                } else {
                    status_strip_->RequestImeProbe(/*immediate=*/true);
                }
            }
            ExpandTaskbarOverlay();
        }
    }
}

bool TaskbarWindow::IsCursorPhysicallyInsideTaskbar() const noexcept {
    if (!IsValid()) {
        return false;
    }
    POINT cursor_pt{};
    if (!::GetCursorPos(&cursor_pt)) {
        return false;
    }
    if (IsUsingHalfHiddenStrip()) {
        return half_strip_ && half_strip_->IsValid() &&
               IsPointInsideWindow(half_strip_->GetHwnd(), cursor_pt);
    }
    if (IsPointInsideWindow(GetHwnd(), cursor_pt)) {
        return true;
    }
    // During the 150ms expand animation (2px/24DIP -> 48DIP), GetWindowRect lags behind
    // the final expanded top edge; also treat the target expanded taskbar rectangle as inside
    // so moving upward into the expanding taskbar never triggers a premature collapse!
    if (is_expanded_) {
        const RectI expanded_rc{
            monitor_info_.monitor_rect.left,
            GetExpandedTopScreenY(),
            monitor_info_.monitor_rect.right,
            monitor_info_.monitor_rect.bottom,
        };
        return expanded_rc.Contains(PointI{cursor_pt.x, cursor_pt.y});
    }
    return false;
}

void TaskbarWindow::SetTrayZOrderYielded(bool yielded) noexcept {
    if (yielded) {
        if (!IsValid() || is_fullscreen_retreated_) {
            return;
        }
        tray_z_order_yielded_ = true;
        if (!tray_yield_timer_running_) {
            if (::SetTimer(
                    GetHwnd(), kTimerIdTrayYieldWatch, kTrayYieldWatchIntervalMs, nullptr) != 0) {
                tray_yield_timer_running_ = true;
            }
        }
        return;
    }

    const bool was_yielded = tray_z_order_yielded_;
    tray_z_order_yielded_ = false;
    if (tray_yield_timer_running_) {
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kTimerIdTrayYieldWatch);
        }
        tray_yield_timer_running_ = false;
    }
    if (was_yielded && IsValid() && !is_fullscreen_retreated_ && IsVisible()) {
        EvaluatePinOpenStateMachine();
    }
}

bool TaskbarWindow::ShouldPinOpen() const noexcept {
    bool tray_popup_menu_active = false;
    if (tray_popup_active_query_cb_) {
        tray_popup_menu_active = tray_popup_active_query_cb_();
    } else if (HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
               menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd)) {
        tray_popup_menu_active = true;
    }

    PinOpenStateInputs in{};
    in.visibility_mode = visibility_mode_;
    in.has_no_visible_normal_windows =
        (window_tracker_ == nullptr) ||
        !window_tracker_->HasVisibleUnminimizedWindowOnMonitor(monitor_info_.handle);
    in.cursor_inside_taskbar = is_mouse_inside_ && IsCursorPhysicallyInsideTaskbar();
    in.associated_flyout_open_or_hovered =
        is_associated_flyout_hovered_ ||
        (status_strip_ && status_strip_->IsChevronExpanded()) ||
        tray_popup_menu_active;
    in.active_shell_flyout_mask = active_flyout_mask_;
    in.ole_dragging = is_ole_dragging_;
    in.tray_dragging =
        is_tray_dragging_ || (status_strip_ && status_strip_->IsDraggingPinnedTray());
    in.app_reordering = (app_strip_ && app_strip_->IsReordering());
    in.has_flashing_window =
        (window_tracker_ && window_tracker_->HasFlashingWindowOnMonitor(monitor_info_.handle));
    return EvaluateShouldPinOpen(in);
}

void TaskbarWindow::EvaluatePinOpenStateMachine() {
    if (!IsValid() || is_fullscreen_retreated_) {
        return;
    }

    if (is_mouse_inside_ && !IsCursorPhysicallyInsideTaskbar()) {
        is_mouse_inside_ = false;
    }

    if (ShouldPinOpen()) {
        const HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
        const bool untracked_native_menu_open =
            !tray_z_order_yielded_ &&
            (menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd));
        if (untracked_native_menu_open && !is_mouse_inside_) {
            if (!is_collapse_timer_armed_) {
                ::SetTimer(GetHwnd(), kTimerIdCollapseDelay, auto_hide_delay_ms_, nullptr);
                is_collapse_timer_armed_ = true;
            }
        } else if (is_collapse_timer_armed_) {
            ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
            is_collapse_timer_armed_ = false;
        }
        if (!is_expanded_) {
            ExpandTaskbarOverlay();
        }
        SyncAutoHideEdgePollTimer();
        return;
    }

    // All Pin-Open conditions are cleared; arm the debounced collapse timer (auto_hide_delay_ms_)
    if (is_expanded_ && !is_collapse_timer_armed_) {
        ::SetTimer(GetHwnd(), kTimerIdCollapseDelay, auto_hide_delay_ms_, nullptr);
        is_collapse_timer_armed_ = true;
    }
    SyncAutoHideEdgePollTimer();
}

void TaskbarWindow::ExpandTaskbarOverlay() {
    if (is_collapse_timer_armed_) {
        ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
        is_collapse_timer_armed_ = false;
    }
    if (is_fullscreen_retreated_) {
        SyncAutoHideEdgePollTimer();
        return;
    }
    if (is_expanded_) {
        SyncAutoHideEdgePollTimer();
        return;
    }

    is_expanded_ = true;
    SyncAutoHideEdgePollTimer();
    // Expand full 48 DIP taskbar as top-level overlay WITHOUT recalculating SPI_SETWORKAREA!
    // Apply target HWND geometry immediately so rapid clicks never desync between HWND and widget coordinates.
    if (status_strip_) {
        (void)status_strip_->RefreshClockText(false);
    }
    UpdateWindowBoundsForState(false);
    ArmMinuteAlignedClockTimer();
    PaintTaskbarFrame();
}

void TaskbarWindow::CollapseTaskbarIfAllowed() {
    if (is_collapse_timer_armed_) {
        ::KillTimer(GetHwnd(), kTimerIdCollapseDelay);
        is_collapse_timer_armed_ = false;
    }
    if (is_fullscreen_retreated_) {
        is_mouse_inside_ = false;
        SyncAutoHideEdgePollTimer();
        return;
    }

    // Double-check if cursor is still physically inside the taskbar window / expanded rect
    if (IsCursorPhysicallyInsideTaskbar()) {
        is_mouse_inside_ = true;
        return;
    }
    is_mouse_inside_ = false;

    if (ShouldPinOpen() || !is_expanded_) {
        if (is_expanded_) {
            EvaluatePinOpenStateMachine();
        } else {
            SyncAutoHideEdgePollTimer();
        }
        return;
    }

    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }
    is_expanded_ = false;
    pill_handle_hovered_ = false;
    pill_handle_pressed_ = false;
    pill_handle_width_dip_ = kPillHandleWidthNormalDip;
    SyncAutoHideEdgePollTimer();
    UpdateWindowBoundsForState(true);
    ArmMinuteAlignedClockTimer();
    PaintTaskbarFrame();
}

void TaskbarWindow::UpdateWindowBoundsForState(bool animate) {
    if (!IsValid()) {
        return;
    }

    widget_host_.GetAnimations().CancelByOwnerTag(kTaskbarExpandAnimTag, false);
    if (is_fullscreen_retreated_) {
        // Never re-show or promote taskbar to HWND_TOPMOST while retreated for a fullscreen app;
        // OnMonitorOcclusionChanged restores bounds & visibility cleanly when fullscreen exits.
        return;
    }

    const int32_t mon_left = monitor_info_.monitor_rect.left;
    const int32_t mon_right = monitor_info_.monitor_rect.right;
    const int32_t mon_bottom = monitor_info_.monitor_rect.bottom;
    const int32_t full_h_px =
        (std::max)(1, DipToPhysical(full_height_dip_, monitor_info_.dpi));
    const int32_t half_h_px =
        (std::max)(1, DipToPhysical(half_height_dip_, monitor_info_.dpi));

    // Decoupled display-only HalfHidden collapsed strip:
    // Keep Shell_TrayWnd hidden at its full-height bounds so third-party WS_CHILD taskbar
    // embeds (e.g. BatteryHub) are completely hidden and never resized/jittered on expand/collapse.
    if (IsUsingHalfHiddenStrip()) {
        const RectI full_bounds{mon_left, mon_bottom - full_h_px, mon_right, mon_bottom};
        const RectI half_bounds{mon_left, mon_bottom - half_h_px, mon_right, mon_bottom};

        if (EnsureHalfHiddenStripCreated()) {
            // Keep hidden Shell_TrayWnd parked at full-height bounds with a warm surface
            // so expanding back to full taskbar is instant with zero swapchain resize.
            const RectI cur_main_rc = GetWindowBounds();
            if (cur_main_rc != full_bounds) {
                SetBounds(
                    full_bounds,
                    SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
            }
            const SizeI full_sz = full_bounds.Size();
            if (surface_.GetSizePx() != full_sz || surface_.GetDpi() != monitor_info_.dpi) {
                surface_.Resize(
                    (std::max)(1, full_sz.width),
                    (std::max)(1, full_sz.height),
                    monitor_info_.dpi);
            }

            if (status_strip_) {
                status_strip_->SetCompactMode(true);
            }

            const SizeI half_sz = half_bounds.Size();
            const SizeF half_size_dip{
                PhysicalToDip(half_sz.width, monitor_info_.dpi),
                PhysicalToDip(half_sz.height, monitor_info_.dpi),
            };
            if (status_strip_) {
                status_strip_->SetMaxWidthBudgetDip(
                    ComputeStatusMaxWidthBudgetDip(half_size_dip.width));
            }
            const float reserved_right_dip = GetStatusReservedWidthDip();

            if (app_strip_) {
                app_strip_->SetVisible(false);
            }
            if (status_area_widget_) {
                status_area_widget_->SetVisible(true);
                status_area_widget_->SetBounds(RectF{
                    (std::max)(0.0f, half_size_dip.width - reserved_right_dip),
                    0.0f,
                    half_size_dip.width,
                    half_size_dip.height,
                });
                status_area_widget_->Arrange(status_area_widget_->GetBounds());
            }

            half_strip_->Surface().Resize(
                (std::max)(1, half_sz.width),
                (std::max)(1, half_sz.height),
                monitor_info_.dpi);

            // Render before showing so there is never an uninitialized flash frame.
            PaintHalfHiddenStripFrame();

            half_strip_->SetBounds(
                half_bounds,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
            half_strip_->SetZOrder(HWND_TOPMOST);

            if (IsVisible()) {
                Hide();
            }
            return;
        }
    } else if (visibility_mode_ != os::TaskbarVisibilityMode::HalfHidden) {
        DestroyHalfHiddenStrip();
    }

    const bool revealing_from_half_strip =
        (half_strip_ && half_strip_->IsValid() && half_strip_->IsVisible());

    RectI target_bounds{};
    if (visibility_mode_ == os::TaskbarVisibilityMode::AlwaysVisible || is_expanded_) {
        target_bounds = RectI{mon_left, mon_bottom - full_h_px, mon_right, mon_bottom};
    } else if (visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden) {
        target_bounds = RectI{mon_left, mon_bottom - half_h_px, mon_right, mon_bottom};
    } else {
        // AutoHide collapsed: 3px wake hot-zone at bottom screen edge (HWND_TOPMOST)
        target_bounds = RectI{
            mon_left,
            mon_bottom - kAutoHideWakeStripHeightPx,
            mon_right,
            mon_bottom,
        };
    }

    const RectI prev_bounds = GetWindowBounds();
    const bool can_animate =
        animate &&
        !revealing_from_half_strip &&
        ui::AnimationScheduler::AreUiAnimationsEnabled() &&
        IsVisible() &&
        !prev_bounds.IsEmpty() &&
        prev_bounds.Width() == target_bounds.Width() &&
        std::abs(prev_bounds.top - target_bounds.top) >= 2;

    const SizeI target_size_px = target_bounds.Size();
    const int32_t surf_h_px = can_animate
        ? (std::max)(prev_bounds.Height(), target_size_px.height)
        : target_size_px.height;

    const HWND native_menu_hwnd = ::FindWindowW(L"#32768", nullptr);
    const bool popup_or_tray_menu_busy =
        tray_z_order_yielded_ ||
        (tray_popup_active_query_cb_ && tray_popup_active_query_cb_()) ||
        (native_menu_hwnd != nullptr && ::IsWindowVisible(native_menu_hwnd)) ||
        (status_strip_ && (status_strip_->IsChevronExpanded() ||
                           (status_strip_->GetLastTrayClickTickMs() != 0 &&
                            (::GetTickCount64() - status_strip_->GetLastTrayClickTickMs()) < 2000)));
    const bool keep_current_z = IsVisible() && popup_or_tray_menu_busy;

    if (!can_animate && !revealing_from_half_strip) {
        SetBounds(target_bounds, SWP_NOACTIVATE | SWP_SHOWWINDOW | (keep_current_z ? SWP_NOZORDER : 0));
        if (!keep_current_z) {
            SetZOrder(HWND_TOPMOST);
        }
        SyncBackdropMaterialForCollapseState();
    } else if (revealing_from_half_strip) {
        if (GetWindowBounds() != target_bounds) {
            SetBounds(target_bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        SyncBackdropMaterialForCollapseState();
    } else {
        if (is_expanded_) {
            SyncBackdropMaterialForCollapseState();
        }
        if (!keep_current_z) {
            SetZOrder(HWND_TOPMOST);
        }
    }

    surface_.Resize(
        (std::max)(1, target_size_px.width),
        (std::max)(1, surf_h_px),
        monitor_info_.dpi);

    const bool is_half_collapsed =
        (visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden && !is_expanded_);
    const bool is_auto_hide_collapsed =
        (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide && !is_expanded_);

    if (status_strip_) {
        status_strip_->SetCompactMode(is_half_collapsed);
    }

    const SizeF size_dip{
        PhysicalToDip(target_size_px.width, monitor_info_.dpi),
        PhysicalToDip(target_size_px.height, monitor_info_.dpi),
    };
    if (status_strip_) {
        status_strip_->SetMaxWidthBudgetDip(ComputeStatusMaxWidthBudgetDip(size_dip.width));
    }
    const float reserved_right_dip = GetStatusReservedWidthDip();

    if (app_strip_) {
        const bool show_app_strip =
            (visibility_mode_ == os::TaskbarVisibilityMode::AlwaysVisible || is_expanded_);
        app_strip_->SetVisible(show_app_strip);
        app_strip_->SetTaskbarLayoutMetrics(size_dip.width, reserved_right_dip);
        app_strip_->SetBounds(RectF{
            0.0f,
            0.0f,
            (std::max)(0.0f, size_dip.width - reserved_right_dip),
            size_dip.height,
        });
    }

    if (status_area_widget_) {
        status_area_widget_->SetVisible(!is_auto_hide_collapsed);
        status_area_widget_->SetBounds(RectF{
            (std::max)(0.0f, size_dip.width - reserved_right_dip),
            0.0f,
            size_dip.width,
            size_dip.height,
        });
    }

    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();

    if (revealing_from_half_strip) {
        // Render full-height Shell_TrayWnd while still hidden, sync TrayNotifyWnd bounds,
        // then reveal Shell_TrayWnd above HalfHiddenStripWindow before hiding the strip.
        PaintTaskbarFrame();
        if (geometry_changed_cb_) {
            geometry_changed_cb_();
        }
        SetBounds(target_bounds, SWP_NOACTIVATE | SWP_SHOWWINDOW | (keep_current_z ? SWP_NOZORDER : 0));
        if (!keep_current_z) {
            SetZOrder(HWND_TOPMOST);
        }
        if (half_strip_ && half_strip_->IsValid()) {
            half_strip_->Hide();
        }
    } else if (can_animate) {
        const float start_top = static_cast<float>(prev_bounds.top);
        const float end_top = static_cast<float>(target_bounds.top);
        const bool expanding = (end_top < start_top);
        (void)widget_host_.GetAnimations().StartPacedFloat(
            start_top,
            end_top,
            expanding ? 150.0f : 135.0f,
            expanding ? ui::EasingType::EaseOutExpo : ui::EasingType::EaseOutCubic,
            1.0f,
            [this, mon_left, mon_right, mon_bottom](float cur_top_f) {
                if (!IsValid() || is_fullscreen_retreated_) {
                    return;
                }
                const int32_t cur_top = (std::min)(
                    mon_bottom - 1,
                    static_cast<int32_t>(std::lround(cur_top_f)));
                SetBounds(
                    RectI{mon_left, cur_top, mon_right, mon_bottom},
                    SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
                surface_.Invalidate();
            },
            [this, target_bounds, target_size_px](bool completed_naturally) {
                if (completed_naturally && IsValid() && !is_fullscreen_retreated_) {
                    SetBounds(
                        target_bounds,
                        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
                    SyncBackdropMaterialForCollapseState();
                    surface_.Resize(
                        (std::max)(1, target_size_px.width),
                        (std::max)(1, target_size_px.height),
                        monitor_info_.dpi);
                    widget_host_.InvalidateAll();
                    PaintTaskbarFrame();
                    if (geometry_changed_cb_) {
                        geometry_changed_cb_();
                    }
                }
            },
            0.0f,
            kTaskbarExpandAnimTag);
        StartOrStopFrameTimer();
    } else if (geometry_changed_cb_) {
        geometry_changed_cb_();
    }
}

// ============================================================================
// Rendering: Full Mode, Half-Hidden Pill Handle & Compact Right Status
// ============================================================================

void TaskbarWindow::RequestCoalescedPaint() {
    if (!IsValid() || is_fullscreen_retreated_) {
        return;
    }
    const uint64_t now_ms = ::GetTickCount64();
    if (last_paint_tick_ms_ == 0 || now_ms < last_paint_tick_ms_ ||
        (now_ms - last_paint_tick_ms_) >= 16) {
        PaintTaskbarFrame();
        return;
    }
    deferred_paint_pending_ = true;
    StartOrStopFrameTimer();
}

void TaskbarWindow::PaintTaskbarFrame() {
    deferred_paint_pending_ = false;
    if (!IsValid() || is_fullscreen_retreated_) {
        return;
    }
    last_paint_tick_ms_ = ::GetTickCount64();

    if (IsUsingHalfHiddenStrip()) {
        PaintHalfHiddenStripFrame();
        return;
    }

    if (visibility_mode_ == os::TaskbarVisibilityMode::AutoHide && !is_expanded_) {
        // 2px wake strip is nearly transparent
        surface_.Invalidate();
        if (surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.01f})) {
            (void)surface_.EndDrawAndPresent(false);
        }
        return;
    }

    ColorRgba bg_clear{0.118f, 0.118f, 0.133f, 0.58f};
    if (ctx_.themeManager) {
        const auto resolved = ctx_.themeManager->GetResolvedTheme();
        bg_clear = core::ThemeManager::ResolveWindowSurfaceTint(
            resolved,
            core::ShellSurfaceKind::Taskbar,
            backdrop_active_ && !backdrop_suppressed_for_autohide_,
            /*elevated_flyout=*/false);
    } else if (ctx_.brushFontCache) {
        bg_clear = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::BgPrimary);
    }

    (void)widget_host_.RenderToSurface(bg_clear, false);
}

bool TaskbarWindow::EnsureHalfHiddenStripCreated() {
    if (half_strip_ && half_strip_->IsValid()) {
        return true;
    }
    const int32_t half_h_px =
        (std::max)(1, DipToPhysical(half_height_dip_, monitor_info_.dpi));
    const RectI half_bounds{
        monitor_info_.monitor_rect.left,
        monitor_info_.monitor_rect.bottom - half_h_px,
        monitor_info_.monitor_rect.right,
        monitor_info_.monitor_rect.bottom,
    };
    auto strip = std::make_unique<HalfHiddenStripWindow>(this);
    if (!strip->Initialize(ctx_, half_bounds, monitor_info_.dpi)) {
        return false;
    }
    half_strip_ = std::move(strip);
    return true;
}

void TaskbarWindow::DestroyHalfHiddenStrip() noexcept {
    if (half_strip_) {
        half_strip_->Shutdown();
        half_strip_.reset();
    }
}

void TaskbarWindow::OnHalfHiddenStripWake() {
    if (!IsValid() || is_fullscreen_retreated_ || is_expanded_) {
        return;
    }
    is_mouse_inside_ = true;
    if (status_strip_) {
        if (monitor_info_.is_primary) {
            (void)status_strip_->RefreshImeState();
        } else {
            status_strip_->RequestImeProbe(/*immediate=*/true);
        }
    }
    ExpandTaskbarOverlay();

    // Immediately arm TME_LEAVE on the newly revealed Shell_TrayWnd so a quick
    // brush over the half-hidden strip cleanly collapses back after auto_hide_delay_ms_.
    if (IsValid() && IsVisible()) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = GetHwnd();
        mouse_leave_tracked_ = (::TrackMouseEvent(&tme) != FALSE);
    }
    StartOrStopFrameTimer();
}

void TaskbarWindow::PaintHalfHiddenStripFrame() {
    if (!half_strip_ || !half_strip_->IsValid() || is_fullscreen_retreated_ ||
        !ctx_.brushFontCache) {
        return;
    }

    auto& strip_surface = half_strip_->Surface();
    if (!strip_surface.IsValid()) {
        return;
    }

    ColorRgba bg_clear{0.118f, 0.118f, 0.133f, 0.58f};
    if (ctx_.themeManager) {
        const auto resolved = ctx_.themeManager->GetResolvedTheme();
        bg_clear = core::ThemeManager::ResolveWindowSurfaceTint(
            resolved,
            core::ShellSurfaceKind::Taskbar,
            half_strip_->IsBackdropActive(),
            /*elevated_flyout=*/false);
    } else {
        bg_clear = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::BgPrimary);
    }

    if (!strip_surface.BeginDraw(bg_clear)) {
        return;
    }

    ui::PaintContext paint_ctx{};
    paint_ctx.dc = strip_surface.GetDeviceContext();
    paint_ctx.brushes = ctx_.brushFontCache;
    paint_ctx.textures = ctx_.texturePool;
    paint_ctx.engine = ctx_.renderEngine;
    paint_ctx.dpi = strip_surface.GetDpi();
    paint_ctx.scale_factor = strip_surface.GetScaleFactor();
    paint_ctx.accumulated_opacity = 1.0f;

    const SizeF size_dip = strip_surface.GetSizeDip();
    if (auto* border_br = paint_ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        const float px_stroke = 1.0f / paint_ctx.scale_factor;
        const float y_hairline = 0.5f * px_stroke;
        paint_ctx.dc->DrawLine(
            D2D1::Point2F(0.0f, y_hairline),
            D2D1::Point2F(size_dip.width, y_hairline),
            border_br,
            px_stroke);
    }

    PaintHalfHiddenCollapsedContent(paint_ctx, size_dip);

    if (status_area_widget_ && status_area_widget_->IsVisible()) {
        const RectF status_rc = status_area_widget_->GetBounds();
        D2D1_MATRIX_3X2_F saved_tx{};
        paint_ctx.dc->GetTransform(&saved_tx);
        paint_ctx.dc->SetTransform(
            D2D1::Matrix3x2F::Translation(status_rc.left, status_rc.top) * saved_tx);
        status_area_widget_->OnPaint(paint_ctx);
        paint_ctx.dc->SetTransform(saved_tx);
    }

    if (strip_surface.EndDrawAndPresent(false)) {
        ::ValidateRect(half_strip_->GetHwnd(), nullptr);
    }
}

std::vector<TaskbarUiaControlInfo> TaskbarWindow::CollectUiaControls() const {
    std::vector<TaskbarUiaControlInfo> controls;
    if (!IsValid() || !IsVisible() || is_fullscreen_retreated_) {
        return controls;
    }
    if (visibility_mode_ != os::TaskbarVisibilityMode::AlwaysVisible && !is_expanded_) {
        return controls;
    }
    controls.reserve(24);
    if (app_strip_) {
        app_strip_->CollectUiaControls(controls, 1000u);
    }
    if (status_strip_) {
        status_strip_->CollectUiaControls(controls, 2000u);
    }
    return controls;
}

void TaskbarWindow::PaintHalfHiddenCollapsedContent(
    const ui::PaintContext& ctx,
    const SizeF& size_dip) {
    // 1. Centered rounded Pill Handle (36 DIP wide, 4 DIP thick, 2 DIP radius, secondary foreground @ 60% alpha)
    const float pill_w = pill_handle_width_dip_;
    const float pill_h = kPillHandleHeightDip;
    const float pill_x = (size_dip.width - pill_w) * 0.5f;
    const float pill_y = (size_dip.height - pill_h) * 0.5f;

    ColorRgba pill_col = ctx.brushes->GetBrushColor(
        pill_handle_hovered_ ? core::ThemeBrushRole::TextPrimary
                             : core::ThemeBrushRole::TextSecondary);
    pill_col.a = pill_handle_hovered_ ? 0.90f : 0.60f;

    if (auto* pill_br = ctx.brushes->GetOrCreateSolidBrush(pill_col)) {
        const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
            D2D1::RectF(pill_x, pill_y, pill_x + pill_w, pill_y + pill_h),
            kPillHandleCornerRadiusDip,
            kPillHandleCornerRadiusDip);
        ctx.dc->FillRoundedRectangle(pill_rr, pill_br);
    }

    // 2. Right-side single-line compact status (中/英, network, volume, HH:mm)
    if (!status_area_widget_) {
        PaintBuiltInStatusFallback(ctx, size_dip);
    }
}

void TaskbarWindow::PaintBuiltInStatusFallback(
    const ui::PaintContext& ctx,
    const SizeF& size_dip) {
    const bool is_compact =
        (visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden && !is_expanded_);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t time_buf[32]{};
    std::swprintf(time_buf, std::size(time_buf), L"%02u:%02u", st.wHour, st.wMinute);
    wchar_t date_buf[32]{};
    std::swprintf(date_buf, std::size(date_buf), L"%04u/%02u/%02u", st.wYear, st.wMonth, st.wDay);

    const float gap = is_compact ? 6.0f : 6.0f;
    const float trailing_pad = is_compact ? 10.0f : 10.0f;
    const float clock_w = is_compact ? 46.0f : 74.0f;
    const float right_edge = size_dip.width - trailing_pad;
    const RectF clock_rc{
        right_edge - clock_w,
        0.0f,
        right_edge,
        size_dip.height,
    };

    if (is_compact) {
        if (auto layout = ctx.brushes->CreateTextLayout(
                time_buf,
                core::TextFormatRole::Caption,
                clock_rc.Width(),
                clock_rc.Height(),
                false)) {
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(clock_rc.left, clock_rc.top),
                    layout.Get(),
                    text_br);
            }
        }
    } else {
        const float half_h = clock_rc.Height() * 0.5f;
        const RectF top_time_rc{clock_rc.left, 4.0f, clock_rc.right, half_h + 1.0f};
        const RectF bot_date_rc{clock_rc.left, half_h - 1.0f, clock_rc.right, clock_rc.bottom - 4.0f};
        if (auto time_layout = ctx.brushes->CreateTextLayout(
                time_buf,
                core::TextFormatRole::Caption,
                top_time_rc.Width(),
                top_time_rc.Height(),
                false)) {
            time_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            time_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(top_time_rc.left, top_time_rc.top),
                    time_layout.Get(),
                    text_br);
            }
        }
        if (auto date_layout = ctx.brushes->CreateTextLayout(
                date_buf,
                core::TextFormatRole::Caption,
                bot_date_rc.Width(),
                bot_date_rc.Height(),
                false)) {
            date_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            date_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(bot_date_rc.left, bot_date_rc.top),
                    date_layout.Get(),
                    text_br);
            }
        }
    }

    {
        const float icon_size = 15.5f;
        const float cell_w = is_compact ? 20.0f : 22.0f;
        const float icon_gap = is_compact ? 5.0f : 6.0f;
        const RectF vol_rc{clock_rc.left - gap - cell_w, 0.0f, clock_rc.left - gap, size_dip.height};
        const RectF net_rc{vol_rc.left - icon_gap - cell_w, 0.0f, vol_rc.left - icon_gap, size_dip.height};

        StatusAreaStripView::DrawVolumeIconWithWaves(ctx, vol_rc, 50, false, true);
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::Wifi,
            net_rc,
            core::ThemeBrushRole::TextPrimary,
            icon_size);
    }
}

// ============================================================================
// OLE Drag-and-Drop Integration
// ============================================================================

void TaskbarWindow::HandleOleDragEnterOrOver(POINTL pt_screen) {
    is_ole_dragging_ = true;
    if (!is_expanded_) {
        ExpandTaskbarOverlay();
    }

    POINT client_pt{pt_screen.x, pt_screen.y};
    ::ScreenToClient(GetHwnd(), &client_pt);
    const PointF win_pos_dip{PxToDip(client_pt.x), PxToDip(client_pt.y)};

    if (app_strip_) {
        app_strip_->OnExternalDragOver(win_pos_dip);
    }
    StartOrStopFrameTimer();
}

void TaskbarWindow::HandleOleDragLeave() noexcept {
    is_ole_dragging_ = false;
    if (app_strip_) {
        app_strip_->OnExternalDragLeave();
    }
    EvaluatePinOpenStateMachine();
    StartOrStopFrameTimer();
}

void TaskbarWindow::HandleOleDropFiles(
    const std::vector<std::wstring>& dropped_paths,
    POINTL /*pt_screen*/) {
    if (!ctx_.pinnedMgr || dropped_paths.empty()) {
        return;
    }

    for (const auto& path : dropped_paths) {
        if (!path.empty()) {
            ctx_.pinnedMgr->PinItem(events::PinTargetArea::Taskbar, path);
        }
    }
}

// ============================================================================
// Frame Animation Timer & Win32 Message Handling
// ============================================================================

void TaskbarWindow::StartOrStopFrameTimer() {
    if (!IsValid()) {
        return;
    }

    const bool any_surface_visible =
        IsVisible() || (half_strip_ && half_strip_->IsValid() && half_strip_->IsVisible());
    const bool can_tick =
        !is_fullscreen_retreated_ &&
        !is_display_off_ &&
        any_surface_visible &&
        occlusion_state_ != events::OcclusionState::FullscreenExclusiveGame &&
        occlusion_state_ != events::OcclusionState::FullscreenRemoteOrVm;

    const bool need_high_freq_timer =
        can_tick &&
        (deferred_paint_pending_ ||
         widget_host_.GetAnimations().HasActiveAnimations() ||
         (widget_host_.GetTooltipOverlay() &&
          widget_host_.GetTooltipOverlay()->HasPendingTimer()) ||
         (!IsUsingHalfHiddenStrip() && app_strip_ && app_strip_->NeedsInteractiveFrameTick()) ||
         (status_strip_ && status_strip_->NeedsFrameTick()));

    const bool need_indeterminate_timer =
        can_tick &&
        !IsUsingHalfHiddenStrip() &&
        (app_strip_ && app_strip_->HasIndeterminateProgress());

    UINT desired_interval_ms = 0u;
    if (need_high_freq_timer) {
        desired_interval_ms = kFrameTickNormalMs;
    } else if (need_indeterminate_timer) {
        desired_interval_ms = os::PowerAndSession::IsEffectivePowerSaverActive()
                                  ? kFrameTickPowerSaverIndeterminateMs
                                  : kFrameTickNormalMs;
    }

    if (desired_interval_ms > 0u) {
        if (!frame_timer_running_ || frame_timer_interval_ms_ != desired_interval_ms) {
            if (!frame_timer_running_) {
                last_frame_tick_ms_ = ::GetTickCount64();
            }
            ::SetTimer(GetHwnd(), kTimerIdFrameTick, desired_interval_ms, nullptr);
            frame_timer_running_ = true;
            frame_timer_interval_ms_ = desired_interval_ms;
        }
    } else if (frame_timer_running_) {
        ::KillTimer(GetHwnd(), kTimerIdFrameTick);
        frame_timer_running_ = false;
        frame_timer_interval_ms_ = 0u;
    }
}

void TaskbarWindow::OnFrameTimerTick() {
    const bool any_surface_visible =
        IsVisible() || (half_strip_ && half_strip_->IsValid() && half_strip_->IsVisible());
    if (is_fullscreen_retreated_ || is_display_off_ || !any_surface_visible ||
        occlusion_state_ == events::OcclusionState::FullscreenExclusiveGame ||
        occlusion_state_ == events::OcclusionState::FullscreenRemoteOrVm) {
        StartOrStopFrameTimer();
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    const float delta_ms =
        (last_frame_tick_ms_ > 0 && now_ms >= last_frame_tick_ms_)
            ? static_cast<float>((std::min<uint64_t>)(150, now_ms - last_frame_tick_ms_))
            : 16.0f;
    last_frame_tick_ms_ = now_ms;

    bool dirty = widget_host_.TickFrame(delta_ms);
    if (app_strip_ && app_strip_->TickTimers(delta_ms)) {
        dirty = true;
    }
    if (status_strip_ && status_strip_->TickTimers(delta_ms)) {
        dirty = true;
    }

    if (dirty || deferred_paint_pending_ ||
        (!IsUsingHalfHiddenStrip() && surface_.HasDirtyRegion())) {
        PaintTaskbarFrame();
    }

    StartOrStopFrameTimer();
}

void TaskbarWindow::OnHalfHiddenStripDpiChanged(uint32_t new_dpi) {
    if (new_dpi == 0) {
        return;
    }
    if (monitor_info_.dpi != new_dpi) {
        monitor_info_.dpi = new_dpi;
        widget_host_.SetDpi(new_dpi);
    }
    UpdateWindowBoundsForState(false);
    PaintTaskbarFrame();
}

void TaskbarWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    os::Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    monitor_info_.dpi = new_dpi;
    widget_host_.SetDpi(new_dpi);
    UpdateWindowBoundsForState(false);
    PaintTaskbarFrame();
}

void TaskbarWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (ps.hdc != nullptr) {
        ::PatBlt(
            ps.hdc,
            ps.rcPaint.left,
            ps.rcPaint.top,
            ps.rcPaint.right - ps.rcPaint.left,
            ps.rcPaint.bottom - ps.rcPaint.top,
            BLACKNESS);
    }
    PaintTaskbarFrame();
    ::EndPaint(GetHwnd(), &ps);
}

std::optional<LRESULT> TaskbarWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    // 1. Anti-Focus-Stealing Contract: never steal focus from foreground app
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }

    // 1b. Lazy Win32 UI Automation Provider for taskbar buttons & accessibility/occupancy probing
    if (msg == WM_GETOBJECT) {
        if (auto res = uia_provider_.HandleGetObject(
                GetHwnd(), wparam, lparam, [this]() { return CollectUiaControls(); });
            res.has_value()) {
            return res;
        }
    }

    // 2. Delegate primary taskbar messages (ShellHook, WM_COPYDATA, etc.) to TaskbarModule
    if (primary_msg_handler_) {
        if (auto res = primary_msg_handler_(GetHwnd(), msg, wparam, lparam); res.has_value()) {
            return res;
        }
    }

    // 3. Touch Swipe-Up Gesture on Half-Hidden Pill Handle or Auto-Hide Bottom Edge
    if (msg == WM_POINTERDOWN || msg == WM_POINTERUPDATE || msg == WM_POINTERUP) {
        const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
        POINTER_INFO pi{};
        if (::GetPointerInfo(pointer_id, &pi) && pi.pointerType == PT_TOUCH) {
            if (msg == WM_POINTERDOWN) {
                active_pointer_id_ = pointer_id;
                pointer_down_screen_pt_ = PointI{pi.ptPixelLocation.x, pi.ptPixelLocation.y};
                if (!is_expanded_) {
                    pill_handle_pressed_ = true;
                    return 0; // Consume touch down on collapsed bar to prevent mis-tapping underlying window
                }
            } else if (msg == WM_POINTERUPDATE && pointer_id == active_pointer_id_) {
                const int32_t dy = pointer_down_screen_pt_.y - pi.ptPixelLocation.y;
                if (!is_expanded_ && dy >= DipToPhysical(8.0f, monitor_info_.dpi)) {
                    ExpandTaskbarOverlay();
                    return 0;
                }
            } else if (msg == WM_POINTERUP && pointer_id == active_pointer_id_) {
                active_pointer_id_ = 0;
                pill_handle_pressed_ = false;
                if (!is_expanded_) {
                    ExpandTaskbarOverlay();
                    return 0;
                }
            }
        }
    }

    // 4. Track mouse enter / leave for Pin-Open State Machine & Auto-Hide wake
    if (msg == os::InputHookThread::kDefaultImeToggleCandidateMessage) {
        ScheduleDebouncedImeProbes();
        return 0;
    }

    if (msg == WM_MOUSEMOVE) {
        if (!mouse_leave_tracked_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = GetHwnd();
            if (::TrackMouseEvent(&tme) != FALSE) {
                mouse_leave_tracked_ = true;
            }
        }
        if (!is_mouse_inside_) {
            is_mouse_inside_ = true;
            if (status_strip_) {
                if (monitor_info_.is_primary) {
                    (void)status_strip_->RefreshImeState();
                } else {
                    status_strip_->RequestImeProbe(/*immediate=*/true);
                }
            }
            if (!is_expanded_) {
                ExpandTaskbarOverlay();
            } else {
                EvaluatePinOpenStateMachine();
            }
            StartOrStopFrameTimer();
        }
    } else if (msg == WM_MOUSELEAVE) {
        mouse_leave_tracked_ = false;
        if (is_expanded_ && IsCursorPhysicallyInsideTaskbar()) {
            // Cursor moved upward into the expanding taskbar while window rect was still animating
            is_mouse_inside_ = true;
        } else {
            is_mouse_inside_ = false;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
            EvaluatePinOpenStateMachine();
        }
    } else if (msg == WM_TIMER) {
        if (wparam == kTimerIdFrameTick) {
            OnFrameTimerTick();
            return 0;
        }
        if (wparam == kTimerIdCollapseDelay) {
            CollapseTaskbarIfAllowed();
            return 0;
        }
        if (wparam == kTimerIdAutoHideEdgePoll) {
            OnAutoHideEdgePollTick();
            return 0;
        }
        if (wparam == kTimerIdTrayYieldWatch) {
            if (tray_yield_tick_cb_) {
                tray_yield_tick_cb_();
            } else {
                SetTrayZOrderYielded(false);
            }
            return 0;
        }
        if (wparam == kTimerIdClockMinuteAlign) {
            bool need_repaint = false;
            if (status_strip_) {
                const auto clock_res = status_strip_->RefreshClockText(false);
                if (clock_res.width_changed) {
                    UpdateWindowBoundsForState(false);
                    need_repaint = true;
                } else if (clock_res.text_changed) {
                    status_strip_->InvalidateClockRect();
                    need_repaint = true;
                }
                if (clock_res.minute_changed) {
                    if (status_strip_->RefreshImeState()) {
                        need_repaint = true;
                    }
                }
            }
            ArmMinuteAlignedClockTimer();
            if (need_repaint || surface_.HasDirtyRegion()) {
                PaintTaskbarFrame();
            }
            return 0;
        }
        if (wparam == kTimerIdImeProbeStage1 || wparam == kTimerIdImeProbeStage2) {
            ::KillTimer(GetHwnd(), wparam);
            if (status_strip_ && status_strip_->RefreshImeState()) {
                PaintTaskbarFrame();
            }
            return 0;
        }
    } else if (msg == WM_POWERBROADCAST) {
        if (wparam == PBT_POWERSETTINGCHANGE && lparam != 0) {
            const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
            if (pbs->PowerSetting == GUID_SESSION_DISPLAY_STATUS &&
                pbs->DataLength >= sizeof(DWORD)) {
                const DWORD disp_state = *reinterpret_cast<const DWORD*>(pbs->Data);
                const bool now_off = (disp_state == 0);
                if (is_display_off_ != now_off) {
                    is_display_off_ = now_off;
                    if (is_display_off_) {
                        if (hover_tooltip_cb_) {
                            hover_tooltip_cb_({});
                        }
                        ::KillTimer(GetHwnd(), kTimerIdClockMinuteAlign);
                        ::KillTimer(GetHwnd(), kTimerIdImeProbeStage1);
                        ::KillTimer(GetHwnd(), kTimerIdImeProbeStage2);
                        if (tray_z_order_yielded_ || tray_yield_timer_running_) {
                            if (non_tray_interaction_cb_) {
                                non_tray_interaction_cb_();
                            }
                            if (tray_z_order_yielded_ || tray_yield_timer_running_) {
                                SetTrayZOrderYielded(false);
                            }
                        }
                        SyncAutoHideEdgePollTimer();
                        StartOrStopFrameTimer();
                    } else {
                        if (IsUsingHalfHiddenStrip() && !is_fullscreen_retreated_ &&
                            half_strip_ && half_strip_->IsValid() && half_strip_->IsVisible() &&
                            (::GetWindowLongPtrW(half_strip_->GetHwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
                            half_strip_->SetZOrder(
                                HWND_TOPMOST,
                                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                        } else if (!tray_z_order_yielded_ && !is_fullscreen_retreated_ && IsValid() &&
                            IsVisible() &&
                            (::GetWindowLongPtrW(GetHwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
                            SetZOrder(
                                HWND_TOPMOST,
                                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                        }
                        if (status_strip_) {
                            const auto clock_res = status_strip_->RefreshClockText(false);
                            if (clock_res.width_changed) {
                                (void)SyncHorizontalStripBudgets();
                            }
                            status_strip_->RefreshBatteryState();
                            (void)status_strip_->RefreshImeState();
                        }
                        ArmMinuteAlignedClockTimer();
                        SyncAutoHideEdgePollTimer();
                        StartOrStopFrameTimer();
                        widget_host_.InvalidateAll();
                        PaintTaskbarFrame();
                    }
                }
            }
            return TRUE;
        }
        if (wparam == PBT_APMPOWERSTATUSCHANGE) {
            StartOrStopFrameTimer();
            if (!is_display_off_ && status_strip_ && status_strip_->RefreshBatteryState()) {
                PaintTaskbarFrame();
            }
            return TRUE;
        }
        if (wparam == PBT_APMRESUMEAUTOMATIC ||
            wparam == PBT_APMRESUMESUSPEND) {
            if (status_strip_) {
                const auto clock_res = status_strip_->RefreshClockText(false);
                if (clock_res.width_changed) {
                    (void)SyncHorizontalStripBudgets();
                }
                status_strip_->RefreshBatteryState();
                (void)status_strip_->RefreshImeState();
            }
            ArmMinuteAlignedClockTimer();
            StartOrStopFrameTimer();
            widget_host_.InvalidateAll();
            PaintTaskbarFrame();
            return TRUE;
        }
    } else if (msg == WM_TIMECHANGE || msg == WM_INPUTLANGCHANGE) {
        if (status_strip_) {
            const auto clock_res = status_strip_->RefreshClockText(false);
            if (clock_res.width_changed) {
                (void)SyncHorizontalStripBudgets();
            }
            (void)status_strip_->RefreshImeState();
        }
        ArmMinuteAlignedClockTimer();
        widget_host_.InvalidateAll();
        PaintTaskbarFrame();
    }

    // 5. Route UI events to WidgetHost
    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        StartOrStopFrameTimer();
        if (surface_.HasDirtyRegion()) {
            PaintTaskbarFrame();
        }
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

} // namespace liteshell::modules::taskbar
