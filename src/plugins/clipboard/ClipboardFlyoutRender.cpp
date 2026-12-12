#include "plugins/clipboard/ClipboardFlyoutWindow.h"

#include "core/render/BrushAndFontCache.h"
#include "core/render/TextureResourcePool.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace liteshell::plugins::clipboard {

using Microsoft::WRL::ComPtr;

namespace {

std::wstring FormatCardDisplayBody(const ClipItem& item) {
    if (IsFilesClipItem(item) && !item.filePaths.empty()) {
        std::wstring out = ClipI18n::Get().filesPrefix;
        const size_t max_show = (std::min<size_t>)(item.filePaths.size(), 3);
        for (size_t i = 0; i < max_show; ++i) {
            if (i > 0) out += L"\n";
            std::filesystem::path p(item.filePaths[i]);
            std::wstring leaf = p.filename().wstring();
            out += leaf.empty() ? item.filePaths[i] : leaf;
        }
        return out;
    }
    return item.previewText;
}

} // namespace

bool ClipboardFlyoutWindow::EnsureSurfaceBrushes() {
    if (!surface_.IsValid() || !ctx_.renderEngine) {
        return false;
    }
    // Share host RenderEngine's D2D1Factory1 and DeviceContext
    ID2D1Factory1* d2d_factory = ctx_.renderEngine->GetD2DFactory();
    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    if (!d2d_factory || !dc) {
        return false;
    }

    const uint64_t cur_gen = ctx_.renderEngine->GetDeviceGenerationId();
    if (!local_brush_ || !bitmap_brush_ || brush_generation_id_ != cur_gen) {
        local_brush_.Reset();
        bitmap_brush_.Reset();
        if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &local_brush_)) ||
            !local_brush_) {
            return false;
        }
        const D2D1_BITMAP_BRUSH_PROPERTIES1 props = D2D1::BitmapBrushProperties1(
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_INTERPOLATION_MODE_LINEAR);
        if (FAILED(dc->CreateBitmapBrush(nullptr, &props, nullptr, &bitmap_brush_)) || !bitmap_brush_) {
            return false;
        }
        brush_generation_id_ = cur_gen;
    }
    return true;
}

bool ClipboardFlyoutWindow::EnsureTextFormats() {
    if (!ctx_.renderEngine) {
        return false;
    }
    // Share host RenderEngine's IDWriteFactory
    IDWriteFactory* dwrite = ctx_.renderEngine->GetDWriteFactoryBase();
    if (!dwrite) {
        return false;
    }

    const auto& tr = ClipI18n::Get();
    if (title_format_ && tab_format_ && body_format_ && body_nowrap_format_ && empty_format_ &&
        small_btn_format_ && tooltip_format_ && icon_format_ && icon_small_format_ &&
        cached_locale_name_ == tr.localeName) {
        return true;
    }

    cached_locale_name_ = tr.localeName;
    text_layout_cache_.clear();
    text_layout_lru_.clear();

    const std::wstring icon_family = ctx_.brushFontCache
        ? ctx_.brushFontCache->GetResolvedIconFontFamily()
        : std::wstring(L"Segoe Fluent Icons");
    const ComPtr<IDWriteFontFallback> cjk_fallback = ctx_.brushFontCache
        ? ctx_.brushFontCache->GetCjkFontFallback()
        : nullptr;

    auto make_ui_fmt = [&](float sz, DWRITE_FONT_WEIGHT weight) -> ComPtr<IDWriteTextFormat> {
        ComPtr<IDWriteTextFormat> fmt;
        HRESULT hr = dwrite->CreateTextFormat(
            L"Segoe UI Variable Text", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, tr.localeName, &fmt);
        if (FAILED(hr) || !fmt) {
            (void)dwrite->CreateTextFormat(
                tr.fallbackFontFamily, nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, tr.localeName, &fmt);
        }
        if (fmt && cjk_fallback) {
            ComPtr<IDWriteTextFormat1> fmt1;
            if (SUCCEEDED(fmt.As(&fmt1)) && fmt1) {
                (void)fmt1->SetFontFallback(cjk_fallback.Get());
            }
        }
        return fmt;
    };

    auto make_icon_fmt = [&](float sz) -> ComPtr<IDWriteTextFormat> {
        ComPtr<IDWriteTextFormat> fmt;
        HRESULT hr = dwrite->CreateTextFormat(
            icon_family.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, tr.localeName, &fmt);
        if (FAILED(hr) || !fmt) {
            (void)dwrite->CreateTextFormat(
                L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, tr.localeName, &fmt);
        }
        if (fmt) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return fmt;
    };

    auto attach_ellipsis = [&](IDWriteTextFormat* fmt) {
        if (!fmt) return;
        ComPtr<IDWriteInlineObject> sign;
        if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            (void)fmt->SetTrimming(&trim, sign.Get());
        }
    };

    title_format_ = make_ui_fmt(14.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (title_format_) {
        title_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        title_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        title_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    tab_format_ = make_ui_fmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (tab_format_) {
        tab_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tab_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tab_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    body_format_ = make_ui_fmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (body_format_) {
        body_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        body_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        body_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        body_format_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 19.0f, 15.0f);
        attach_ellipsis(body_format_.Get());
    }

    body_nowrap_format_ = make_ui_fmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (body_nowrap_format_) {
        body_nowrap_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        body_nowrap_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        body_nowrap_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        body_nowrap_format_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 19.0f, 15.0f);
        attach_ellipsis(body_nowrap_format_.Get());
    }

    empty_format_ = make_ui_fmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (empty_format_) {
        empty_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        empty_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        empty_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }

    small_btn_format_ = make_ui_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (small_btn_format_) {
        small_btn_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        small_btn_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        small_btn_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        attach_ellipsis(small_btn_format_.Get());
    }

    tooltip_format_ = make_ui_fmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (tooltip_format_) {
        tooltip_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tooltip_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tooltip_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    icon_format_ = make_icon_fmt(14.5f);
    icon_small_format_ = make_icon_fmt(12.0f);

    return title_format_ && tab_format_ && body_format_ && body_nowrap_format_ && empty_format_ &&
           small_btn_format_ && tooltip_format_ && icon_format_ && icon_small_format_;
}

uint64_t ClipboardFlyoutWindow::ComputeClipThumbKey(
    uint64_t item_id, uint32_t target_w_px, uint32_t target_h_px) noexcept {
    const uint64_t w12 = static_cast<uint64_t>(target_w_px & 0xFFFU);
    const uint64_t h12 = static_cast<uint64_t>(target_h_px & 0xFFFU);
    uint64_t key = (0xC11BULL << 48) | ((item_id & 0xFFFFFFULL) << 24) | (w12 << 12) | h12;
    if (item_id > 0xFFFFFFULL) {
        key ^= (item_id * 0x9E3779B97F4A7C15ULL);
    }
    return key;
}

void ClipboardFlyoutWindow::TrackUploadedThumbnail(uint64_t key, uint64_t item_id) {
    if (auto it = uploaded_thumbs_.find(key); it != uploaded_thumbs_.end()) {
        it->second.item_id = item_id;
        uploaded_thumb_lru_.splice(uploaded_thumb_lru_.begin(), uploaded_thumb_lru_, it->second.lru_it);
        return;
    }

    while (uploaded_thumbs_.size() >= kMaxActiveClipThumbnails && !uploaded_thumb_lru_.empty()) {
        const uint64_t old_key = uploaded_thumb_lru_.back();
        uploaded_thumb_lru_.pop_back();
        uploaded_thumbs_.erase(old_key);
        if (ctx_.texturePool && ctx_.texturePool->IsInitialized()) {
            ctx_.texturePool->InvalidateKey(old_key);
        }
    }

    uploaded_thumb_lru_.push_front(key);
    uploaded_thumbs_.emplace(key, UploadedThumbEntry{item_id, uploaded_thumb_lru_.begin()});
}

ID2D1Bitmap1* ClipboardFlyoutWindow::ResolveOrUploadThumbnail(
    const ClipItem& item, float target_dip_w, float target_dip_h) {
    const std::wstring& rel_file =
        !item.thumbFileName.empty() ? item.thumbFileName : item.imageFileName;
    if (!HasClipPreviewImage(item) || rel_file.empty() ||
        !ctx_.texturePool || !ctx_.texturePool->IsInitialized()) {
        return nullptr;
    }

    const uint32_t w_px = static_cast<uint32_t>(std::clamp(DipToPx(target_dip_w), 16, 1024));
    const uint32_t h_px = static_cast<uint32_t>(std::clamp(DipToPx(target_dip_h), 16, 1024));
    const uint64_t key = ComputeClipThumbKey(item.id, w_px, h_px);

    if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
        TrackUploadedThumbnail(key, item.id);
        return existing;
    }

    std::wstring full_path = storage_.GetSafeFullPath(rel_file);
    if (full_path.empty() && !item.thumbFileName.empty() && !item.imageFileName.empty()) {
        full_path = storage_.GetSafeFullPath(item.imageFileName);
    }
    if (full_path.empty()) {
        return nullptr;
    }

    TrackUploadedThumbnail(key, item.id);

    if (ctx_.threadPool != nullptr) {
        const auto token = alive_token_;
        return ctx_.texturePool->RequestFileTextureAsync(
            key,
            std::filesystem::path(full_path),
            w_px,
            h_px,
            core::TextureCacheTier::DynamicLru,
            [this, token](uint64_t, ID2D1Bitmap1* bmp) {
                if (!bmp || !token || !token->alive.load(std::memory_order_acquire)) {
                    return;
                }
                EnqueueUiCompletion([this]() {
                    if (visible_) RenderFrame();
                });
            });
    }

    IWICImagingFactory* wic = ctx_.renderEngine ? ctx_.renderEngine->GetWicFactoryBase() : nullptr;
    auto decoded = core::TextureResourcePool::DecodeWicFileToCpuPixels(
        std::filesystem::path(full_path), w_px, h_px, wic);
    if (!decoded.IsOk()) {
        return nullptr;
    }
    return ctx_.texturePool->PutTextureFromPixels(
        key, decoded.Value(), core::TextureCacheTier::DynamicLru);
}

