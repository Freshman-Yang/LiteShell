#include "os/pch.h"
#include "StartBottomBarView.h"
#include "common/I18n.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/DesktopNamespaceModel.h"

#include <cwctype>

namespace liteshell::modules {

namespace {

constexpr std::array<BottomBarFocusStop, 2> kOrderedStops = {
    BottomBarFocusStop::UserCard,
    BottomBarFocusStop::PowerButton,
};

[[nodiscard]] size_t FindStopOrderIndex(BottomBarFocusStop stop) noexcept {
    for (size_t i = 0; i < kOrderedStops.size(); ++i) {
        if (kOrderedStops[i] == stop) {
            return i;
        }
    }
    return 0;
}

} // namespace

StartBottomBarView::StartBottomBarView() {
    SetId("start.bottom_bar");
    SetFocusable(true, 2);

    // Zero-RPC instant environment fallback at boot; full display name & avatar load on-demand
    wchar_t env_user[256]{};
    const DWORD len =
        ::GetEnvironmentVariableW(L"USERNAME", env_user, static_cast<DWORD>(std::size(env_user)));
    user_profile_.display_name =
        (len > 0 && len < std::size(env_user)) ? std::wstring(env_user, len) : L"User";
    user_profile_.is_remote_session = os::PowerAndSession::IsRemoteDesktopSession();
}

void StartBottomBarView::BindServices(
    core::ThreadPool* thread_pool,
    core::TextureResourcePool* texture_pool,
    core::EventBus* event_bus) {
    thread_pool_ = thread_pool;
    texture_pool_ = texture_pool;
    event_bus_ = event_bus;
}

void StartBottomBarView::SetUserDisplayOptions(bool hide_avatar, bool hide_name) {
    const bool avatar_changed = (hide_user_avatar_ != hide_avatar);
    const bool name_changed = (hide_user_name_ != hide_name);
    if (!avatar_changed && !name_changed) {
        return;
    }

    hide_user_avatar_ = hide_avatar;
    hide_user_name_ = hide_name;

    if (hide_user_avatar_ && avatar_texture_key_ != 0) {
        if (texture_pool_ != nullptr) {
            (void)texture_pool_->EvictDynamic(avatar_texture_key_);
            texture_pool_->InvalidateKey(avatar_texture_key_);
        }
        avatar_texture_key_ = 0;
        avatar_loaded_px_ = 0;
    }

    Invalidate();
}

std::wstring StartBottomBarView::ExtractUserInitial(std::wstring_view display_name) {
    for (size_t i = 0; i < display_name.size(); ++i) {
        const wchar_t ch = display_name[i];
        if (std::iswspace(ch) != 0) {
            continue;
        }
        if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < display_name.size()) {
            const wchar_t lo = display_name[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                return std::wstring(display_name.substr(i, 2));
            }
        }
        return std::wstring(1, static_cast<wchar_t>(::towupper(ch)));
    }
    return {};
}

std::wstring StartBottomBarView::ResolveQuickAccessFolderTarget(BottomBarFocusStop /*stop*/) {
    return {};
}

