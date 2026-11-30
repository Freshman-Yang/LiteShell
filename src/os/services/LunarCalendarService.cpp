#include "os/pch.h"
#include "os/services/LunarCalendarService.h"

#include <roapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Globalization.h>

namespace liteshell::os {

namespace {

constexpr std::array<std::wstring_view, 10> kHeavenlyStems = {
    L"甲", L"乙", L"丙", L"丁", L"戊", L"己", L"庚", L"辛", L"壬", L"癸"};

constexpr std::array<std::wstring_view, 12> kEarthlyBranches = {
    L"子", L"丑", L"寅", L"卯", L"辰", L"巳", L"午", L"未", L"申", L"酉", L"戌", L"亥"};

constexpr std::array<std::wstring_view, 12> kZodiacAnimals = {
    L"鼠", L"牛", L"虎", L"兔", L"龙", L"蛇", L"马", L"羊", L"猴", L"鸡", L"狗", L"猪"};

constexpr std::array<std::wstring_view, 12> kLunarMonthNames = {
    L"正月", L"二月", L"三月", L"四月", L"五月", L"六月",
    L"七月", L"八月", L"九月", L"十月", L"冬月", L"腊月"};

constexpr std::array<std::wstring_view, 30> kLunarDayNames = {
    L"初一", L"初二", L"初三", L"初四", L"初五", L"初六", L"初七", L"初八", L"初九", L"初十",
    L"十一", L"十二", L"十三", L"十四", L"十五", L"十六", L"十七", L"十八", L"十九", L"二十",
    L"廿一", L"廿二", L"廿三", L"廿四", L"廿五", L"廿六", L"廿七", L"廿八", L"廿九", L"三十"};

// 24 Solar Terms ordered by ecliptic longitude 0 deg (春分) .. 345 deg (惊蛰) in 15-deg steps.
constexpr std::array<std::wstring_view, 24> kSolarTermsByLongitudeIndex = {
    L"春分", L"清明", L"谷雨", L"立夏", L"小满", L"芒种",
    L"夏至", L"小暑", L"大暑", L"立秋", L"处暑", L"白露",
    L"秋分", L"寒露", L"霜降", L"立冬", L"小雪", L"大雪",
    L"冬至", L"小寒", L"大寒", L"立春", L"雨水", L"惊蛰"};

// Backup GB/T 33661-2017 table for 1900..2100 in case WinRT activation is unavailable.
// Bits 0..3: leap month (0 if none)
// Bits 4..15: 12 normal month lengths (1 = 30 days, 0 = 29 days, from 1st to 12th month)
// Bit 16: leap month length (1 = 30 days, 0 = 29 days)
constexpr std::array<uint32_t, 201> kLunarYearTable1900To2100 = {
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2,
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977,
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970,
    0x06566, 0x0d4a0, 0x0ea50, 0x06e95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950,
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557,
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0,
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0,
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6,
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570,
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x05ac0, 0x0ab60, 0x096d5, 0x092e0,
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5,
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930,
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530,
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45,
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0,
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06b20, 0x1a6c4, 0x0aae0,
    0x092e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4,
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0,
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160,
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a4d0, 0x0d150, 0x0f252,
    0x0d520};

// ============================================================================
// Purple Mountain Observatory (PMO) Apparent Solar Longitude Astronomical Math
// ============================================================================

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;

[[nodiscard]] double NormalizeDegrees360(double deg) noexcept {
    double r = std::fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    return r;
}

[[nodiscard]] double WrapAngleDiff180(double deg) noexcept {
    double d = NormalizeDegrees360(deg);
    if (d >= 180.0) {
        d -= 360.0;
    }
    return d;
}

[[nodiscard]] double GregorianToJulianDay(int32_t year, int32_t month, double day_with_fraction) noexcept {
    int32_t y = year;
    int32_t m = month;
    if (m <= 2) {
        y -= 1;
        m += 12;
    }
    const int32_t a = y / 100;
    const int32_t b = 2 - a + (a / 4);
    const double jd = std::floor(365.25 * static_cast<double>(y + 4716)) +
                      std::floor(30.6001 * static_cast<double>(m + 1)) +
                      day_with_fraction + static_cast<double>(b) - 1524.5;
    return jd;
}

void JulianDayToGregorianDate(double jd, int32_t& out_year, int32_t& out_month, int32_t& out_day) noexcept {
    const double z_d = std::floor(jd + 0.5);
    const int64_t z = static_cast<int64_t>(z_d);
    int64_t a = z;
    if (z >= 2299161) {
        const int64_t alpha = static_cast<int64_t>(std::floor((static_cast<double>(z) - 1867216.25) / 36524.25));
        a = z + 1 + alpha - (alpha / 4);
    }
    const int64_t b = a + 1524;
    const int64_t c = static_cast<int64_t>(std::floor((static_cast<double>(b) - 122.1) / 365.25));
    const int64_t d = static_cast<int64_t>(std::floor(365.25 * static_cast<double>(c)));
    const int64_t e = static_cast<int64_t>(std::floor(static_cast<double>(b - d) / 30.6001));

    out_day = static_cast<int32_t>(b - d - static_cast<int64_t>(std::floor(30.6001 * static_cast<double>(e))));
    out_month = static_cast<int32_t>((e < 14) ? (e - 1) : (e - 13));
    out_year = static_cast<int32_t>((out_month > 2) ? (c - 4716) : (c - 4715));
}

// Dynamical Time minus Universal Time (Delta T = TT - UT1) in seconds (Meeus / Espenak polynomial).
[[nodiscard]] double EstimateDeltaTSeconds(int32_t year) noexcept {
    const double t = static_cast<double>(year - 2000) / 100.0;
    if (year >= 2005 && year <= 2050) {
        const double y = static_cast<double>(year - 2000);
        return 62.92 + 0.32217 * y + 0.005589 * y * y;
    }
    return 102.0 + 102.0 * t + 25.3 * t * t;
}

// Computes apparent geocentric solar ecliptic longitude (degrees, 0..360) at Julian Ephemeris Day (JDE).
[[nodiscard]] double ComputeApparentSolarLongitudeDeg(double jde) noexcept {
    const double t = (jde - 2451545.0) / 36525.0;
    const double t2 = t * t;
    const double t3 = t2 * t;

    // Geometric mean longitude of the Sun (degrees)
    const double l0 = NormalizeDegrees360(280.46646 + 36000.76983 * t + 0.0003032 * t2);

    // Mean anomaly of the Sun (degrees)
    const double m_deg = NormalizeDegrees360(357.52911 + 35999.05029 * t - 0.0001537 * t2 - 0.00000048 * t3);
    const double m_rad = m_deg * kDegToRad;

    // Sun's equation of the center
    const double c = (1.914602 - 0.004817 * t - 0.000014 * t2) * std::sin(m_rad) +
                     (0.019993 - 0.000101 * t) * std::sin(2.0 * m_rad) +
                     0.000289 * std::sin(3.0 * m_rad);

    // True longitude of the Sun
    const double true_long = l0 + c;

    // Apparent longitude correction (nutation and aberration)
    const double omega_rad = (125.04 - 1934.136 * t) * kDegToRad;
    const double apparent_long = true_long - 0.00569 - 0.00478 * std::sin(omega_rad);

    return NormalizeDegrees360(apparent_long);
}

// Solves the exact Beijing (UTC+8) calendar day on which the Sun reaches target_longitude_deg.
[[nodiscard]] int32_t ComputeSolarTermDayInMonth(
    int32_t year, int32_t month, double initial_day_estimate, double target_longitude_deg) noexcept {
    double jde = GregorianToJulianDay(year, month, initial_day_estimate);
    for (int i = 0; i < 5; ++i) {
        const double current_long = ComputeApparentSolarLongitudeDeg(jde);
        const double diff_deg = WrapAngleDiff180(current_long - target_longitude_deg);
        jde -= diff_deg * (365.2421897 / 360.0);
        if (std::abs(diff_deg) < 1e-6) {
            break;
        }
    }

    const double delta_t_days = EstimateDeltaTSeconds(year) / 86400.0;
    const double jd_utc8 = jde - delta_t_days + (8.0 / 24.0);

    int32_t term_year = 0;
    int32_t term_month = 0;
    int32_t term_day = 0;
    JulianDayToGregorianDate(jd_utc8, term_year, term_month, term_day);
    if (term_year == year && term_month == month) {
        return term_day;
    }
    return -1;
}

// ============================================================================
// Offline GB/T 33661-2017 Table Helpers (1900..2100)
// ============================================================================

[[nodiscard]] int32_t GetTableLeapMonth(int32_t lunar_year) noexcept {
    if (lunar_year < 1900 || lunar_year > 2100) return 0;
    return static_cast<int32_t>(kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)] & 0x0Fu);
}