void ClipboardFlyoutWindow::EvictUploadedThumbnails() noexcept {
    if (ctx_.texturePool && ctx_.texturePool->IsInitialized()) {
        for (const auto& [key, entry] : uploaded_thumbs_) {
            (void)entry;
            ctx_.texturePool->InvalidateKey(key);
        }
    }
    uploaded_thumbs_.clear();
    try {
        uploaded_thumbs_.rehash(0);
    } catch (...) {
    }
    uploaded_thumb_lru_.clear();
}

bool ClipboardFlyoutWindow::EvictItemThumbnails(uint64_t item_id) noexcept {
    bool evicted_any = false;
    for (auto it = uploaded_thumbs_.begin(); it != uploaded_thumbs_.end();) {
        if (it->second.item_id == item_id) {
            const uint64_t key = it->first;
            if (ctx_.texturePool && ctx_.texturePool->IsInitialized()) {
                ctx_.texturePool->InvalidateKey(key);
            }
            uploaded_thumb_lru_.erase(it->second.lru_it);
            it = uploaded_thumbs_.erase(it);
            evicted_any = true;
        } else {
            ++it;
        }
    }
    if (uploaded_thumbs_.empty()) {
        try {
            uploaded_thumbs_.rehash(0);
        } catch (...) {
        }
    }
    return evicted_any;
}

