#include "os/pch.h"
#include "StartAllAppsView.h"

#include "common/Hash.h"
#include "common/I18n.h"
#include "core/render/BrushAndFontCache.h"
#include "core/text/PinyinMatcher.h"
#include "shell_view/IconExtractionPipeline.h"

#include <KnownFolders.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <shlobj.h>
#include <shlwapi.h>
#include <unordered_map>
#include <unordered_set>

namespace liteshell::modules {

namespace {

[[nodiscard]] wchar_t ToLowerAsciiFast(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + 32) : ch;
}

[[nodiscard]] std::wstring ToLowerPath(std::wstring_view path) {
    std::wstring out(path);
    for (wchar_t& ch : out) {
        if (ch == L'/') {
            ch = L'\\';
        } else if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + 32);
        }
    }
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::wstring ToLowerUnicode(std::wstring_view text) {
    std::wstring out(text);
    for (wchar_t& ch : out) {
        if (ch < 0x80) {
            ch = ToLowerAsciiFast(ch);
        } else if (ch < 0x3000) {
            ch = static_cast<wchar_t>(reinterpret_cast<uintptr_t>(
                ::CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(ch)))));
        }
    }
    return out;
}

[[nodiscard]] wchar_t ResolveBucketLetter(
    std::wstring_view display_name,
    std::wstring_view pinyin) noexcept {
    size_t pos = 0;
    while (pos < display_name.size() && display_name[pos] == L' ') {
        ++pos;
    }
    if (pos < display_name.size()) {
        const wchar_t first = display_name[pos];
        if (first >= L'A' && first <= L'Z') {
            return first;
        }
        if (first >= L'a' && first <= L'z') {
            return static_cast<wchar_t>(first - 32);
        }
        if (!pinyin.empty()) {
            const wchar_t p0 = pinyin[0];
            if (p0 >= L'A' && p0 <= L'Z') {
                return p0;
            }
            if (p0 >= L'a' && p0 <= L'z') {
                return static_cast<wchar_t>(p0 - 32);
            }
        }
        if (const char* syl = core::PinyinMatcher::GetHanziSyllable(first);
            syl != nullptr && syl[0] != '\0') {
            const char c0 = syl[0];
            if (c0 >= 'A' && c0 <= 'Z') {
                return static_cast<wchar_t>(c0);
            }
            if (c0 >= 'a' && c0 <= 'z') {
                return static_cast<wchar_t>(c0 - 32);
            }
        }
    }
    return L'#';
}

[[nodiscard]] constexpr int32_t BucketToIndex(wchar_t bucket) noexcept {
    if (bucket >= L'A' && bucket <= L'Z') {
        return 1 + static_cast<int32_t>(bucket - L'A');
    }
    return 0;
}

[[nodiscard]] constexpr wchar_t IndexToBucket(int32_t index) noexcept {
    if (index >= 1 && index <= 26) {
        return static_cast<wchar_t>(L'A' + (index - 1));
    }
    return L'#';
}

[[nodiscard]] std::wstring ResolveKnownFolderLower(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (FAILED(::SHGetKnownFolderPath(id, 0, nullptr, &raw)) || raw == nullptr) {
        return {};
    }
    std::wstring res = ToLowerPath(raw);
    ::CoTaskMemFree(raw);
    return res;
}

[[nodiscard]] bool IsGenericStartMenuSubdir(std::wstring_view name_lower) noexcept {
    static constexpr std::wstring_view kGenericDirs[] = {
        L"bin",
        L"tools",
        L"utilities",
        L"vc",
        L"x64",
        L"x86",
        L"64bit",
        L"arm64",
    };
    for (const auto& generic : kGenericDirs) {
        if (name_lower == generic) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring ResolveLocalizedFolderName(const std::wstring& folder_path) {
    if (folder_path.empty()) {
        return {};
    }
    wchar_t res_module[MAX_PATH]{};
    int res_id = 0;
    if (FAILED(::SHGetLocalizedName(folder_path.c_str(), res_module, MAX_PATH, &res_id)) ||
        res_module[0] == L'\0') {
        return {};
    }
    const int signed_id = (res_id > 0) ? -res_id : res_id;
    wchar_t indirect[MAX_PATH + 32]{};
    const int written = ::swprintf_s(
        indirect, _countof(indirect), L"@%s,%d", res_module, signed_id);
    if (written <= 0) {
        return {};
    }
    wchar_t localized[MAX_PATH]{};
    if (FAILED(::SHLoadIndirectString(indirect, localized, MAX_PATH, nullptr)) ||
        localized[0] == L'\0') {
        return {};
    }
    return std::wstring(localized);
}

[[nodiscard]] std::wstring BuildSortKeyLower(
    std::wstring_view name,
    std::wstring_view pinyin) {
    if (!pinyin.empty()) {
        return ToLowerUnicode(pinyin);
    }
    std::wstring generated = core::PinyinMatcher::GetCamelPinyin(name);
    if (!generated.empty()) {
        return ToLowerUnicode(generated);
    }
    return ToLowerUnicode(name);
}

[[nodiscard]] bool IsWordChar(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') ||
           (ch >= L'A' && ch <= L'Z') ||
           (ch >= L'0' && ch <= L'9') ||
           ch >= 0x00C0;
}

[[nodiscard]] bool IsNumericToken(std::wstring_view tok) noexcept {
    if (tok.empty()) {
        return false;
    }
    for (wchar_t ch : tok) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
    }
    return true;
}

// Extracts lowercase tokens (splitting on punctuation & camelCase boundaries) and compact alnum/CJK form.
void TokenizeNameForHeuristic(
    std::wstring_view raw,
    std::vector<std::wstring>& out_tokens,
    std::wstring& out_compact) {
    out_tokens.clear();
    out_compact.clear();

    std::wstring cur;
    wchar_t prev_raw = 0;
    for (wchar_t ch : raw) {
        if (!IsWordChar(ch)) {
            if (!cur.empty()) {
                out_tokens.push_back(std::move(cur));
                cur.clear();
            }
            prev_raw = 0;
            continue;
        }

        // Split camelCase boundary (e.g. "OriginPro" -> "origin", "pro"; "FileManager" -> "file", "manager")
        const bool is_upper = (ch >= L'A' && ch <= L'Z');
        const bool prev_lower = (prev_raw >= L'a' && prev_raw <= L'z');
        if (is_upper && prev_lower && !cur.empty()) {
            out_tokens.push_back(std::move(cur));
            cur.clear();
        }

        const wchar_t lower = (ch < 0x80) ? ToLowerAsciiFast(ch) : ch;
        cur.push_back(lower);
        out_compact.push_back(lower);
        prev_raw = ch;
    }
    if (!cur.empty()) {
        out_tokens.push_back(std::move(cur));
    }
}

[[nodiscard]] std::wstring ExtractExeStemLower(const shell_view::CatalogAppEntry& entry) {
    const std::wstring& src = !entry.target_exe_path.empty() ? entry.target_exe_path : entry.action_path;
    if (src.empty()) {
        return {};
    }
    const size_t slash = src.find_last_of(L"\\/");
    const std::wstring_view file = (slash == std::wstring::npos) ? std::wstring_view(src) : std::wstring_view(src).substr(slash + 1);
    const size_t dot = file.find_last_of(L'.');
    const std::wstring_view stem = (dot == std::wstring_view::npos) ? file : file.substr(0, dot);
    return ToLowerUnicode(stem);
}

[[nodiscard]] bool HasExeExtension(std::wstring_view path) noexcept {
    if (path.size() < 4) {
        return false;
    }
    const std::wstring_view tail = path.substr(path.size() - 4);
    return ToLowerAsciiFast(tail[0]) == L'.' &&
           ToLowerAsciiFast(tail[1]) == L'e' &&
           ToLowerAsciiFast(tail[2]) == L'x' &&
           ToLowerAsciiFast(tail[3]) == L'e';
}

[[nodiscard]] bool ContainsToken(
    const std::vector<std::wstring>& tokens,
    std::wstring_view needle) noexcept {
    for (const auto& t : tokens) {
        if (t == needle) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] size_t SelectPrimaryFolderChildIndex(
    std::wstring_view folder_name,
    const std::vector<shell_view::CatalogAppEntry>& children,
    const std::vector<size_t>& child_subdepths) {
    if (children.size() <= 1) {
        return 0;
    }

    static constexpr std::wstring_view kFolderFillerTokens[] = {
        L"lab", L"labs", L"inc", L"corp", L"corporation", L"software",
        L"technologies", L"technology", L"systems", L"system", L"studio",
        L"studios", L"group", L"ltd", L"llc", L"co", L"company", L"suite",
        L"tools", L"utilities", L"utility", L"apps", L"applications",
        L"programs", L"windows", L"microsoft",
    };

    static constexpr std::wstring_view kHeavyPenaltyTokens[] = {
        L"uninstall", L"uninstaller", L"remove", L"updater", L"update", L"updates",
        L"help", L"manual", L"manuals", L"doc", L"docs", L"documentation",
        L"readme", L"changelog", L"faq", L"faqs", L"license", L"licensing",
        L"activate", L"activation", L"register", L"registration", L"repair",
        L"troubleshoot", L"feedback", L"bug", L"crash", L"diagnostic",
        L"diagnostics", L"safemode", L"benchmark", L"sample", L"samples",
        L"demo", L"tutorial", L"website", L"homepage", L"online", L"support",
        L"forum",
    };
    static constexpr std::wstring_view kHeavyPenaltySubstrings[] = {
        L"check for update", L"release notes", L"what's new", L"whats new",
        L"safe mode", L"report a bug",
        L"卸载", L"卸載", L"更新", L"升级", L"升級", L"帮助", L"幫助",
        L"手册", L"手冊", L"文档", L"文檔", L"说明", L"說明", L"许可", L"許可",
        L"激活", L"注册", L"註冊", L"修复", L"修復", L"反馈", L"反饋",
        L"诊断", L"診斷", L"安全模式", L"示例", L"教程", L"官网", L"官網",
        L"主页", L"主頁", L"支持",
    };

    static constexpr std::wstring_view kModeratePenaltyTokens[] = {
        L"powershell", L"terminal", L"console", L"cmd", L"shell", L"bash",
        L"prompt", L"config", L"configure", L"configuration", L"settings",
        L"setting", L"setup", L"installer", L"wizard", L"manager", L"monitor",
        L"service", L"services", L"server", L"daemon", L"agent", L"helper",
        L"utility", L"utilities", L"tool", L"tools", L"viewer", L"inspector",
        L"debugger", L"profiler", L"compiler", L"sdk", L"cli", L"idle", L"pip",
        L"env", L"environment", L"reset", L"clean", L"cleaner", L"migration",
        L"import", L"export", L"converter",
    };
    static constexpr std::wstring_view kModeratePenaltySubstrings[] = {
        L"command prompt", L"developer command", L"developer powershell",
        L"命令行", L"终端", L"終端", L"配置", L"设置", L"設置",
        L"向导", L"嚮導", L"管理器", L"服务", L"服務", L"助手",
        L"工具", L"清理", L"重置",
    };

    static constexpr std::wstring_view kGenericHostExeStems[] = {
        L"cmd", L"powershell", L"pwsh", L"explorer", L"rundll32", L"mmc",
        L"wscript", L"cscript", L"mshta", L"hh", L"notepad", L"wordpad",
        L"control", L"conhost", L"msiexec",
    };

    const std::wstring folder_lower = ToLowerUnicode(folder_name);
    std::vector<std::wstring> folder_tokens;
    std::wstring folder_compact;
    TokenizeNameForHeuristic(folder_name, folder_tokens, folder_compact);

    std::vector<std::wstring> core_folder_tokens;
    for (const auto& t : folder_tokens) {
        if (t.size() < 2 || IsNumericToken(t)) {
            continue;
        }
        bool is_filler = false;
        for (const auto f : kFolderFillerTokens) {
            if (t == f) {
                is_filler = true;
                break;
            }
        }
        if (!is_filler) {
            core_folder_tokens.push_back(t);
        }
    }
    if (core_folder_tokens.empty()) {
        for (const auto& t : folder_tokens) {
            if (!t.empty() && !IsNumericToken(t)) {
                core_folder_tokens.push_back(t);
            }
        }
    }
    if (core_folder_tokens.empty()) {
        core_folder_tokens = folder_tokens;
    }

    size_t best_index = 0;
    int best_score = INT_MIN;

    std::vector<std::wstring> child_tokens;
    std::wstring child_compact;

    for (size_t i = 0; i < children.size(); ++i) {
        const auto& child = children[i];
        const std::wstring child_lower = ToLowerUnicode(child.name);
        TokenizeNameForHeuristic(child.name, child_tokens, child_compact);
        const std::wstring exe_stem = ExtractExeStemLower(child);

        int score = 0;

        // A. Similarity to folder name / brand tokens
        if (!folder_compact.empty() && !child_compact.empty()) {
            if (child_compact == folder_compact) {
                score += 120;
            } else if (child_compact.starts_with(folder_compact)) {
                score += 95;
            } else if (folder_compact.starts_with(child_compact) && child_compact.size() >= 3) {
                score += 90;
            }
        }

        int core_matches = 0;
        bool first_token_exact = false;
        bool first_token_prefix = false;
        for (const auto& core : core_folder_tokens) {
            bool matched_this_core = false;
            if (!child_tokens.empty()) {
                const auto& c0 = child_tokens[0];
                if (c0 == core) {
                    first_token_exact = true;
                    matched_this_core = true;
                } else if (core.size() >= 3 && (c0.starts_with(core) || core.starts_with(c0))) {
                    first_token_prefix = true;
                    matched_this_core = true;
                }
            }
            if (!matched_this_core) {
                for (const auto& ct : child_tokens) {
                    if (ct == core || (core.size() >= 3 && ct.starts_with(core))) {
                        matched_this_core = true;
                        break;
                    }
                }
            }
            if (!matched_this_core && core.size() >= 3 && child_compact.find(core) != std::wstring::npos) {
                matched_this_core = true;
            }
            if (matched_this_core) {
                ++core_matches;
            }
        }

        if (first_token_exact) {
            score += 85;
        } else if (first_token_prefix) {
            score += 75;
        } else if (core_matches > 0) {
            score += 55;
        }
        if (core_matches > 1) {
            score += (std::min)(core_matches - 1, 3) * 15;
        }

        // Target executable stem matching folder core token
        bool is_generic_host_exe = false;
        if (!exe_stem.empty()) {
            for (const auto g : kGenericHostExeStems) {
                if (exe_stem == g) {
                    is_generic_host_exe = true;
                    break;
                }
            }
            if (is_generic_host_exe) {
                score -= 40;
            } else {
                for (const auto& core : core_folder_tokens) {
                    if (core.size() >= 3 &&
                        (exe_stem == core || exe_stem.starts_with(core))) {
                        score += 45;
                        break;
                    }
                }
            }
        }

        if (HasExeExtension(child.target_exe_path) || HasExeExtension(child.action_path)) {
            score += 15;
        }

        // B. Auxiliary / secondary tool penalties (skip if folder name itself contains the word)
        bool heavy_hit = false;
        for (const auto kw : kHeavyPenaltyTokens) {
            if (!ContainsToken(folder_tokens, kw) &&
                (ContainsToken(child_tokens, kw) || (!exe_stem.empty() && exe_stem.find(kw) != std::wstring::npos))) {
                heavy_hit = true;
                break;
            }
        }
        if (!heavy_hit) {
            for (const auto sub : kHeavyPenaltySubstrings) {
                if (folder_lower.find(sub) == std::wstring::npos &&
                    child_lower.find(sub) != std::wstring::npos) {
                    heavy_hit = true;
                    break;
                }
            }
        }
        if (heavy_hit) {
            score -= 110;
        }

        bool mod_hit = false;
        for (const auto kw : kModeratePenaltyTokens) {
            if (!ContainsToken(folder_tokens, kw) && ContainsToken(child_tokens, kw)) {
                mod_hit = true;
                break;
            }
        }
        if (!mod_hit) {
            for (const auto sub : kModeratePenaltySubstrings) {
                if (folder_lower.find(sub) == std::wstring::npos &&
                    child_lower.find(sub) != std::wstring::npos) {
                    mod_hit = true;
                    break;
                }
            }
        }
        if (mod_hit) {
            score -= 55;
        }

        // C. Folder depth & name conciseness tie-breakers
        if (i < child_subdepths.size() && child_subdepths[i] == 0) {
            score += 15;
        }
        if (child_tokens.size() > 2) {
            score -= static_cast<int>((std::min)(child_tokens.size() - 2, static_cast<size_t>(8))) * 2;
        }
        if (child.name.find(L'(') != std::wstring::npos || child.name.find(L'[') != std::wstring::npos) {
            const bool is_arch_paren =
                child_lower.find(L"64-bit") != std::wstring::npos ||
                child_lower.find(L"32-bit") != std::wstring::npos ||
                child_lower.find(L"x64") != std::wstring::npos ||
                child_lower.find(L"arm64") != std::wstring::npos;
            score -= is_arch_paren ? 2 : 6;
        }

        if (score > best_score) {
            best_score = score;
            best_index = i;
        }
    }

    return best_index;
}

} // namespace

// ============================================================================
// StartHeaderBarView
// ============================================================================

StartHeaderBarView::StartHeaderBarView() {
    SetId("start.header");
    SetFocusable(true, 0);
}

void StartHeaderBarView::SetActiveView(StartMenuSubView view) {
    if (active_view_ != view) {
        active_view_ = view;
        button_hovered_ = false;
        button_pressed_ = false;
        Invalidate();
    }
}

void StartHeaderBarView::FocusButtonFromKeyboard() {
    show_keyboard_focus_ring_ = true;
    RequestFocus(true);
    Invalidate();
}

void StartHeaderBarView::SetShowKeyboardFocusRing(bool show) {
    if (show_keyboard_focus_ring_ != show) {
        show_keyboard_focus_ring_ = show;
        Invalidate();
    }
}

RectF StartHeaderBarView::ComputeButtonRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return RectF{};
    }
    const float btn_w = (active_view_ == StartMenuSubView::Pinned) ? 88.0f : 72.0f;
    const float btn_h = kButtonHeightDip;
    const float right = (std::max)(local.left + btn_w, local.right - (kHorizontalPaddingDip - 10.0f));
    const float left = right - btn_w;
    const float top = (std::max)(local.top + 8.0f, local.bottom - btn_h - 8.0f);
    return RectF::FromXYWH(left, top, btn_w, btn_h);
}