void StartBottomBarView::RefreshUserProfileAsync() {
    user_profile_.is_remote_session = os::PowerAndSession::IsRemoteDesktopSession();

    const bool want_avatar = !hide_user_avatar_;
    const bool want_name = !hide_user_name_;
    if (!want_avatar && !want_name) {
        return;
    }

    const uint32_t dpi = (GetHost() != nullptr) ? GetHost()->GetDpi() : kDefaultSystemDpi;
    const uint32_t avatar_px = static_cast<uint32_t>(
        (std::max)(24, DipToPhysical(kAvatarDiameterDip, dpi)));

    if (profile_loaded_once_) {
        if (!want_avatar || !user_profile_.HasCustomAvatar()) {
            return;
        }
        if (avatar_loaded_px_ == avatar_px &&
            avatar_texture_key_ != 0 && texture_pool_ != nullptr &&
            texture_pool_->FindTexture(avatar_texture_key_) != nullptr) {
            return;
        }
    }

    bool expected = false;
    if (!profile_query_in_flight_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    const uint32_t decode_bound_px = avatar_px * 3u;

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* bus = event_bus_;

    auto task = [weak_self, bus, avatar_px, decode_bound_px, want_avatar]() {
        if (weak_self.expired()) {
            return;
        }

        os::UserProfileInfo info = os::PowerAndSession::QueryCurrentUserProfile();
        core::CpuBitmapData circular_avatar{};

        if (want_avatar && info.HasCustomAvatar()) {
            auto decoded = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                info.avatar_image_path, decode_bound_px, decode_bound_px);
            if (decoded.IsOk() && decoded.Value().IsValid()) {
                circular_avatar = CropBitmapToAntialiasedCircle(decoded.Value(), avatar_px);
            }
        }

        auto apply_on_main = [weak_self,
                              avatar_px,
                              profile = std::move(info),
                              avatar_data = std::move(circular_avatar)]() mutable {
            auto locked = weak_self.lock();
            if (!locked) {
                return;
            }
            auto* self = static_cast<StartBottomBarView*>(locked.get());
            self->profile_query_in_flight_.store(false, std::memory_order_release);
            self->profile_loaded_once_ = true;
            self->user_profile_ = std::move(profile);
            self->avatar_loaded_px_ = avatar_px;

            if (!self->hide_user_avatar_ && avatar_data.IsValid() && self->texture_pool_ != nullptr) {
                const uint64_t key = core::TextureResourcePool::ComputeTextureKey(
                    L"start.user_avatar." + self->user_profile_.sid_string,
                    avatar_data.width);
                if (self->texture_pool_->PutTextureFromPixels(
                        key,
                        avatar_data,
                        core::TextureCacheTier::DynamicLru,
                        false) != nullptr) {
                    self->avatar_texture_key_ = key;
                }
            }
            self->Invalidate();
        };

        if (bus != nullptr && !bus->IsMainThread()) {
            bus->PostCallbackToMainThread(std::move(apply_on_main));
        } else {
            apply_on_main();
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(task));
    } else {
        task();
    }
}

void StartBottomBarView::FocusStop(BottomBarFocusStop stop) {
    focused_stop_ = stop;
    show_keyboard_focus_ring_ = true;
    RequestFocus();
    Invalidate();
}

void StartBottomBarView::ExecuteAccountAction(AccountMenuAction action) {
    if (on_dismiss_start_menu_) {
        on_dismiss_start_menu_();
    }

    if (on_account_action_override_) {
        on_account_action_override_(action);
        return;
    }

    switch (action) {
        case AccountMenuAction::Lock:
            (void)os::PowerAndSession::LockScreen();
            break;
        case AccountMenuAction::SignOut:
            (void)os::PowerAndSession::SignOutSession();
            break;
        case AccountMenuAction::SwitchUser:
            // Disconnects active console session to LogonUI User Switcher without closing apps;
            // falls back to LockWorkStation if Fast User Switching is disabled by group policy.
            if (!::WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, FALSE)) {
                (void)os::PowerAndSession::LockScreen();
            }
            break;
        case AccountMenuAction::DisconnectRemote:
            (void)os::PowerAndSession::DisconnectRemoteSession();
            break;
        case AccountMenuAction::AccountSettings:
            os::ProcessLauncher::OpenUriAsync(L"ms-settings:yourinfo");
            break;
    }
}