IDWriteTextLayout* ClipboardFlyoutWindow::GetOrCreateCardTextLayout(
    const ClipItem& item, float max_width, float max_height, uint32_t max_lines) {
    const bool use_nowrap = item.isTabularPreview;
    IDWriteTextFormat* text_fmt = use_nowrap ? body_nowrap_format_.Get() : body_format_.Get();
    if (!text_fmt || !ctx_.renderEngine || max_width <= 4.0f || max_height <= 4.0f) {
        return nullptr;
    }
    IDWriteFactory* dwrite = ctx_.renderEngine->GetDWriteFactoryBase();
    if (!dwrite) {
        return nullptr;
    }

    if (auto it = text_layout_cache_.find(item.id); it != text_layout_cache_.end()) {
        auto& entry = it->second;
        if (entry.content_hash == item.contentHash &&
            std::abs(entry.layout_width - max_width) < 0.5f &&
            std::abs(entry.layout_height - max_height) < 0.5f &&
            entry.max_lines == max_lines &&
            entry.no_wrap == use_nowrap &&
            entry.layout) {
            text_layout_lru_.splice(text_layout_lru_.begin(), text_layout_lru_, entry.lru_it);
            return entry.layout.Get();
        }
        text_layout_lru_.erase(entry.lru_it);
        text_layout_cache_.erase(it);
    }

    std::wstring text = FormatCardDisplayBody(item);
    if (text.empty()) {
        return nullptr;
    }

    if (use_nowrap && max_lines > 0) {
        uint32_t seen_lines = 1;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == L'\n') {
                if (seen_lines >= max_lines) {
                    text.resize(i);
                    break;
                }
                ++seen_lines;
            }
        }
    }

    const float effective_max_h = (max_lines > 0)
        ? (std::min)(max_height, static_cast<float>(max_lines) * 19.0f + 1.0f)
        : max_height;

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            text_fmt,
            max_width,
            effective_max_h,
            &layout)) || !layout) {
        return nullptr;
    }

    if (text_layout_cache_.size() >= kMaxTextLayoutCache && !text_layout_lru_.empty()) {
        const uint64_t evict_id = text_layout_lru_.back();
        text_layout_lru_.pop_back();
        text_layout_cache_.erase(evict_id);
    }

    text_layout_lru_.push_front(item.id);
    TextLayoutCacheEntry entry{};
    entry.content_hash = item.contentHash;
    entry.layout_width = max_width;
    entry.layout_height = max_height;
    entry.max_lines = max_lines;
    entry.no_wrap = use_nowrap;
    entry.layout = std::move(layout);
    entry.lru_it = text_layout_lru_.begin();

    auto [ins_it, _] = text_layout_cache_.emplace(item.id, std::move(entry));
    return ins_it->second.layout.Get();
}

void ClipboardFlyoutWindow::RenderFrame() {
    if (!visible_ || !EnsureTextFormats()) {
        return;
    }

    surface_.Invalidate();
    if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }

    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    if (!dc || !EnsureSurfaceBrushes()) {
        (void)surface_.EndDrawAndPresent(false);
        return;
    }
    ID2D1SolidColorBrush* brush = local_brush_.Get();
    const auto& strings = ClipI18n::Get();

    // 0. Translucent frosted-glass window tint overlay (swap chain cleared to (0,0,0,0) above)
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    const float win_radius = palette_.window_corner_radius;
    const D2D1_ROUNDED_RECT win_rr = D2D1::RoundedRect(
        D2D1::RectF(0.0f, 0.0f, Layout::WINDOW_WIDTH, Layout::WINDOW_HEIGHT),
        win_radius,
        win_radius);
    brush->SetColor(D2D1::ColorF(
        palette_.window_tint.r,
        palette_.window_tint.g,
        palette_.window_tint.b,
        palette_.window_tint.a));
    dc->FillRoundedRectangle(win_rr, brush);

    if (entrance_anim_active_ && entrance_anim_progress_ < 1.0f) {
        const float y_off = Layout::ENTRANCE_SLIDE_DIP * (1.0f - entrance_anim_progress_);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, y_off));
    } else {
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    // 1. Top Title Bar (0..40 DIP) & Navigation Bar (40..76 DIP)
    DrawTopBar(dc, brush, strings);
    DrawNavBar(dc, brush, strings);

    // 2. Card Viewport (76..420 DIP)
    const D2D1_RECT_F viewport_clip = D2D1::RectF(
        0.0f, kViewportTopDip, Layout::WINDOW_WIDTH, Layout::WINDOW_HEIGHT);
    liteshell::core::PushPixelSnappedClip(dc, viewport_clip);

    const float total_h = list_layout_.CalculateTotalContentHeight(active_items_);

    if (active_items_.empty()) {
        if (empty_format_) {
            brush->SetColor(palette_.text_secondary);
            const D2D1_RECT_F empty_rc = D2D1::RectF(
                24.0f,
                kViewportTopDip,
                Layout::WINDOW_WIDTH - 24.0f,
                Layout::WINDOW_HEIGHT - 24.0f);
            dc->DrawText(
                strings.emptyHint,
                static_cast<UINT32>(std::wcslen(strings.emptyHint)),
                empty_format_.Get(),
                empty_rc,
                brush);
        }
    } else {
        list_layout_.EnsureLayoutCache(active_items_);
        const float view_start = (std::max)(0.0f, view_state_.scrollOffsetY);
        const float view_end = view_start + Layout::VIEWPORT_HEIGHT;
        const size_t first_idx = list_layout_.FindFirstVisibleCandidateIndex(view_start);

        for (size_t i = first_idx; i < active_items_.size(); ++i) {
            const float content_top = list_layout_.GetItemTopY(i);
            if (content_top > view_end) {
                break;
            }
            const ClipItem& item = active_items_[i];
            const float card_h = GetClipCardHeight(item);
            if (content_top + card_h < view_start) {
                continue;
            }
            const float screen_top = kViewportTopDip + (content_top - view_start);
            DrawClipboardCard(dc, brush, item, screen_top, card_h, strings);
        }
    }

    dc->PopAxisAlignedClip();

    // 3. Scrollbar & Drag-Drop Indicator
    DrawScrollbarAndDropIndicator(dc, brush, total_h);

    // 4. Crisp 1-DIP outer frame inner border (#FFFFFF19 dark / #00000014 light)
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    brush->SetColor(palette_.window_border);
    const D2D1_ROUNDED_RECT frame_rr = D2D1::RoundedRect(
        D2D1::RectF(0.5f, 0.5f, Layout::WINDOW_WIDTH - 0.5f, Layout::WINDOW_HEIGHT - 0.5f),
        win_radius,
        win_radius);
    dc->DrawRoundedRectangle(frame_rr, brush, 1.0f);

    (void)surface_.EndDrawAndPresent(false);

    // 5. External non-activating hover action tooltip (Pin/Unpin, Paste as Plain Text, Delete)
    UpdateActionTooltip(strings);
}

void ClipboardFlyoutWindow::DrawTopBar(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* brush,
    const ClipLocalizedStrings& strings) {
    if (title_format_) {
        const D2D1_RECT_F title_rc = D2D1::RectF(
            16.0f, 0.0f, Layout::WINDOW_WIDTH - 16.0f, Layout::TOP_BAR_HEIGHT);
        brush->SetColor(palette_.text_primary);
        dc->DrawText(
            strings.appTitle,
            static_cast<UINT32>(std::wcslen(strings.appTitle)),
            title_format_.Get(),
            title_rc,
            brush);
    }
}