void StartHeaderBarView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }

    const std::wstring_view title_text = (active_view_ == StartMenuSubView::Pinned)
        ? TrZhEn(L"已固定", L"Pinned")
        : TrZhEn(L"全部应用", L"All apps");

    const RectF btn_rc = ComputeButtonRectLocal();
    const float row_top = btn_rc.IsEmpty()
        ? (std::max)(local.top + 8.0f, local.bottom - kButtonHeightDip - 8.0f)
        : btn_rc.top;
    const float row_h = btn_rc.IsEmpty() ? kButtonHeightDip : btn_rc.Height();

    // 1. Left Title (aligned cleanly with grid & All Apps content column)
    if (auto* title_brush = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
        if (auto fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                14.0f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP)) {
            const float title_left = local.left + kHorizontalPaddingDip;
            const float title_w = (std::max)(40.0f, btn_rc.left - title_left - 12.0f);
            if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                    title_text, fmt, title_w, row_h, false)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(title_left, row_top),
                    layout.Get(),
                    title_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
    }

    // 2. Right Borderless Ghost Action ("全部应用 >" / "< 返回")
    //    Resting state has no background box or border; hover/press shows a soft rounded pill.
    if (!btn_rc.IsEmpty()) {
        const bool kb_focused = show_keyboard_focus_ring_ && IsFocused();
        if (button_pressed_ || button_hovered_) {
            ID2D1Brush* pill_br = ctx.brushes->GetBrush(
                button_pressed_ ? core::ThemeBrushRole::PressedOverlay : core::ThemeBrushRole::HoverOverlay);
            if (pill_br != nullptr) {
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(btn_rc.left, btn_rc.top, btn_rc.right, btn_rc.bottom),
                    6.0f,
                    6.0f);
                ctx.dc->FillRoundedRectangle(rr, pill_br);
            }
        }
        if (kb_focused) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_br = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                    D2D1::RectF(btn_rc.left + 0.75f, btn_rc.top + 0.75f, btn_rc.right - 0.75f, btn_rc.bottom - 0.75f),
                    5.25f,
                    5.25f);
                ctx.dc->DrawRoundedRectangle(focus_rr, focus_br, 1.5f);
            }
        }

        ColorRgba fg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
        fg_col.a *= (button_pressed_ ? 0.68f : ((button_hovered_ || kb_focused) ? 1.0f : 0.80f)) * ctx.accumulated_opacity;
        auto* fg_brush = ctx.brushes->GetOrCreateSolidBrush(fg_col);
        if (fg_brush != nullptr) {
            if (active_view_ == StartMenuSubView::Pinned) {
                const std::wstring_view btn_label = TrZhEn(L"全部应用", L"All apps");
                if (auto fmt = ctx.brushes->GetOrCreateTextFormat(
                        L"Segoe UI Variable Text",
                        12.5f,
                        DWRITE_FONT_WEIGHT_NORMAL,
                        DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_TEXT_ALIGNMENT_TRAILING,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                        DWRITE_WORD_WRAPPING_NO_WRAP)) {
                    const float text_w = (std::max)(20.0f, btn_rc.Width() - 26.0f);
                    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                            btn_label, fmt, text_w, btn_rc.Height(), false)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(btn_rc.left + 4.0f, btn_rc.top),
                            layout.Get(),
                            fg_brush,
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
                const RectF icon_rc = RectF::FromXYWH(btn_rc.right - 20.0f, btn_rc.top, 12.0f, btn_rc.Height());
                ctx.brushes->DrawIconGlyph(
                    ctx.dc, core::FluentIconGlyph::ChevronRight, icon_rc, fg_brush, 10.0f);
            } else {
                const RectF icon_rc = RectF::FromXYWH(btn_rc.left + 8.0f, btn_rc.top, 12.0f, btn_rc.Height());
                ctx.brushes->DrawIconGlyph(
                    ctx.dc, core::FluentIconGlyph::ChevronLeft, icon_rc, fg_brush, 10.0f);

                const std::wstring_view btn_label = TrZhEn(L"返回", L"Back");
                if (auto fmt = ctx.brushes->GetOrCreateTextFormat(
                        L"Segoe UI Variable Text",
                        12.5f,
                        DWRITE_FONT_WEIGHT_NORMAL,
                        DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_TEXT_ALIGNMENT_LEADING,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                        DWRITE_WORD_WRAPPING_NO_WRAP)) {
                    const float text_w = (std::max)(20.0f, btn_rc.Width() - 26.0f);
                    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                            btn_label, fmt, text_w, btn_rc.Height(), false)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(btn_rc.left + 24.0f, btn_rc.top),
                            layout.Get(),
                            fg_brush,
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
            }
        }
    }
}

