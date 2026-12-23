#include "app/base/format.hpp"

#include <array>
#include <cmath>
#include <format>

#include "app/base/win.hpp"

namespace furl::app {
namespace {

struct Separators {
    std::wstring thousand = L",", decimal = L".";
    Separators() {
        std::array<wchar_t, 8> buffer{};
        const auto size = static_cast<int>(buffer.size());
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_STHOUSAND, buffer.data(), size))
            thousand = buffer.data();
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SDECIMAL, buffer.data(), size))
            decimal = buffer.data();
    }
};

const Separators& separators() {
    static const Separators s;
    return s;
}

std::wstring fixed(double value, int decimals) {
    auto text = std::format(L"{:.{}f}", value, decimals);
    if (const auto dot = text.find(L'.'); dot != text.npos) text.replace(dot, 1, separators().decimal);
    return text;
}

struct Scaled {
    double value;
    std::wstring_view unit;
};

Scaled scale_bytes(double bytes) {
    static constexpr std::array<std::wstring_view, 6> units = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB"};
    std::size_t i = 0;
    // 999.95 rounds up to 1000.0, which would read as four digits; move on to the next unit first.
    while (bytes >= 999.95 && i + 1 < units.size()) bytes /= 1024, ++i;
    return {bytes, units[i]};
}

SYSTEMTIME local_time(std::uint64_t filetime) {
    const FILETIME utc{static_cast<DWORD>(filetime), static_cast<DWORD>(filetime >> 32)};
    SYSTEMTIME st{}, local{};
    FileTimeToSystemTime(&utc, &st);
    SystemTimeToTzSpecificLocalTimeEx(nullptr, &st, &local);
    return local;
}

std::wstring date_text(const SYSTEMTIME& st, DWORD flags, const wchar_t* pattern = nullptr) {
    std::array<wchar_t, 80> buffer{};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, flags, &st, pattern, buffer.data(),
                    static_cast<int>(buffer.size()), nullptr);
    return buffer.data();
}

std::int64_t day_number(const SYSTEMTIME& st) {
    SYSTEMTIME midnight = st;
    midnight.wHour = midnight.wMinute = midnight.wSecond = midnight.wMilliseconds = 0;
    FILETIME ft{};
    SystemTimeToFileTime(&midnight, &ft);
    const auto ticks = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return static_cast<std::int64_t>(ticks / 864'000'000'000ull);
}

}  // namespace

std::wstring format_count(std::uint64_t n) {
    auto text = std::to_wstring(n);
    for (auto i = static_cast<std::ptrdiff_t>(text.size()) - 3; i > 0; i -= 3)
        text.insert(static_cast<std::size_t>(i), separators().thousand);
    return text;
}

std::wstring format_size(std::uint64_t bytes) {
    const auto [value, unit] = scale_bytes(static_cast<double>(bytes));
    return std::format(L"{} {}", bytes < 1000 ? std::to_wstring(bytes) : fixed(value, 1), unit);
}

std::wstring format_size_round(std::uint64_t bytes) {
    const auto [value, unit] = scale_bytes(static_cast<double>(bytes));
    return std::format(L"{} {}", bytes < 1000 ? std::to_wstring(bytes) : fixed(value, value < 9.95 ? 1 : 0),
                       unit);
}

std::wstring format_speed(double bytes_per_second) {
    return format_size_round(static_cast<std::uint64_t>(std::max(0.0, bytes_per_second))) + L"/s";
}

std::wstring format_seconds(double seconds) {
    seconds = std::max(0.0, seconds);
    if (seconds < 0.995) return fixed(std::max(seconds, 0.01), 2) + L" s";
    if (seconds < 9.95) return fixed(seconds, 1) + L" s";
    const auto whole = static_cast<std::uint64_t>(std::llround(seconds));
    if (whole < 60) return std::format(L"{} s", whole);
    if (whole < 3600) {
        return whole % 60 ? std::format(L"{} min {} s", whole / 60, whole % 60)
                          : std::format(L"{} min", whole / 60);
    }
    return std::format(L"{} h {} min", whole / 3600, whole / 60 % 60);
}

std::wstring format_clock(double seconds) {
    const auto whole = static_cast<std::uint64_t>(std::max(0.0, seconds));
    if (whole < 3600) return std::format(L"{}:{:02}", whole / 60, whole % 60);
    return std::format(L"{}:{:02}:{:02}", whole / 3600, whole / 60 % 60, whole % 60);
}

std::wstring format_date(std::uint64_t filetime) {
    if (!filetime) return {};
    const auto st = local_time(filetime);
    std::array<wchar_t, 80> time{};
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, time.data(),
                    static_cast<int>(time.size()));
    return std::format(L"{} {}", date_text(st, DATE_SHORTDATE), time.data());
}

std::wstring format_day(std::uint64_t filetime) {
    if (!filetime) return {};
    const auto st = local_time(filetime);
    const auto days = day_number(local_time(now_filetime())) - day_number(st);
    if (days == 0) return L"Today";
    if (days == 1) return L"Yesterday";
    if (days > 1 && days < 7) return date_text(st, 0, L"dddd");
    return date_text(st, DATE_SHORTDATE);
}

std::wstring plural(std::uint64_t n, std::wstring_view one, std::wstring_view many) {
    return std::format(L"{} {}", format_count(n), n == 1 ? one : many);
}

int saved_percent(std::uint64_t size, std::uint64_t packed) {
    if (!size || packed >= size) return 0;
    const double saved = 100.0 * (1.0 - static_cast<double>(packed) / static_cast<double>(size));
    return std::clamp(static_cast<int>(std::floor(saved + 0.5)), 0, 99);
}

std::wstring saved_text(std::uint64_t size, std::uint64_t packed) {
    const int percent = saved_percent(size, packed);
    return percent ? std::format(L"{}% smaller", percent) : std::wstring();
}

std::uint64_t now_filetime() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

}  // namespace furl::app
