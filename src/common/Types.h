#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace liteshell {

// ============================================================================
// 7.2.1 (2) Host Process Exit Code Contract (HostExitCode)
// ============================================================================

enum class HostExitCode : uint32_t {
    // Normal exit (WM_ENDSESSION logout/shutdown).
    // Watchdog cleans up handles and exits without restarting Host or launching explorer.exe.
    CleanExit = 0,

    // Internal shell restart request or Watchdog emergency hotkey (Ctrl+Alt+Shift+R).
    // Watchdog resets sliding crash counter and immediately relaunches LiteShell.Host.exe.
    RestartRequested = 100,

    // User-initiated fallback, Watchdog hotkey (Ctrl+Alt+Shift+E), or fatal incompatibility.
    // Watchdog stops retrying, restores Explorer registry verbs, and launches %SystemRoot%\explorer.exe.
    FallbackToExplorer = 101,

    // Representative unhandled SEH crash code (any exit code outside {0, 100, 101} is treated as a crash).
    // Watchdog captures MiniDump and applies the 10s / 3-crash circuit breaker policy.
    UnhandledCrash = 0xC0000005u,
};

[[nodiscard]] constexpr uint32_t ToExitCodeValue(HostExitCode code) noexcept {
    return static_cast<uint32_t>(code);
}

[[nodiscard]] constexpr bool IsControlledExitCode(uint32_t exit_code) noexcept {
    return exit_code == static_cast<uint32_t>(HostExitCode::CleanExit) ||
           exit_code == static_cast<uint32_t>(HostExitCode::RestartRequested) ||
           exit_code == static_cast<uint32_t>(HostExitCode::FallbackToExplorer);
}

[[nodiscard]] constexpr bool IsUnhandledCrashExitCode(uint32_t exit_code) noexcept {
    return !IsControlledExitCode(exit_code);
}

// ============================================================================
// DPI Scaling Constants & Conversion Helpers
// ============================================================================

inline constexpr uint32_t kDefaultSystemDpi = 96;

[[nodiscard]] constexpr float GetDpiScaleFactor(uint32_t dpi) noexcept {
    return dpi > 0 ? (static_cast<float>(dpi) / static_cast<float>(kDefaultSystemDpi)) : 1.0f;
}

[[nodiscard]] inline int32_t DipToPhysical(float dip, uint32_t dpi) noexcept {
    return static_cast<int32_t>(std::lround(dip * GetDpiScaleFactor(dpi)));
}

[[nodiscard]] constexpr float PhysicalToDip(int32_t physical_px, uint32_t dpi) noexcept {
    return static_cast<float>(physical_px) / GetDpiScaleFactor(dpi);
}

// ============================================================================
// Basic 2D Geometry Primitives (Physical Integer & DIP Floating-Point)
// ============================================================================

struct PointI {
    int32_t x = 0;
    int32_t y = 0;

    constexpr PointI() noexcept = default;
    constexpr PointI(int32_t x_val, int32_t y_val) noexcept : x(x_val), y(y_val) {}

    constexpr bool operator==(const PointI&) const noexcept = default;

    [[nodiscard]] constexpr PointI Offset(int32_t dx, int32_t dy) const noexcept {
        return {x + dx, y + dy};
    }
};

struct PointF {
    float x = 0.0f;
    float y = 0.0f;

    constexpr PointF() noexcept = default;
    constexpr PointF(float x_val, float y_val) noexcept : x(x_val), y(y_val) {}

    constexpr bool operator==(const PointF&) const noexcept = default;

    [[nodiscard]] constexpr PointF Offset(float dx, float dy) const noexcept {
        return {x + dx, y + dy};
    }
};

struct SizeI {
    int32_t width = 0;
    int32_t height = 0;

    constexpr SizeI() noexcept = default;
    constexpr SizeI(int32_t w, int32_t h) noexcept : width(w), height(h) {}

    constexpr bool operator==(const SizeI&) const noexcept = default;

    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return width <= 0 || height <= 0;
    }
};

struct SizeF {
    float width = 0.0f;
    float height = 0.0f;

