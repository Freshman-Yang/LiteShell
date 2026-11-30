#pragma once

#include "os/pch.h"

namespace liteshell::modules {

// ============================================================================
// LunarCalendar: Verified 1900-2100 Chinese Lunar Calendar (GB/T 33661 / HKO),
// 24 Solar Terms (Purple Mountain Observatory Apparent Solar Longitude, UTC+8),
// and Traditional / Gregorian Holidays
// ============================================================================

struct LunarCalendarDate {
    int32_t gregorian_year = 2026;
    int32_t gregorian_month = 1;
    int32_t gregorian_day = 1;
    int32_t day_of_week = 0; // 0 = Sunday .. 6 = Saturday

    int32_t lunar_year = 2026;
    int32_t lunar_month = 1;      // 1..12
    int32_t lunar_day = 1;        // 1..30
    bool is_leap_month = false;   // e.g. true for 2025 闰六月
    int32_t sexagenary_year = 1;  // 1..60 (1 = 甲子)

    std::wstring stem_branch_year;  // e.g. L"丙午"
    std::wstring zodiac;            // e.g. L"马"
    std::wstring lunar_month_text;  // e.g. L"正月", L"闰六月", L"十月", L"腊月"
    std::wstring lunar_day_text;    // e.g. L"初一", L"初六", L"十五", L"三十"
    std::wstring full_lunar_text;   // e.g. L"丙午年十月初六"

    std::wstring solar_term;        // 24 Solar Terms: 小寒..冬至
    std::wstring lunar_holiday;     // 除夕, 春节, 元宵, 清明, 端午, 七夕, 中秋, 重阳, 腊八...
    std::wstring gregorian_holiday; // 元旦, 劳动节, 国庆节...

    std::wstring cell_sub_label;    // Label displayed on the 2nd line of a Calendar cell
    bool highlight_sub_label = false; // Accent color for Holidays, Solar Terms & 初一 month start
};

class LunarCalendar {
public:
    LunarCalendar() = delete;

    // Queries full Chinese Lunar metadata for a Gregorian date in [1900..2100].
    [[nodiscard]] static LunarCalendarDate QueryDate(int32_t year, int32_t month, int32_t day);

    // Returns the leap month number (1..12) for a Lunar year in [1900..2100], or 0 if none.
    [[nodiscard]] static int32_t GetLeapMonth(int32_t lunar_year) noexcept;

    // Returns days (29 or 30) in normal Lunar month [1..12] of lunar_year.
    [[nodiscard]] static int32_t GetLunarMonthDays(int32_t lunar_year, int32_t lunar_month) noexcept;

    // Returns days (29 or 30, or 0 if no leap month) in the leap month of lunar_year.
    [[nodiscard]] static int32_t GetLeapMonthDays(int32_t lunar_year) noexcept;

    // Returns total days in lunar_year (353..385).
    [[nodiscard]] static int32_t GetLunarYearTotalDays(int32_t lunar_year) noexcept;

    // Computes 24 Solar Term name ("小寒".."冬至") if (year, month, day) falls on a transition day (UTC+8).
    [[nodiscard]] static std::wstring ComputeSolarTerm(int32_t year, int32_t month, int32_t day);

    // Gregorian helpers
    [[nodiscard]] static constexpr bool IsGregorianLeapYear(int32_t year) noexcept {
        return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    }

    [[nodiscard]] static constexpr int32_t GetDaysInGregorianMonth(int32_t year, int32_t month) noexcept {
        constexpr std::array<int32_t, 12> kDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12) {
            return 30;
        }
        if (month == 2 && IsGregorianLeapYear(year)) {
            return 29;
        }
        return kDays[static_cast<size_t>(month - 1)];
    }

    // Sakamoto's weekday formula: 0 = Sunday .. 6 = Saturday
    [[nodiscard]] static constexpr int32_t GetDayOfWeek(int32_t year, int32_t month, int32_t day) noexcept {
        constexpr int32_t kOffsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
        if (month < 1 || month > 12 || day < 1 || day > 31) {
            return 0;
        }
        const int32_t y = year - (month < 3 ? 1 : 0);
        return (y + y / 4 - y / 100 + y / 400 + kOffsets[month - 1] + day) % 7;
    }
};

} // namespace liteshell::modules
