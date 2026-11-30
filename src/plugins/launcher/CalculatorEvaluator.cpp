#include "plugins/launcher/CalculatorEvaluator.h"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4200 4201)
#endif
#include "tinyexpr.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace liteshell::plugins::launcher {

namespace {

constexpr size_t kMaxExpressionLength = 512;
constexpr size_t kMaxExpandedLength = 2048;
constexpr int kMaxParenDepth = 64;
constexpr int kMaxRecursionDepth = 32;
constexpr double kMaxExactIntDouble = 9007199254740992.0; // 2^53

// Internal non-typeable markers emitted only by Stage 1 / Stage 2 (Stage 1 rejects all < 0x20).
constexpr char kMarkerDegree = '\x1E';
constexpr char kMarkerInternalFn = '\x1F';

[[nodiscard]] constexpr bool IsWideSpace(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\u3000';
}

[[nodiscard]] constexpr bool IsAsciiSpace(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

[[nodiscard]] constexpr bool IsAsciiDigit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] constexpr bool IsAsciiHexDigit(char ch) noexcept {
    return IsAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] constexpr bool IsAsciiAlpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] constexpr bool IsAsciiAlnum(char ch) noexcept {
    return IsAsciiDigit(ch) || IsAsciiAlpha(ch);
}

[[nodiscard]] constexpr char ToLowerAscii(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] constexpr std::wstring_view TrimWide(std::wstring_view sv) noexcept {
    while (!sv.empty() && IsWideSpace(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && IsWideSpace(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] constexpr std::string_view TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && IsAsciiSpace(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && IsAsciiSpace(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string LowerAscii(std::string_view sv) {
    std::string out;
    out.resize(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) {
        out[i] = ToLowerAscii(sv[i]);
    }
    return out;
}

// =============================================================================
// Strict Mathematical Functions (Fail-Closed on Domain/Truncation Errors)
// =============================================================================

double TeCbrt(double x) noexcept {
    return std::cbrt(x);
}

double TeDeg(double x) noexcept {
    return x * (180.0 / 3.14159265358979323846);
}

double TeLog2(double x) noexcept {
    return std::log2(x);
}

double TeRad(double x) noexcept {
    return x * (3.14159265358979323846 / 180.0);
}

double TeRound(double x) noexcept {
    return std::round(x);
}

double TeStrictFac(double x) noexcept {
    if (!std::isfinite(x) || x < 0.0 || std::trunc(x) != x || x > 170.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const int n = static_cast<int>(x);
    double res = 1.0;
    for (int i = 2; i <= n; ++i) {
        res *= static_cast<double>(i);
    }
    return res;
}

uint64_t GcdU64(uint64_t a, uint64_t b) noexcept {
    while (b != 0) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

double TeStrictNcr(double n, double r) noexcept {
    if (!std::isfinite(n) || !std::isfinite(r) ||
        n < 0.0 || r < 0.0 || r > n ||
        std::trunc(n) != n || std::trunc(r) != r ||
        n > kMaxExactIntDouble) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const uint64_t un = static_cast<uint64_t>(n);
    uint64_t ur = static_cast<uint64_t>(r);
    if (ur > un - ur) {
        ur = un - ur;
    }
    if (ur > 1000000ULL) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    uint64_t result = 1;
    for (uint64_t i = 1; i <= ur; ++i) {
        uint64_t m = un - ur + i;
        const uint64_t g = GcdU64(result, i);
        result /= g;
        m /= (i / g);
        if (result > std::numeric_limits<uint64_t>::max() / m) {
            return std::numeric_limits<double>::infinity();
        }
        result *= m;
    }
    return static_cast<double>(result);
}

double TeStrictNpr(double n, double r) noexcept {
    if (!std::isfinite(n) || !std::isfinite(r) ||
        n < 0.0 || r < 0.0 || r > n ||
        std::trunc(n) != n || std::trunc(r) != r ||
        n > kMaxExactIntDouble) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const uint64_t un = static_cast<uint64_t>(n);
    const uint64_t ur = static_cast<uint64_t>(r);
    if (ur > 170ULL) {
        return std::numeric_limits<double>::infinity();
    }
    double result = 1.0;
    for (uint64_t i = 0; i < ur; ++i) {
        result *= static_cast<double>(un - i);
        if (!std::isfinite(result)) {
            return std::numeric_limits<double>::infinity();
        }
    }
    return result;
}

double TeLogBase(double base, double x) noexcept {
    if (!std::isfinite(base) || !std::isfinite(x) ||
        base <= 0.0 || base == 1.0 || x <= 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (base == 2.0) {
        return std::log2(x);
    }
    if (base == 10.0) {
        return std::log10(x);
    }
    return std::log(x) / std::log(base);
}

double TeNthRoot(double n, double x) noexcept {
    if (!std::isfinite(n) || !std::isfinite(x) || n == 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (x == 0.0) {
        return (n > 0.0) ? 0.0 : std::numeric_limits<double>::quiet_NaN();
    }
    if (x < 0.0) {
        if (std::trunc(n) == n && std::fabs(n) <= kMaxExactIntDouble) {
            const int64_t ni = static_cast<int64_t>(n);
            if ((ni & 1) != 0) {
                return -std::pow(-x, 1.0 / n);
            }
        }
        return std::numeric_limits<double>::quiet_NaN();
    }
    return std::pow(x, 1.0 / n);
}

const te_variable kExtraFunctions[] = {
    {"cbrt", reinterpret_cast<const void*>(&TeCbrt), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"deg", reinterpret_cast<const void*>(&TeDeg), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"fac", reinterpret_cast<const void*>(&TeStrictFac), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"log2", reinterpret_cast<const void*>(&TeLog2), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"ncr", reinterpret_cast<const void*>(&TeStrictNcr), TE_FUNCTION2 | TE_FLAG_PURE, nullptr},
    {"npr", reinterpret_cast<const void*>(&TeStrictNpr), TE_FUNCTION2 | TE_FLAG_PURE, nullptr},
    {"rad", reinterpret_cast<const void*>(&TeRad), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"round", reinterpret_cast<const void*>(&TeRound), TE_FUNCTION1 | TE_FLAG_PURE, nullptr},
    {"te_logb", reinterpret_cast<const void*>(&TeLogBase), TE_FUNCTION2 | TE_FLAG_PURE, nullptr},
    {"te_nroot", reinterpret_cast<const void*>(&TeNthRoot), TE_FUNCTION2 | TE_FLAG_PURE, nullptr},
};

// =============================================================================
// Whitelisted Identifiers (Strict Closed Set)
// =============================================================================

[[nodiscard]] constexpr bool IsKnownConstant(std::string_view ident) noexcept {
    return ident == "pi" || ident == "e";
}

// Returns canonical TinyExpr function name for 1-arg functions, or empty if not a known 1-arg function.
[[nodiscard]] constexpr std::string_view CanonicalFunc1(std::string_view ident) noexcept {
    if (ident == "abs" || ident == "acos" || ident == "asin" || ident == "atan" ||
        ident == "cbrt" || ident == "ceil" || ident == "cos" || ident == "cosh" ||
        ident == "deg" || ident == "exp" || ident == "fac" || ident == "floor" ||
        ident == "ln" || ident == "log" || ident == "log10" || ident == "log2" ||
        ident == "rad" || ident == "round" || ident == "sin" || ident == "sinh" ||
        ident == "sqrt" || ident == "tan" || ident == "tanh") {
        return ident;
    }
    if (ident == "arcsin") return "asin";
    if (ident == "arccos") return "acos";
    if (ident == "arctan") return "atan";
    if (ident == "fact") return "fac";
    return {};
}

[[nodiscard]] constexpr bool IsKnownFunc2(std::string_view ident) noexcept {
    return ident == "atan2" || ident == "ncr" || ident == "npr" || ident == "pow";
}

[[nodiscard]] constexpr bool IsKnownAnyFunction(std::string_view ident) noexcept {
    return !CanonicalFunc1(ident).empty() || IsKnownFunc2(ident);
}

[[nodiscard]] bool IsBareSignedDecimalLiteral(std::string_view s) noexcept {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
        ++i;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
            ++i;
        }
    }

    bool has_digits = false;
    while (i < s.size() && IsAsciiDigit(s[i])) {
        has_digits = true;
        ++i;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && IsAsciiDigit(s[i])) {
            has_digits = true;
            ++i;
        }
    }
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return has_digits && i == s.size();
}

// Validates whether s[pos] (which is ',') is a valid decimal thousands separator
// (e.g. 1,234 or 12,345,678.90) rather than a malformed token or C comma operator.
[[nodiscard]] bool IsValidThousandsComma(std::string_view s, size_t pos) noexcept {
    if (pos == 0 || pos + 3 >= s.size()) {
        return false;
    }
    if (!IsAsciiDigit(s[pos + 1]) || !IsAsciiDigit(s[pos + 2]) || !IsAsciiDigit(s[pos + 3])) {
        return false;
    }
    if (pos + 4 < s.size() && IsAsciiAlnum(s[pos + 4]) && s[pos + 4] != 'e' && s[pos + 4] != 'E') {
        return false;
    }

    size_t left = pos;
    while (left > 0 && IsAsciiDigit(s[left - 1])) {
        --left;
    }
    const size_t group_len = pos - left;
    if (group_len == 0 || group_len > 3) {
        return false;
    }

    if (left > 0 && s[left - 1] == ',') {
        return group_len == 3;
    }

    if (s[left] == '0') {
        return false;
    }
    if (left > 0) {
        const char prev = s[left - 1];
        if (prev == '.' || prev == '_' || IsAsciiAlnum(prev)) {
            return false;
        }
    }
    return true;
}

// =============================================================================
// Stage 1: Unicode & Cosmetic Delimiter Normalization
// =============================================================================

[[nodiscard]] constexpr char MapUnicodeSuperscript(wchar_t wc) noexcept {
    switch (wc) {
        case L'\u2070': return '0';
        case L'\u00B9': return '1';
        case L'\u00B2': return '2';
        case L'\u00B3': return '3';
        case L'\u2074': return '4';
        case L'\u2075': return '5';
        case L'\u2076': return '6';
        case L'\u2077': return '7';
        case L'\u2078': return '8';
        case L'\u2079': return '9';
        case L'\u207B': return '-';
        default: return '\0';
    }
}

struct Stage1Result {
    std::string ascii;
    bool had_explicit_trailing_eq = false;
};

[[nodiscard]] std::optional<Stage1Result> NormalizeUnicodeToAscii(std::wstring_view query) {
    std::string out;
    out.reserve(query.size() + 16);

    for (size_t i = 0; i < query.size(); ++i) {
        const wchar_t wc = query[i];

        // Consecutive Unicode superscripts (e.g. 3², 2⁻¹, 10⁶ -> ^(2), ^(-1), ^(6)).
        if (const char sup0 = MapUnicodeSuperscript(wc); sup0 != '\0') {
            std::string exp_digits;
            exp_digits.push_back(sup0);
            while (i + 1 < query.size()) {
                const char sup_next = MapUnicodeSuperscript(query[i + 1]);
                if (sup_next == '\0') {
                    break;
                }
                exp_digits.push_back(sup_next);
                ++i;
            }
            // Superscript '-' only valid as leading sign followed by digits.
            size_t digit_start = (exp_digits[0] == '-') ? 1 : 0;
            if (digit_start >= exp_digits.size()) {
                return std::nullopt;
            }
            for (size_t k = digit_start; k < exp_digits.size(); ++k) {
                if (!IsAsciiDigit(exp_digits[k])) {
                    return std::nullopt;
                }
            }
            out.append("^(");
            out.append(exp_digits);
            out.push_back(')');
            if (out.size() > kMaxExpandedLength) {
                return std::nullopt;
            }
            continue;
        }

        if (wc >= 0x20 && wc <= 0x7E) {
            out.push_back(static_cast<char>(wc));
        } else if (wc >= 0xFF01 && wc <= 0xFF5E) {
            // Fullwidth ASCII ('！'..'～' -> '!'..'~')
            out.push_back(static_cast<char>(wc - 0xFEE0));
        } else if (wc == L'\u3010') { // '【'
            out.push_back('[');
        } else if (wc == L'\u3011') { // '】'
            out.push_back(']');
        } else if (wc == L'\u00D7' || wc == L'\u00B7' || wc == L'\u2219' ||
                   wc == L'\u22C5' || wc == L'\u2217') { // '×', '·', '∙', '⋅', '∗'
            out.push_back('*');
        } else if (wc == L'\u00F7' || wc == L'\u2215') { // '÷', '∕'
            out.push_back('/');
        } else if (wc == L'\u2212' || wc == L'\u2013') { // '−', '–'
            out.push_back('-');
        } else if (wc == L'\u03C0') { // 'π'
            if (!out.empty() && IsAsciiAlpha(out.back())) {
                out.push_back(' ');
            }
            out.append("pi");
            if (i + 1 < query.size()) {
                const wchar_t next_wc = query[i + 1];
                if ((next_wc >= L'a' && next_wc <= L'z') ||
                    (next_wc >= L'A' && next_wc <= L'Z') ||
                    next_wc == L'\u03C0') {
                    out.push_back(' ');
                }
            }
        } else if (wc == L'\u221A') { // '√'
            if (!out.empty() && IsAsciiAlpha(out.back())) {
                out.push_back(' ');
            }
            out.append("\\sqrt ");
        } else if (wc == L'\u221B') { // '∛'
            if (!out.empty() && IsAsciiAlpha(out.back())) {
                out.push_back(' ');
            }
            out.append("\\cbrt ");
        } else if (wc == L'\u00B0') { // '°'
            out.push_back(kMarkerDegree);
        } else if (IsWideSpace(wc)) {
            out.push_back(' ');
        } else {
            return std::nullopt;
        }

        if (out.size() > kMaxExpandedLength) {
            return std::nullopt;
        }
    }

    // Strip optional single trailing '='.
    bool had_trailing_eq = false;
    std::string_view sv = TrimAscii(out);
    if (!sv.empty() && sv.back() == '=') {
        had_trailing_eq = true;
        sv.remove_suffix(1);
        sv = TrimAscii(sv);
    }

    // Strip optional matching outer LaTeX math-mode delimiters: $$...$$, $...$, \(...\), \[...\].
    if (sv.size() >= 4 && sv.substr(0, 2) == "$$" && sv.substr(sv.size() - 2) == "$$") {
        sv = TrimAscii(sv.substr(2, sv.size() - 4));
    } else if (sv.size() >= 2 && sv.front() == '$' && sv.back() == '$') {
        sv = TrimAscii(sv.substr(1, sv.size() - 2));
    } else if (sv.size() >= 4 && sv.substr(0, 2) == "\\(" && sv.substr(sv.size() - 2) == "\\)") {
        sv = TrimAscii(sv.substr(2, sv.size() - 4));
    } else if (sv.size() >= 4 && sv.substr(0, 2) == "\\[" && sv.substr(sv.size() - 2) == "\\]") {
        sv = TrimAscii(sv.substr(2, sv.size() - 4));
    }

    if (sv.empty()) {
        return std::nullopt;
    }

    return Stage1Result{std::string(sv), had_trailing_eq};
}

// =============================================================================
// Stage 2: Deterministic Structured / LaTeX Rewriter (Stack-Matched, No Regex)
// =============================================================================

void SkipSpaces(std::string_view s, size_t& pos) noexcept {
    while (pos < s.size() && IsAsciiSpace(s[pos])) {
        ++pos;
    }
}

// Finds matching closing delimiter for open_ch ('(', '[', '{') starting at open_pos.
// Skips escaped LaTeX braces '\{' and '\}'.
[[nodiscard]] std::optional<size_t> FindMatchingDelimiter(
    std::string_view s,
    size_t open_pos,
    char open_ch,
    char close_ch) noexcept {
    if (open_pos >= s.size() || s[open_pos] != open_ch) {
        return std::nullopt;
    }

    std::array<char, kMaxParenDepth> stack{};
    int depth = 0;
    stack[0] = close_ch;
    depth = 1;

    for (size_t i = open_pos + 1; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch == '\\' && i + 1 < s.size()) {
            const char nxt = s[i + 1];
            if (nxt == '{' || nxt == '}' || nxt == '(' || nxt == ')' || nxt == '[' || nxt == ']') {
                ++i;
                continue;
            }
        }
        if (ch == '(' || ch == '[' || ch == '{') {
            if (depth >= kMaxParenDepth) {
                return std::nullopt;
            }
            stack[static_cast<size_t>(depth++)] = (ch == '(') ? ')' : ((ch == '[') ? ']' : '}');
        } else if (ch == ')' || ch == ']' || ch == '}') {
            if (depth <= 0 || stack[static_cast<size_t>(depth - 1)] != ch) {
                return std::nullopt;
            }
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::nullopt;
}

enum class LeftDelimKind : uint8_t {
    Paren,  // \left( ... \right)
    Square, // \left[ ... \right]
    Brace,  // \left\{ ... \right\}
    Abs,    // \left| ... \right|
};

[[nodiscard]] bool MatchLeftDelimAt(
    std::string_view s,
    size_t pos,
    LeftDelimKind kind,
    size_t& after_pos) noexcept {
    if (pos >= s.size()) {
        return false;
    }
    switch (kind) {
        case LeftDelimKind::Paren:
            if (s[pos] == '(') { after_pos = pos + 1; return true; }
            return false;
        case LeftDelimKind::Square:
            if (s[pos] == '[') { after_pos = pos + 1; return true; }
            return false;
        case LeftDelimKind::Brace:
            if (pos + 1 < s.size() && s[pos] == '\\' && s[pos + 1] == '{') {
                after_pos = pos + 2;
                return true;
            }
            return false;
        case LeftDelimKind::Abs:
            if (s[pos] == '|') { after_pos = pos + 1; return true; }
            return false;
    }
    return false;
}

[[nodiscard]] bool MatchRightDelimAt(
    std::string_view s,
    size_t pos,
    LeftDelimKind kind,
    size_t& after_pos) noexcept {
    if (pos >= s.size()) {
        return false;
    }
    switch (kind) {
        case LeftDelimKind::Paren:
            if (s[pos] == ')') { after_pos = pos + 1; return true; }
            return false;
        case LeftDelimKind::Square:
            if (s[pos] == ']') { after_pos = pos + 1; return true; }
            return false;
        case LeftDelimKind::Brace:
            if (pos + 1 < s.size() && s[pos] == '\\' && s[pos + 1] == '}') {
                after_pos = pos + 2;
                return true;
            }
            return false;
        case LeftDelimKind::Abs:
            if (s[pos] == '|') { after_pos = pos + 1; return true; }
            return false;
    }
    return false;
}

// Finds matching '\right<delim>' for a '\left<delim>' starting at content_start (right after opening delim).
// On success returns {end_of_content (start of \right), pos_after_right_delim}.
[[nodiscard]] std::optional<std::pair<size_t, size_t>> FindMatchingRightDelim(
    std::string_view s,
    size_t content_start,
    LeftDelimKind kind) noexcept {
    int nesting = 1;
    for (size_t i = content_start; i < s.size(); ++i) {
        if (s[i] != '\\') {
            continue;
        }
        if (i + 5 <= s.size() && s.substr(i, 5) == "\\left" &&
            (i + 5 >= s.size() || !IsAsciiAlpha(s[i + 5]))) {
            size_t j = i + 5;
            SkipSpaces(s, j);
            size_t after = 0;
            if (MatchLeftDelimAt(s, j, kind, after)) {
                ++nesting;
                if (nesting > kMaxParenDepth) {
                    return std::nullopt;
                }
                i = after - 1;
                continue;
            }
        }
        if (i + 6 <= s.size() && s.substr(i, 6) == "\\right" &&
            (i + 6 >= s.size() || !IsAsciiAlpha(s[i + 6]))) {
            size_t j = i + 6;
            SkipSpaces(s, j);
            size_t after = 0;
            if (MatchRightDelimAt(s, j, kind, after)) {
                --nesting;
                if (nesting == 0) {
                    return std::pair<size_t, size_t>{i, after};
                }
                i = after - 1;
                continue;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> RewriteStructuredSyntax(
    std::string_view s,
    int depth);

// Reads a mandatory '{...}' LaTeX argument at pos (after optional spaces).
[[nodiscard]] std::optional<std::string> ReadBracedArg(
    std::string_view s,
    size_t& pos,
    int depth) {
    SkipSpaces(s, pos);
    if (pos >= s.size() || s[pos] != '{') {
        return std::nullopt;
    }
    auto close_pos = FindMatchingDelimiter(s, pos, '{', '}');
    if (!close_pos.has_value()) {
        return std::nullopt;
    }
    std::string_view inner = TrimAscii(s.substr(pos + 1, *close_pos - pos - 1));
    if (inner.empty()) {
        return std::nullopt;
    }
    pos = *close_pos + 1;
    return RewriteStructuredSyntax(inner, depth + 1);
}

// Reads a single unsigned primary atom (number literal, constant pi/e/\pi) for bare \sqrt or log_a.
[[nodiscard]] std::optional<std::string> ReadUnsignedSimpleAtom(
    std::string_view s,
    size_t& pos) {
    SkipSpaces(s, pos);
    if (pos >= s.size()) {
        return std::nullopt;
    }

    // \pi constant
    if (s.substr(pos, 3) == "\\pi" &&
        (pos + 3 >= s.size() || !IsAsciiAlpha(s[pos + 3]))) {
        pos += 3;
        return std::string("pi");
    }

    // Hex literal 0x...
    if (s[pos] == '0' && pos + 1 < s.size() && (s[pos + 1] == 'x' || s[pos + 1] == 'X')) {
        size_t j = pos + 2;
        bool any = false;
        while (j < s.size() && (IsAsciiHexDigit(s[j]) || s[j] == '_')) {
            if (s[j] != '_') {
                any = true;
            }
            ++j;
        }
        if (!any) {
            return std::nullopt;
        }
        std::string res(s.substr(pos, j - pos));
        pos = j;
        return res;
    }

    // Binary literal 0b...
    if (s[pos] == '0' && pos + 1 < s.size() && (s[pos + 1] == 'b' || s[pos + 1] == 'B')) {
        size_t j = pos + 2;
        bool any = false;
        while (j < s.size() && (s[j] == '0' || s[j] == '1' || s[j] == '_')) {
            if (s[j] != '_') {
                any = true;
            }
            ++j;
        }
        if (!any) {
            return std::nullopt;
        }
        std::string res(s.substr(pos, j - pos));
        pos = j;
        return res;
    }

    // Unsigned decimal / scientific number
    if (IsAsciiDigit(s[pos]) || s[pos] == '.') {
        size_t j = pos;
        bool has_digits = false;
        while (j < s.size() && (IsAsciiDigit(s[j]) || s[j] == ',' || s[j] == '_')) {
            if (IsAsciiDigit(s[j])) {
                has_digits = true;
            }
            ++j;
        }
        if (j < s.size() && s[j] == '.') {
            ++j;
            while (j < s.size() && IsAsciiDigit(s[j])) {
                has_digits = true;
                ++j;
            }
        }
        if (!has_digits) {
            return std::nullopt;
        }
        if (j < s.size() && (s[j] == 'e' || s[j] == 'E')) {
            size_t ep = j + 1;
            if (ep < s.size() && (s[ep] == '+' || s[ep] == '-')) {
                ++ep;
            }
            if (ep < s.size() && IsAsciiDigit(s[ep])) {
                while (ep < s.size() && IsAsciiDigit(s[ep])) {
                    ++ep;
                }
                j = ep;
            }
        }
        std::string res(s.substr(pos, j - pos));
        pos = j;
        return res;
    }

    // Known constant identifier (pi / e)
    if (IsAsciiAlpha(s[pos])) {
        size_t j = pos;
        while (j < s.size() && IsAsciiAlnum(s[j])) {
            ++j;
        }
        std::string lower = LowerAscii(s.substr(pos, j - pos));
        if (IsKnownConstant(lower)) {
            pos = j;
            return lower;
        }
        return std::nullopt;
    }

    return std::nullopt;
}

// Parses a subscripted logarithm starting right after "log_" or "\log_".
// Emits \x1Flogb((base),(arg)) and advances pos.
[[nodiscard]] std::optional<std::string> ParseSubscriptLog(
    std::string_view s,
    size_t& pos,
    int depth) {
    if (depth >= kMaxRecursionDepth || pos >= s.size()) {
        return std::nullopt;
    }

    // 1. Parse base: {expr}, (expr), or simple unsigned number/constant.
    std::optional<std::string> base;
    if (s[pos] == '{') {
        base = ReadBracedArg(s, pos, depth);
    } else if (s[pos] == '(') {
        auto close_pos = FindMatchingDelimiter(s, pos, '(', ')');
        if (!close_pos.has_value()) {
            return std::nullopt;
        }
        std::string_view inner = TrimAscii(s.substr(pos + 1, *close_pos - pos - 1));
        if (inner.empty()) {
            return std::nullopt;
        }
        pos = *close_pos + 1;
        base = RewriteStructuredSyntax(inner, depth + 1);
    } else {
        base = ReadUnsignedSimpleAtom(s, pos);
    }
    if (!base.has_value() || base->empty()) {
        return std::nullopt;
    }

    // 2. Parse argument: {expr}, (expr), or bare unsigned simple atom (with strict lookahead guard).
    SkipSpaces(s, pos);
    if (pos >= s.size()) {
        return std::nullopt;
    }

    std::optional<std::string> arg;
    bool bare_arg = false;

    if (s[pos] == '{') {
        arg = ReadBracedArg(s, pos, depth);
    } else if (s[pos] == '(') {
        auto close_pos = FindMatchingDelimiter(s, pos, '(', ')');
        if (!close_pos.has_value()) {
            return std::nullopt;
        }
        std::string_view inner = TrimAscii(s.substr(pos + 1, *close_pos - pos - 1));
        if (inner.empty()) {
            return std::nullopt;
        }
        pos = *close_pos + 1;
        arg = RewriteStructuredSyntax(inner, depth + 1);
    } else if (s[pos] == '\\' && pos + 5 <= s.size() && s.substr(pos, 5) == "\\left" &&
               (pos + 5 >= s.size() || !IsAsciiAlpha(s[pos + 5]))) {
        size_t j = pos + 5;
        SkipSpaces(s, j);
        size_t content_start = 0;
        if (!MatchLeftDelimAt(s, j, LeftDelimKind::Paren, content_start)) {
            return std::nullopt;
        }
        auto match = FindMatchingRightDelim(s, content_start, LeftDelimKind::Paren);
        if (!match.has_value()) {
            return std::nullopt;
        }
        std::string_view inner = TrimAscii(s.substr(content_start, match->first - content_start));
        if (inner.empty()) {
            return std::nullopt;
        }
        pos = match->second;
        arg = RewriteStructuredSyntax(inner, depth + 1);
    } else {
        arg = ReadUnsignedSimpleAtom(s, pos);
        bare_arg = true;
    }

    if (!arg.has_value() || arg->empty()) {
        return std::nullopt;
    }

    // Strict zero-ambiguity guard for bare non-parenthesized argument (e.g. reject log_2 2^8, log_2 8*3, log_2 8!).
    if (bare_arg) {
        size_t peek = pos;
        SkipSpaces(s, peek);
        if (peek < s.size()) {
            const char next_ch = s[peek];
            const bool safe_boundary =
                (next_ch == '+' || next_ch == '-' || next_ch == ')' ||
                 next_ch == ']' || next_ch == '}' || next_ch == ',');
            if (!safe_boundary) {
                return std::nullopt;
            }
        }
    }

    std::string out;
    out.push_back(kMarkerInternalFn);
    out.append("logb((");
    out.append(*base);
    out.append("),(");
    out.append(*arg);
    out.append("))");
    return out;
}

// Parses a radical (\sqrt or \cbrt) starting right after the command name.
[[nodiscard]] std::optional<std::string> ParseRadical(
    std::string_view s,
    size_t& pos,
    bool is_cbrt,
    int depth) {
    if (depth >= kMaxRecursionDepth) {
        return std::nullopt;
    }

    SkipSpaces(s, pos);
    if (pos >= s.size()) {
        return std::nullopt;
    }

    // Optional [n] root index on \sqrt[n]{x}
    if (!is_cbrt && s[pos] == '[') {
        auto close_br = FindMatchingDelimiter(s, pos, '[', ']');
        if (!close_br.has_value()) {
            return std::nullopt;
        }
        std::string_view idx_raw = TrimAscii(s.substr(pos + 1, *close_br - pos - 1));
        if (idx_raw.empty()) {
            return std::nullopt;
        }
        pos = *close_br + 1;
        auto idx_rewritten = RewriteStructuredSyntax(idx_raw, depth + 1);
        if (!idx_rewritten.has_value()) {
            return std::nullopt;
        }
        auto rad_rewritten = ReadBracedArg(s, pos, depth);
        if (!rad_rewritten.has_value()) {
            return std::nullopt;
        }
        std::string out;
        out.push_back(kMarkerInternalFn);
        out.append("nroot((");
        out.append(*idx_rewritten);
        out.append("),(");
        out.append(*rad_rewritten);
        out.append("))");
        return out;
    }

    const char* fn_name = is_cbrt ? "cbrt" : "sqrt";

    if (s[pos] == '{') {
        auto arg = ReadBracedArg(s, pos, depth);
        if (!arg.has_value()) {
            return std::nullopt;
        }
        return std::string(fn_name) + "(" + *arg + ")";
    }

    if (s[pos] == '(') {
        auto close_p = FindMatchingDelimiter(s, pos, '(', ')');
        if (!close_p.has_value()) {
            return std::nullopt;
        }
        std::string_view inner = TrimAscii(s.substr(pos + 1, *close_p - pos - 1));
        if (inner.empty()) {
            return std::nullopt;
        }
        pos = *close_p + 1;
        auto arg = RewriteStructuredSyntax(inner, depth + 1);
        if (!arg.has_value()) {
            return std::nullopt;
        }
        return std::string(fn_name) + "(" + *arg + ")";
    }

    // Nested radical: √√16 or \sqrt\sqrt{16}
    if (s.substr(pos, 5) == "\\sqrt" && (pos + 5 >= s.size() || !IsAsciiAlpha(s[pos + 5]))) {
        pos += 5;
        auto inner = ParseRadical(s, pos, false, depth + 1);
        if (!inner.has_value()) {
            return std::nullopt;
        }
        return std::string(fn_name) + "(" + *inner + ")";
    }
    if (s.substr(pos, 5) == "\\cbrt" && (pos + 5 >= s.size() || !IsAsciiAlpha(s[pos + 5]))) {
        pos += 5;
        auto inner = ParseRadical(s, pos, true, depth + 1);
        if (!inner.has_value()) {
            return std::nullopt;
        }
        return std::string(fn_name) + "(" + *inner + ")";
    }

    // Bare single unsigned primary atom (e.g. √9, √pi)
    auto atom = ReadUnsignedSimpleAtom(s, pos);
    if (!atom.has_value()) {
        return std::nullopt;
    }

    // Reject ambiguous postfix '!' or degree right after bare √9 (e.g. √9! could be (√9)! or √(9!)).
    size_t peek = pos;
    SkipSpaces(s, peek);
    if (peek < s.size() && (s[peek] == '!' || s[peek] == kMarkerDegree)) {
        return std::nullopt;
    }

    return std::string(fn_name) + "(" + *atom + ")";
}

[[nodiscard]] bool IsLatexSizingCommand(std::string_view cmd) noexcept {
    return cmd == "big" || cmd == "Big" || cmd == "bigg" || cmd == "Bigg" ||
           cmd == "bigl" || cmd == "bigr" || cmd == "Bigl" || cmd == "Bigr" ||
           cmd == "biggl" || cmd == "biggr" || cmd == "Biggl" || cmd == "Biggr";
}

// Strips purely cosmetic LaTeX delimiter-sizing prefixes (\bigl, \bigr, \Big, etc.)
// strictly when followed by '(', ')', '[', or ']'. Any dangling sizing command is left
// intact so Stage 2 rejects it fail-closed.
[[nodiscard]] std::string StripLatexSizingPrefixes(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '\\' && i + 1 < s.size() && IsAsciiAlpha(s[i + 1])) {
            size_t cmd_end = i + 1;
            while (cmd_end < s.size() && IsAsciiAlpha(s[cmd_end])) {
                ++cmd_end;
            }
            std::string_view cmd = s.substr(i + 1, cmd_end - (i + 1));
            if (IsLatexSizingCommand(cmd)) {
                size_t peek = cmd_end;
                SkipSpaces(s, peek);
                if (peek < s.size() &&
                    (s[peek] == '(' || s[peek] == ')' || s[peek] == '[' || s[peek] == ']')) {
                    i = peek;
                    continue;
                }
            }
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

[[nodiscard]] std::optional<std::string> RewriteStructuredSyntax(
    std::string_view s,
    int depth) {
    if (depth > kMaxRecursionDepth || s.size() > kMaxExpandedLength) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(s.size() + 16);

    std::string last_word;
    bool prev_was_bare_number = false;

    auto append_checked = [&](std::string_view piece) -> bool {
        if (out.size() + piece.size() > kMaxExpandedLength) {
            return false;
        }
        out.append(piece);
        return true;
    };

    for (size_t i = 0; i < s.size();) {
        const char ch = s[i];

        if (IsAsciiSpace(ch)) {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            ++i;
            continue;
        }

        // Convert '^\circ' or '^{\circ}' into internal degree marker.
        if (ch == '^') {
            size_t j = i + 1;
            SkipSpaces(s, j);
            if (j + 5 <= s.size() && s.substr(j, 5) == "\\circ" &&
                (j + 5 >= s.size() || !IsAsciiAlpha(s[j + 5]))) {
                out.push_back(kMarkerDegree);
                i = j + 5;
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }
            if (j < s.size() && s[j] == '{') {
                auto close_b = FindMatchingDelimiter(s, j, '{', '}');
                if (close_b.has_value()) {
                    std::string_view inner = TrimAscii(s.substr(j + 1, *close_b - j - 1));
                    if (inner == "\\circ") {
                        out.push_back(kMarkerDegree);
                        i = *close_b + 1;
                        last_word.clear();
                        prev_was_bare_number = false;
                        continue;
                    }
                }
            }
            out.push_back('^');
            ++i;
            last_word.clear();
            prev_was_bare_number = false;
            continue;
        }

        // Backslash LaTeX commands
        if (ch == '\\') {
            if (i + 1 >= s.size()) {
                return std::nullopt;
            }
            const char nxt = s[i + 1];

            // Single-symbol LaTeX escapes
            if (nxt == ',' || nxt == ';' || nxt == ':' || nxt == '!' || nxt == ' ') {
                if (!out.empty() && out.back() != ' ') {
                    out.push_back(' ');
                }
                i += 2;
                continue;
            }
            if (nxt == '{' || nxt == '}') {
                // Only valid after \left/\right or sizing cmd; bare \{ \} rejected to avoid set notation ambiguity.
                return std::nullopt;
            }
            if (!IsAsciiAlpha(nxt)) {
                return std::nullopt;
            }

            size_t cmd_start = i + 1;
            size_t cmd_end = cmd_start;
            while (cmd_end < s.size() && IsAsciiAlpha(s[cmd_end])) {
                ++cmd_end;
            }
            // Allow trailing digits on commands like \log2, \log10
            while (cmd_end < s.size() && IsAsciiDigit(s[cmd_end])) {
                ++cmd_end;
            }
            std::string_view cmd = s.substr(cmd_start, cmd_end - cmd_start);
            i = cmd_end;

            if (cmd == "quad" || cmd == "qquad") {
                if (!out.empty() && out.back() != ' ') {
                    out.push_back(' ');
                }
                continue;
            }

            if (cmd == "left") {
                SkipSpaces(s, i);
                if (i >= s.size()) {
                    return std::nullopt;
                }
                std::optional<LeftDelimKind> delim_kind;
                size_t content_start = 0;
                if (MatchLeftDelimAt(s, i, LeftDelimKind::Paren, content_start)) {
                    delim_kind = LeftDelimKind::Paren;
                } else if (MatchLeftDelimAt(s, i, LeftDelimKind::Square, content_start)) {
                    if (IsKnownAnyFunction(last_word)) {
                        return std::nullopt;
                    }
                    delim_kind = LeftDelimKind::Square;
                } else if (MatchLeftDelimAt(s, i, LeftDelimKind::Brace, content_start)) {
                    delim_kind = LeftDelimKind::Brace;
                } else if (MatchLeftDelimAt(s, i, LeftDelimKind::Abs, content_start)) {
                    delim_kind = LeftDelimKind::Abs;
                } else {
                    return std::nullopt;
                }

                auto match = FindMatchingRightDelim(s, content_start, *delim_kind);
                if (!match.has_value()) {
                    return std::nullopt;
                }
                std::string_view inner = TrimAscii(s.substr(content_start, match->first - content_start));
                if (inner.empty()) {
                    return std::nullopt;
                }
                auto rewritten = RewriteStructuredSyntax(inner, depth + 1);
                if (!rewritten.has_value()) {
                    return std::nullopt;
                }
                const char* prefix = (*delim_kind == LeftDelimKind::Abs) ? "abs(" : "(";
                if (!append_checked(prefix) || !append_checked(*rewritten) || !append_checked(")")) {
                    return std::nullopt;
                }
                i = match->second;
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "right") {
                // Unmatched \right without corresponding \left -> fail closed.
                return std::nullopt;
            }

            if (cmd == "times" || cmd == "cdot" || cmd == "ast") {
                if (!append_checked(" * ")) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "div") {
                if (!append_checked(" / ")) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "pi") {
                if (!out.empty() && IsAsciiAlpha(out.back())) {
                    out.push_back(' ');
                }
                if (!append_checked("pi")) {
                    return std::nullopt;
                }
                if (i < s.size() && IsAsciiAlpha(s[i])) {
                    out.push_back(' ');
                }
                last_word = "pi";
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac" || cmd == "cfrac") {
                // Reject bare number immediately before \frac (e.g. "2\frac{1}{2}" mixed fraction ambiguity).
                if (prev_was_bare_number) {
                    return std::nullopt;
                }
                auto num = ReadBracedArg(s, i, depth);
                if (!num.has_value()) {
                    return std::nullopt;
                }
                auto den = ReadBracedArg(s, i, depth);
                if (!den.has_value()) {
                    return std::nullopt;
                }
                if (!append_checked("((") || !append_checked(*num) ||
                    !append_checked(")/(") || !append_checked(*den) ||
                    !append_checked("))")) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "binom" || cmd == "dbinom" || cmd == "tbinom") {
                auto n_arg = ReadBracedArg(s, i, depth);
                if (!n_arg.has_value()) {
                    return std::nullopt;
                }
                auto k_arg = ReadBracedArg(s, i, depth);
                if (!k_arg.has_value()) {
                    return std::nullopt;
                }
                if (!append_checked("ncr((") || !append_checked(*n_arg) ||
                    !append_checked("),(") || !append_checked(*k_arg) ||
                    !append_checked("))")) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (cmd == "sqrt" || cmd == "cbrt") {
                auto rad = ParseRadical(s, i, cmd == "cbrt", depth);
                if (!rad.has_value()) {
                    return std::nullopt;
                }
                if (!out.empty() && IsAsciiAlpha(out.back())) {
                    out.push_back(' ');
                }
                if (!append_checked(*rad)) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            std::string lower_cmd = LowerAscii(cmd);
            if (lower_cmd == "log" && i < s.size() && s[i] == '_') {
                ++i;
                auto log_expr = ParseSubscriptLog(s, i, depth);
                if (!log_expr.has_value()) {
                    return std::nullopt;
                }
                if (!append_checked(*log_expr)) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (const std::string_view fn1 = CanonicalFunc1(lower_cmd); !fn1.empty()) {
                if (!out.empty() && IsAsciiAlpha(out.back())) {
                    out.push_back(' ');
                }
                if (!append_checked(fn1)) {
                    return std::nullopt;
                }
                if (i < s.size() && IsAsciiAlpha(s[i])) {
                    out.push_back(' ');
                }
                last_word = std::string(fn1);
                prev_was_bare_number = false;
                continue;
            }

            // Unknown LaTeX command -> fail closed.
            return std::nullopt;
        }

        // Plain identifier (check for plain log_a(b) / log_a b).
        if (IsAsciiAlpha(ch)) {
            size_t start = i;
            while (i < s.size() && IsAsciiAlnum(s[i])) {
                ++i;
            }
            std::string lower = LowerAscii(s.substr(start, i - start));

            if (lower == "log" && i < s.size() && s[i] == '_') {
                ++i;
                auto log_expr = ParseSubscriptLog(s, i, depth);
                if (!log_expr.has_value()) {
                    return std::nullopt;
                }
                if (!append_checked(*log_expr)) {
                    return std::nullopt;
                }
                last_word.clear();
                prev_was_bare_number = false;
                continue;
            }

            if (!append_checked(lower)) {
                return std::nullopt;
            }
            last_word = std::move(lower);
            prev_was_bare_number = false;
            continue;
        }

        // Grouping delimiters: enforce strict matching of (), [], {} and block func[...].
        if (ch == '(' || ch == '[' || ch == '{') {
            // Block square brackets directly after a function name (e.g. log[2](8), Log[2,8], sin[1]).
            if (ch == '[' && IsKnownAnyFunction(last_word)) {
                return std::nullopt;
            }
            const char close_ch = (ch == '(') ? ')' : ((ch == '[') ? ']' : '}');
            auto close_pos = FindMatchingDelimiter(s, i, ch, close_ch);
            if (!close_pos.has_value()) {
                return std::nullopt;
            }
            std::string_view inner = TrimAscii(s.substr(i + 1, *close_pos - i - 1));
            if (inner.empty()) {
                return std::nullopt;
            }
            auto rewritten = RewriteStructuredSyntax(inner, depth + 1);
            if (!rewritten.has_value()) {
                return std::nullopt;
            }
            if (!append_checked("(") || !append_checked(*rewritten) || !append_checked(")")) {
                return std::nullopt;
            }
            i = *close_pos + 1;
            last_word.clear();
            prev_was_bare_number = false;
            continue;
        }

        if (ch == ')' || ch == ']' || ch == '}') {
            // Unmatched closing delimiter.
            return std::nullopt;
        }

        // Numbers (track prev_was_bare_number for mixed-fraction \frac guard).
        if (IsAsciiDigit(ch)) {
            out.push_back(ch);
            ++i;
            last_word.clear();
            prev_was_bare_number = true;
            continue;
        }

        // Pass through remaining ASCII characters for strict Stage 3 validation.
        out.push_back(ch);
        ++i;
        if (ch != '.' && ch != ',' && ch != '_') {
            prev_was_bare_number = false;
        }
        last_word.clear();
    }

    return out;
}

// =============================================================================
// Stage 3: Strict Lexical Tokenization
// =============================================================================

enum class TokenKind : uint8_t {
    Number,
    Constant,
    Func1,
    Func2,
    LParen,
    RParen,
    Comma,
    Op,
    Bang,
    Degree,
};

enum class SpecialDisplayKind : uint8_t {
    None,
    InternalLogBase,
    InternalNthRoot,
};

struct Token {
    TokenKind kind = TokenKind::Number;
    std::string eval_text;
    std::string display_text;
    SpecialDisplayKind special = SpecialDisplayKind::None;
};

[[nodiscard]] std::optional<std::vector<Token>> Tokenize(std::string_view src) {
    struct ParenFrame {
        bool allows_single_comma = false;
        bool comma_consumed = false;
        bool has_content = false;
    };
    std::array<ParenFrame, kMaxParenDepth> paren_stack{};
    int paren_depth = 0;

    std::vector<Token> tokens;
    tokens.reserve(src.size() / 2 + 8);

    auto mark_paren_content = [&]() {
        if (paren_depth > 0) {
            paren_stack[static_cast<size_t>(paren_depth - 1)].has_content = true;
        }
    };

    for (size_t i = 0; i < src.size();) {
        const char ch = src[i];

        if (IsAsciiSpace(ch)) {
            ++i;
            continue;
        }

        // Internal synthesized 2-arg function (\x1Flogb or \x1Fnroot)
        if (ch == kMarkerInternalFn) {
            ++i;
            size_t start = i;
            while (i < src.size() && IsAsciiAlpha(src[i])) {
                ++i;
            }
            std::string_view name = src.substr(start, i - start);
            if (name == "logb") {
                tokens.push_back(Token{
                    TokenKind::Func2, "te_logb", "te_logb", SpecialDisplayKind::InternalLogBase});
            } else if (name == "nroot") {
                tokens.push_back(Token{
                    TokenKind::Func2, "te_nroot", "te_nroot", SpecialDisplayKind::InternalNthRoot});
            } else {
                return std::nullopt;
            }
            mark_paren_content();
            continue;
        }

        if (ch == kMarkerDegree) {
            tokens.push_back(Token{TokenKind::Degree, "", "", SpecialDisplayKind::None});
            mark_paren_content();
            ++i;
            continue;
        }

        // Identifiers (constants and functions)
        if (IsAsciiAlpha(ch)) {
            size_t start = i;
            while (i < src.size() && IsAsciiAlnum(src[i])) {
                ++i;
            }
            std::string ident = LowerAscii(src.substr(start, i - start));

            if (IsKnownConstant(ident)) {
                tokens.push_back(Token{TokenKind::Constant, ident, ident, SpecialDisplayKind::None});
            } else if (const std::string_view fn1 = CanonicalFunc1(ident); !fn1.empty()) {
                std::string disp = (fn1 == "log") ? std::string("log10") : std::string(fn1);
                tokens.push_back(Token{
                    TokenKind::Func1, std::string(fn1), std::move(disp), SpecialDisplayKind::None});
            } else if (IsKnownFunc2(ident)) {
                tokens.push_back(Token{TokenKind::Func2, ident, ident, SpecialDisplayKind::None});
            } else {
                // Unknown identifier -> fail closed.
                return std::nullopt;
            }
            mark_paren_content();
            continue;
        }

        // Numeric literals (binary, hex, decimal / scientific)
        if (IsAsciiDigit(ch) || ch == '.') {
            // Binary literal: 0b...
            if (ch == '0' && i + 1 < src.size() && (src[i + 1] == 'b' || src[i + 1] == 'B')) {
                size_t j = i + 2;
                uint64_t bits_val = 0;
                int sig_bits = 0;
                bool any_bit = false;
                std::string disp = "0b";
                while (j < src.size() && (src[j] == '0' || src[j] == '1' || src[j] == '_')) {
                    if (src[j] == '_') {
                        if (!any_bit || j + 1 >= src.size() ||
                            (src[j + 1] != '0' && src[j + 1] != '1')) {
                            return std::nullopt;
                        }
                        ++j;
                        continue;
                    }
                    const uint64_t bit = static_cast<uint64_t>(src[j] - '0');
                    if (bit == 1 || sig_bits > 0) {
                        ++sig_bits;
                        if (sig_bits > 53) {
                            return std::nullopt;
                        }
                    }
                    bits_val = (bits_val << 1) | bit;
                    disp.push_back(src[j]);
                    any_bit = true;
                    ++j;
                }
                if (!any_bit) {
                    return std::nullopt;
                }
                if (j < src.size() && (IsAsciiAlnum(src[j]) || src[j] == '.' || src[j] == '_')) {
                    return std::nullopt;
                }
                char num_buf[32]{};
                const auto [ptr, ec] = std::to_chars(num_buf, num_buf + sizeof(num_buf), bits_val);
                if (ec != std::errc{}) {
                    return std::nullopt;
                }
                tokens.push_back(Token{
                    TokenKind::Number,
                    std::string(num_buf, static_cast<size_t>(ptr - num_buf)),
                    std::move(disp),
                    SpecialDisplayKind::None});
                mark_paren_content();
                i = j;
                continue;
            }

            // Hex literal: 0x...
            if (ch == '0' && i + 1 < src.size() && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                size_t j = i + 2;
                bool any_hex = false;
                std::string hex_str = "0x";
                while (j < src.size() && (IsAsciiHexDigit(src[j]) || src[j] == '_')) {
                    if (src[j] == '_') {
                        if (!any_hex || j + 1 >= src.size() || !IsAsciiHexDigit(src[j + 1])) {
                            return std::nullopt;
                        }
                        ++j;
                        continue;
                    }
                    hex_str.push_back(ToLowerAscii(src[j]));
                    any_hex = true;
                    ++j;
                }
                if (!any_hex) {
                    return std::nullopt;
                }
                if (j < src.size() && (IsAsciiAlnum(src[j]) || src[j] == '.' || src[j] == '_')) {
                    return std::nullopt;
                }
                tokens.push_back(Token{
                    TokenKind::Number, hex_str, hex_str, SpecialDisplayKind::None});
                mark_paren_content();
                i = j;
                continue;
            }

            // Decimal / scientific literal
            const bool inside_two_arg_fn =
                paren_depth > 0 && paren_stack[static_cast<size_t>(paren_depth - 1)].allows_single_comma;

            std::string eval_num;
            std::string disp_num;
            bool has_digits = false;
            bool has_dot = false;

            while (i < src.size()) {
                const char c = src[i];
                if (IsAsciiDigit(c)) {
                    eval_num.push_back(c);
                    disp_num.push_back(c);
                    has_digits = true;
                    ++i;
                } else if (c == '.') {
                    if (has_dot) {
                        return std::nullopt;
                    }
                    has_dot = true;
                    eval_num.push_back('.');
                    disp_num.push_back('.');
                    ++i;
                } else if (c == '_') {
                    if (!has_digits || i + 1 >= src.size() || !IsAsciiDigit(src[i + 1])) {
                        return std::nullopt;
                    }
                    ++i;
                } else if (c == ',') {
                    if (has_dot || inside_two_arg_fn || !IsValidThousandsComma(src, i)) {
                        break;
                    }
                    disp_num.push_back(',');
                    ++i;
                } else {
                    break;
                }
            }

            if (!has_digits) {
                return std::nullopt;
            }

            // Scientific notation exponent: e[+-]?digits (only when immediately followed by digits, no spaces).
            if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
                size_t ep = i + 1;
                if (ep < src.size() && (src[ep] == '+' || src[ep] == '-')) {
                    ++ep;
                }
                if (ep < src.size() && IsAsciiDigit(src[ep])) {
                    eval_num.push_back('e');
                    disp_num.push_back('e');
                    ++i;
                    if (src[i] == '+' || src[i] == '-') {
                        eval_num.push_back(src[i]);
                        disp_num.push_back(src[i]);
                        ++i;
                    }
                    while (i < src.size() && IsAsciiDigit(src[i])) {
                        eval_num.push_back(src[i]);
                        disp_num.push_back(src[i]);
                        ++i;
                    }
                }
            }

            // Reject malformed second decimal point right after exponent (e.g. 1e2.3)
            if (i < src.size() && src[i] == '.') {
                return std::nullopt;
            }

            tokens.push_back(Token{
                TokenKind::Number, std::move(eval_num), std::move(disp_num), SpecialDisplayKind::None});
            mark_paren_content();
            continue;
        }

        if (ch == '(') {
            if (paren_depth >= kMaxParenDepth) {
                return std::nullopt;
            }
            const bool is_fn2_call = !tokens.empty() && tokens.back().kind == TokenKind::Func2;
            mark_paren_content();
            paren_stack[static_cast<size_t>(paren_depth++)] = ParenFrame{is_fn2_call, false, false};
            tokens.push_back(Token{TokenKind::LParen, "(", "(", SpecialDisplayKind::None});
            ++i;
            continue;
        }

        if (ch == ')') {
            if (paren_depth <= 0) {
                return std::nullopt;
            }
            const ParenFrame closed = paren_stack[static_cast<size_t>(--paren_depth)];
            if (!closed.has_content) {
                return std::nullopt;
            }
            if (closed.allows_single_comma && !closed.comma_consumed) {
                return std::nullopt;
            }
            tokens.push_back(Token{TokenKind::RParen, ")", ")", SpecialDisplayKind::None});
            ++i;
            continue;
        }

        if (ch == ',') {
            if (paren_depth <= 0) {
                return std::nullopt;
            }
            ParenFrame& top = paren_stack[static_cast<size_t>(paren_depth - 1)];
            if (!top.allows_single_comma || top.comma_consumed || !top.has_content) {
                return std::nullopt;
            }
            top.comma_consumed = true;
            top.has_content = false; // Require non-empty 2nd argument
            tokens.push_back(Token{TokenKind::Comma, ",", ", ", SpecialDisplayKind::None});
            ++i;
            continue;
        }

        if (ch == '!') {
            tokens.push_back(Token{TokenKind::Bang, "!", "!", SpecialDisplayKind::None});
            mark_paren_content();
            ++i;
            continue;
        }

        if (ch == '*' && i + 1 < src.size() && src[i + 1] == '*') {
            if (i + 2 < src.size() && src[i + 2] == '*') {
                return std::nullopt;
            }
            tokens.push_back(Token{TokenKind::Op, "^", "^", SpecialDisplayKind::None});
            mark_paren_content();
            i += 2;
            continue;
        }

        if (ch == '+' || ch == '-' || ch == '*' || ch == '/' || ch == '%' || ch == '^') {
            std::string op(1, ch);
            tokens.push_back(Token{TokenKind::Op, op, op, SpecialDisplayKind::None});
            mark_paren_content();
            ++i;
            continue;
        }

        // Reject everything else ('=', '<', '>', '&', '|', '$', '_', etc.)
        return std::nullopt;
    }

    if (paren_depth != 0 || tokens.empty()) {
        return std::nullopt;
    }
    return tokens;
}

// =============================================================================
// Stage 4: Strict Postfix & Unambiguous Implicit Multiplication Transform
// =============================================================================

// Finds the start index of the immediately preceding primary expression ending at last_idx.
// Returns std::nullopt if last_idx does not end a valid primary (Number, Constant, (...) or func(...)).
[[nodiscard]] std::optional<size_t> FindPrecedingPrimaryStart(
    const std::vector<Token>& out,
    size_t last_idx) noexcept {
    if (last_idx >= out.size()) {
        return std::nullopt;
    }
    const TokenKind kind = out[last_idx].kind;
    if (kind == TokenKind::Number) {
        return last_idx;
    }
    if (kind == TokenKind::RParen) {
        int depth = 1;
        size_t pos = last_idx;
        while (pos > 0) {
            --pos;
            if (out[pos].kind == TokenKind::RParen) {
                ++depth;
            } else if (out[pos].kind == TokenKind::LParen) {
                --depth;
                if (depth == 0) {
                    if (pos > 0 &&
                        (out[pos - 1].kind == TokenKind::Func1 ||
                         out[pos - 1].kind == TokenKind::Func2)) {
                        return pos - 1;
                    }
                    return pos;
                }
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool TransformTokens(std::vector<Token>& tokens) {
    // Pass 4a: Normalize bare 1-arg function calls (Guard B) & verify 2-arg calls have '('.
    {
        std::vector<Token> norm;
        norm.reserve(tokens.size() + 8);
        for (size_t i = 0; i < tokens.size(); ++i) {
            const Token& tok = tokens[i];
            if (tok.kind == TokenKind::Func2) {
                if (i + 1 >= tokens.size() || tokens[i + 1].kind != TokenKind::LParen) {
                    return false;
                }
                norm.push_back(tok);
                continue;
            }
            if (tok.kind == TokenKind::Func1) {
                if (i + 1 >= tokens.size()) {
                    return false;
                }
                if (tokens[i + 1].kind == TokenKind::LParen) {
                    norm.push_back(tok);
                    continue;
                }
                // Bare 1-arg function without parentheses: allow ONLY single Number/Constant
                // followed by end, ')', ',', '+', or '-' (rejects sin 2pi, cos pi/2, sin 2^3, etc.).
                const Token& arg = tokens[i + 1];
                if (arg.kind != TokenKind::Number && arg.kind != TokenKind::Constant) {
                    return false;
                }
                if (i + 2 < tokens.size()) {
                    const Token& after = tokens[i + 2];
                    const bool safe_after =
                        after.kind == TokenKind::RParen ||
                        after.kind == TokenKind::Comma ||
                        (after.kind == TokenKind::Op &&
                         (after.eval_text == "+" || after.eval_text == "-"));
                    if (!safe_after) {
                        return false;
                    }
                }
                norm.push_back(tok);
                norm.push_back(Token{TokenKind::LParen, "(", "(", SpecialDisplayKind::None});
                norm.push_back(arg);
                norm.push_back(Token{TokenKind::RParen, ")", ")", SpecialDisplayKind::None});
                ++i;
                continue;
            }
            norm.push_back(tok);
        }
        tokens = std::move(norm);
    }

    // Pass 4b: Postfix factorial ('!') and degree ('°') wrapping.
    {
        std::vector<Token> out;
        out.reserve(tokens.size() + 16);

        std::array<bool, kMaxParenDepth + 1> after_pow_stack{};
        int pdepth = 0;
        bool prev_was_postfix_bang = false;
        bool prev_was_postfix_deg = false;

        for (size_t i = 0; i < tokens.size(); ++i) {
            const Token& tok = tokens[i];

            if (tok.kind == TokenKind::Bang) {
                // Reject double/chained factorial (e.g. 5!!) and leading '!'.
                if (prev_was_postfix_bang || out.empty()) {
                    return false;
                }
                auto start = FindPrecedingPrimaryStart(out, out.size() - 1);
                if (!start.has_value()) {
                    return false;
                }
                out.insert(
                    out.begin() + static_cast<std::ptrdiff_t>(*start),
                    {Token{TokenKind::Func1, "fac", "fac", SpecialDisplayKind::None},
                     Token{TokenKind::LParen, "(", "(", SpecialDisplayKind::None}});
                out.push_back(Token{TokenKind::RParen, ")", ")", SpecialDisplayKind::None});
                prev_was_postfix_bang = true;
                prev_was_postfix_deg = false;
                continue;
            }

            if (tok.kind == TokenKind::Degree) {
                // Reject chained '°°' and '2^3°' ambiguity (Guard C).
                if (prev_was_postfix_deg || out.empty() ||
                    after_pow_stack[static_cast<size_t>(pdepth)]) {
                    return false;
                }
                auto start = FindPrecedingPrimaryStart(out, out.size() - 1);
                if (!start.has_value()) {
                    return false;
                }
                out.insert(
                    out.begin() + static_cast<std::ptrdiff_t>(*start),
                    {Token{TokenKind::Func1, "rad", "rad", SpecialDisplayKind::None},
                     Token{TokenKind::LParen, "(", "(", SpecialDisplayKind::None}});
                out.push_back(Token{TokenKind::RParen, ")", ")", SpecialDisplayKind::None});
                prev_was_postfix_deg = true;
                prev_was_postfix_bang = false;
                continue;
            }

            prev_was_postfix_bang = false;
            prev_was_postfix_deg = false;

            if (tok.kind == TokenKind::LParen) {
                if (pdepth >= kMaxParenDepth) {
                    return false;
                }
                ++pdepth;
                after_pow_stack[static_cast<size_t>(pdepth)] = false;
            } else if (tok.kind == TokenKind::RParen) {
                if (pdepth <= 0) {
                    return false;
                }
                --pdepth;
            } else if (tok.kind == TokenKind::Op) {
                after_pow_stack[static_cast<size_t>(pdepth)] = (tok.eval_text == "^");
            } else if (tok.kind == TokenKind::Comma) {
                after_pow_stack[static_cast<size_t>(pdepth)] = false;
            }

            out.push_back(tok);
        }
        tokens = std::move(out);
    }

    // Pass 4c: Unambiguous implicit multiplication insertion with Guards A, C, D.
    {
        struct PrecedenceState {
            bool after_div_or_mod = false;
            bool after_pow = false;
        };
        std::array<PrecedenceState, kMaxParenDepth + 1> state_stack{};
        int pdepth = 0;

        std::vector<Token> out;
        out.reserve(tokens.size() + 16);

        for (size_t i = 0; i < tokens.size(); ++i) {
            const Token& cur = tokens[i];

            if (!out.empty()) {
                const TokenKind prev_k = out.back().kind;
                const TokenKind cur_k = cur.kind;

                // Guard D: Never multiply adjacent numbers (e.g. "1 2") or constant followed by number ("pi 2").
                if ((prev_k == TokenKind::Number && cur_k == TokenKind::Number) ||
                    (prev_k == TokenKind::Constant && cur_k == TokenKind::Number)) {
                    return false;
                }

                const bool prev_is_value =
                    prev_k == TokenKind::Number ||
                    prev_k == TokenKind::RParen ||
                    prev_k == TokenKind::Constant;
                const bool cur_starts_value =
                    cur_k == TokenKind::LParen ||
                    cur_k == TokenKind::Constant ||
                    cur_k == TokenKind::Func1 ||
                    cur_k == TokenKind::Func2 ||
                    (cur_k == TokenKind::Number && prev_k == TokenKind::RParen);

                if (prev_is_value && cur_starts_value) {
                    const PrecedenceState& st = state_stack[static_cast<size_t>(pdepth)];
                    // Guard A (blocks 6/2(1+2), 1/2pi, 1/(1+2)(3+4)) & Guard C (blocks 2^3(4), 2^2pi).
                    if (st.after_div_or_mod || st.after_pow) {
                        return false;
                    }
                    out.push_back(Token{TokenKind::Op, "*", "*", SpecialDisplayKind::None});
                }
            }

            if (cur.kind == TokenKind::LParen) {
                if (pdepth >= kMaxParenDepth) {
                    return false;
                }
                ++pdepth;
                state_stack[static_cast<size_t>(pdepth)] = PrecedenceState{};
            } else if (cur.kind == TokenKind::RParen) {
                if (pdepth <= 0) {
                    return false;
                }
                --pdepth;
            } else if (cur.kind == TokenKind::Op) {
                PrecedenceState& st = state_stack[static_cast<size_t>(pdepth)];
                if (cur.eval_text == "/" || cur.eval_text == "%") {
                    st.after_div_or_mod = true;
                    st.after_pow = false;
                } else if (cur.eval_text == "^") {
                    st.after_pow = true;
                } else {
                    // Explicit '+', '-', '*' reset both flags.
                    st.after_div_or_mod = false;
                    st.after_pow = false;
                }
            } else if (cur.kind == TokenKind::Comma) {
                state_stack[static_cast<size_t>(pdepth)] = PrecedenceState{};
            }

            out.push_back(cur);
        }
        tokens = std::move(out);
    }

    return !tokens.empty();
}

// =============================================================================
// Stage 5: Expression Emission & Result Formatting
// =============================================================================

// Strips one redundant outer (...) pair from a token slice when matched end-to-end.
void TrimOuterParenTokens(
    const std::vector<Token>& tokens,
    size_t& begin,
    size_t& end) noexcept {
    while (end >= begin + 2 &&
           tokens[begin].kind == TokenKind::LParen &&
           tokens[end - 1].kind == TokenKind::RParen) {
        int depth = 0;
        bool matches_end = true;
        for (size_t i = begin; i < end - 1; ++i) {
            if (tokens[i].kind == TokenKind::LParen) ++depth;
            else if (tokens[i].kind == TokenKind::RParen) --depth;
            if (depth == 0) {
                matches_end = false;
                break;
            }
        }
        if (!matches_end) {
            break;
        }
        ++begin;
        --end;
    }
}

void EmitDisplayRange(
    const std::vector<Token>& tokens,
    size_t begin,
    size_t end,
    std::string& out,
    int depth) {
    if (depth > kMaxRecursionDepth) {
        return;
    }
    for (size_t i = begin; i < end; ++i) {
        const Token& tok = tokens[i];
        if (tok.special == SpecialDisplayKind::InternalLogBase ||
            tok.special == SpecialDisplayKind::InternalNthRoot) {
            // Find matching "(arg1, arg2)"
            if (i + 1 < end && tokens[i + 1].kind == TokenKind::LParen) {
                int pdepth = 1;
                size_t comma_pos = end;
                size_t close_pos = end;
                for (size_t j = i + 2; j < end; ++j) {
                    if (tokens[j].kind == TokenKind::LParen) {
                        ++pdepth;
                    } else if (tokens[j].kind == TokenKind::RParen) {
                        --pdepth;
                        if (pdepth == 0) {
                            close_pos = j;
                            break;
                        }
                    } else if (tokens[j].kind == TokenKind::Comma && pdepth == 1) {
                        comma_pos = j;
                    }
                }
                if (comma_pos < close_pos && close_pos < end) {
                    size_t a1_b = i + 2;
                    size_t a1_e = comma_pos;
                    size_t a2_b = comma_pos + 1;
                    size_t a2_e = close_pos;
                    TrimOuterParenTokens(tokens, a1_b, a1_e);
                    TrimOuterParenTokens(tokens, a2_b, a2_e);

                    if (tok.special == SpecialDisplayKind::InternalLogBase) {
                        out.append("(ln(");
                        EmitDisplayRange(tokens, a2_b, a2_e, out, depth + 1);
                        out.append(")/ln(");
                        EmitDisplayRange(tokens, a1_b, a1_e, out, depth + 1);
                        out.append("))");
                    } else {
                        out.append("((");
                        EmitDisplayRange(tokens, a2_b, a2_e, out, depth + 1);
                        out.append(")^(1/(");
                        EmitDisplayRange(tokens, a1_b, a1_e, out, depth + 1);
                        out.append(")))");
                    }
                    i = close_pos;
                    continue;
                }
            }
        }
        out.append(tok.display_text);
    }
}

[[nodiscard]] std::wstring AsciiToWide(std::string_view s) {
    std::wstring out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<wchar_t>(static_cast<unsigned char>(s[i]));
    }
    return out;
}

[[nodiscard]] std::optional<std::wstring> FormatDoubleResult(double value) {
    if (!std::isfinite(value)) {
        return std::nullopt;
    }

    const double clean_val = (value == 0.0) ? 0.0 : value;
    char buf[64]{};

    if (std::fabs(clean_val) <= kMaxExactIntDouble && std::trunc(clean_val) == clean_val) {
        const int64_t int_val = static_cast<int64_t>(clean_val);
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), int_val);
        if (ec != std::errc{}) {
            return std::nullopt;
        }
        return AsciiToWide(std::string_view(buf, static_cast<size_t>(ptr - buf)));
    }

    const auto [ptr, ec] =
        std::to_chars(buf, buf + sizeof(buf), clean_val, std::chars_format::general, 14);
    if (ec != std::errc{}) {
        return std::nullopt;
    }

    std::string_view sv(buf, static_cast<size_t>(ptr - buf));
    if (sv == "-0") {
        sv = "0";
    }
    return AsciiToWide(sv);
}

} // namespace

bool CalculatorEvaluator::IsCalculatorQuery(std::wstring_view query) noexcept {
    while (!query.empty() && IsWideSpace(query.front())) {
        query.remove_prefix(1);
    }
    return !query.empty() && (query.front() == L'=' || query.front() == L'\uFF1D');
}

std::optional<CalculatorEvalResult> CalculatorEvaluator::TryEvaluate(
    std::wstring_view query) {
    if (!IsCalculatorQuery(query)) {
        return std::nullopt;
    }

    query = TrimWide(query);
    query.remove_prefix(1); // Strip leading '=' or '＝'
    query = TrimWide(query);

    if (query.empty() || query.size() > kMaxExpressionLength) {
        return std::nullopt;
    }

    // Stage 1: Unicode & cosmetic symbol normalization.
    auto stage1 = NormalizeUnicodeToAscii(query);
    if (!stage1.has_value()) {
        return std::nullopt;
    }

    // Do not pop up redundant result while user is still typing a bare decimal literal (e.g. "= 123").
    if (!stage1->had_explicit_trailing_eq && IsBareSignedDecimalLiteral(stage1->ascii)) {
        return std::nullopt;
    }

    // Stage 2: Deterministic structured & LaTeX subset rewriter (with strict bracket matching).
    const std::string desized = StripLatexSizingPrefixes(stage1->ascii);
    auto rewritten = RewriteStructuredSyntax(desized, 0);
    if (!rewritten.has_value() || rewritten->empty() || rewritten->size() > kMaxExpandedLength) {
        return std::nullopt;
    }

    // Stage 3: Strict closed-set lexical tokenization.
    auto tokens = Tokenize(*rewritten);
    if (!tokens.has_value()) {
        return std::nullopt;
    }

    // Stage 4: Strict bare-fn guard, postfix '!'/'°', and zero-ambiguity implicit multiplication.
    if (!TransformTokens(*tokens)) {
        return std::nullopt;
    }

    // Stage 5: Emit explicit evaluation & display strings, then evaluate with TinyExpr.
    std::string eval_expr;
    eval_expr.reserve(rewritten->size() + 32);
    for (const Token& tok : *tokens) {
        eval_expr.append(tok.eval_text);
        if (eval_expr.size() > kMaxExpandedLength) {
            return std::nullopt;
        }
    }

    std::string display_expr;
    display_expr.reserve(eval_expr.size() + 16);
    EmitDisplayRange(*tokens, 0, tokens->size(), display_expr, 0);

    int err = 0;
    te_expr* compiled = te_compile(
        eval_expr.c_str(),
        kExtraFunctions,
        static_cast<int>(std::size(kExtraFunctions)),
        &err);
    if (compiled == nullptr || err != 0) {
        if (compiled != nullptr) {
            te_free(compiled);
        }
        return std::nullopt;
    }

    const double result_val = te_eval(compiled);
    te_free(compiled);

    auto formatted = FormatDoubleResult(result_val);
    if (!formatted.has_value()) {
        return std::nullopt;
    }

    return CalculatorEvalResult{
        std::move(*formatted),
        AsciiToWide(display_expr),
    };
}

} // namespace liteshell::plugins::launcher