void ClipboardFlyoutWindow::DrawNavBar(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* brush,
    const ClipLocalizedStrings& strings) {
    // 1. Segmented Pill Track container
    const D2D1_ROUNDED_RECT track_rr = D2D1::RoundedRect(kNavSegmentTrackRect, 6.0f, 6.0f);
    brush->SetColor(palette_.nav_track_bg);
    dc->FillRoundedRectangle(track_rr, brush);
    brush->SetColor(palette_.nav_track_border);
    dc->DrawRoundedRectangle(track_rr, brush, 1.0f);

    // 2. History Tab Icon Button (\xF0E3)
    const bool hist_active = (view_state_.activeTab == Tab::History);
    const bool hist_hovered = (view_state_.hoveredRegion == HitRegionType::TabHistory);
    if (hist_active) {
        const D2D1_ROUNDED_RECT active_rr = D2D1::RoundedRect(kTabHistoryRect, 5.0f, 5.0f);
        brush->SetColor(palette_.nav_active_pill_bg);
        dc->FillRoundedRectangle(active_rr, brush);
        brush->SetColor(palette_.nav_active_pill_border);
        dc->DrawRoundedRectangle(active_rr, brush, 1.0f);
    } else if (hist_hovered) {
        brush->SetColor(palette_.subtle_hover_fill);
        dc->FillRoundedRectangle(D2D1::RoundedRect(kTabHistoryRect, 5.0f, 5.0f), brush);
    }
    if (ctx_.brushFontCache != nullptr) {
        brush->SetColor((hist_active || hist_hovered) ? palette_.text_primary : palette_.text_secondary);
        ctx_.brushFontCache->DrawIconGlyph(
            dc,
            core::FluentIconGlyph::ClipboardList,
            RectF{kTabHistoryRect.left, kTabHistoryRect.top, kTabHistoryRect.right, kTabHistoryRect.bottom},
            brush,
            14.5f);
    } else if (icon_format_) {
        brush->SetColor((hist_active || hist_hovered) ? palette_.text_primary : palette_.text_secondary);
        dc->DrawText(FluentIcons::HistoryTab, 1, icon_format_.Get(), kTabHistoryRect, brush);
    }

    // 3. Pinned Tab Icon Button (\xE718)
    const bool pin_active = (view_state_.activeTab == Tab::Pinned);
    const bool pin_hovered = (view_state_.hoveredRegion == HitRegionType::TabPinned);
    if (pin_active) {
        const D2D1_ROUNDED_RECT active_rr = D2D1::RoundedRect(kTabPinnedRect, 5.0f, 5.0f);
        brush->SetColor(palette_.nav_active_pill_bg);
        dc->FillRoundedRectangle(active_rr, brush);
        brush->SetColor(palette_.nav_active_pill_border);
        dc->DrawRoundedRectangle(active_rr, brush, 1.0f);
    } else if (pin_hovered) {
        brush->SetColor(palette_.subtle_hover_fill);
        dc->FillRoundedRectangle(D2D1::RoundedRect(kTabPinnedRect, 5.0f, 5.0f), brush);
    }
    if (ctx_.brushFontCache != nullptr) {
        brush->SetColor((pin_active || pin_hovered) ? palette_.text_primary : palette_.text_secondary);
        ctx_.brushFontCache->DrawIconGlyph(
            dc,
            core::FluentIconGlyph::Pin,
            RectF{kTabPinnedRect.left, kTabPinnedRect.top, kTabPinnedRect.right, kTabPinnedRect.bottom},
            brush,
            14.5f);
    } else if (icon_format_) {
        brush->SetColor((pin_active || pin_hovered) ? palette_.text_primary : palette_.text_secondary);
        dc->DrawText(FluentIcons::PinUnpinned, 1, icon_format_.Get(), kTabPinnedRect, brush);
    }

    // 4. Right-aligned "全部清除" (Clear All) button when list is non-empty
    if (!active_items_.empty()) {
        const bool clear_hovered = (view_state_.hoveredRegion == HitRegionType::ClearAllButton);
        const D2D1_ROUNDED_RECT clear_rr = D2D1::RoundedRect(kClearAllBtnRect, 5.0f, 5.0f);
        if (clear_hovered) {
            brush->SetColor(palette_.subtle_hover_fill);
            dc->FillRoundedRectangle(clear_rr, brush);
            brush->SetColor(palette_.card_border);
            dc->DrawRoundedRectangle(clear_rr, brush, 1.0f);
        }
        if (small_btn_format_) {
            brush->SetColor(clear_hovered ? palette_.text_primary : palette_.text_secondary);
            dc->DrawText(
                strings.clearAll,
                static_cast<UINT32>(std::wcslen(strings.clearAll)),
                small_btn_format_.Get(),
                kClearAllBtnRect,
                brush);
        }
    }

    // 5. Subtle header-to-viewport divider line (strengthened when scrolled)
    D2D1_COLOR_F div_col = palette_.divider_line;
    if (view_state_.scrollOffsetY <= 0.5f) {
        div_col.a *= 0.55f;
    }
    brush->SetColor(div_col);
    dc->DrawLine(
        D2D1::Point2F(12.0f, kViewportTopDip - 0.5f),
        D2D1::Point2F(Layout::WINDOW_WIDTH - 12.0f, kViewportTopDip - 0.5f),
        brush,
        1.0f);
}