void StartHeaderBarView::OnMouseMove(ui::MouseEvent& event) {
    const bool hit = ComputeButtonRectLocal().Contains(event.local_pos_dip);
    if (hit != button_hovered_) {
        button_hovered_ = hit;
        Invalidate();
    }
}

void StartHeaderBarView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (button_hovered_ || button_pressed_) {
        button_hovered_ = false;
        button_pressed_ = false;
        Invalidate();
    }
}

void StartHeaderBarView::OnMouseDown(ui::MouseEvent& event) {
    if (show_keyboard_focus_ring_) {
        show_keyboard_focus_ring_ = false;
        Invalidate();
    }
    if (event.button != ui::MouseButton::Left) {
        return;
    }
    if (ComputeButtonRectLocal().Contains(event.local_pos_dip)) {
        button_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void StartHeaderBarView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left || !button_pressed_) {
        return;
    }
    const bool inside = ComputeButtonRectLocal().Contains(event.local_pos_dip);
    button_pressed_ = false;
    ReleaseMouseCapture();
    Invalidate();
    event.handled = true;
    if (inside && on_toggle_subview_) {
        on_toggle_subview_(false);
    }
}

void StartHeaderBarView::OnMouseCaptureLost() {
    if (button_pressed_) {
        button_pressed_ = false;
        Invalidate();
    }
}

void StartHeaderBarView::OnKeyDown(ui::KeyEvent& event) {
    if (event.virtual_key == VK_TAB) {
        const bool forward = !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
        if (on_tab_navigate_out_) {
            on_tab_navigate_out_(forward);
            event.handled = true;
        }
        return;
    }
    if (event.virtual_key == VK_DOWN) {
        if (on_navigate_down_) {
            on_navigate_down_();
            event.handled = true;
        }
        return;
    }
    if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
        if (!show_keyboard_focus_ring_) {
            show_keyboard_focus_ring_ = true;
            Invalidate();
        }
        if (on_toggle_subview_) {
            on_toggle_subview_(true);
        }
        event.handled = true;
        return;
    }
}

