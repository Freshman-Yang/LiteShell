#include "os/pch.h"
#include "LunarCalendar.h"

namespace liteshell::modules {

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
constexpr std::array<std::wstring_view, 24> kSolarTermsByLongitude = {
    L"春分", L"清明", L"谷雨", L"立夏", L"小满", L"芒种",
    L"夏至", L"小暑", L"大暑", L"立秋", L"处暑", L"白露",
    L"秋分", L"寒露", L"霜降", L"立冬", L"小雪", L"大雪",
    L"冬至", L"小寒", L"大寒", L"立春", L"雨水", L"惊蛰"};

// Standard verified Hong Kong Observatory / GB/T 33661-2017 table for Lunar years 1900..2100.
// Epoch: Gregorian 1900-01-31 == Lunar 1900-01-01 (庚子年正月初一).
// Bits 0..3:   Leap month index (1..12, or 0 if no leap month)
// Bits 4..15:  12 normal month lengths (1 = 30 days, 0 = 29 days, bit 15 = 1st month .. bit 4 = 12th month)
// Bit 16:      Leap month length (1 = 30 days, 0 = 29 days)
constexpr std::array<uint32_t, 201> kLunarYearTable1900To2100 = {
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2, // 1900-1909
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977, // 1910-1919
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970, // 1920-1929
    0x06566, 0x0d4a0, 0x0ea50, 0x06e95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950, // 1930-1939
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557, // 1940-1949
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0, // 1950-1959
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0, // 1960-1969
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6, // 1970-1979
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570, // 1980-1989
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x05ac0, 0x0ab60, 0x096d5, 0x092e0, // 1990-1999
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5, // 2000-2009
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930, // 2010-2019
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530, // 2020-2029
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45, // 2030-2039
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0, // 2040-2049
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06b20, 0x1a6c4, 0x0aae0, // 2050-2059
    0x092e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4, // 2060-2069
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0, // 2070-2079
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160, // 2080-2089
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a4d0, 0x0d150, 0x0f252, // 2090-2099
    0x0d520                                                                                    // 2100
};

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;

[[nodiscard]] constexpr int64_t CivilDaysFromEpoch(int32_t y, int32_t m, int32_t d) noexcept {
    // Howard Hinnant's exact civil-to-days algorithm (days since 1970-01-01)
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153u * static_cast<uint32_t>(m + (m > 2 ? -3 : 9)) + 2u) / 5u +
                         static_cast<uint32_t>(d) - 1u;
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

[[nodiscard]] double NormalizeDeg360(double deg) noexcept {
    double r = std::fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    return r;
}

[[nodiscard]] double WrapDiff180(double deg) noexcept {
    double d = NormalizeDeg360(deg);
    if (d >= 180.0) {
        d -= 360.0;
    }
    return d;
}

[[nodiscard]] double GregorianToJulianDay(int32_t year, int32_t month, double day_fraction) noexcept {
    int32_t y = year;
    int32_t m = month;
    if (m <= 2) {
        y -= 1;
        m += 12;
    }
    const int32_t a = y / 100;
    const int32_t b = 2 - a + (a / 4);
    return std::floor(365.25 * static_cast<double>(y + 4716)) +
           std::floor(30.6001 * static_cast<double>(m + 1)) +
           day_fraction + static_cast<double>(b) - 1524.5;
}

void JulianDayToGregorianDate(double jd, int32_t& out_year, int32_t& out_month, int32_t& out_day) noexcept {
    const int64_t z = static_cast<int64_t>(std::floor(jd + 0.5));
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

[[nodiscard]] double EstimateDeltaTSeconds(int32_t year) noexcept {
    if (year >= 2005 && year <= 2050) {
        const double y = static_cast<double>(year - 2000);
        return 62.92 + 0.32217 * y + 0.005589 * y * y;
    }
    const double t = static_cast<double>(year - 2000) / 100.0;
    return 102.0 + 102.0 * t + 25.3 * t * t;
}

[[nodiscard]] double ApparentSolarLongitudeDeg(double jde) noexcept {
    const double t = (jde - 2451545.0) / 36525.0;
    const double t2 = t * t;
    const double t3 = t2 * t;

    const double l0 = NormalizeDeg360(280.46646 + 36000.76983 * t + 0.0003032 * t2);
    const double m_deg = NormalizeDeg360(357.52911 + 35999.05029 * t - 0.0001537 * t2 - 0.00000048 * t3);
    const double m_rad = m_deg * kDegToRad;

    const double c = (1.914602 - 0.004817 * t - 0.000014 * t2) * std::sin(m_rad) +
                     (0.019993 - 0.000101 * t) * std::sin(2.0 * m_rad) +
                     0.000289 * std::sin(3.0 * m_rad);

    const double omega_rad = (125.04 - 1934.136 * t) * kDegToRad;
    return NormalizeDeg360(l0 + c - 0.00569 - 0.00478 * std::sin(omega_rad));
}

[[nodiscard]] int32_t SolveSolarTermDayInMonth(
    int32_t year, int32_t month, double est_day, double target_long_deg) noexcept {
    double jde = GregorianToJulianDay(year, month, est_day);
    for (int i = 0; i < 5; ++i) {
        const double diff = WrapDiff180(ApparentSolarLongitudeDeg(jde) - target_long_deg);
        jde -= diff * (365.2421897 / 360.0);
        if (std::abs(diff) < 1e-6) {
            break;
        }
    }
    const double jd_utc8 = jde - (EstimateDeltaTSeconds(year) / 86400.0) + (8.0 / 24.0);
    int32_t ty = 0;
    int32_t tm = 0;
    int32_t td = 0;
    JulianDayToGregorianDate(jd_utc8, ty, tm, td);
    return (ty == year && tm == month) ? td : -1;
}

[[nodiscard]] std::wstring MatchLunarHoliday(
    int32_t lunar_month, int32_t lunar_day, bool is_leap_month, bool is_new_years_eve) {
    if (is_new_years_eve) {
        return L"除夕";
    }
    if (is_leap_month) {
        return {};
    }
    if (lunar_month == 1 && lunar_day == 1)  return L"春节";
    if (lunar_month == 1 && lunar_day == 15) return L"元宵";
    if (lunar_month == 2 && lunar_day == 2)  return L"龙抬头";
    if (lunar_month == 5 && lunar_day == 5)  return L"端午";
    if (lunar_month == 7 && lunar_day == 7)  return L"七夕";
    if (lunar_month == 7 && lunar_day == 15) return L"中元";
    if (lunar_month == 8 && lunar_day == 15) return L"中秋";
    if (lunar_month == 9 && lunar_day == 9)  return L"重阳";
    if (lunar_month == 12 && lunar_day == 8) return L"腊八";
    if (lunar_month == 12 && lunar_day == 23) return L"小年";
    return {};
}

[[nodiscard]] std::wstring MatchGregorianHoliday(int32_t month, int32_t day) {
    if (month == 1 && day == 1)   return L"元旦";
    if (month == 2 && day == 14)  return L"情人节";
    if (month == 3 && day == 8)   return L"妇女节";
    if (month == 3 && day == 12)  return L"植树节";
    if (month == 5 && day == 1)   return L"劳动节";
    if (month == 5 && day == 4)   return L"青年节";
    if (month == 6 && day == 1)   return L"儿童节";
    if (month == 7 && day == 1)   return L"建党节";
    if (month == 8 && day == 1)   return L"建军节";
    if (month == 9 && day == 10)  return L"教师节";
    if (month == 10 && day == 1)  return L"国庆节";
    return {};
}

} // namespace

int32_t LunarCalendar::GetLeapMonth(int32_t lunar_year) noexcept {
    if (lunar_year < 1900 || lunar_year > 2100) {
        return 0;
    }
    return static_cast<int32_t>(kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)] & 0x0Fu);
}