void ClipboardFlyoutWindow::DrawClipboardCard(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* brush,
    const ClipItem& item,
    float card_top,
    float card_height,
    const ClipLocalizedStrings& strings) {
    constexpr float kCardRadius = 8.0f;
    const float card_left = Layout::LIST_PAD_HORZ;
    const float card_right = Layout::WINDOW_WIDTH - Layout::LIST_PAD_HORZ;
    const D2D1_RECT_F card_rc = D2D1::RectF(card_left, card_top, card_right, card_top + card_height);
    const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(card_rc, kCardRadius, kCardRadius);

    const bool is_selected = (view_state_.selectedItemId == item.id);
    const bool is_hovered = (view_state_.hoveredItemId == item.id);
    const bool is_dragging = (view_state_.draggingItemId == item.id);

    // 1. Subtle elevation drop shadow (omitted under translucent glass so card interiors stay clean and luminous)
    if (!palette_.translucent_glass) {
        brush->SetColor(palette_.card_shadow);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(card_rc.left, card_rc.top + 1.5f, card_rc.right, card_rc.bottom + 1.5f),
                kCardRadius,
                kCardRadius),
            brush);
    }

    // 2. Layered frosted surface card fill & 1px inner border
    D2D1_COLOR_F fill = palette_.card_bg;
    if (is_selected && is_hovered) fill = palette_.card_selected_hover_bg;
    else if (is_selected)           fill = palette_.card_selected_bg;
    else if (is_hovered)            fill = palette_.card_hover_bg;
    if (is_dragging)                fill.a *= 0.55f;

    brush->SetColor(fill);
    dc->FillRoundedRectangle(card_rr, brush);

    const D2D1_COLOR_F border_col = is_selected
        ? palette_.card_selected_border
        : (is_hovered ? palette_.card_hover_border : palette_.card_border);
    brush->SetColor(border_col);
    const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
        D2D1::RectF(card_rc.left + 0.5f, card_rc.top + 0.5f, card_rc.right - 0.5f, card_rc.bottom - 0.5f),
        kCardRadius - 0.5f,
        kCardRadius - 0.5f);
    dc->DrawRoundedRectangle(border_rr, brush, 1.0f);

    // 3. Left vertical accent pill when selected (3.0 x 22.0 DIP)
    if (is_selected) {
        const float mid_y = (card_rc.top + card_rc.bottom) * 0.5f;
        const D2D1_RECT_F pill_rc = D2D1::RectF(card_left + 3.0f, mid_y - 11.0f, card_left + 6.0f, mid_y + 11.0f);
        brush->SetColor(palette_.accent);
        dc->FillRoundedRectangle(D2D1::RoundedRect(pill_rc, 1.5f, 1.5f), brush);
    }

    // 4. Card body content (Image / Mixed Dynamic Left-Right / 3-Line Text)
    const float content_left = card_left + 12.0f;
    const float content_right = card_right - Layout::CARD_ACTION_WIDTH - 2.0f;

    if (IsImageClipItem(item)) {
        const D2D1_RECT_F img_rc = D2D1::RectF(
            content_left,
            card_top + 8.0f,
            content_right,
            card_top + card_height - 8.0f);
        ID2D1Bitmap1* bmp = ResolveOrUploadThumbnail(
            item, img_rc.right - img_rc.left, img_rc.bottom - img_rc.top);
        DrawRoundedThumbnail(dc, bmp, img_rc, 5.0f);
        if (!bmp && small_btn_format_) {
            brush->SetColor(palette_.text_muted);
            dc->DrawText(
                strings.imgPreviewUnavailable,
                static_cast<UINT32>(std::wcslen(strings.imgPreviewUnavailable)),
                small_btn_format_.Get(),
                img_rc,
                brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    } else if (IsMixedPreviewClipItem(item)) {
        constexpr float kColGap = 10.0f;
        constexpr float kMinActualTextW = 28.0f;
        constexpr float kMinImgBoxW = 24.0f;
        constexpr float kMinCompetingRatio = 0.30f;
        constexpr float kMaxCompetingRatio = 0.55f;

        const float total_w = (std::max)(120.0f, content_right - content_left);
        const float avail_w = (std::max)(110.0f, total_w - kColGap);
        const float thumb_top = card_top + 8.0f;
        const float thumb_bottom = card_top + card_height - 8.0f;
        const float thumb_h = (std::max)(24.0f, thumb_bottom - thumb_top);

        // 1. Natural aspect-fit width of the image at full card thumbnail height (144 DIP)
        float img_ar = 4.0f / 3.0f;
        if (item.imageWidth > 0 && item.imageHeight > 0) {
            img_ar = std::clamp(
                static_cast<float>(item.imageWidth) / static_cast<float>(item.imageHeight),
                0.17f,
                6.0f);
        }
        const float ideal_img_w = std::ceil(thumb_h * img_ar);
        const float free_text_w = std::floor((std::max)(0.0f, avail_w - ideal_img_w));

        // 2. Joint text-volume & image-aspect wrap width:
        //    - Portrait/square images automatically yield unused horizontal width to text (free_text_w)
        //    - Wide images compete smoothly in [30%, 55%] so medium text utilizes the 7-line height
        float est_run_dip = 0.0f;
        for (wchar_t ch : item.previewText) {
            if (ch >= 0xDC00U && ch <= 0xDFFFU) {
                continue;
            }
            if (ch == L'\n') {
                est_run_dip += 42.0f;
            } else if (std::iswspace(static_cast<wint_t>(ch))) {
                est_run_dip += 3.8f;
            } else if (ch <= 0x00FFU) {
                est_run_dip += 7.2f;
            } else {
                est_run_dip += 13.0f;
            }
            if (est_run_dip > 900.0f) {
                break;
            }
        }

        const float min_competing_w = std::floor(avail_w * kMinCompetingRatio);
        const float max_competing_w = std::floor(avail_w * kMaxCompetingRatio);
        const float competing_text_w = std::clamp(
            std::ceil(est_run_dip / 4.5f),
            min_competing_w,
            max_competing_w);

        const float max_allowed_text_w = (std::max)(min_competing_w, avail_w - kMinImgBoxW);
        const float layout_max_w = std::clamp(
            (std::max)(competing_text_w, free_text_w),
            min_competing_w,
            max_allowed_text_w);

        const float mixed_text_top = card_top + 11.0f;
        const float mixed_text_h = (std::max)(20.0f, card_height - 22.0f);
        IDWriteTextLayout* tl = GetOrCreateCardTextLayout(item, layout_max_w, mixed_text_h, 7);

        float actual_text_w = layout_max_w;
        if (tl) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) {
                float measured_w = std::ceil((std::max)(tm.width, tm.widthIncludingTrailingWhitespace)) + 2.0f;
                if (tm.lineCount > 7U) {
                    measured_w += 14.0f;
                }
                actual_text_w = std::clamp(measured_w, kMinActualTextW, layout_max_w);
            }
        }

        // 3. Compact left-aligned adjacent two-column placement regardless of which comes first
        const float max_thumb_w = (std::max)(kMinImgBoxW, avail_w - actual_text_w);
        const float thumb_w = std::clamp(ideal_img_w, kMinImgBoxW, max_thumb_w);

        D2D1_RECT_F thumb_rc{};
        float text_left = content_left;
        if (item.imageFirst) {
            thumb_rc = D2D1::RectF(content_left, thumb_top, content_left + thumb_w, thumb_bottom);
            text_left = thumb_rc.right + kColGap;
        } else {
            text_left = content_left;
            const float thumb_left = content_left + actual_text_w + kColGap;
            thumb_rc = D2D1::RectF(thumb_left, thumb_top, thumb_left + thumb_w, thumb_bottom);
        }

        if (tl) {
            const float mixed_clip_h = (std::min)(mixed_text_h, 7.0f * 19.0f + 1.0f);
            const D2D1_RECT_F mixed_clip = D2D1::RectF(
                text_left,
                mixed_text_top,
                text_left + layout_max_w,
                mixed_text_top + mixed_clip_h);
            liteshell::core::PushPixelSnappedClip(dc, mixed_clip);
            brush->SetColor(palette_.text_primary);
            dc->DrawTextLayout(
                D2D1::Point2F(text_left, mixed_text_top),
                tl,
                brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            dc->PopAxisAlignedClip();
        }

        ID2D1Bitmap1* bmp = ResolveOrUploadThumbnail(
            item, thumb_rc.right - thumb_rc.left, thumb_rc.bottom - thumb_rc.top);
        DrawRoundedThumbnail(dc, bmp, thumb_rc, 5.0f);
        if (!bmp && small_btn_format_) {
            brush->SetColor(palette_.text_muted);
            dc->DrawText(
                strings.imgPreviewUnavailable,
                static_cast<UINT32>(std::wcslen(strings.imgPreviewUnavailable)),
                small_btn_format_.Get(),
                thumb_rc,
                brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    } else {
        // 3 lines * 19.0 DIP uniform line spacing = 57.0 DIP; provide 58.0 DIP height centered at +9.5 DIP
        const float text_top = card_top + 9.5f;
        const float text_h = (std::max)(20.0f, card_height - 18.0f);
        const float text_w = (std::max)(40.0f, content_right - content_left);
        if (IDWriteTextLayout* tl = GetOrCreateCardTextLayout(item, text_w, text_h, 3)) {
            const float text_clip_h = (std::min)(text_h, 3.0f * 19.0f + 1.0f);
            const D2D1_RECT_F text_clip = D2D1::RectF(
                content_left,
                text_top,
                content_left + text_w,
                text_top + text_clip_h);
            liteshell::core::PushPixelSnappedClip(dc, text_clip);
            brush->SetColor(palette_.text_primary);
            dc->DrawTextLayout(
                D2D1::Point2F(content_left, text_top),
                tl,
                brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            dc->PopAxisAlignedClip();
        }
    }

    // 5. Right-side 3-button action strip (32 DIP wide):
    // Top: Pin/Unpin (\xE718 / \xE840), Middle: Plain-Text Paste (\xE8A5), Bottom: Delete (\xE74D)
    if (icon_small_format_) {
        const D2D1_RECT_F pin_rc = GetCardPinBtnRect(card_top);
        const D2D1_RECT_F plain_rc = GetCardPlainPasteBtnRect(card_top);
        const D2D1_RECT_F del_rc = GetCardDeleteBtnRect(card_top, card_height);

        if (is_hovered) {
            // Top: Pin / Unpin button
            const bool pin_hov = (view_state_.hoveredRegion == HitRegionType::CardPinButton);
            if (pin_hov) {
                brush->SetColor(palette_.action_hover_fill);
                dc->FillRoundedRectangle(D2D1::RoundedRect(pin_rc, 4.0f, 4.0f), brush);
            }
            const auto draw_card_glyph = [&](core::FluentIconGlyph g, const D2D1_RECT_F& rc, const wchar_t* fb) {
                if (ctx_.brushFontCache != nullptr) {
                    ctx_.brushFontCache->DrawIconGlyph(
                        dc, g, RectF{rc.left, rc.top, rc.right, rc.bottom}, brush, 12.0f);
                } else if (icon_small_format_) {
                    dc->DrawText(fb, 1, icon_small_format_.Get(), rc, brush);
                }
            };

            brush->SetColor(item.isPinned
                ? palette_.accent
                : (pin_hov ? palette_.text_primary : palette_.text_secondary));
            draw_card_glyph(
                item.isPinned ? core::FluentIconGlyph::Pinned : core::FluentIconGlyph::Pin,
                pin_rc,
                item.isPinned ? FluentIcons::PinPinned : FluentIcons::PinUnpinned);

            // Middle: Plain-Text Paste button (shown for text/rich-text items)
            if (CanPlainTextPaste(item)) {
                const bool plain_hov = (view_state_.hoveredRegion == HitRegionType::CardPlainPasteButton);
                if (plain_hov) {
                    brush->SetColor(palette_.action_hover_fill);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(plain_rc, 4.0f, 4.0f), brush);
                }
                brush->SetColor(plain_hov ? palette_.text_primary : palette_.text_secondary);
                draw_card_glyph(core::FluentIconGlyph::Document, plain_rc, FluentIcons::PlainText);
            }

            // Bottom: Delete button
            const bool del_hov = (view_state_.hoveredRegion == HitRegionType::CardDeleteButton);
            if (del_hov) {
                brush->SetColor(palette_.slide_delete_hover);
                dc->FillRoundedRectangle(D2D1::RoundedRect(del_rc, 4.0f, 4.0f), brush);
            }
            brush->SetColor(del_hov ? palette_.danger_red : palette_.text_secondary);
            draw_card_glyph(core::FluentIconGlyph::Delete, del_rc, FluentIcons::DeleteTrash);
        } else if (item.isPinned) {
            // Subtle pinned badge when card is not hovered
            brush->SetColor(palette_.pinned_badge_idle);
            if (ctx_.brushFontCache != nullptr) {
                ctx_.brushFontCache->DrawIconGlyph(
                    dc,
                    core::FluentIconGlyph::Pinned,
                    RectF{pin_rc.left, pin_rc.top, pin_rc.right, pin_rc.bottom},
                    brush,
                    12.0f);
            } else if (icon_small_format_) {
                dc->DrawText(
                    FluentIcons::PinPinned,
                    1,
                    icon_small_format_.Get(),
                    pin_rc,
                    brush);
            }
        }
    }
}

void ClipboardFlyoutWindow::DrawRoundedThumbnail(
    ID2D1DeviceContext* dc,
    ID2D1Bitmap1* bmp,
    const D2D1_RECT_F& container_rect,
    float radius) {
    if (!bmp || !bitmap_brush_) {
        return;
    }

    const D2D1_SIZE_F bmp_sz = bmp->GetSize();
    const float cw = container_rect.right - container_rect.left;
    const float ch = container_rect.bottom - container_rect.top;
    if (bmp_sz.width <= 0.0f || bmp_sz.height <= 0.0f || cw <= 1.0f || ch <= 1.0f) {
        return;
    }

    // Uniform aspect-fit scaling preserving aspect ratio, left-aligned and vertically centered
    const float scale = (std::min)(cw / bmp_sz.width, ch / bmp_sz.height);
    const float draw_w = bmp_sz.width * scale;
    const float draw_h = bmp_sz.height * scale;
    const float dx = container_rect.left;
    const float dy = container_rect.top + (ch - draw_h) * 0.5f;

    bitmap_brush_->SetBitmap(bmp);
    bitmap_brush_->SetTransform(
        D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(dx, dy));

    const D2D1_ROUNDED_RECT draw_rr = D2D1::RoundedRect(
        D2D1::RectF(dx, dy, dx + draw_w, dy + draw_h), radius, radius);
    dc->FillRoundedRectangle(draw_rr, bitmap_brush_.Get());
    bitmap_brush_->SetBitmap(nullptr);
}

void ClipboardFlyoutWindow::DrawScrollbarAndDropIndicator(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* brush,
    float total_content_height) {
    if (view_state_.showDropIndicator) {
        const float raw_y = kViewportTopDip + (view_state_.dropIndicatorY - view_state_.scrollOffsetY);
        const float dpi_scale = (std::max)(1.0f, static_cast<float>(GetDpi()) / 96.0f);
        const auto snap = [dpi_scale](float v) noexcept {
            return std::round(v * dpi_scale) / dpi_scale;
        };
        const float pill_h = (std::max)(1.0f / dpi_scale, snap(2.0f));
        const float pill_top = snap(raw_y - pill_h * 0.5f);
        const float pill_bottom = pill_top + pill_h;
        constexpr float kPillLeft = Layout::LIST_PAD_HORZ + 8.0f;
        constexpr float kPillRight = Layout::WINDOW_WIDTH - Layout::LIST_PAD_HORZ - 8.0f;

        if (kPillRight > kPillLeft &&
            pill_bottom > kViewportTopDip &&
            pill_top < Layout::WINDOW_HEIGHT - 1.0f) {
            liteshell::core::PushPixelSnappedClip(
                dc,
                D2D1::RectF(0.0f, kViewportTopDip, Layout::WINDOW_WIDTH, Layout::WINDOW_HEIGHT - 1.0f),
                dpi_scale);
            brush->SetColor(palette_.accent);
            const float r = pill_h * 0.5f;
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(kPillLeft, pill_top, kPillRight, pill_bottom), r, r),
                brush);
            dc->PopAxisAlignedClip();
        }
    }

    const ScrollbarMetrics sb = CalculateScrollbarMetrics(total_content_height, view_state_.scrollOffsetY);
    if (sb.isVisible) {
        const bool dragging = view_state_.isDraggingScrollbar;
        const bool hovered = (view_state_.hoveredRegion == HitRegionType::Scrollbar);
        const float w = dragging ? 6.0f : (hovered ? 5.0f : 3.0f);
        const D2D1_ROUNDED_RECT thumb_rr = D2D1::RoundedRect(
            D2D1::RectF(Layout::WINDOW_WIDTH - w - 2.5f, sb.thumbTop, Layout::WINDOW_WIDTH - 2.5f, sb.thumbBottom),
            w * 0.5f, w * 0.5f);
        brush->SetColor(
            dragging
                ? palette_.scrollbar_thumb_dragging
                : (hovered ? palette_.scrollbar_thumb_hover : palette_.scrollbar_thumb));
        dc->FillRoundedRectangle(thumb_rr, brush);
    }
}