void StartHeaderBarView::OnFocusGained() {
    show_keyboard_focus_ring_ = (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
    Invalidate();
}

void StartHeaderBarView::OnFocusLost() {
    if (show_keyboard_focus_ring_) {
        show_keyboard_focus_ring_ = false;
    }
    Invalidate();
}

// ============================================================================
// StartAllAppsView
// ============================================================================

StartAllAppsView::StartAllAppsView() {
    SetId("start.all_apps");
    SetFocusable(true);
    bucket_row_index_.fill(-1);
}

StartAllAppsView::~StartAllAppsView() {
    ReleaseAllMemory();
}

void StartAllAppsView::BindServices(
    shell_view::AppCatalogBridge* app_catalog,
    shell_view::IconExtractionPipeline* icon_pipeline,
    core::TextureResourcePool* texture_pool,
    core::ConfigCenter* config_center) {
    app_catalog_ = app_catalog;
    icon_pipeline_ = icon_pipeline;
    texture_pool_ = texture_pool;
    config_center_ = config_center;
}

void StartAllAppsView::EnsureLoaded() {
    if (!is_loaded_ || catalog_dirty_) {
        LoadFromCatalog(false);
    }
}

void StartAllAppsView::LoadFromCatalog(bool preserve_state) {
    if (!preserve_state) {
        expanded_folder_keys_.clear();
        scroll_offset_dip_ = 0.0f;
        smooth_scroll_.Cancel(GetHost(), 0.0f);
        jump_overlay_active_ = false;
        hovered_row_ = -1;
        pressed_row_ = -1;
        pressed_row_button_.reset();
        selected_row_ = -1;
        hovered_jump_tile_ = -1;
        pressed_jump_tile_ = -1;
    }

    pending_icon_keys_.clear();
    icon_repaint_queued_ = false;

    std::vector<shell_view::CatalogAppEntry> raw_entries;
    bool indexing = false;
    if (app_catalog_ != nullptr) {
        (void)app_catalog_->QueryInstalledApps(raw_entries, indexing);
    }
    is_indexing_ = indexing;
    is_loaded_ = true;
    catalog_dirty_ = false;

    // Resolve eligible root prefixes for Scheme I subfolder aggregation:
    // CommonPrograms + Programs + active custom scan roots (excluding Desktop/PublicDesktop).
    // Pure directory-shell stripping is enabled only for Start Menu roots; custom scan roots
    // keep the first-level folder name so bin / x64 / 64bit never overwrite app names.
    struct GroupRoot {
        std::wstring path_lower;
        bool is_start_menu = false;
    };
    std::vector<GroupRoot> group_roots;
    const std::wstring common_programs = ResolveKnownFolderLower(FOLDERID_CommonPrograms);
    const std::wstring user_programs = ResolveKnownFolderLower(FOLDERID_Programs);
    const std::wstring public_desktop = ResolveKnownFolderLower(FOLDERID_PublicDesktop);
    const std::wstring user_desktop = ResolveKnownFolderLower(FOLDERID_Desktop);

    auto add_group_root = [&](const std::wstring& norm, bool is_start_menu) {
        if (norm.empty() || norm == public_desktop || norm == user_desktop) {
            return;
        }
        for (auto& existing : group_roots) {
            if (existing.path_lower == norm) {
                existing.is_start_menu = existing.is_start_menu || is_start_menu;
                return;
            }
        }
        group_roots.push_back(GroupRoot{norm, is_start_menu});
    };
    add_group_root(common_programs, true);
    add_group_root(user_programs, true);
    if (config_center_ != nullptr) {
        const auto scan_roots =
            core::ResolveEffectiveLauncherScanRoots(config_center_->GetConfig().launcher_plugin);
        for (const auto& r : scan_roots) {
            add_group_root(ToLowerPath(r.path), false);
        }
    }
    std::sort(group_roots.begin(), group_roots.end(),
              [](const GroupRoot& a, const GroupRoot& b) {
                  return a.path_lower.size() > b.path_lower.size();
              });

    struct MatchedEntryPath {
        size_t root_index = 0;
        bool matched = false;
        std::wstring orig_root_prefix;
        std::vector<std::wstring> orig_segs;
        std::vector<std::wstring> lower_segs;
    };

    auto try_match_entry_path =
        [&](const std::wstring& raw_path, MatchedEntryPath& out) -> bool {
        if (raw_path.empty()) {
            return false;
        }
        std::wstring orig_norm(raw_path);
        for (wchar_t& ch : orig_norm) {
            if (ch == L'/') {
                ch = L'\\';
            }
        }
        while (orig_norm.size() > 3 && orig_norm.back() == L'\\') {
            orig_norm.pop_back();
        }
        const std::wstring norm_path = ToLowerPath(orig_norm);
        for (size_t root_idx = 0; root_idx < group_roots.size(); ++root_idx) {
            const std::wstring& root = group_roots[root_idx].path_lower;
            if (norm_path.size() > root.size() + 1 &&
                norm_path.compare(0, root.size(), root) == 0 &&
                norm_path[root.size()] == L'\\') {
                const size_t rel_start = root.size() + 1;
                const size_t last_slash = norm_path.find_last_of(L'\\');
                if (last_slash == std::wstring::npos || last_slash <= rel_start) {
                    return false;
                }
                out.orig_segs.clear();
                out.lower_segs.clear();
                size_t seg_start = rel_start;
                while (seg_start < last_slash) {
                    size_t seg_end = norm_path.find(L'\\', seg_start);
                    if (seg_end == std::wstring::npos || seg_end > last_slash) {
                        seg_end = last_slash;
                    }
                    if (seg_end > seg_start) {
                        std::wstring orig_seg = orig_norm.substr(seg_start, seg_end - seg_start);
                        std::wstring lower_seg = ToLowerUnicode(orig_seg);
                        out.orig_segs.push_back(std::move(orig_seg));
                        out.lower_segs.push_back(std::move(lower_seg));
                    }
                    seg_start = seg_end + 1;
                }
                if (out.orig_segs.empty()) {
                    return false;
                }
                out.root_index = root_idx;
                out.orig_root_prefix = orig_norm.substr(0, root.size());
                out.matched = true;
                return true;
            }
        }
        return false;
    };

    // Pass 1 (in-memory only): pre-match each entry against roots and aggregate direct file
    // counts, subtree entry counts, and immediate valid child directories across Start Menu roots.
    struct StartMenuDirStats {
        size_t direct_file_count = 0;
        size_t total_entry_count = 0;
        std::unordered_set<std::wstring> child_dir_names_lower;
    };
    std::unordered_map<std::wstring, StartMenuDirStats> start_menu_dir_stats;
    std::vector<MatchedEntryPath> matched_paths(raw_entries.size());

    for (size_t i = 0; i < raw_entries.size(); ++i) {
        const auto& entry = raw_entries[i];
        if (entry.kind != shell_view::CatalogAppKind::Win32) {
            continue;
        }
        auto& mp = matched_paths[i];
        if (!try_match_entry_path(entry.action_path, mp) && !entry.target_exe_path.empty()) {
            // Keep top-level .lnk shortcuts (e.g. Start Menu\GeoGebra.lnk) grouped with
            // sibling executables when their target lives inside a custom scan subfolder.
            (void)try_match_entry_path(entry.target_exe_path, mp);
        }
        if (mp.matched && group_roots[mp.root_index].is_start_menu) {
            std::wstring prefix = mp.lower_segs[0];
            for (size_t d = 0; d + 1 < mp.lower_segs.size(); ++d) {
                auto& stats = start_menu_dir_stats[prefix];
                stats.total_entry_count += 1;
                stats.child_dir_names_lower.insert(mp.lower_segs[d + 1]);
                prefix.push_back(L'\\');
                prefix.append(mp.lower_segs[d + 1]);
            }
            auto& leaf_stats = start_menu_dir_stats[prefix];
            leaf_stats.total_entry_count += 1;
            leaf_stats.direct_file_count += 1;
        }
    }

    struct FolderChildCandidate {
        shell_view::CatalogAppEntry entry;
        std::wstring sort_key_lower;
        std::wstring name_lower;
        size_t subdepth = 0; // 0 = directly under chosen bucket folder
    };
    struct FolderBucket {
        std::wstring display_name;
        std::wstring last_checked_folder_path;
        bool localized_resolved = false;
        std::vector<FolderChildCandidate> items;
    };
    std::unordered_map<std::wstring, FolderBucket> folder_buckets;
    std::vector<shell_view::CatalogAppEntry> standalone_apps;
    standalone_apps.reserve(raw_entries.size());

    // Pass 2: assign entries to buckets using controlled Start Menu shell stripping and
    // collision-free relative path keys.
    for (size_t i = 0; i < raw_entries.size(); ++i) {
        auto& entry = raw_entries[i];
        const auto& mp = matched_paths[i];
        if (!mp.matched) {
            standalone_apps.push_back(std::move(entry));
            continue;
        }

        const GroupRoot& root = group_roots[mp.root_index];
        size_t chosen_depth = 0;
        std::wstring rel_prefix_lower = mp.lower_segs[0];

        if (root.is_start_menu) {
            while (chosen_depth + 1 < mp.lower_segs.size()) {
                const auto it = start_menu_dir_stats.find(rel_prefix_lower);
                if (it == start_menu_dir_stats.end() || it->second.direct_file_count > 0) {
                    break;
                }
                const auto& child_dirs = it->second.child_dir_names_lower;
                if (child_dirs.empty()) {
                    break;
                }

                bool has_generic_child = false;
                for (const auto& child_name : child_dirs) {
                    if (IsGenericStartMenuSubdir(child_name)) {
                        has_generic_child = true;
                        break;
                    }
                }
                if (has_generic_child) {
                    break;
                }

                const std::wstring& cur_name_lower = mp.lower_segs[chosen_depth];
                const std::wstring& next_name_lower = mp.lower_segs[chosen_depth + 1];
                if (child_dirs.size() == 1) {
                    // Single-child wrapper shell: strip only if child preserves full outer name
                    // (e.g. ESET -> ESET Security, Visual Studio -> Visual Studio Tools).
                    if (cur_name_lower.empty() ||
                        next_name_lower.find(cur_name_lower) == std::wstring::npos) {
                        break;
                    }
                } else {
                    // Multi-child vendor shell: strip only if at least one child directory
                    // represents a real multi-entry product group (>= 2 entries), preventing
                    // single-tool suites (e.g. Windows Kits) from shattering to top level.
                    bool has_multi_entry_child = false;
                    for (const auto& child_name : child_dirs) {
                        std::wstring child_prefix;
                        child_prefix.reserve(rel_prefix_lower.size() + 1 + child_name.size());
                        child_prefix.append(rel_prefix_lower).push_back(L'\\');
                        child_prefix.append(child_name);
                        if (const auto cit = start_menu_dir_stats.find(child_prefix);
                            cit != start_menu_dir_stats.end() &&
                            cit->second.total_entry_count >= 2) {
                            has_multi_entry_child = true;
                            break;
                        }
                    }
                    if (!has_multi_entry_child) {
                        break;
                    }
                }
                // Validated vendor shell or single-child wrapper: drill down into child directory.
                ++chosen_depth;
                rel_prefix_lower.push_back(L'\\');
                rel_prefix_lower.append(mp.lower_segs[chosen_depth]);
            }
        }

        std::wstring bucket_key;
        if (root.is_start_menu) {
            bucket_key.reserve(3 + rel_prefix_lower.size());
            bucket_key.append(L"sm:").append(rel_prefix_lower);
        } else {
            bucket_key.reserve(6 + root.path_lower.size() + mp.lower_segs[0].size());
            bucket_key.append(L"root:").append(root.path_lower).push_back(L'\\');
            bucket_key.append(mp.lower_segs[0]);
        }

        std::wstring matched_folder_full_path = mp.orig_root_prefix;
        for (size_t d = 0; d <= chosen_depth; ++d) {
            matched_folder_full_path.push_back(L'\\');
            matched_folder_full_path.append(mp.orig_segs[d]);
        }
        const size_t matched_subdepth = (mp.orig_segs.size() - 1) - chosen_depth;

        auto& bucket = folder_buckets[bucket_key];
        if (bucket.display_name.empty()) {
            bucket.display_name = mp.orig_segs[chosen_depth];
        }
        if (!bucket.localized_resolved &&
            !matched_folder_full_path.empty() &&
            matched_folder_full_path != bucket.last_checked_folder_path) {
            bucket.last_checked_folder_path = matched_folder_full_path;
            std::wstring localized = ResolveLocalizedFolderName(matched_folder_full_path);
            if (!localized.empty()) {
                bucket.display_name = std::move(localized);
                bucket.localized_resolved = true;
            }
        }
        FolderChildCandidate cand{};
        cand.sort_key_lower = BuildSortKeyLower(entry.name, entry.pinyin);
        cand.name_lower = ToLowerUnicode(entry.name);
        cand.subdepth = matched_subdepth;
        cand.entry = std::move(entry);
        bucket.items.push_back(std::move(cand));
    }

    folders_.clear();
    top_entries_.clear();
    top_entries_.reserve(standalone_apps.size() + folder_buckets.size());

    const auto admin_tools_it = folder_buckets.find(L"sm:administrative tools");
    const bool has_admin_tools_folder =
        (admin_tools_it != folder_buckets.end() && admin_tools_it->second.items.size() >= 2);
    const std::wstring user_admin_lnk =
        user_programs.empty() ? std::wstring{} : (user_programs + L"\\administrative tools.lnk");
    const std::wstring common_admin_lnk =
        common_programs.empty() ? std::wstring{} : (common_programs + L"\\administrative tools.lnk");

    // Auto-flatten 1-item subfolders; fold >=2-item subfolders into FolderNode.
    for (auto& [key_lower, bucket] : folder_buckets) {
        if (bucket.items.size() <= 1) {
            if (!bucket.items.empty()) {
                standalone_apps.push_back(std::move(bucket.items[0].entry));
            }
            continue;
        }

        std::sort(bucket.items.begin(), bucket.items.end(),
                  [](const FolderChildCandidate& a, const FolderChildCandidate& b) {
                      if (a.sort_key_lower != b.sort_key_lower) {
                          return a.sort_key_lower < b.sort_key_lower;
                      }
                      return a.name_lower < b.name_lower;
                  });

        FolderNode node;
        node.key_lower = key_lower;
        node.name = std::move(bucket.display_name);
        node.expanded = preserve_state && expanded_folder_keys_.contains(node.key_lower);
        node.children.reserve(bucket.items.size());
        std::vector<size_t> subdepths;
        subdepths.reserve(bucket.items.size());
        for (auto& cand : bucket.items) {
            node.children.push_back(std::move(cand.entry));
            subdepths.push_back(cand.subdepth);
        }
        node.primary_child_index =
            SelectPrimaryFolderChildIndex(node.name, node.children, subdepths);

        const size_t folder_idx = folders_.size();
        const std::wstring folder_pinyin = core::PinyinMatcher::GetCamelPinyin(node.name);
        TopEntry top;
        top.is_folder = true;
        top.bucket = ResolveBucketLetter(node.name, folder_pinyin);
        top.sort_key_lower = BuildSortKeyLower(node.name, folder_pinyin);
        top.name_lower = ToLowerUnicode(node.name);
        top.folder_index = folder_idx;

        folders_.push_back(std::move(node));
        top_entries_.push_back(std::move(top));
    }

    for (auto& app : standalone_apps) {
        // When Windows' Administrative Tools folder ("Windows 工具") is already present as a
        // collapsible folder, omit the redundant top-level Administrative Tools.lnk -> control.exe
        // entry that opens the exact same folder view under an identical localized display name.
        if (has_admin_tools_folder && app.kind == shell_view::CatalogAppKind::Win32) {
            const std::wstring action_lower = ToLowerPath(app.action_path);
            if ((!user_admin_lnk.empty() && action_lower == user_admin_lnk) ||
                (!common_admin_lnk.empty() && action_lower == common_admin_lnk)) {
                const std::wstring target_lower = ToLowerPath(app.target_exe_path);
                if (target_lower.ends_with(L"\\control.exe")) {
                    continue;
                }
            }
        }
        TopEntry top;
        top.is_folder = false;
        top.bucket = ResolveBucketLetter(app.name, app.pinyin);
        top.sort_key_lower = BuildSortKeyLower(app.name, app.pinyin);
        top.name_lower = ToLowerUnicode(app.name);
        top.app = std::move(app);
        top_entries_.push_back(std::move(top));
    }

    std::sort(top_entries_.begin(), top_entries_.end(),
              [](const TopEntry& a, const TopEntry& b) {
                  const int32_t ba = BucketToIndex(a.bucket);
                  const int32_t bb = BucketToIndex(b.bucket);
                  if (ba != bb) return ba < bb;
                  if (a.sort_key_lower != b.sort_key_lower) {
                      return a.sort_key_lower < b.sort_key_lower;
                  }
                  return a.name_lower < b.name_lower;
              });

    RebuildDisplayRows();
    ClampScrollOffset();
    Invalidate();
}

void StartAllAppsView::ResetTransientUiState() noexcept {
    pending_icon_keys_.clear();
    icon_repaint_queued_ = false;
    if (!expanded_folder_keys_.empty()) {
        expanded_folder_keys_.clear();
        for (auto& folder : folders_) {
            folder.expanded = false;
        }
        if (is_loaded_) {
            RebuildDisplayRows();
        }
    }

    scroll_offset_dip_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_row_ = -1;
    pressed_row_ = -1;
    pressed_row_button_.reset();
    selected_row_ = -1;
    last_visible_first_ = 0;
    last_visible_last_ = 0;
    jump_overlay_active_ = false;
    hovered_jump_tile_ = -1;
    pressed_jump_tile_ = -1;
    scrollbar_.Reset();
    pointer_inside_ = false;
    show_keyboard_focus_ring_ = false;
}

void StartAllAppsView::SetShowKeyboardFocusRing(bool show) {
    if (show_keyboard_focus_ring_ != show) {
        show_keyboard_focus_ring_ = show;
        Invalidate();
    }
}

void StartAllAppsView::FocusFromKeyboard(bool first_item) {
    show_keyboard_focus_ring_ = true;
    if (!rows_.empty()) {
        if (first_item) {
            selected_row_ = -1;
            for (size_t i = 0; i < rows_.size(); ++i) {
                if (rows_[i].kind != RowKind::SectionHeader) {
                    selected_row_ = static_cast<int32_t>(i);
                    break;
                }
            }
        } else {
            selected_row_ = -1;
            for (size_t i = rows_.size(); i > 0; --i) {
                if (rows_[i - 1].kind != RowKind::SectionHeader) {
                    selected_row_ = static_cast<int32_t>(i - 1);
                    break;
                }
            }
        }
        if (selected_row_ >= 0) {
            EnsureRowVisible(selected_row_);
        }
    }
    RequestFocus(true);
    Invalidate();
}

void StartAllAppsView::ReleaseAllMemory() noexcept {
    is_loaded_ = false;
    catalog_dirty_ = true;
    is_indexing_ = false;

    folders_.clear();
    folders_.shrink_to_fit();
    top_entries_.clear();
    top_entries_.shrink_to_fit();
    rows_.clear();
    rows_.shrink_to_fit();
    expanded_folder_keys_.clear();
    bucket_row_index_.fill(-1);

    pending_icon_keys_.clear();
    icon_repaint_queued_ = false;

    total_content_height_dip_ = 0.0f;
    scroll_offset_dip_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_row_ = -1;
    pressed_row_ = -1;
    pressed_row_button_.reset();
    selected_row_ = -1;
    last_visible_first_ = 0;
    last_visible_last_ = 0;
    jump_overlay_active_ = false;
    hovered_jump_tile_ = -1;
    pressed_jump_tile_ = -1;
    scrollbar_.Reset();
    pointer_inside_ = false;
    show_keyboard_focus_ring_ = false;
}

void StartAllAppsView::OnDeviceLost() noexcept {
    pending_icon_keys_.clear();
    icon_repaint_queued_ = false;
}

void StartAllAppsView::CloseJumpOverlay() {
    if (jump_overlay_active_) {
        jump_overlay_active_ = false;
        hovered_jump_tile_ = -1;
        pressed_jump_tile_ = -1;
        Invalidate();
    }
}

void StartAllAppsView::RebuildDisplayRows() {
    rows_.clear();
    bucket_row_index_.fill(-1);

    float y = 4.0f;
    wchar_t cur_bucket = 0;
    for (size_t i = 0; i < top_entries_.size(); ++i) {
        const auto& top = top_entries_[i];
        if (top.bucket != cur_bucket) {
            cur_bucket = top.bucket;
            const int32_t b_idx = BucketToIndex(cur_bucket);
            if (b_idx >= 0 && b_idx < 27 && bucket_row_index_[static_cast<size_t>(b_idx)] < 0) {
                bucket_row_index_[static_cast<size_t>(b_idx)] = static_cast<int32_t>(rows_.size());
            }
            DisplayRow hdr{};
            hdr.kind = RowKind::SectionHeader;
            hdr.bucket = cur_bucket;
            hdr.top_dip = y;
            hdr.height_dip = kSectionHeaderHeightDip;
            rows_.push_back(hdr);
            y += hdr.height_dip;
        }

        if (top.is_folder) {
            DisplayRow frow{};
            frow.kind = RowKind::FolderItem;
            frow.bucket = cur_bucket;
            frow.top_index = i;
            frow.top_dip = y;
            frow.height_dip = kItemRowHeightDip;
            rows_.push_back(frow);
            y += frow.height_dip;

            const auto& folder = folders_[top.folder_index];
            if (folder.expanded) {
                for (size_t c = 0; c < folder.children.size(); ++c) {
                    DisplayRow crow{};
                    crow.kind = RowKind::AppItem;
                    crow.bucket = cur_bucket;
                    crow.top_index = i;
                    crow.child_index = c;
                    crow.top_dip = y;
                    crow.height_dip = kItemRowHeightDip;
                    crow.is_folder_child = true;
                    rows_.push_back(crow);
                    y += crow.height_dip;
                }
            }
        } else {
            DisplayRow arow{};
            arow.kind = RowKind::AppItem;
            arow.bucket = cur_bucket;
            arow.top_index = i;
            arow.top_dip = y;
            arow.height_dip = kItemRowHeightDip;
            rows_.push_back(arow);
            y += arow.height_dip;
        }
    }

    total_content_height_dip_ = y + 8.0f;

    if (hovered_row_ >= static_cast<int32_t>(rows_.size())) {
        hovered_row_ = -1;
    }
    if (selected_row_ >= 0) {
        if (rows_.empty()) {
            selected_row_ = -1;
        } else {
            if (static_cast<size_t>(selected_row_) >= rows_.size()) {
                selected_row_ = static_cast<int32_t>(rows_.size() - 1);
            }
            if (rows_[static_cast<size_t>(selected_row_)].kind == RowKind::SectionHeader) {
                int32_t fixed = -1;
                for (int32_t i = selected_row_ + 1; static_cast<size_t>(i) < rows_.size(); ++i) {
                    if (rows_[static_cast<size_t>(i)].kind != RowKind::SectionHeader) {
                        fixed = i;
                        break;
                    }
                }
                if (fixed < 0) {
                    for (int32_t i = selected_row_ - 1; i >= 0; --i) {
                        if (rows_[static_cast<size_t>(i)].kind != RowKind::SectionHeader) {
                            fixed = i;
                            break;
                        }
                    }
                }
                selected_row_ = fixed;
            }
        }
    }
}

const shell_view::CatalogAppEntry* StartAllAppsView::GetRowAppEntry(
    const DisplayRow& row) const noexcept {
    if (row.kind != RowKind::AppItem || row.top_index >= top_entries_.size()) {
        return nullptr;
    }
    const auto& top = top_entries_[row.top_index];
    if (row.is_folder_child) {
        if (!top.is_folder || top.folder_index >= folders_.size()) {
            return nullptr;
        }
        const auto& children = folders_[top.folder_index].children;
        if (row.child_index >= children.size()) {
            return nullptr;
        }
        return &children[row.child_index];
    }
    return &top.app;
}

const shell_view::CatalogAppEntry* StartAllAppsView::GetRowIconSourceApp(
    const DisplayRow& row) const noexcept {
    if (row.kind == RowKind::FolderItem) {
        if (row.top_index >= top_entries_.size()) {
            return nullptr;
        }
        const auto& top = top_entries_[row.top_index];
        if (!top.is_folder || top.folder_index >= folders_.size()) {
            return nullptr;
        }
        const auto& folder = folders_[top.folder_index];
        // Expanded folders render FluentIconGlyph::FolderOpen to avoid duplicating child icons.
        if (folder.expanded || folder.children.empty()) {
            return nullptr;
        }
        const size_t primary_idx =
            (folder.primary_child_index < folder.children.size()) ? folder.primary_child_index : 0;
        return &folder.children[primary_idx];
    }
    return GetRowAppEntry(row);
}

float StartAllAppsView::GetMaxScrollDip() const noexcept {
    const float vp_h = GetLocalBounds().Height();
    return (std::max)(0.0f, total_content_height_dip_ - vp_h);
}

void StartAllAppsView::Arrange(const RectF& final_rect_dip) {
    ui::Widget::Arrange(final_rect_dip);
    ClampScrollOffset();
}

void StartAllAppsView::ClampScrollOffset() noexcept {
    const float max_scroll = GetMaxScrollDip();
    scroll_offset_dip_ = std::clamp(scroll_offset_dip_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_dip_, max_scroll);
}

int32_t StartAllAppsView::HitTestRowAt(PointF local_pos_dip) const noexcept {
    const RectF local = GetLocalBounds();
    if (!local.Contains(local_pos_dip) || rows_.empty()) {
        return -1;
    }
    const float row_left = local.left + kHorizontalPaddingDip;
    const float row_right = local.right - kHorizontalPaddingDip;
    if (local_pos_dip.x < row_left || local_pos_dip.x >= row_right) {
        return -1;
    }
    const float content_y = local_pos_dip.y + scroll_offset_dip_;
    // Binary search by row top_dip
    auto it = std::upper_bound(
        rows_.begin(), rows_.end(), content_y,
        [](float y, const DisplayRow& r) { return y < r.top_dip; });
    if (it == rows_.begin()) {
        return -1;
    }
    --it;
    if (content_y >= it->top_dip && content_y < it->top_dip + it->height_dip) {
        if (it->kind == RowKind::SectionHeader) {
            const float pill_right = (std::min)(row_right, row_left + kSectionHeaderPillWidthDip);
            const float pill_top = it->top_dip + kSectionHeaderPillInsetYDip;
            const float pill_bottom = it->top_dip + it->height_dip - kSectionHeaderPillInsetYDip;
            if (local_pos_dip.x >= pill_right ||
                content_y < pill_top ||
                content_y >= pill_bottom) {
                return -1;
            }
        }
        return static_cast<int32_t>(std::distance(rows_.begin(), it));
    }
    return -1;
}

namespace {

struct JumpGridLayout {
    static constexpr int32_t kCols = 4;
    static constexpr int32_t kRows = 7;

    float origin_x = 0.0f;
    float origin_y = 0.0f;
    float tile_w = 72.0f;
    float tile_h = 48.0f;
    float gap_x = 8.0f;
    float gap_y = 8.0f;
    float font_size = 18.0f;
    float corner_radius = 6.0f;
    bool valid = false;
};

[[nodiscard]] JumpGridLayout ComputeJumpGridLayout(const RectF& local) noexcept {
    JumpGridLayout out{};
    if (local.IsEmpty()) {
        return out;
    }

    constexpr float kNominalTileW = 72.0f;
    constexpr float kNominalTileH = 48.0f;
    constexpr float kNominalGap = 8.0f;
    constexpr float kPadX = 16.0f;
    constexpr float kPadY = 10.0f;

    const float nominal_w = JumpGridLayout::kCols * kNominalTileW + (JumpGridLayout::kCols - 1) * kNominalGap;
    const float nominal_h = JumpGridLayout::kRows * kNominalTileH + (JumpGridLayout::kRows - 1) * kNominalGap;

    const float avail_w = (local.Width() > kPadX * 2.0f + 40.0f) ? (local.Width() - kPadX * 2.0f) : local.Width();
    const float avail_h = (local.Height() > kPadY * 2.0f + 40.0f) ? (local.Height() - kPadY * 2.0f) : local.Height();

    if (avail_w >= nominal_w) {
        out.tile_w = kNominalTileW;
        out.gap_x = kNominalGap;
    } else {
        out.gap_x = std::clamp(avail_w / 39.0f, 2.0f, kNominalGap);
        out.tile_w = (std::max)(12.0f, (avail_w - (JumpGridLayout::kCols - 1) * out.gap_x) / JumpGridLayout::kCols);
    }

    if (avail_h >= nominal_h) {
        out.tile_h = kNominalTileH;
        out.gap_y = kNominalGap;
    } else {
        out.gap_y = std::clamp(avail_h / 48.0f, 2.0f, kNominalGap);
        out.tile_h = (std::max)(12.0f, (avail_h - (JumpGridLayout::kRows - 1) * out.gap_y) / JumpGridLayout::kRows);
    }

    const float grid_w = JumpGridLayout::kCols * out.tile_w + (JumpGridLayout::kCols - 1) * out.gap_x;
    const float grid_h = JumpGridLayout::kRows * out.tile_h + (JumpGridLayout::kRows - 1) * out.gap_y;
    out.origin_x = (std::max)(local.left, local.left + (local.Width() - grid_w) * 0.5f);
    out.origin_y = (std::max)(local.top, local.top + (local.Height() - grid_h) * 0.5f);
    out.font_size = std::clamp((std::min)(out.tile_h * 0.42f, out.tile_w * 0.35f), 11.0f, 18.0f);
    out.corner_radius = std::clamp(out.tile_h * 0.125f, 3.0f, 6.0f);
    out.valid = true;
    return out;
}

} // namespace

RectF StartAllAppsView::GetJumpTileRect(int32_t tile_index) const noexcept {
    const RectF local = GetLocalBounds();
    if (tile_index < 0 || tile_index >= 27 || local.IsEmpty()) {
        return RectF{};
    }
    const JumpGridLayout gl = ComputeJumpGridLayout(local);
    if (!gl.valid) {
        return RectF{};
    }

    const int32_t col = tile_index % JumpGridLayout::kCols;
    const int32_t row = tile_index / JumpGridLayout::kCols;
    return RectF::FromXYWH(
        gl.origin_x + col * (gl.tile_w + gl.gap_x),
        gl.origin_y + row * (gl.tile_h + gl.gap_y),
        gl.tile_w,
        gl.tile_h);
}

int32_t StartAllAppsView::HitTestJumpTileAt(PointF local_pos_dip) const noexcept {
    if (!GetLocalBounds().Contains(local_pos_dip)) {
        return -1;
    }
    for (int32_t i = 0; i < 27; ++i) {
        if (GetJumpTileRect(i).Contains(local_pos_dip)) {
            return i;
        }
    }
    return -1;
}

RectF StartAllAppsView::GetScrollTrackRect() const noexcept {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return RectF{};
    }
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        local.right,
        local.top + 6.0f,
        local.bottom - 6.0f,
        ui::ScrollbarStyle::kHitTrackWidthDip);
}