int32_t LunarCalendar::GetLunarMonthDays(int32_t lunar_year, int32_t lunar_month) noexcept {
    if (lunar_year < 1900 || lunar_year > 2100 || lunar_month < 1 || lunar_month > 12) {
        return 29;
    }
    const uint32_t code = kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)];
    return (code & (0x10000u >> lunar_month)) ? 30 : 29;
}

int32_t LunarCalendar::GetLeapMonthDays(int32_t lunar_year) noexcept {
    if (GetLeapMonth(lunar_year) == 0) {
        return 0;
    }
    const uint32_t code = kLunarYearTable1900To2100[static_cast<size_t>(lunar_year - 1900)];
    return (code & 0x10000u) ? 30 : 29;
}

int32_t LunarCalendar::GetLunarYearTotalDays(int32_t lunar_year) noexcept {
    if (lunar_year < 1900 || lunar_year > 2100) {
        return 354;
    }
    int32_t sum = GetLeapMonthDays(lunar_year);
    for (int32_t m = 1; m <= 12; ++m) {
        sum += GetLunarMonthDays(lunar_year, m);
    }
    return sum;
}

std::wstring LunarCalendar::ComputeSolarTerm(int32_t year, int32_t month, int32_t day) {
    if (year < 1900 || year > 2105 || month < 1 || month > 12 || day < 1 || day > 31) {
        return {};
    }
    const int32_t term1_idx = (2 * month + 17) % 24;
    const int32_t term2_idx = (2 * month + 18) % 24;

    if (day <= 12) {
        if (day == SolveSolarTermDayInMonth(year, month, 6.0, static_cast<double>(term1_idx) * 15.0)) {
            return std::wstring(kSolarTermsByLongitude[static_cast<size_t>(term1_idx)]);
        }
    } else if (day >= 17) {
        if (day == SolveSolarTermDayInMonth(year, month, 21.0, static_cast<double>(term2_idx) * 15.0)) {
            return std::wstring(kSolarTermsByLongitude[static_cast<size_t>(term2_idx)]);
        }
    }
    return {};
}