void ClipboardFlyoutWindow::HideActionTooltip() noexcept {
    tooltip_visible_ = false;
    if (tooltip_hwnd_ && ::IsWindow(tooltip_hwnd_)) {
        ::ShowWindow(tooltip_hwnd_, SW_HIDE);
    }
}

void ClipboardFlyoutWindow::DestroyActionTooltipWindow() noexcept {
    tooltip_visible_ = false;
    tooltip_text_.clear();
    try {
        tooltip_text_.shrink_to_fit();
    } catch (...) {
    }
    tooltip_surface_.Shutdown();
    if (tooltip_hwnd_ && ::IsWindow(tooltip_hwnd_)) {
        ::SetWindowLongPtrW(tooltip_hwnd_, GWLP_USERDATA, 0);
        ::DestroyWindow(tooltip_hwnd_);
    }
    tooltip_hwnd_ = nullptr;
}

LRESULT CALLBACK ClipboardFlyoutWindow::TooltipWndProcStatic(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        auto* self = static_cast<ClipboardFlyoutWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(hwnd, &ps);
            if (auto* self = reinterpret_cast<ClipboardFlyoutWindow*>(
                    ::GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                self->PaintActionTooltipWindow();
            }
            ::EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void ClipboardFlyoutWindow::PaintActionTooltipWindow() noexcept {
    if (!tooltip_hwnd_ || !::IsWindow(tooltip_hwnd_) || !tooltip_visible_ ||
        tooltip_text_.empty() || !tooltip_format_ || !ctx_.renderEngine || !ctx_.brushFontCache) {
        return;
    }

    RECT rc{};
    ::GetClientRect(tooltip_hwnd_, &rc);
    const int32_t w_px = (std::max)(1L, rc.right - rc.left);
    const int32_t h_px = (std::max)(1L, rc.bottom - rc.top);
    const uint32_t dpi = GetDpi();

    if (!tooltip_surface_.IsValid() || tooltip_surface_.GetHwnd() != tooltip_hwnd_) {
        if (!tooltip_surface_.Initialize(ctx_.renderEngine, tooltip_hwnd_, w_px, h_px, dpi)) {
            return;
        }
    } else {
        (void)tooltip_surface_.Resize(w_px, h_px, dpi);
    }
    tooltip_surface_.Invalidate();

    const ColorRgba clear_bg{
        palette_.tooltip_bg.r,
        palette_.tooltip_bg.g,
        palette_.tooltip_bg.b,
        palette_.tooltip_bg.a,
    };
    if (!tooltip_surface_.BeginDraw(clear_bg)) {
        return;
    }

    ID2D1DeviceContext* dc = tooltip_surface_.GetDeviceContext();
    const SizeF dip_sz = tooltip_surface_.GetSizeDip();

    const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
        D2D1::RectF(0.5f, 0.5f, dip_sz.width - 0.5f, dip_sz.height - 0.5f), 4.0f, 4.0f);
    if (auto* border_br = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{
            palette_.tooltip_border.r,
            palette_.tooltip_border.g,
            palette_.tooltip_border.b,
            palette_.tooltip_border.a})) {
        dc->DrawRoundedRectangle(border_rr, border_br, 1.0f);
    }

    if (auto* text_br = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{
            palette_.tooltip_text.r,
            palette_.tooltip_text.g,
            palette_.tooltip_text.b,
            palette_.tooltip_text.a})) {
        dc->DrawText(
            tooltip_text_.c_str(),
            static_cast<UINT32>(tooltip_text_.size()),
            tooltip_format_.Get(),
            D2D1::RectF(0.0f, 0.0f, dip_sz.width, dip_sz.height),
            text_br);
    }

    (void)tooltip_surface_.EndDrawAndPresent(false);
}