void StartAllAppsView::EnsureRowVisible(int32_t row_index) {
    if (row_index < 0 || static_cast<size_t>(row_index) >= rows_.size()) {
        return;
    }
    const auto& row = rows_[static_cast<size_t>(row_index)];
    const float vp_h = GetLocalBounds().Height();
    if (row.top_dip < scroll_offset_dip_) {
        scroll_offset_dip_ = row.top_dip;
    } else if (row.top_dip + row.height_dip > scroll_offset_dip_ + vp_h) {
        scroll_offset_dip_ = row.top_dip + row.height_dip - vp_h;
    }
    ClampScrollOffset();
    smooth_scroll_.Cancel(GetHost(), scroll_offset_dip_);
}

ID2D1Bitmap1* StartAllAppsView::FindCachedIcon(
    const shell_view::CatalogAppEntry& app) const noexcept {
    if (icon_pipeline_ == nullptr || texture_pool_ == nullptr || app.action_path.empty()) {
        return nullptr;
    }
    const auto req = shell_view::BuildSharedAppIconRequest(
        app.action_path, app.kind == shell_view::CatalogAppKind::Uwp);
    const uint64_t key = icon_pipeline_->ComputeRequestKey(req);
    return texture_pool_->FindTexture(key);
}

void StartAllAppsView::ScheduleVisibleIcons(size_t first_row, size_t last_row) {
    if (icon_pipeline_ == nullptr || texture_pool_ == nullptr || rows_.empty()) {
        return;
    }

    constexpr size_t kPrefetchRows = 6;
    const size_t start = (first_row > kPrefetchRows) ? (first_row - kPrefetchRows) : 0;
    const size_t end = (std::min)(rows_.size() - 1, last_row + kPrefetchRows);

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::TextureResourcePool* pool_ptr = texture_pool_;

    for (size_t i = start; i <= end; ++i) {
        const auto* app = GetRowIconSourceApp(rows_[i]);
        if (app == nullptr || app->action_path.empty()) {
            continue;
        }
        const auto req = shell_view::BuildSharedAppIconRequest(
            app->action_path, app->kind == shell_view::CatalogAppKind::Uwp);
        const uint64_t key = icon_pipeline_->ComputeRequestKey(req);
        if (texture_pool_->FindTexture(key) != nullptr) {
            continue;
        }
        if (!pending_icon_keys_.insert(key).second) {
            continue;
        }

        (void)icon_pipeline_->RequestIconAsync(
            req,
            core::TextureCacheTier::AppIconLru,
            [weak_self, pool_ptr](uint64_t ready_key, ID2D1Bitmap1* bmp) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<StartAllAppsView*>(locked.get());
                    self->pending_icon_keys_.erase(ready_key);
                    ID2D1Bitmap1* placeholder =
                        (pool_ptr != nullptr) ? pool_ptr->GetPlaceholderBitmap() : nullptr;
                    if (!self->IsVisible() || self->in_paint_pass_ ||
                        self->jump_overlay_active_ || self->icon_repaint_queued_ ||
                        bmp == nullptr || bmp == placeholder ||
                        self->icon_pipeline_ == nullptr || self->rows_.empty() ||
                        self->last_visible_first_ >= self->rows_.size() ||
                        self->last_visible_first_ > self->last_visible_last_) {
                        return;
                    }
                    const size_t vis_end =
                        (std::min)(self->last_visible_last_, self->rows_.size() - 1);
                    for (size_t row_idx = self->last_visible_first_; row_idx <= vis_end; ++row_idx) {
                        const auto* vis_app = self->GetRowIconSourceApp(self->rows_[row_idx]);
                        if (vis_app == nullptr || vis_app->action_path.empty()) {
                            continue;
                        }
                        const auto vis_req = shell_view::BuildSharedAppIconRequest(
                            vis_app->action_path,
                            vis_app->kind == shell_view::CatalogAppKind::Uwp);
                        if (self->icon_pipeline_->ComputeRequestKey(vis_req) == ready_key) {
                            self->icon_repaint_queued_ = true;
                            self->Invalidate();
                            return;
                        }
                    }
                }
            });
    }
}

