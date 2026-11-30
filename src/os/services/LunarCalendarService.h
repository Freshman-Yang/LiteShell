#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.4.2 Offline Chinese Lunar Calendar & 24 Solar Terms Data Contract
// ============================================================================

struct LunarDateInfo {
    int32_t gregorian_year = 0;
    int32_t gregorian_month = 0;
    int32_t gregorian_day = 0;
    int32_t day_of_week = 0; // 0 = Sunday .. 6 = Saturday

    int32_t sexagenary_year = 1; // 1..60 (1 = 甲子)
    int32_t lunar_year = 0;
    int32_t lunar_month = 1;     // 1..12
    int32_t lunar_day = 1;       // 1..30
    bool is_leap_month = false;  // ChineseLunar IsIntercalary

    std::wstring stem_branch_year;  // e.g. L"丙午"
    std::wstring zodiac;            // e.g. L"马"
    std::wstring lunar_year_text;   // e.g. L"丙午马年"
    std::wstring lunar_month_text;  // e.g. L"正月", L"闰四月", L"腊月"
    std::wstring lunar_day_text;    // e.g. L"初一", L"十五", L"廿三"
    std::wstring full_lunar_text;   // e.g. L"丙午马年 十月初三"

    std::wstring solar_term;        // 24 Solar Terms (e.g. L"清明", L"立冬")
    std::wstring lunar_festival;    // Traditional Lunar Festival (e.g. L"春节", L"除夕", L"中秋节")
    std::wstring solar_festival;    // Fixed Gregorian Festival (e.g. L"元旦", L"劳动节", L"国庆节")
    std::wstring display_sub_label; // Priority: lunar_festival > solar_festival > solar_term > lunar day/month

    [[nodiscard]] bool HasFestivalOrTerm() const noexcept {
        return !lunar_festival.empty() || !solar_festival.empty() || !solar_term.empty();
    }
};

class LunarCalendarService {
public:
    LunarCalendarService() = default;
    ~LunarCalendarService() = default;

    // Queries complete Chinese Lunar, 24 Solar Terms, and festival metadata for a Gregorian date.
    [[nodiscard]] static LunarDateInfo QueryDate(int32_t year, int32_t month, int32_t day);
    [[nodiscard]] static LunarDateInfo QuerySystemTime(const SYSTEMTIME& st);
    [[nodiscard]] static LunarDateInfo QueryToday();

    // Computes the 24 Solar Term name for the given Gregorian date using the
    // Purple Mountain Observatory (PMO) apparent solar longitude formula (UTC+8).
    // Returns empty string if the date does not fall on a solar term transition day.
    [[nodiscard]] static std::wstring ComputeSolarTerm(int32_t year, int32_t month, int32_t day);

    // Gregorian calendar helper utilities.
    [[nodiscard]] static constexpr bool IsLeapYear(int32_t year) noexcept {
        return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    }

    [[nodiscard]] static constexpr int32_t GetDaysInGregorianMonth(int32_t year, int32_t month) noexcept {
        constexpr std::array<int32_t, 12> kMonthDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12) {
            return 30;
        }
        if (month == 2 && IsLeapYear(year)) {
            return 29;
        }
        return kMonthDays[static_cast<size_t>(month - 1)];
    }

    // Sakamoto's algorithm: returns 0 = Sunday, 1 = Monday, ..., 6 = Saturday.
    [[nodiscard]] static constexpr int32_t GetDayOfWeek(int32_t year, int32_t month, int32_t day) noexcept {
        constexpr int32_t kOffsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
        if (month < 1 || month > 12 || day < 1 || day > 31) {
            return 0;
        }
        int32_t y = year - (month < 3 ? 1 : 0);
        return (y + y / 4 - y / 100 + y / 400 + kOffsets[month - 1] + day) % 7;
    }
};

} // namespace liteshell::os

namespace liteshell {
using os::LunarCalendarService;
using os::LunarDateInfo;
} // namespace liteshell