void StartBottomBarView::ExecutePowerAction(PowerMenuAction action, bool shift_pressed) {
    if (on_dismiss_start_menu_) {
        on_dismiss_start_menu_();
    }

    if (on_power_action_override_) {
        on_power_action_override_(action, shift_pressed);
        return;
    }

    switch (action) {
        case PowerMenuAction::Sleep:
            (void)os::PowerAndSession::EnterSleep();
            break;
        case PowerMenuAction::Hibernate:
            (void)os::PowerAndSession::EnterHibernate();
            break;
        case PowerMenuAction::Shutdown:
            (void)os::PowerAndSession::ShutdownSystem(shift_pressed);
            break;
        case PowerMenuAction::Restart:
            (void)os::PowerAndSession::RestartSystem(shift_pressed);
            break;
        case PowerMenuAction::UpdateAndShutdown:
            (void)os::PowerAndSession::ShutdownAndInstallUpdates();
            break;
        case PowerMenuAction::UpdateAndRestart:
            (void)os::PowerAndSession::RestartAndInstallUpdates(shift_pressed);
            break;
    }
}

void StartBottomBarView::TriggerQuickFolderButton(BottomBarFocusStop stop) {
    const std::wstring target_folder = ResolveQuickAccessFolderTarget(stop);
    if (target_folder.empty()) {
        return;
    }

    HMONITOR launch_mon = nullptr;
    if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
        launch_mon = ::MonitorFromWindow(GetHost()->GetHwnd(), MONITOR_DEFAULTTONEAREST);
    }

    if (on_dismiss_start_menu_) {
        on_dismiss_start_menu_();
    }

    if (on_quick_folder_invoked_) {
        on_quick_folder_invoked_(stop, target_folder);
    }

    if (event_bus_ != nullptr) {
        events::RequestNavigateAndSelectEvent nav{};
        nav.folderOrVirtualPath = target_folder;
        nav.openInNewTab = true;
        nav.forceNewWindow = false;
        nav.preferredMonitor = launch_mon;
        event_bus_->Publish(nav);
    }
}

RectF StartBottomBarView::GetPowerButtonRectLocal() const noexcept {
    const RectF bounds = GetLocalBounds();
    const float top = (bounds.Height() - kRightIconButtonSizeDip) * 0.5f;
    return RectF::FromXYWH(
        bounds.right - kHorizontalPaddingDip - kRightIconButtonSizeDip,
        top,
        kRightIconButtonSizeDip,
        kRightIconButtonSizeDip);
}

RectF StartBottomBarView::GetUserCardRectLocal() const noexcept {
    const RectF bounds = GetLocalBounds();
    if (hide_user_name_) {
        const float btn_size = 40.0f;
        const float top = (bounds.Height() - btn_size) * 0.5f;
        return RectF::FromXYWH(kHorizontalPaddingDip, top, btn_size, btn_size);
    }
    const float card_h = hide_user_avatar_ ? 38.0f : 42.0f;
    const float top = (bounds.Height() - card_h) * 0.5f;
    const float max_right = GetPowerButtonRectLocal().left - 12.0f;
    const float avail_w = (std::max)(88.0f, max_right - kHorizontalPaddingDip);
    const float max_card_w = (std::min)(hide_user_avatar_ ? 192.0f : 216.0f, avail_w);
    const float min_card_w = (std::min)(hide_user_avatar_ ? 56.0f : 80.0f, max_card_w);

    float text_w_dip = 0.0f;
    const uint32_t dpi = (GetHost() != nullptr) ? GetHost()->GetDpi() : kDefaultSystemDpi;
    auto* brushes = (GetHost() != nullptr) ? GetHost()->GetBrushes() : nullptr;
    const uint64_t typography_gen = (brushes != nullptr) ? brushes->GetTypographyGeneration() : 0;
    if (cached_name_width_dip_ >= 0.0f &&
        cached_measured_dpi_ == dpi &&
        cached_measured_typography_gen_ == typography_gen &&
        cached_measured_name_ == user_profile_.display_name) {
        text_w_dip = cached_name_width_dip_;
    } else if (brushes != nullptr) {
        if (auto layout = brushes->CreateTextLayout(
                user_profile_.display_name,
                TextFormatRole::Body,
                1024.0f,
                card_h,
                false)) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                text_w_dip = std::ceil((std::max)(0.0f, metrics.widthIncludingTrailingWhitespace));
                cached_measured_name_ = user_profile_.display_name;
                cached_measured_dpi_ = dpi;
                cached_measured_typography_gen_ = typography_gen;
                cached_name_width_dip_ = text_w_dip;
            }
        }
    } else {
        text_w_dip = static_cast<float>(user_profile_.display_name.size()) * 8.0f;
    }

    const float content_w = hide_user_avatar_
        ? (14.0f + text_w_dip + 14.0f)
        : (6.0f + kAvatarDiameterDip + 10.0f + text_w_dip + 14.0f);
    const float card_w = std::clamp(std::ceil(content_w), min_card_w, max_card_w);
    return RectF::FromXYWH(kHorizontalPaddingDip, top, card_w, card_h);
}