void StartAllAppsView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (jump_overlay_active_) {
        PaintJumpOverlay(ctx);
    } else {
        PaintListView(ctx);
    }
}

void StartAllAppsView::PaintListView(const ui::PaintContext& ctx) {
    icon_repaint_queued_ = false;
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }

    struct PaintPassGuard {
        bool& flag;
        explicit PaintPassGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~PaintPassGuard() noexcept { flag = false; }
    } paint_guard(in_paint_pass_);

    // Empty or initial indexing placeholder
    if (rows_.empty()) {
        if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
            const std::wstring_view msg = is_indexing_
                ? TrZhEn(L"正在加载应用...", L"Loading apps...")
                : TrZhEn(L"暂无应用", L"No apps found");
            if (auto fmt = ctx.brushes->GetOrCreateTextFormat(
                    L"Segoe UI Variable Text",
                    13.0f,
                    DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                    DWRITE_WORD_WRAPPING_NO_WRAP)) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        msg, fmt, local.Width(), local.Height(), false)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(local.left, local.top),
                        layout.Get(),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        }
        return;
    }

    ClampScrollOffset();

    // Compute visible row range [first_row, last_row] via binary search
    auto it_first = std::upper_bound(
        rows_.begin(), rows_.end(), scroll_offset_dip_,
        [](float y, const DisplayRow& r) { return y < r.top_dip + r.height_dip; });
    const size_t first_row = static_cast<size_t>(std::distance(rows_.begin(), it_first));
    if (first_row >= rows_.size()) {
        return;
    }

    const float view_bottom = scroll_offset_dip_ + local.Height();
    size_t last_row = first_row;
    while (last_row + 1 < rows_.size() && rows_[last_row + 1].top_dip < view_bottom) {
        ++last_row;
    }
    last_visible_first_ = first_row;
    last_visible_last_ = last_row;

    core::PushPixelSnappedClip(
        ctx.dc,
        D2D1::RectF(local.left, local.top, local.right, local.bottom),
        ctx.scale_factor);

    auto fmt_header = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        14.0f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto fmt_item = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        13.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    auto* primary_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
    auto* secondary_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);
    auto* hover_br = ctx.brushes->GetBrush(core::ThemeBrushRole::HoverOverlay);
    auto* press_br = ctx.brushes->GetBrush(core::ThemeBrushRole::PressedOverlay);
    auto* sel_br = ctx.brushes->GetBrush(core::ThemeBrushRole::SelectionFill);
    auto* guide_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle);

    const float row_left = local.left + kHorizontalPaddingDip;
    const float row_right = local.right - kHorizontalPaddingDip;

    for (size_t i = first_row; i <= last_row; ++i) {
        const auto& row = rows_[i];
        const float y = local.top + (row.top_dip - scroll_offset_dip_);
        const RectF row_rc = RectF::FromXYWH(row_left, y, (std::max)(0.0f, row_right - row_left), row.height_dip);

        const bool is_hovered = (static_cast<int32_t>(i) == hovered_row_);
        const bool is_pressed = (static_cast<int32_t>(i) == pressed_row_);
        const bool is_selected = (static_cast<int32_t>(i) == selected_row_);

        if (row.kind == RowKind::SectionHeader) {
            // Compact clickable letter pill on left side of section row
            const RectF hdr_pill = RectF::FromXYWH(
                row_rc.left,
                row_rc.top + kSectionHeaderPillInsetYDip,
                (std::min)(row_rc.Width(), kSectionHeaderPillWidthDip),
                row_rc.Height() - kSectionHeaderPillInsetYDip * 2.0f);
            if (is_pressed && press_br != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(hdr_pill.left, hdr_pill.top, hdr_pill.right, hdr_pill.bottom), 4.0f, 4.0f),
                    press_br);
            } else if (is_hovered && hover_br != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(hdr_pill.left, hdr_pill.top, hdr_pill.right, hdr_pill.bottom), 4.0f, 4.0f),
                    hover_br);
            }

            if (fmt_header && primary_br != nullptr) {
                const wchar_t label[2] = {row.bucket, L'\0'};
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        std::wstring_view(label, 1), fmt_header, hdr_pill.Width(), hdr_pill.Height(), false)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(hdr_pill.left + 10.0f, hdr_pill.top),
                        layout.Get(),
                        primary_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
            continue;
        }

        // Row hover / press / selection background
        const RectF bg_rc = RectF::FromXYWH(row_rc.left, row_rc.top + 1.0f, row_rc.Width(), row_rc.Height() - 2.0f);
        const bool kb_selected = is_selected && show_keyboard_focus_ring_ && IsFocused();
        ID2D1Brush* row_bg = nullptr;
        if (is_pressed) {
            row_bg = press_br;
        } else if (is_hovered) {
            row_bg = hover_br;
        } else if (kb_selected) {
            row_bg = sel_br;
        }
        if (row_bg != nullptr) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bg_rc.left, bg_rc.top, bg_rc.right, bg_rc.bottom), 5.0f, 5.0f),
                row_bg);
        }
        if (kb_selected) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_br = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                ctx.dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(bg_rc.left + 0.75f, bg_rc.top + 0.75f, bg_rc.right - 0.75f, bg_rc.bottom - 0.75f),
                        4.5f,
                        4.5f),
                    focus_br,
                    1.5f);
            }
        }

        const float indent = row.is_folder_child ? kFolderIndentDip : 0.0f;
        if (row.is_folder_child && guide_br != nullptr) {
            const float gx = row_rc.left + 19.0f;
            ctx.dc->DrawLine(
                D2D1::Point2F(gx, row_rc.top),
                D2D1::Point2F(gx, row_rc.bottom),
                guide_br,
                1.0f);
        }

        const float icon_x = row_rc.left + 10.0f + indent;
        const float icon_y = row_rc.top + (row_rc.Height() - kIconSizeDip) * 0.5f;
        const RectF icon_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
            RectF::FromXYWH(icon_x, icon_y, kIconSizeDip, kIconSizeDip), ctx.dpi);
        const uint32_t icon_dest_w_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Width(), ctx.dpi)));
        const uint32_t icon_dest_h_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Height(), ctx.dpi)));

        if (row.kind == RowKind::FolderItem) {
            const auto& folder = folders_[top_entries_[row.top_index].folder_index];
            ID2D1Bitmap1* folder_bmp = nullptr;
            if (!folder.expanded && !folder.children.empty()) {
                const size_t primary_idx =
                    (folder.primary_child_index < folder.children.size()) ? folder.primary_child_index : 0;
                folder_bmp = FindCachedIcon(folder.children[primary_idx]);
            }
            if (folder_bmp != nullptr) {
                const D2D1_SIZE_U bmp_px = folder_bmp->GetPixelSize();
                const bool exact_1to1 = (bmp_px.width == icon_dest_w_px && bmp_px.height == icon_dest_h_px);
                ctx.dc->DrawBitmap(
                    folder_bmp,
                    D2D1::RectF(icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom),
                    ctx.accumulated_opacity,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    folder.expanded ? core::FluentIconGlyph::FolderOpen : core::FluentIconGlyph::Folder,
                    icon_rc,
                    secondary_br != nullptr ? secondary_br : primary_br,
                    18.0f);
            }

            const float text_x = icon_rc.right + 12.0f;
            const float text_w = (std::max)(20.0f, row_rc.right - text_x - 32.0f);
            if (fmt_item && primary_br != nullptr) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        folder.name, fmt_item, text_w, row_rc.Height(), true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_x, row_rc.top),
                        layout.Get(),
                        primary_br,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }

            const RectF chev_rc = RectF::FromXYWH(row_rc.right - 26.0f, row_rc.top, 18.0f, row_rc.Height());
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                folder.expanded ? core::FluentIconGlyph::ChevronDown : core::FluentIconGlyph::ChevronRight,
                chev_rc,
                secondary_br != nullptr ? secondary_br : primary_br,
                10.0f);
        } else if (const auto* app = GetRowAppEntry(row); app != nullptr) {
            if (ID2D1Bitmap1* bmp = FindCachedIcon(*app); bmp != nullptr) {
                const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
                const bool exact_1to1 = (bmp_px.width == icon_dest_w_px && bmp_px.height == icon_dest_h_px);
                ctx.dc->DrawBitmap(
                    bmp,
                    D2D1::RectF(icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom),
                    ctx.accumulated_opacity,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::ViewGrid,
                    icon_rc,
                    secondary_br != nullptr ? secondary_br : primary_br,
                    16.0f);
            }

            const float text_x = icon_rc.right + 12.0f;
            const float text_w = (std::max)(20.0f, row_rc.right - text_x - 10.0f);
            if (fmt_item && primary_br != nullptr) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        app->name, fmt_item, text_w, row_rc.Height(), true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_x, row_rc.top),
                        layout.Get(),
                        primary_br,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();

    PaintScrollBar(ctx);
    ScheduleVisibleIcons(first_row, last_row);
}