    constexpr SizeF() noexcept = default;
    constexpr SizeF(float w, float h) noexcept : width(w), height(h) {}

    constexpr bool operator==(const SizeF&) const noexcept = default;

    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return width <= 0.0f || height <= 0.0f;
    }
};

struct ThicknessF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    constexpr ThicknessF() noexcept = default;
    constexpr explicit ThicknessF(float uniform) noexcept
        : left(uniform), top(uniform), right(uniform), bottom(uniform) {}
    constexpr ThicknessF(float horizontal, float vertical) noexcept
        : left(horizontal), top(vertical), right(horizontal), bottom(vertical) {}
    constexpr ThicknessF(float l, float t, float r, float b) noexcept
        : left(l), top(t), right(r), bottom(b) {}

    constexpr bool operator==(const ThicknessF&) const noexcept = default;

    [[nodiscard]] constexpr float Horizontal() const noexcept { return left + right; }
    [[nodiscard]] constexpr float Vertical() const noexcept { return top + bottom; }
};

struct CornerRadiusF {
    float top_left = 0.0f;
    float top_right = 0.0f;
    float bottom_right = 0.0f;
    float bottom_left = 0.0f;

    constexpr CornerRadiusF() noexcept = default;
    constexpr explicit CornerRadiusF(float uniform) noexcept
        : top_left(uniform), top_right(uniform), bottom_right(uniform), bottom_left(uniform) {}
    constexpr CornerRadiusF(float tl, float tr, float br, float bl) noexcept
        : top_left(tl), top_right(tr), bottom_right(br), bottom_left(bl) {}

    constexpr bool operator==(const CornerRadiusF&) const noexcept = default;

    [[nodiscard]] constexpr bool IsZero() const noexcept {
        return top_left <= 0.0f && top_right <= 0.0f && bottom_right <= 0.0f && bottom_left <= 0.0f;
    }
};

struct RectI {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;

    constexpr RectI() noexcept = default;
    constexpr RectI(int32_t l, int32_t t, int32_t r, int32_t b) noexcept
        : left(l), top(t), right(r), bottom(b) {}

    [[nodiscard]] static constexpr RectI FromXYWH(int32_t x, int32_t y, int32_t w, int32_t h) noexcept {
        return {x, y, x + w, y + h};
    }

    constexpr bool operator==(const RectI&) const noexcept = default;

    [[nodiscard]] constexpr int32_t Width() const noexcept { return right - left; }
    [[nodiscard]] constexpr int32_t Height() const noexcept { return bottom - top; }
    [[nodiscard]] constexpr SizeI Size() const noexcept { return {Width(), Height()}; }
    [[nodiscard]] constexpr PointI TopLeft() const noexcept { return {left, top}; }
    [[nodiscard]] constexpr PointI Center() const noexcept {
        return {left + (right - left) / 2, top + (bottom - top) / 2};
    }

    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return right <= left || bottom <= top;
    }

    [[nodiscard]] constexpr bool Contains(PointI pt) const noexcept {
        return pt.x >= left && pt.x < right && pt.y >= top && pt.y < bottom;
    }

    [[nodiscard]] constexpr bool Contains(int32_t x, int32_t y) const noexcept {
        return Contains(PointI{x, y});
    }

    [[nodiscard]] constexpr bool Intersects(const RectI& other) const noexcept {
        return left < other.right && right > other.left && top < other.bottom && bottom > other.top;
    }

    [[nodiscard]] constexpr RectI Intersect(const RectI& other) const noexcept {
        const int32_t l = (std::max)(left, other.left);
        const int32_t t = (std::max)(top, other.top);
        const int32_t r = (std::min)(right, other.right);
        const int32_t b = (std::min)(bottom, other.bottom);
        if (r <= l || b <= t) {
            return {};
        }
        return {l, t, r, b};
    }

    [[nodiscard]] constexpr RectI Offset(int32_t dx, int32_t dy) const noexcept {
        return {left + dx, top + dy, right + dx, bottom + dy};
    }

    [[nodiscard]] constexpr RectI Inflate(int32_t dx, int32_t dy) const noexcept {
        return {left - dx, top - dy, right + dx, bottom + dy};
    }
};

struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    constexpr RectF() noexcept = default;
    constexpr RectF(float l, float t, float r, float b) noexcept
        : left(l), top(t), right(r), bottom(b) {}

    [[nodiscard]] static constexpr RectF FromXYWH(float x, float y, float w, float h) noexcept {
        return {x, y, x + w, y + h};
    }

    constexpr bool operator==(const RectF&) const noexcept = default;

    [[nodiscard]] constexpr float Width() const noexcept { return right - left; }
    [[nodiscard]] constexpr float Height() const noexcept { return bottom - top; }
    [[nodiscard]] constexpr SizeF Size() const noexcept { return {Width(), Height()}; }
    [[nodiscard]] constexpr PointF TopLeft() const noexcept { return {left, top}; }
    [[nodiscard]] constexpr PointF Center() const noexcept {
        return {left + (right - left) * 0.5f, top + (bottom - top) * 0.5f};
    }

    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return right <= left || bottom <= top;
    }

    [[nodiscard]] constexpr bool Contains(PointF pt) const noexcept {
        return pt.x >= left && pt.x < right && pt.y >= top && pt.y < bottom;
    }

    [[nodiscard]] constexpr bool Contains(float x, float y) const noexcept {
        return Contains(PointF{x, y});
    }

    [[nodiscard]] constexpr bool Intersects(const RectF& other) const noexcept {
        return left < other.right && right > other.left && top < other.bottom && bottom > other.top;
    }

    [[nodiscard]] constexpr RectF Intersect(const RectF& other) const noexcept {
        const float l = (std::max)(left, other.left);
        const float t = (std::max)(top, other.top);
        const float r = (std::min)(right, other.right);
        const float b = (std::min)(bottom, other.bottom);
        if (r <= l || b <= t) {
            return {};
        }
        return {l, t, r, b};
    }

    [[nodiscard]] constexpr RectF Offset(float dx, float dy) const noexcept {
        return {left + dx, top + dy, right + dx, bottom + dy};
    }

    [[nodiscard]] constexpr RectF Inflate(float dx, float dy) const noexcept {
        return {left - dx, top - dy, right + dx, bottom + dy};
    }

    [[nodiscard]] constexpr RectF Deflate(const ThicknessF& padding) const noexcept {
        return {
            left + padding.left,
            top + padding.top,
            right - padding.right,
            bottom - padding.bottom,
        };
    }
};

// ============================================================================
// Color Primitive (Normalized Float RGBA + Hex Parser for theme.toml)
// ============================================================================

struct ColorRgba {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;

    constexpr ColorRgba() noexcept = default;
    constexpr ColorRgba(float red, float green, float blue, float alpha = 1.0f) noexcept
        : r(red), g(green), b(blue), a(alpha) {}

    [[nodiscard]] static constexpr ColorRgba FromBytes(
        uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha = 255) noexcept {
        return {
            static_cast<float>(red) / 255.0f,
            static_cast<float>(green) / 255.0f,
            static_cast<float>(blue) / 255.0f,
            static_cast<float>(alpha) / 255.0f,
        };
    }

    [[nodiscard]] constexpr ColorRgba WithAlpha(float alpha) const noexcept {
        return {r, g, b, alpha};
    }

    // Parses "#RRGGBB" or "#RRGGBBAA" (as specified in theme.toml).
    [[nodiscard]] static constexpr ColorRgba FromHex(
        std::string_view hex, ColorRgba fallback = {0.0f, 0.0f, 0.0f, 1.0f}) noexcept {
        if (!hex.empty() && hex.front() == '#') {
            hex.remove_prefix(1);
        }
        if (hex.size() != 6 && hex.size() != 8) {
            return fallback;
        }

        auto parse_nibble = [](char c) constexpr noexcept -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        };

        auto parse_byte = [&](size_t idx) constexpr noexcept -> int {
            const int hi = parse_nibble(hex[idx]);
            const int lo = parse_nibble(hex[idx + 1]);
            return (hi < 0 || lo < 0) ? -1 : ((hi << 4) | lo);
        };