// ============================================================================
// Thread-Local Native Windows::Globalization::Calendar (ChineseLunar) Engine
// ============================================================================

struct RawLunarQueryResult {
    int32_t sexagenary_year = 1; // 1..60
    int32_t lunar_year = 2026;
    int32_t lunar_month = 1;     // 1..12
    int32_t lunar_day = 1;       // 1..30
    bool is_leap_month = false;
    bool is_new_years_eve = false;
};

class ThreadLocalWinRtLunarEngine {
public:
    [[nodiscard]] bool Query(int32_t year, int32_t month, int32_t day, RawLunarQueryResult& out) noexcept {
        if (!EnsureInitialized()) {
            return false;
        }

        try {
            // Convert Gregorian (year, month, day, 12:00:00) via Gregorian Calendar to DateTime.
            gregorian_cal_.Day(1);
            gregorian_cal_.Year(year);
            gregorian_cal_.Month(month);
            gregorian_cal_.Day(day);
            gregorian_cal_.Period(1);
            gregorian_cal_.Hour(12);
            gregorian_cal_.Minute(0);
            gregorian_cal_.Second(0);

            const auto target_dt = gregorian_cal_.GetDateTime();
            lunar_cal_.SetDateTime(target_dt);

            const int32_t sexagenary_year = lunar_cal_.Year();
            const int32_t raw_month = lunar_cal_.Month();
            const int32_t lunar_day = lunar_cal_.Day();
            const int32_t months_in_year = lunar_cal_.NumberOfMonthsInThisYear();
            // Note: MonthAsSoloString() throws E_INVALIDARG on ChineseLunarCalendar in Win11,
            // whereas MonthAsNumericString() reliably returns e.g. "6*" for leap 6th month and "7" for 7th month.
            const std::wstring month_num_str(lunar_cal_.MonthAsNumericString());

            int32_t approx_lunar_year = year;
            if (month <= 2 && raw_month >= 11) {
                approx_lunar_year = year - 1;
            }

            bool is_intercalary =
                (!month_num_str.empty() &&
                 (month_num_str.find(L'*') != std::wstring::npos ||
                  month_num_str.find(L'闰') != std::wstring::npos));
            int32_t logical_month = 0;
            for (wchar_t ch : month_num_str) {
                if (ch >= L'0' && ch <= L'9') {
                    logical_month = logical_month * 10 + static_cast<int32_t>(ch - L'0');
                }
            }

            if (logical_month < 1 || logical_month > 12) {
                logical_month = raw_month;
                if (months_in_year == 13) {
                    const int32_t table_leap = GetTableLeapMonth(approx_lunar_year);
                    if (table_leap > 0) {
                        is_intercalary = (raw_month == table_leap + 1);
                        if (raw_month > table_leap) {
                            logical_month = raw_month - 1;
                        }
                    } else if (is_intercalary) {
                        logical_month = (std::max)(1, raw_month - 1);
                    }
                }
            }

            // Check if tomorrow is Lunar 1st Month 1st Day (春节) -> today is dynamically 除夕.
            bool is_new_years_eve = false;
            if (logical_month == 12 && !is_intercalary && lunar_day >= 29) {
                const auto tomorrow_dt = target_dt + std::chrono::hours(24);
                lunar_cal_.SetDateTime(tomorrow_dt);
                if (lunar_cal_.Month() == 1 && lunar_cal_.Day() == 1) {
                    const std::wstring tomorrow_num_str(lunar_cal_.MonthAsNumericString());
                    if (tomorrow_num_str.find(L'*') == std::wstring::npos) {
                        is_new_years_eve = true;
                    }
                }
            }

            out.sexagenary_year = std::clamp<int32_t>(sexagenary_year, 1, 60);
            out.lunar_year = approx_lunar_year;
            out.lunar_month = std::clamp<int32_t>(logical_month, 1, 12);
            out.lunar_day = std::clamp<int32_t>(lunar_day, 1, 30);
            out.is_leap_month = is_intercalary;
            out.is_new_years_eve = is_new_years_eve;
            return true;
        } catch (...) {
            return false;
        }
    }