void StartAllAppsView::PaintJumpOverlay(const ui::PaintContext& ctx) {
    const RectF local = GetLocalBounds();
    const JumpGridLayout gl = ComputeJumpGridLayout(local);
    if (!gl.valid) {
        return;
    }

    auto fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        gl.font_size,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* primary_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
    auto* disabled_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextDisabled);
    auto* hover_br = ctx.brushes->GetBrush(core::ThemeBrushRole::HoverOverlay);
    auto* press_br = ctx.brushes->GetBrush(core::ThemeBrushRole::PressedOverlay);

    core::PushPixelSnappedClip(ctx.dc, local, ctx.scale_factor);
    for (int32_t i = 0; i < 27; ++i) {
        const RectF tile_rc = GetJumpTileRect(i);
        const bool available = (bucket_row_index_[static_cast<size_t>(i)] >= 0);

        if (available) {
            ID2D1Brush* bg = nullptr;
            if (i == pressed_jump_tile_) {
                bg = press_br;
            } else if (i == hovered_jump_tile_) {
                bg = hover_br;
            }
            if (bg != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(tile_rc.left, tile_rc.top, tile_rc.right, tile_rc.bottom),
                        gl.corner_radius, gl.corner_radius),
                    bg);
            }
        }

        if (fmt) {
            ID2D1Brush* fg = available ? primary_br : disabled_br;
            if (fg != nullptr) {
                const wchar_t ch = IndexToBucket(i);
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        std::wstring_view(&ch, 1), fmt, tile_rc.Width(), tile_rc.Height(), false)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(tile_rc.left, tile_rc.top),
                        layout.Get(),
                        fg,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        }
    }
    ctx.dc->PopAxisAlignedClip();
}

void StartAllAppsView::PaintScrollBar(const ui::PaintContext& ctx) {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty() || GetMaxScrollDip() <= 0.5f) {
        return;
    }
    scrollbar_.Paint(
        ctx,
        GetScrollTrackRect(),
        total_content_height_dip_,
        local.Height(),
        scroll_offset_dip_,
        local.right,
        ui::ScrollbarStyle::kFlyoutRightInsetDip,
        ui::ScrollbarStyle::kMinThumbLengthDip);
}

void StartAllAppsView::OnMouseMove(ui::MouseEvent& event) {
    if (jump_overlay_active_) {
        const int32_t hit = HitTestJumpTileAt(event.local_pos_dip);
        if (hit != hovered_jump_tile_) {
            hovered_jump_tile_ = hit;
            Invalidate();
        }
        return;
    }

    if (scrollbar_.dragging) {
        const RectF local = GetLocalBounds();
        const RectF track = GetScrollTrackRect();
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                track,
                total_content_height_dip_,
                local.Height(),
                event.local_pos_dip,
                scroll_offset_dip_,
                &sb_changed)) {
            if (sb_changed) {
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), scroll_offset_dip_);
                Invalidate();
            }
            event.handled = true;
            return;
        }
    }

    pointer_inside_ = true;
    last_pointer_local_pos_dip_ = event.local_pos_dip;
    const bool sb_hov_changed = scrollbar_.UpdateHover(
        GetMaxScrollDip() > 0.5f, GetScrollTrackRect(), event.local_pos_dip);
    const int32_t row_hit = scrollbar_.hovered ? -1 : HitTestRowAt(event.local_pos_dip);
    if (sb_hov_changed || row_hit != hovered_row_) {
        hovered_row_ = row_hit;
        Invalidate();
    }
}

void StartAllAppsView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    pointer_inside_ = false;
    if (!scrollbar_.dragging &&
        (hovered_row_ != -1 || hovered_jump_tile_ != -1 || scrollbar_.hovered)) {
        hovered_row_ = -1;
        hovered_jump_tile_ = -1;
        scrollbar_.hovered = false;
        Invalidate();
    }
}

void StartAllAppsView::OnMouseDown(ui::MouseEvent& event) {
    if (show_keyboard_focus_ring_) {
        show_keyboard_focus_ring_ = false;
        Invalidate();
    }
    if (jump_overlay_active_) {
        if (event.button == ui::MouseButton::Left) {
            const int32_t hit = HitTestJumpTileAt(event.local_pos_dip);
            if (hit >= 0 && bucket_row_index_[static_cast<size_t>(hit)] >= 0) {
                pressed_jump_tile_ = hit;
                CaptureMouse();
                Invalidate();
            } else {
                CloseJumpOverlay();
            }
            event.handled = true;
        } else if (event.button == ui::MouseButton::Right) {
            CloseJumpOverlay();
            event.handled = true;
        }
        return;
    }

    if (event.button == ui::MouseButton::Left) {
        if (GetMaxScrollDip() > 0.5f) {
            const RectF local = GetLocalBounds();
            const RectF track = GetScrollTrackRect();
            if (scrollbar_.HandleMouseDown(
                    track,
                    total_content_height_dip_,
                    local.Height(),
                    event.local_pos_dip,
                    scroll_offset_dip_)) {
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), scroll_offset_dip_);
                hovered_row_ = -1;
                pressed_row_ = -1;
                pressed_row_button_.reset();
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }

        const int32_t hit = HitTestRowAt(event.local_pos_dip);
        if (hit >= 0 && !pressed_row_button_.has_value()) {
            pressed_row_ = hit;
            pressed_row_button_ = ui::MouseButton::Left;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        const int32_t hit = HitTestRowAt(event.local_pos_dip);
        if (hit >= 0 && static_cast<size_t>(hit) < rows_.size()) {
            const DisplayRow& row = rows_[static_cast<size_t>(hit)];
            if (row.kind == RowKind::FolderItem) {
                if (!scrollbar_.dragging && !pressed_row_button_.has_value()) {
                    pressed_row_ = hit;
                    pressed_row_button_ = ui::MouseButton::Right;
                    CaptureMouse();
                    Invalidate();
                    event.handled = true;
                }
                return;
            }
            const auto* app = GetRowAppEntry(row);
            if (app != nullptr && on_app_context_menu_) {
                PointI screen_pt{};
                if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
                    const uint32_t dpi = GetHost()->GetDpi();
                    POINT pt{
                        DipToPhysical(event.window_pos_dip.x, dpi),
                        DipToPhysical(event.window_pos_dip.y, dpi),
                    };
                    ::ClientToScreen(GetHost()->GetHwnd(), &pt);
                    screen_pt = PointI{pt.x, pt.y};
                }
                on_app_context_menu_(*app, screen_pt);
                event.handled = true;
            }
        }
    }
}

void StartAllAppsView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left && event.button != ui::MouseButton::Right) {
        return;
    }

    if (event.button == ui::MouseButton::Left &&
        scrollbar_.HandleMouseUp(
            GetMaxScrollDip() > 0.5f, GetScrollTrackRect(), event.local_pos_dip)) {
        ReleaseMouseCapture();
        hovered_row_ = scrollbar_.hovered ? -1 : HitTestRowAt(event.local_pos_dip);
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Left && jump_overlay_active_ && pressed_jump_tile_ >= 0) {
        const int32_t target = pressed_jump_tile_;
        const int32_t hit = HitTestJumpTileAt(event.local_pos_dip);
        pressed_jump_tile_ = -1;
        ReleaseMouseCapture();
        event.handled = true;
        if (hit == target && target < 27) {
            const int32_t row_idx = bucket_row_index_[static_cast<size_t>(target)];
            jump_overlay_active_ = false;
            hovered_jump_tile_ = -1;
            if (row_idx >= 0 && static_cast<size_t>(row_idx) < rows_.size()) {
                scroll_offset_dip_ = rows_[static_cast<size_t>(row_idx)].top_dip;
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), scroll_offset_dip_);
            }
        }
        Invalidate();
        return;
    }

    if (pressed_row_ >= 0 && pressed_row_button_.has_value() && event.button == *pressed_row_button_) {
        const int32_t target = pressed_row_;
        const ui::MouseButton active_button = *pressed_row_button_;
        const int32_t hit = HitTestRowAt(event.local_pos_dip);
        pressed_row_ = -1;
        pressed_row_button_.reset();
        ReleaseMouseCapture();
        event.handled = true;

        if (hit == target && static_cast<size_t>(target) < rows_.size()) {
            const DisplayRow row = rows_[static_cast<size_t>(target)];
            if (row.kind == RowKind::FolderItem) {
                auto& folder = folders_[top_entries_[row.top_index].folder_index];
                folder.expanded = !folder.expanded;
                if (folder.expanded) {
                    expanded_folder_keys_.insert(folder.key_lower);
                } else {
                    expanded_folder_keys_.erase(folder.key_lower);
                }
                RebuildDisplayRows();
                ClampScrollOffset();
            } else if (active_button == ui::MouseButton::Left) {
                if (row.kind == RowKind::SectionHeader) {
                    smooth_scroll_.Cancel(GetHost(), scroll_offset_dip_);
                    scrollbar_.Reset();
                    jump_overlay_active_ = true;
                    hovered_jump_tile_ = -1;
                    pressed_jump_tile_ = -1;
                } else if (const auto* app = GetRowAppEntry(row); app != nullptr) {
                    const shell_view::CatalogAppEntry app_copy = *app;
                    const bool run_admin =
                        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
                    if (on_activate_app_) {
                        on_activate_app_(app_copy, run_admin);
                    }
                }
            }
        }
        Invalidate();
    }
}