RectF StartBottomBarView::GetStopRectLocal(BottomBarFocusStop stop) const noexcept {
    switch (stop) {
        case BottomBarFocusStop::UserCard:
            return GetUserCardRectLocal();
        case BottomBarFocusStop::PowerButton:
        default:
            return GetPowerButtonRectLocal();
    }
}

RectI StartBottomBarView::GetStopScreenRect(BottomBarFocusStop stop) const noexcept {
    const RectF local_rc = GetStopRectLocal(stop);
    const PointF win_tl = LocalToWindow(PointF{local_rc.left, local_rc.top});
    const PointF win_br = LocalToWindow(PointF{local_rc.right, local_rc.bottom});
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return RectI{
            static_cast<int32_t>(win_tl.x),
            static_cast<int32_t>(win_tl.y),
            static_cast<int32_t>(win_br.x),
            static_cast<int32_t>(win_br.y),
        };
    }

    const uint32_t dpi = GetHost()->GetDpi();
    POINT tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(GetHost()->GetHwnd(), &tl);
    ::ClientToScreen(GetHost()->GetHwnd(), &br);
    return RectI{tl.x, tl.y, br.x, br.y};
}

PointI StartBottomBarView::GetStopTopLeftScreenPoint(BottomBarFocusStop stop) const noexcept {
    const RectI rc = GetStopScreenRect(stop);
    return PointI{rc.left, rc.top};
}