    ~ThreadLocalWinRtLunarEngine() noexcept {
        gregorian_cal_ = nullptr;
        lunar_cal_ = nullptr;
        if (ro_initialized_by_us_) {
            ::RoUninitialize();
        }
    }

private:
    [[nodiscard]] bool EnsureInitialized() noexcept {
        if (initialized_) {
            return valid_;
        }
        initialized_ = true;

        try {
            try {
                gregorian_cal_ = winrt::Windows::Globalization::Calendar();
            } catch (const winrt::hresult_error& ex) {
                if (ex.code() == CO_E_NOTINITIALIZED) {
                    if (SUCCEEDED(::RoInitialize(RO_INIT_MULTITHREADED))) {
                        ro_initialized_by_us_ = true;
                    }
                    gregorian_cal_ = winrt::Windows::Globalization::Calendar();
                } else {
                    return false;
                }
            }

            lunar_cal_ = winrt::Windows::Globalization::Calendar();
            gregorian_cal_.ChangeCalendarSystem(
                winrt::Windows::Globalization::CalendarIdentifiers::Gregorian());
            gregorian_cal_.ChangeClock(
                winrt::Windows::Globalization::ClockIdentifiers::TwentyFourHour());
            lunar_cal_.ChangeCalendarSystem(
                winrt::Windows::Globalization::CalendarIdentifiers::ChineseLunar());
            lunar_cal_.ChangeClock(
                winrt::Windows::Globalization::ClockIdentifiers::TwentyFourHour());

            valid_ = true;
            return true;
        } catch (...) {
            gregorian_cal_ = nullptr;
            lunar_cal_ = nullptr;
            return false;
        }
    }