void StartAllAppsView::OnMouseWheel(ui::MouseEvent& event) {
    if (jump_overlay_active_ || scrollbar_.dragging ||
        event.is_horizontal_wheel || std::abs(event.wheel_delta) < 1e-4f) {
        return;
    }
    const float max_scroll = GetMaxScrollDip();
    if (max_scroll <= 0.5f) {
        return;
    }
    pointer_inside_ = true;
    last_pointer_local_pos_dip_ = event.local_pos_dip;
    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
        kItemRowHeightDip, GetLocalBounds().Height());
    smooth_scroll_.HandleWheel(
        this,
        scroll_offset_dip_,
        max_scroll,
        event.wheel_delta,
        notch_dist,
        [this](float new_offset) {
            const float clamped = std::clamp(new_offset, 0.0f, GetMaxScrollDip());
            if (std::abs(clamped - scroll_offset_dip_) > 0.05f) {
                scroll_offset_dip_ = clamped;
                if (pointer_inside_ && !scrollbar_.dragging && !scrollbar_.hovered) {
                    hovered_row_ = HitTestRowAt(last_pointer_local_pos_dip_);
                }
                Invalidate();
            }
        },
        event.raw_wheel_delta);
    event.handled = true;
}

void StartAllAppsView::OnMouseCaptureLost() {
    scrollbar_.dragging = false;
    pressed_row_ = -1;
    pressed_row_button_.reset();
    pressed_jump_tile_ = -1;
    Invalidate();
}

void StartAllAppsView::OnKeyDown(ui::KeyEvent& event) {
    if (jump_overlay_active_) {
        if (event.virtual_key == VK_ESCAPE) {
            CloseJumpOverlay();
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_TAB) {
        const bool forward = !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
        if (on_tab_navigate_out_) {
            on_tab_navigate_out_(forward);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_BACK) {
        if (on_request_back_) {
            on_request_back_();
            event.handled = true;
        }
        return;
    }

    if (rows_.empty()) {
        if (event.virtual_key == VK_UP && on_navigate_up_) {
            on_navigate_up_();
            event.handled = true;
        }
        return;
    }

    auto ensure_kb_ring = [&]() {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        show_keyboard_focus_ring_ = true;
    };

    auto find_next_selectable = [&](int32_t start, int32_t delta) -> int32_t {
        int32_t cur = start;
        while (true) {
            cur += delta;
            if (cur < 0 || static_cast<size_t>(cur) >= rows_.size()) {
                return -1;
            }
            if (rows_[static_cast<size_t>(cur)].kind != RowKind::SectionHeader) {
                return cur;
            }
        }
    };

    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);

    switch (event.virtual_key) {
        case VK_DOWN: {
            ensure_kb_ring();
            const int32_t next = find_next_selectable(selected_row_, +1);
            if (next >= 0) {
                selected_row_ = next;
                EnsureRowVisible(selected_row_);
                Invalidate();
            }
            event.handled = true;
            break;
        }
        case VK_UP: {
            ensure_kb_ring();
            if (selected_row_ < 0) {
                const int32_t first = find_next_selectable(-1, +1);
                if (first >= 0) {
                    selected_row_ = first;
                    EnsureRowVisible(selected_row_);
                    Invalidate();
                } else if (on_navigate_up_) {
                    on_navigate_up_();
                }
            } else {
                const int32_t prev = find_next_selectable(selected_row_, -1);
                if (prev >= 0) {
                    selected_row_ = prev;
                    EnsureRowVisible(selected_row_);
                    Invalidate();
                } else if (on_navigate_up_) {
                    on_navigate_up_();
                }
            }
            event.handled = true;
            break;
        }
        case VK_RIGHT: {
            ensure_kb_ring();
            if (selected_row_ >= 0 && static_cast<size_t>(selected_row_) < rows_.size()) {
                const DisplayRow row = rows_[static_cast<size_t>(selected_row_)];
                if (row.kind == RowKind::FolderItem) {
                    auto& folder = folders_[top_entries_[row.top_index].folder_index];
                    if (!folder.expanded) {
                        folder.expanded = true;
                        expanded_folder_keys_.insert(folder.key_lower);
                        RebuildDisplayRows();
                        ClampScrollOffset();
                        EnsureRowVisible(selected_row_);
                        Invalidate();
                    } else {
                        const int32_t next = find_next_selectable(selected_row_, +1);
                        if (next >= 0 && rows_[static_cast<size_t>(next)].is_folder_child) {
                            selected_row_ = next;
                            EnsureRowVisible(selected_row_);
                            Invalidate();
                        }
                    }
                }
            }
            event.handled = true;
            break;
        }
        case VK_LEFT: {
            ensure_kb_ring();
            if (selected_row_ >= 0 && static_cast<size_t>(selected_row_) < rows_.size()) {
                const DisplayRow row = rows_[static_cast<size_t>(selected_row_)];
                if (row.kind == RowKind::FolderItem) {
                    auto& folder = folders_[top_entries_[row.top_index].folder_index];
                    if (folder.expanded) {
                        folder.expanded = false;
                        expanded_folder_keys_.erase(folder.key_lower);
                        RebuildDisplayRows();
                        ClampScrollOffset();
                        EnsureRowVisible(selected_row_);
                        Invalidate();
                    }
                } else if (row.is_folder_child) {
                    for (int32_t i = selected_row_ - 1; i >= 0; --i) {
                        if (rows_[static_cast<size_t>(i)].kind == RowKind::FolderItem &&
                            rows_[static_cast<size_t>(i)].top_index == row.top_index) {
                            selected_row_ = i;
                            EnsureRowVisible(selected_row_);
                            Invalidate();
                            break;
                        }
                    }
                }
            }
            event.handled = true;
            break;
        }
        case VK_NEXT: {
            ensure_kb_ring();
            const int32_t page_rows = (std::max)(1, static_cast<int32_t>(GetLocalBounds().Height() / kItemRowHeightDip) - 1);
            int32_t cur = (selected_row_ >= 0) ? selected_row_ : find_next_selectable(-1, +1);
            for (int32_t step = 0; step < page_rows && cur >= 0; ++step) {
                const int32_t next = find_next_selectable(cur, +1);
                if (next < 0) break;
                cur = next;
            }
            if (cur >= 0) {
                selected_row_ = cur;
                EnsureRowVisible(selected_row_);
                Invalidate();
            }
            event.handled = true;
            break;
        }
        case VK_PRIOR: {
            ensure_kb_ring();
            const int32_t page_rows = (std::max)(1, static_cast<int32_t>(GetLocalBounds().Height() / kItemRowHeightDip) - 1);
            int32_t cur = (selected_row_ >= 0) ? selected_row_ : find_next_selectable(-1, +1);
            for (int32_t step = 0; step < page_rows && cur >= 0; ++step) {
                const int32_t prev = find_next_selectable(cur, -1);
                if (prev < 0) break;
                cur = prev;
            }
            if (cur >= 0) {
                selected_row_ = cur;
                EnsureRowVisible(selected_row_);
                Invalidate();
            }
            event.handled = true;
            break;
        }
        case VK_HOME: {
            ensure_kb_ring();
            const int32_t first = find_next_selectable(-1, +1);
            if (first >= 0) {
                selected_row_ = first;
                EnsureRowVisible(selected_row_);
                Invalidate();
            }
            event.handled = true;
            break;
        }
        case VK_END: {
            ensure_kb_ring();
            const int32_t last = find_next_selectable(static_cast<int32_t>(rows_.size()), -1);
            if (last >= 0) {
                selected_row_ = last;
                EnsureRowVisible(selected_row_);
                Invalidate();
            }
            event.handled = true;
            break;
        }
        case VK_APPS:
        case VK_F10: {
            if (event.virtual_key == VK_F10 && !shift) {
                break;
            }
            if (selected_row_ >= 0 && static_cast<size_t>(selected_row_) < rows_.size() &&
                on_app_context_menu_ && GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
                const DisplayRow& row = rows_[static_cast<size_t>(selected_row_)];
                if (const auto* app = GetRowAppEntry(row); app != nullptr) {
                    ensure_kb_ring();
                    const RectF local = GetLocalBounds();
                    const float y = local.top + (row.top_dip - scroll_offset_dip_) + row.height_dip * 0.5f;
                    const PointF win_pt = LocalToWindow(PointF{local.left + kHorizontalPaddingDip + 40.0f, y});
                    const uint32_t dpi = GetHost()->GetDpi();
                    POINT pt{DipToPhysical(win_pt.x, dpi), DipToPhysical(win_pt.y, dpi)};
                    ::ClientToScreen(GetHost()->GetHwnd(), &pt);
                    on_app_context_menu_(*app, PointI{pt.x, pt.y});
                    event.handled = true;
                }
            }
            break;
        }
        case VK_RETURN:
        case VK_SPACE: {
            if (selected_row_ >= 0 && static_cast<size_t>(selected_row_) < rows_.size()) {
                ensure_kb_ring();
                const DisplayRow row = rows_[static_cast<size_t>(selected_row_)];
                if (row.kind == RowKind::FolderItem) {
                    auto& folder = folders_[top_entries_[row.top_index].folder_index];
                    folder.expanded = !folder.expanded;
                    if (folder.expanded) {
                        expanded_folder_keys_.insert(folder.key_lower);
                    } else {
                        expanded_folder_keys_.erase(folder.key_lower);
                    }
                    RebuildDisplayRows();
                    ClampScrollOffset();
                    EnsureRowVisible(selected_row_);
                    Invalidate();
                } else if (const auto* app = GetRowAppEntry(row); app != nullptr && on_activate_app_) {
                    const shell_view::CatalogAppEntry app_copy = *app;
                    const bool run_admin =
                        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
                    on_activate_app_(app_copy, run_admin);
                }
                event.handled = true;
            }
            break;
        }
        default:
            break;
    }
}

void StartAllAppsView::OnFocusGained() {
    show_keyboard_focus_ring_ = (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
    if (show_keyboard_focus_ring_ && selected_row_ < 0) {
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].kind != RowKind::SectionHeader) {
                selected_row_ = static_cast<int32_t>(i);
                EnsureRowVisible(selected_row_);
                break;
            }
        }
    }
    Invalidate();
}

void StartAllAppsView::OnFocusLost() {
    if (show_keyboard_focus_ring_) {
        show_keyboard_focus_ring_ = false;
    }
    Invalidate();
}

} // namespace liteshell::modules