core::CpuBitmapData StartBottomBarView::CropBitmapToAntialiasedCircle(
    const core::CpuBitmapData& src,
    uint32_t target_diameter_px) {
    if (!src.IsValid() || target_diameter_px == 0) {
        return {};
    }

    const uint32_t crop_square = (std::min)(src.width, src.height);
    const uint32_t d = (std::min)(target_diameter_px, crop_square);
    if (d == 0) {
        return {};
    }

    core::CpuBitmapData out{};
    out.width = d;
    out.height = d;
    out.stride = d * 4;
    out.pixels_pbgra.resize(static_cast<size_t>(out.stride) * d, 0);

    const float radius = static_cast<float>(d) * 0.5f;
    const float cx = radius - 0.5f;
    const float cy = radius - 0.5f;
    const float src_off_x = static_cast<float>(src.width - crop_square) * 0.5f;
    const float src_off_y = static_cast<float>(src.height - crop_square) * 0.5f;
    const float scale = static_cast<float>(crop_square) / static_cast<float>(d);

    auto sample_bilinear = [&](float sx, float sy, uint8_t out_bgra[4]) noexcept {
        const float clamped_x = std::clamp(sx, 0.0f, static_cast<float>(src.width - 1));
        const float clamped_y = std::clamp(sy, 0.0f, static_cast<float>(src.height - 1));
        const uint32_t x0 = static_cast<uint32_t>(clamped_x);
        const uint32_t y0 = static_cast<uint32_t>(clamped_y);
        const uint32_t x1 = (std::min)(x0 + 1u, src.width - 1u);
        const uint32_t y1 = (std::min)(y0 + 1u, src.height - 1u);
        const float fx = clamped_x - static_cast<float>(x0);
        const float fy = clamped_y - static_cast<float>(y0);

        const uint8_t* r0 = src.pixels_pbgra.data() + static_cast<size_t>(y0) * src.stride;
        const uint8_t* r1 = src.pixels_pbgra.data() + static_cast<size_t>(y1) * src.stride;
        const uint8_t* p00 = r0 + static_cast<size_t>(x0) * 4u;
        const uint8_t* p10 = r0 + static_cast<size_t>(x1) * 4u;
        const uint8_t* p01 = r1 + static_cast<size_t>(x0) * 4u;
        const uint8_t* p11 = r1 + static_cast<size_t>(x1) * 4u;

        for (int c = 0; c < 4; ++c) {
            const float top = static_cast<float>(p00[c]) * (1.0f - fx) + static_cast<float>(p10[c]) * fx;
            const float bot = static_cast<float>(p01[c]) * (1.0f - fx) + static_cast<float>(p11[c]) * fx;
            const float val = top * (1.0f - fy) + bot * fy;
            out_bgra[c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
        }
    };

    for (uint32_t y = 0; y < d; ++y) {
        uint8_t* dst_row = out.pixels_pbgra.data() + static_cast<size_t>(y) * out.stride;

        for (uint32_t x = 0; x < d; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float dy = static_cast<float>(y) - cy;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float coverage = std::clamp(radius - dist + 0.5f, 0.0f, 1.0f);

            if (coverage <= 0.0f) {
                continue;
            }

            uint8_t sampled[4]{};
            const float sx = src_off_x + (static_cast<float>(x) + 0.5f) * scale - 0.5f;
            const float sy = src_off_y + (static_cast<float>(y) + 0.5f) * scale - 0.5f;
            sample_bilinear(sx, sy, sampled);

            const size_t d_idx = static_cast<size_t>(x) * 4u;
            dst_row[d_idx + 0] = static_cast<uint8_t>(std::lround(static_cast<float>(sampled[0]) * coverage));
            dst_row[d_idx + 1] = static_cast<uint8_t>(std::lround(static_cast<float>(sampled[1]) * coverage));
            dst_row[d_idx + 2] = static_cast<uint8_t>(std::lround(static_cast<float>(sampled[2]) * coverage));
            dst_row[d_idx + 3] = static_cast<uint8_t>(std::lround(static_cast<float>(sampled[3]) * coverage));
        }
    }

    return out;
}

SizeF StartBottomBarView::Measure(const SizeF& available_size_dip) {
    return SizeF{available_size_dip.width, kPreferredHeightDip};
}

std::wstring StartBottomBarView::GetTooltipTextAt(PointF local_pos_dip) const {
    const auto stop = HitTestStop(local_pos_dip);
    if (!stop.has_value()) {
        return {};
    }
    switch (*stop) {
        case BottomBarFocusStop::UserCard:
            if (hide_user_name_) {
                return std::wstring(TrZhEn(L"账户", L"Account"));
            }
            return user_profile_.display_name;
        case BottomBarFocusStop::PowerButton:
            return std::wstring(Tr(
                pending_update_reboot_
                    ? StringId::StartMenuPowerPendingUpdate
                    : StringId::StartMenuPower));
    }
    return {};
}

void StartBottomBarView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF bounds = GetLocalBounds();

    if (paint_top_divider_) {
        ColorRgba div_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        div_col.a *= ctx.accumulated_opacity;
        if (auto* div_br = ctx.brushes->GetOrCreateSolidBrush(div_col)) {
            const float stroke_w = 1.0f / (std::max)(1.0f, ctx.scale_factor);
            ctx.dc->DrawLine(
                D2D1::Point2F(0.0f, stroke_w * 0.5f),
                D2D1::Point2F(bounds.right, stroke_w * 0.5f),
                div_br,
                stroke_w);
        }
    }

    auto draw_stop_plate = [&](const RectF& rc, BottomBarFocusStop stop, float corner_rad) {
        const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
            D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), corner_rad, corner_rad);

        if (pressed_stop_ == stop) {
            ColorRgba c = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
            c.a *= ctx.accumulated_opacity;
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(c)) {
                ctx.dc->FillRoundedRectangle(rrect, br);
            }
        } else if (hovered_stop_ == stop) {
            ColorRgba c = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            c.a *= ctx.accumulated_opacity;
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(c)) {
                ctx.dc->FillRoundedRectangle(rrect, br);
            }
        }

        if (show_keyboard_focus_ring_ && IsFocused() && focused_stop_ == stop) {
            ColorRgba fc = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            fc.a *= ctx.accumulated_opacity;
            if (auto* fbr = ctx.brushes->GetOrCreateSolidBrush(fc)) {
                ctx.dc->DrawRoundedRectangle(rrect, fbr, 1.5f);
            }
        }
    };

    // 1. Left: User Profile Pill Button (respecting hide_user_avatar_ & hide_user_name_)
    const RectF user_rc = GetUserCardRectLocal();
    draw_stop_plate(user_rc, BottomBarFocusStop::UserCard, user_rc.Height() * 0.5f);

    const bool draw_circle_slot = !hide_user_avatar_ || hide_user_name_;
    float avatar_right_edge = user_rc.left;

    if (draw_circle_slot) {
        const float avatar_x = hide_user_name_
            ? (user_rc.Center().x - kAvatarDiameterDip * 0.5f)
            : (user_rc.left + 6.0f);
        const float avatar_y = user_rc.Center().y - kAvatarDiameterDip * 0.5f;
        const RectF avatar_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
            RectF::FromXYWH(avatar_x, avatar_y, kAvatarDiameterDip, kAvatarDiameterDip),
            ctx.dpi);
        avatar_right_edge = avatar_rc.right;
        const D2D1_ELLIPSE avatar_ellipse = D2D1::Ellipse(
            D2D1::Point2F(avatar_rc.Center().x, avatar_rc.Center().y),
            avatar_rc.Width() * 0.5f,
            avatar_rc.Height() * 0.5f);

        ID2D1Bitmap1* avatar_bmp = nullptr;
        if (!hide_user_avatar_ && avatar_texture_key_ != 0 && texture_pool_ != nullptr) {
            avatar_bmp = texture_pool_->FindTexture(avatar_texture_key_);
        }
        const uint32_t desired_avatar_px = static_cast<uint32_t>(
            (std::max)(24, DipToPhysical(kAvatarDiameterDip, ctx.dpi)));
        if (!hide_user_avatar_ && profile_loaded_once_ && user_profile_.HasCustomAvatar() &&
            (avatar_loaded_px_ != desired_avatar_px ||
             (avatar_texture_key_ != 0 && avatar_bmp == nullptr))) {
            RefreshUserProfileAsync();
        }

        if (avatar_bmp != nullptr) {
            const D2D1_SIZE_U bmp_px = avatar_bmp->GetPixelSize();
            const uint32_t dest_w_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(avatar_rc.Width(), ctx.dpi)));
            const uint32_t dest_h_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(avatar_rc.Height(), ctx.dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
            ctx.dc->DrawBitmap(
                avatar_bmp,
                D2D1::RectF(avatar_rc.left, avatar_rc.top, avatar_rc.right, avatar_rc.bottom),
                ctx.accumulated_opacity,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            ColorRgba ring_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
            ring_col.a *= ctx.accumulated_opacity;
            if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ring_col)) {
                ctx.dc->DrawEllipse(avatar_ellipse, ring_br, 1.0f);
            }
        } else {
            ColorRgba badge_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
            badge_bg.a = 0.24f * ctx.accumulated_opacity;
            if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(badge_bg)) {
                ctx.dc->FillEllipse(avatar_ellipse, bg_br);
            }
            ColorRgba ring_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
            ring_col.a *= ctx.accumulated_opacity;
            if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ring_col)) {
                ctx.dc->DrawEllipse(avatar_ellipse, ring_br, 1.0f);
            }

            const std::wstring initial = (!hide_user_avatar_ && !hide_user_name_)
                ? ExtractUserInitial(user_profile_.display_name)
                : std::wstring{};
            if (!initial.empty()) {
                if (auto init_layout = ctx.brushes->CreateTextLayout(
                        initial,
                        TextFormatRole::BodyStrong,
                        avatar_rc.Width(),
                        avatar_rc.Height(),
                        false)) {
                    init_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    init_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ColorRgba ic_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
                    ic_col.a *= ctx.accumulated_opacity;
                    if (auto* ic_br = ctx.brushes->GetOrCreateSolidBrush(ic_col)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(avatar_rc.left, avatar_rc.top),
                            init_layout.Get(),
                            ic_br,
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    }
                }
            } else {
                ColorRgba sym_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
                sym_col.a *= ctx.accumulated_opacity;
                if (auto* sym_br = ctx.brushes->GetOrCreateSolidBrush(sym_col)) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::UserFolder,
                        avatar_rc,
                        sym_br,
                        15.0f);
                }
            }
        }
    }

    if (!hide_user_name_) {
        const float name_left = draw_circle_slot
            ? (avatar_right_edge + 10.0f)
            : (user_rc.left + 14.0f);
        const float name_max_w = (std::max)(24.0f, user_rc.right - name_left - 12.0f);
        if (auto name_layout = ctx.brushes->CreateTextLayout(
                user_profile_.display_name,
                TextFormatRole::Body,
                name_max_w,
                user_rc.Height(),
                true)) {
            name_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ColorRgba name_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
            name_col.a *= ctx.accumulated_opacity;
            if (auto* name_br = ctx.brushes->GetOrCreateSolidBrush(name_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(name_left, user_rc.top),
                    name_layout.Get(),
                    name_br,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }

    ColorRgba icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    icon_col.a *= ctx.accumulated_opacity;
    ID2D1SolidColorBrush* icon_br = ctx.brushes->GetOrCreateSolidBrush(icon_col);

    auto draw_quick_icon_btn = [&](BottomBarFocusStop stop, wchar_t glyph_code) {
        const RectF rc = GetStopRectLocal(stop);
        draw_stop_plate(rc, stop, 6.0f);
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, glyph_code, rc, icon_br, 16.0f);
        }
    };

    // 2. Bottom-Right Power Button
    draw_quick_icon_btn(
        BottomBarFocusStop::PowerButton,
        static_cast<wchar_t>(FluentIconGlyph::PowerButton));

    if (pending_update_reboot_) {
        const RectF pwr_rc = GetStopRectLocal(BottomBarFocusStop::PowerButton);
        const D2D1_ELLIPSE dot = D2D1::Ellipse(
            D2D1::Point2F(pwr_rc.right - 7.5f, pwr_rc.top + 7.5f),
            3.5f,
            3.5f);
        ColorRgba dot_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Warning);
        dot_col.a *= ctx.accumulated_opacity;
        if (ID2D1SolidColorBrush* dot_br = ctx.brushes->GetOrCreateSolidBrush(dot_col)) {
            ctx.dc->FillEllipse(dot, dot_br);
        }
    }
}