void ClipboardFlyoutWindow::UpdateActionTooltip(const ClipLocalizedStrings& strings) {
    if (!visible_ || is_dragging_window_ || is_mouse_down_ ||
        view_state_.draggingItemId != 0 || view_state_.isDraggingScrollbar ||
        view_state_.hoveredItemId == 0 || !tooltip_format_ || !ctx_.renderEngine) {
        HideActionTooltip();
        return;
    }

    if (view_state_.hoveredRegion != HitRegionType::CardPinButton &&
        view_state_.hoveredRegion != HitRegionType::CardPlainPasteButton &&
        view_state_.hoveredRegion != HitRegionType::CardDeleteButton) {
        HideActionTooltip();
        return;
    }

    const HWND hwnd = GetHwnd();
    IDWriteFactory* dwrite = ctx_.renderEngine->GetDWriteFactoryBase();
    if (!hwnd || !::IsWindow(hwnd) || !dwrite) {
        HideActionTooltip();
        return;
    }

    list_layout_.EnsureLayoutCache(active_items_);

    const ClipItem* hovered_item = nullptr;
    size_t hovered_idx = 0;
    for (size_t i = 0; i < active_items_.size(); ++i) {
        if (active_items_[i].id == view_state_.hoveredItemId) {
            hovered_item = &active_items_[i];
            hovered_idx = i;
            break;
        }
    }
    if (!hovered_item) {
        HideActionTooltip();
        return;
    }

    const float view_start = (std::max)(0.0f, view_state_.scrollOffsetY);
    const float card_top = kViewportTopDip + (list_layout_.GetItemTopY(hovered_idx) - view_start);
    const float card_h = GetClipCardHeight(*hovered_item);

    const wchar_t* tip_text = nullptr;
    D2D1_RECT_F btn_rc{};

    if (view_state_.hoveredRegion == HitRegionType::CardPinButton) {
        tip_text = hovered_item->isPinned ? strings.unpinItem : strings.pinItem;
        btn_rc = GetCardPinBtnRect(card_top);
    } else if (view_state_.hoveredRegion == HitRegionType::CardPlainPasteButton) {
        if (!CanPlainTextPaste(*hovered_item)) {
            HideActionTooltip();
            return;
        }
        tip_text = strings.plainTextPaste;
        btn_rc = GetCardPlainPasteBtnRect(card_top);
    } else {
        tip_text = strings.deleteItem;
        btn_rc = GetCardDeleteBtnRect(card_top, card_h);
    }

    if (!tip_text || tip_text[0] == L'\0' ||
        btn_rc.bottom <= kViewportTopDip || btn_rc.top >= Layout::WINDOW_HEIGHT) {
        HideActionTooltip();
        return;
    }

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(
            tip_text,
            static_cast<UINT32>(std::wcslen(tip_text)),
            tooltip_format_.Get(),
            240.0f,
            28.0f,
            &layout)) || !layout) {
        HideActionTooltip();
        return;
    }

    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        HideActionTooltip();
        return;
    }

    const float tip_w_dip = std::ceil(metrics.widthIncludingTrailingWhitespace) + 20.0f;
    constexpr float kTipHDip = 26.0f;

    const int tip_w_px = (std::max)(24, DipToPx(tip_w_dip));
    const int tip_h_px = (std::max)(18, DipToPx(kTipHDip));
    const int gap_px = (std::max)(4, DipToPx(6.0f));

    POINT btn_tl{ DipToPx(btn_rc.left), DipToPx(btn_rc.top) };
    POINT btn_br{ DipToPx(btn_rc.right), DipToPx(btn_rc.bottom) };
    ::ClientToScreen(hwnd, &btn_tl);
    ::ClientToScreen(hwnd, &btn_br);

    // Default to the RIGHT of the button unless monitor work area lacks horizontal room
    int tip_x = btn_br.x + gap_px;
    int tip_y = (btn_tl.y + btn_br.y - tip_h_px) / 2;

    MONITORINFO mi{ sizeof(mi) };
    if (::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        if (tip_x + tip_w_px > mi.rcWork.right - 4) {
            tip_x = btn_tl.x - tip_w_px - gap_px;
        }
        const int min_y = static_cast<int>(mi.rcWork.top + 4);
        const int max_y = (std::max)(min_y, static_cast<int>(mi.rcWork.bottom - tip_h_px - 4));
        tip_y = std::clamp(tip_y, min_y, max_y);
    }

    if (!tooltip_hwnd_ || !::IsWindow(tooltip_hwnd_)) {
        constexpr wchar_t kClipboardTooltipClass[] = L"LiteShell_ClipboardActionTooltipWnd";
        const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &ClipboardFlyoutWindow::TooltipWndProcStatic;
        wc.hInstance = hinst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClipboardTooltipClass;
        (void)::RegisterClassExW(&wc);

        tooltip_hwnd_ = ::CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kClipboardTooltipClass,
            L"",
            WS_POPUP,
            tip_x,
            tip_y,
            tip_w_px,
            tip_h_px,
            hwnd,
            nullptr,
            hinst,
            this);
        if (!tooltip_hwnd_) {
            return;
        }
    }

    (void)os::Win32Window::SetWindowDarkMode(tooltip_hwnd_, palette_.is_dark);
    (void)os::Win32Window::SetWindowCornerPreference(tooltip_hwnd_, os::WindowCornerMode::RoundSmall);

    tooltip_text_ = tip_text;
    tooltip_w_dip_ = tip_w_dip;
    tooltip_h_dip_ = kTipHDip;

    ::SetWindowPos(
        tooltip_hwnd_,
        HWND_TOPMOST,
        tip_x,
        tip_y,
        tip_w_px,
        tip_h_px,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    tooltip_visible_ = true;

    PaintActionTooltipWindow();
}

} // namespace liteshell::plugins::clipboard