    bool initialized_ = false;
    bool valid_ = false;
    bool ro_initialized_by_us_ = false;
    winrt::Windows::Globalization::Calendar gregorian_cal_{nullptr};
    winrt::Windows::Globalization::Calendar lunar_cal_{nullptr};
};

// Offline GB/T 33661-2017 table fallback (1900-01-31 = Lunar 1900-01-01).
[[nodiscard]] int32_t GetTableLeapMonthDays(int32_t lunar_year) noexcept {
    if (GetTableLeapMonth(lunar_year) == 0) return 0;
    const uint32_t code = kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)];
    return (code & 0x10000u) ? 30 : 29;
}

[[nodiscard]] int32_t GetTableNormalMonthDays(int32_t lunar_year, int32_t lunar_month) noexcept {
    if (lunar_year < 1900 || lunar_year > 2100 || lunar_month < 1 || lunar_month > 12) return 29;
    const uint32_t code = kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)];
    return (code & (0x10000u >> lunar_month)) ? 30 : 29;
}

[[nodiscard]] int32_t GetTableLunarYearTotalDays(int32_t lunar_year) noexcept {
    int32_t sum = GetTableLeapMonthDays(lunar_year);
    for (int32_t m = 1; m <= 12; ++m) {
        sum += GetTableNormalMonthDays(lunar_year, m);
    }
    return sum;
}

[[nodiscard]] RawLunarQueryResult QueryFallbackTable(int32_t year, int32_t month, int32_t day) noexcept {
    RawLunarQueryResult res{};
    const double base_jd = GregorianToJulianDay(1900, 1, 31.0);
    const double target_jd = GregorianToJulianDay(year, month, static_cast<double>(day));
    int32_t offset = static_cast<int32_t>( std::llround(target_jd - base_jd));
    if (offset < 0) {
        res.lunar_year = year;
        res.sexagenary_year = ((year - 4) % 60 + 60) % 60 + 1;
        return res;
    }

    int32_t l_year = 1900;
    int32_t days_in_year = 0;
    bool is_new_years_eve = false;
    while (l_year <= 2100) {
        days_in_year = GetTableLunarYearTotalDays(l_year);
        if (offset < days_in_year) {
            is_new_years_eve = (offset == days_in_year - 1);
            break;
        }
        offset -= days_in_year;
        ++l_year;
    }

    const int32_t leap_month = GetTableLeapMonth(l_year);
    bool is_leap = false;
    int32_t l_month = 1;

    for (int32_t m = 1; m <= 12; ++m) {
        const int32_t normal_days = GetTableNormalMonthDays(l_year, m);
        if (offset < normal_days) {
            l_month = m;
            is_leap = false;
            break;
        }
        offset -= normal_days;

        if (leap_month == m) {
            const int32_t leap_days = GetTableLeapMonthDays(l_year);
            if (offset < leap_days) {
                l_month = m;
                is_leap = true;
                break;
            }
            offset -= leap_days;
        }
    }

    res.lunar_year = l_year;
    res.sexagenary_year = ((l_year - 4) % 60 + 60) % 60 + 1;
    res.lunar_month = std::clamp(l_month, 1, 12);
    res.lunar_day = std::clamp(offset + 1, 1, 30);
    res.is_leap_month = is_leap;
    res.is_new_years_eve = is_new_years_eve;
    return res;
}