void StartBottomBarView::OnMouseMove(ui::MouseEvent& event) {
    const auto hit = HitTestStop(event.local_pos_dip);
    if (hovered_stop_ != hit) {
        hovered_stop_ = hit;
        SetCursor(hit.has_value() ? ui::CursorType::Hand : ui::CursorType::Arrow);
        Invalidate();
    }
}

void StartBottomBarView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_stop_.has_value()) {
        hovered_stop_.reset();
        Invalidate();
    }
}

void StartBottomBarView::OnMouseDown(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left && event.button != ui::MouseButton::Right) {
        return;
    }
    if (pressed_button_.has_value()) {
        return;
    }
    const auto hit = HitTestStop(event.local_pos_dip);
    pressed_stop_ = hit;
    if (hit.has_value()) {
        pressed_button_ = event.button;
        focused_stop_ = *hit;
        show_keyboard_focus_ring_ = false;
        RequestFocus();
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void StartBottomBarView::OnMouseUp(ui::MouseEvent& event) {
    if (!pressed_button_.has_value() || event.button != *pressed_button_) {
        return;
    }
    const auto prev_pressed = pressed_stop_;
    pressed_stop_.reset();
    pressed_button_.reset();
    ReleaseMouseCapture();
    Invalidate();

    const auto hit = HitTestStop(event.local_pos_dip);
    if (prev_pressed.has_value() && hit == prev_pressed) {
        ActivateStop(*hit);
        event.handled = true;
    }
}

void StartBottomBarView::OnMouseCaptureLost() {
    if (pressed_stop_.has_value() || pressed_button_.has_value()) {
        pressed_stop_.reset();
        pressed_button_.reset();
        Invalidate();
    }
}

void StartBottomBarView::OnKeyDown(ui::KeyEvent& event) {
    const size_t idx = FindStopOrderIndex(focused_stop_);
    auto ensure_keyboard_ring = [this]() {
        if (!show_keyboard_focus_ring_) {
            show_keyboard_focus_ring_ = true;
            Invalidate();
        }
    };

    if (event.virtual_key == VK_TAB) {
        ensure_keyboard_ring();
        const bool forward = !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
        if (forward) {
            if (idx + 1 < kOrderedStops.size()) {
                focused_stop_ = kOrderedStops[idx + 1];
                Invalidate();
            } else if (on_tab_navigate_out_) {
                on_tab_navigate_out_(true);
            }
        } else {
            if (idx > 0) {
                focused_stop_ = kOrderedStops[idx - 1];
                Invalidate();
            } else if (on_tab_navigate_out_) {
                on_tab_navigate_out_(false);
            }
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_LEFT) {
        ensure_keyboard_ring();
        if (idx > 0) {
            focused_stop_ = kOrderedStops[idx - 1];
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_RIGHT) {
        ensure_keyboard_ring();
        if (idx + 1 < kOrderedStops.size()) {
            focused_stop_ = kOrderedStops[idx + 1];
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_UP) {
        ensure_keyboard_ring();
        if (on_tab_navigate_out_) {
            on_tab_navigate_out_(false);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
        ensure_keyboard_ring();
        ActivateStop(focused_stop_);
        event.handled = true;
    }
}

void StartBottomBarView::OnFocusGained() {
    if (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
        show_keyboard_focus_ring_ = true;
    }
    Invalidate();
}

void StartBottomBarView::OnFocusLost() {
    show_keyboard_focus_ring_ = false;
    Invalidate();
}

std::optional<BottomBarFocusStop> StartBottomBarView::HitTestStop(PointF local_pos_dip) const noexcept {
    for (const BottomBarFocusStop stop : kOrderedStops) {
        if (GetStopRectLocal(stop).Contains(local_pos_dip)) {
            return stop;
        }
    }
    return std::nullopt;
}

void StartBottomBarView::ActivateStop(BottomBarFocusStop stop) {
    switch (stop) {
        case BottomBarFocusStop::UserCard:
        case BottomBarFocusStop::PowerButton:
            if (on_open_menu_) {
                on_open_menu_(stop, GetStopScreenRect(stop));
            }
            return;
    }
}

} // namespace liteshell::modules