LunarCalendarDate LunarCalendar::QueryDate(int32_t year, int32_t month, int32_t day) {
    LunarCalendarDate info{};
    info.gregorian_year = year;
    info.gregorian_month = month;
    info.gregorian_day = day;
    info.day_of_week = GetDayOfWeek(year, month, day);

    constexpr int64_t kEpoch1900Jan31 = CivilDaysFromEpoch(1900, 1, 31);
    int64_t offset = CivilDaysFromEpoch(year, month, day) - kEpoch1900Jan31;

    int32_t l_year = 1900;
    int32_t l_month = 1;
    int32_t l_day = 1;
    bool is_leap = false;
    bool is_new_years_eve = false;

    if (offset >= 0) {
        while (l_year <= 2100) {
            const int32_t year_days = GetLunarYearTotalDays(l_year);
            if (offset < year_days) {
                // Remaining offset == year_days - 1 means tomorrow is 正月初一 of l_year + 1 -> 除夕!
                is_new_years_eve = (offset == year_days - 1);
                break;
            }
            offset -= year_days;
            ++l_year;
        }

        if (l_year <= 2100) {
            const int32_t leap_m = GetLeapMonth(l_year);
            for (int32_t m = 1; m <= 12; ++m) {
                const int32_t normal_days = GetLunarMonthDays(l_year, m);
                if (offset < normal_days) {
                    l_month = m;
                    is_leap = false;
                    break;
                }
                offset -= normal_days;

                if (leap_m == m) {
                    const int32_t leap_days = GetLeapMonthDays(l_year);
                    if (offset < leap_days) {
                        l_month = m;
                        is_leap = true;
                        break;
                    }
                    offset -= leap_days;
                }
            }
            l_day = std::clamp(static_cast<int32_t>(offset) + 1, 1, 30);
        } else {
            l_year = year;
        }
    } else {
        // Dates in Jan 1900 prior to 1900-01-31 belong to Lunar year 1899 (己亥年腊月, 30 days).
        l_year = 1899;
        l_month = 12;
        l_day = std::clamp(static_cast<int32_t>(30 + offset) + 1, 1, 30);
        is_new_years_eve = (offset == -1);
    }

    info.lunar_year = l_year;
    info.lunar_month = std::clamp(l_month, 1, 12);
    info.lunar_day = std::clamp(l_day, 1, 30);
    info.is_leap_month = is_leap;
    info.sexagenary_year = ((l_year - 4) % 60 + 60) % 60 + 1;

    const size_t stem_idx = static_cast<size_t>((info.sexagenary_year - 1) % 10);
    const size_t branch_idx = static_cast<size_t>((info.sexagenary_year - 1) % 12);

    info.stem_branch_year = std::wstring(kHeavenlyStems[stem_idx]) + std::wstring(kEarthlyBranches[branch_idx]);
    info.zodiac = std::wstring(kZodiacAnimals[branch_idx]);

    const std::wstring_view base_m = kLunarMonthNames[static_cast<size_t>(info.lunar_month - 1)];
    info.lunar_month_text = info.is_leap_month ? (L"闰" + std::wstring(base_m)) : std::wstring(base_m);
    info.lunar_day_text = std::wstring(kLunarDayNames[static_cast<size_t>(info.lunar_day - 1)]);
    info.full_lunar_text = info.stem_branch_year + L"年" + info.lunar_month_text + info.lunar_day_text;

    info.solar_term = ComputeSolarTerm(year, month, day);
    info.lunar_holiday = MatchLunarHoliday(info.lunar_month, info.lunar_day, info.is_leap_month, is_new_years_eve);
    info.gregorian_holiday = MatchGregorianHoliday(month, day);

    if (info.lunar_holiday.empty() && info.solar_term == L"清明") {
        info.lunar_holiday = L"清明";
    }

    if (!info.lunar_holiday.empty()) {
        info.cell_sub_label = info.lunar_holiday;
        info.highlight_sub_label = true;
    } else if (!info.gregorian_holiday.empty()) {
        info.cell_sub_label = info.gregorian_holiday;
        info.highlight_sub_label = true;
    } else if (!info.solar_term.empty()) {
        info.cell_sub_label = info.solar_term;
        info.highlight_sub_label = true;
    } else if (info.lunar_day == 1) {
        info.cell_sub_label = info.lunar_month_text;
        info.highlight_sub_label = true;
    } else {
        info.cell_sub_label = info.lunar_day_text;
        info.highlight_sub_label = false;
    }

    if (I18n::GetLanguage() == Language::ZhTW) {
        info.stem_branch_year = ZhUiStr(std::move(info.stem_branch_year));
        info.zodiac = ZhUiStr(std::move(info.zodiac));
        info.lunar_month_text = ZhUiStr(std::move(info.lunar_month_text));
        info.lunar_day_text = ZhUiStr(std::move(info.lunar_day_text));
        info.full_lunar_text = ZhUiStr(std::move(info.full_lunar_text));
        info.solar_term = ZhUiStr(std::move(info.solar_term));
        info.lunar_holiday = ZhUiStr(std::move(info.lunar_holiday));
        info.gregorian_holiday = ZhUiStr(std::move(info.gregorian_holiday));
        info.cell_sub_label = ZhUiStr(std::move(info.cell_sub_label));
    }

    return info;
}

} // namespace liteshell::modules