[[nodiscard]] std::wstring MatchLunarFestival(
    int32_t lunar_month, int32_t lunar_day, bool is_leap_month, bool is_new_years_eve) {
    if (is_new_years_eve) {
        return L"除夕";
    }
    if (is_leap_month) {
        return {};
    }
    if (lunar_month == 1 && lunar_day == 1) return L"春节";
    if (lunar_month == 1 && lunar_day == 15) return L"元宵节";
    if (lunar_month == 2 && lunar_day == 2) return L"龙抬头";
    if (lunar_month == 5 && lunar_day == 5) return L"端午节";
    if (lunar_month == 7 && lunar_day == 7) return L"七夕节";
    if (lunar_month == 7 && lunar_day == 15) return L"中元节";
    if (lunar_month == 8 && lunar_day == 15) return L"中秋节";
    if (lunar_month == 9 && lunar_day == 9) return L"重阳节";
    if (lunar_month == 12 && lunar_day == 8) return L"腊八节";
    if (lunar_month == 12 && lunar_day == 23) return L"北方小年";
    if (lunar_month == 12 && lunar_day == 24) return L"南方小年";
    return {};
}

[[nodiscard]] std::wstring MatchSolarFestival(int32_t month, int32_t day) {
    if (month == 1 && day == 1) return L"元旦";
    if (month == 2 && day == 14) return L"情人节";
    if (month == 3 && day == 8) return L"妇女节";
    if (month == 3 && day == 12) return L"植树节";
    if (month == 5 && day == 1) return L"劳动节";
    if (month == 5 && day == 4) return L"青年节";
    if (month == 6 && day == 1) return L"儿童节";
    if (month == 7 && day == 1) return L"建党节";
    if (month == 8 && day == 1) return L"建军节";
    if (month == 9 && day == 10) return L"教师节";
    if (month == 10 && day == 1) return L"国庆节";
    if (month == 12 && day == 25) return L"圣诞节";
    return {};
}

} // namespace

// ============================================================================
// LunarCalendarService Implementation
// ============================================================================

std::wstring LunarCalendarService::ComputeSolarTerm(int32_t year, int32_t month, int32_t day) {
    if (year < 1600 || year > 2400 || month < 1 || month > 12 || day < 1 || day > 31) {
        return {};
    }

    // In Gregorian month M (1..12), the two solar terms have longitude indices:
    // term1_idx = (2 * M + 17) % 24  (occurs around day 4..8)
    // term2_idx = (2 * M + 18) % 24  (occurs around day 19..23)
    const int32_t term1_idx = (2 * month + 17) % 24;
    const int32_t term2_idx = (2 * month + 18) % 24;

    if (day <= 12) {
        const double target_long1 = static_cast<double>(term1_idx) * 15.0;
        const int32_t term1_day = ComputeSolarTermDayInMonth(year, month, 6.0, target_long1);
        if (day == term1_day) {
            return std::wstring(kSolarTermsByLongitudeIndex[static_cast<size_t>(term1_idx)]);
        }
    } else if (day >= 17) {
        const double target_long2 = static_cast<double>(term2_idx) * 15.0;
        const int32_t term2_day = ComputeSolarTermDayInMonth(year, month, 21.0, target_long2);
        if (day == term2_day) {
            return std::wstring(kSolarTermsByLongitudeIndex[static_cast<size_t>(term2_idx)]);
        }
    }

    return {};
}