        const int r_byte = parse_byte(0);
        const int g_byte = parse_byte(2);
        const int b_byte = parse_byte(4);
        const int a_byte = (hex.size() == 8) ? parse_byte(6) : 255;

        if (r_byte < 0 || g_byte < 0 || b_byte < 0 || a_byte < 0) {
            return fallback;
        }
        return FromBytes(
            static_cast<uint8_t>(r_byte),
            static_cast<uint8_t>(g_byte),
            static_cast<uint8_t>(b_byte),
            static_cast<uint8_t>(a_byte));
    }

    constexpr bool operator==(const ColorRgba&) const noexcept = default;
};

// ============================================================================
// Lightweight Error & Result Types
// ============================================================================

enum class ErrorCode : uint32_t {
    Ok = 0,
    InvalidArgument,
    NotFound,
    AlreadyExists,
    AccessDenied,
    IoError,
    ParseError,
    ComError,
    Win32Error,
    DeviceLost,
    Timeout,
    Cancelled,
    NotSupported,
    InternalError,
};

struct ErrorInfo {
    ErrorCode code = ErrorCode::InternalError;
    int32_t native_code = 0; // Optional HRESULT or Win32 DWORD error code
    std::wstring message;

    ErrorInfo() = default;
    ErrorInfo(ErrorCode err_code, std::wstring msg = {}, int32_t native = 0)
        : code(err_code), native_code(native), message(std::move(msg)) {}
};

template <typename T = void>
class Result {
public:
    [[nodiscard]] static Result Ok(T value) {
        return Result(std::move(value));
    }

    [[nodiscard]] static Result Err(ErrorCode code, std::wstring message = {}, int32_t native_code = 0) {
        return Result(ErrorInfo{code, std::move(message), native_code});
    }

    [[nodiscard]] static Result Err(ErrorInfo error) {
        return Result(std::move(error));
    }

    [[nodiscard]] bool IsOk() const noexcept {
        return std::holds_alternative<T>(storage_);
    }

    [[nodiscard]] bool IsError() const noexcept {
        return std::holds_alternative<ErrorInfo>(storage_);
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return IsOk();
    }

    [[nodiscard]] T& Value() & {
        return std::get<T>(storage_);
    }

    [[nodiscard]] const T& Value() const& {
        return std::get<T>(storage_);
    }

    [[nodiscard]] T&& Value() && {
        return std::get<T>(std::move(storage_));
    }

    [[nodiscard]] T ValueOr(T default_value) const& {
        return IsOk() ? std::get<T>(storage_) : std::move(default_value);
    }

    [[nodiscard]] const ErrorInfo& Error() const& {
        return std::get<ErrorInfo>(storage_);
    }

    [[nodiscard]] ErrorCode Code() const noexcept {
        return IsOk() ? ErrorCode::Ok : std::get<ErrorInfo>(storage_).code;
    }

private:
    explicit Result(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    explicit Result(ErrorInfo error) : storage_(std::in_place_index<1>, std::move(error)) {}

    std::variant<T, ErrorInfo> storage_;
};

template <>
class Result<void> {
public:
    [[nodiscard]] static Result Ok() noexcept {
        return Result();
    }

    [[nodiscard]] static Result Err(ErrorCode code, std::wstring message = {}, int32_t native_code = 0) {
        return Result(ErrorInfo{code, std::move(message), native_code});
    }

    [[nodiscard]] static Result Err(ErrorInfo error) {
        return Result(std::move(error));
    }

    [[nodiscard]] bool IsOk() const noexcept {
        return error_.code == ErrorCode::Ok;
    }

    [[nodiscard]] bool IsError() const noexcept {
        return error_.code != ErrorCode::Ok;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return IsOk();
    }

    [[nodiscard]] const ErrorInfo& Error() const noexcept {
        return error_;
    }

    [[nodiscard]] ErrorCode Code() const noexcept {
        return error_.code;
    }

private:
    Result() noexcept : error_(ErrorCode::Ok, {}, 0) {}
    explicit Result(ErrorInfo error) : error_(std::move(error)) {}

    ErrorInfo error_;
};

using Status = Result<void>;

} // namespace liteshell