LunarDateInfo LunarCalendarService::QueryDate(int32_t year, int32_t month, int32_t day) {
    LunarDateInfo info{};
    info.gregorian_year = year;
    info.gregorian_month = month;
    info.gregorian_day = day;
    info.day_of_week = GetDayOfWeek(year, month, day);

    RawLunarQueryResult raw{};
    if (year >= 1900 && year <= 2100) {
        raw = QueryFallbackTable(year, month, day);
    } else {
        thread_local ThreadLocalWinRtLunarEngine s_winrt_engine;
        if (!s_winrt_engine.Query(year, month, day, raw)) {
            raw = QueryFallbackTable(year, month, day);
        }
    }

    info.sexagenary_year = std::clamp(raw.sexagenary_year, 1, 60);
    info.lunar_year = raw.lunar_year;
    info.lunar_month = std::clamp(raw.lunar_month, 1, 12);
    info.lunar_day = std::clamp(raw.lunar_day, 1, 30);
    info.is_leap_month = raw.is_leap_month;

    const size_t stem_idx = static_cast<size_t>((info.sexagenary_year - 1) % 10);
    const size_t branch_idx = static_cast<size_t>((info.sexagenary_year - 1) % 12);

    info.stem_branch_year = std::wstring(kHeavenlyStems[stem_idx]) + std::wstring(kEarthlyBranches[branch_idx]);
    info.zodiac = std::wstring(kZodiacAnimals[branch_idx]);
    info.lunar_year_text = info.stem_branch_year + info.zodiac + L"年";

    const std::wstring_view base_month_str = kLunarMonthNames[static_cast<size_t>(info.lunar_month - 1)];
    info.lunar_month_text = info.is_leap_month
                                ? (L"闰" + std::wstring(base_month_str))
                                : std::wstring(base_month_str);

    info.lunar_day_text = std::wstring(kLunarDayNames[static_cast<size_t>(info.lunar_day - 1)]);
    info.full_lunar_text = info.lunar_year_text + L" " + info.lunar_month_text + info.lunar_day_text;

    info.solar_term = ComputeSolarTerm(year, month, day);
    info.lunar_festival = MatchLunarFestival(
        info.lunar_month, info.lunar_day, info.is_leap_month, raw.is_new_years_eve);
    info.solar_festival = MatchSolarFestival(month, day);

    // Qingming is both a 24 Solar Term and a statutory traditional festival.
    if (info.lunar_festival.empty() && info.solar_term == L"清明") {
        info.lunar_festival = L"清明节";
    }

    if (!info.lunar_festival.empty()) {
        info.display_sub_label = info.lunar_festival;
    } else if (!info.solar_festival.empty()) {
        info.display_sub_label = info.solar_festival;
    } else if (!info.solar_term.empty()) {
        info.display_sub_label = info.solar_term;
    } else if (info.lunar_day == 1) {
        info.display_sub_label = info.lunar_month_text;
    } else {
        info.display_sub_label = info.lunar_day_text;
    }

    if (I18n::GetLanguage() == Language::ZhTW) {
        info.stem_branch_year = ZhUiStr(std::move(info.stem_branch_year));
        info.zodiac = ZhUiStr(std::move(info.zodiac));
        info.lunar_year_text = ZhUiStr(std::move(info.lunar_year_text));
        info.lunar_month_text = ZhUiStr(std::move(info.lunar_month_text));
        info.lunar_day_text = ZhUiStr(std::move(info.lunar_day_text));
        info.full_lunar_text = ZhUiStr(std::move(info.full_lunar_text));
        info.solar_term = ZhUiStr(std::move(info.solar_term));
        info.lunar_festival = ZhUiStr(std::move(info.lunar_festival));
        info.solar_festival = ZhUiStr(std::move(info.solar_festival));
        info.display_sub_label = ZhUiStr(std::move(info.display_sub_label));
    }

    return info;
}

LunarDateInfo LunarCalendarService::QuerySystemTime(const SYSTEMTIME& st) {
    return QueryDate(
        static_cast<int32_t>(st.wYear),
        static_cast<int32_t>(st.wMonth),
        static_cast<int32_t>(st.wDay));
}

LunarDateInfo LunarCalendarService::QueryToday() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    return QuerySystemTime(st);
}

} // namespace liteshell::os
