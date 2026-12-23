// Numbers, sizes, times and dates the way the app shows them. Separators follow the user's locale.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace furl::app {

[[nodiscard]] std::wstring format_count(std::uint64_t n);           // 4,498
[[nodiscard]] std::wstring format_size(std::uint64_t bytes);        // 105.6 MB
[[nodiscard]] std::wstring format_size_round(std::uint64_t bytes);  // 106 MB, but 4.2 MB
[[nodiscard]] std::wstring format_speed(double bytes_per_second);   // 412 MB/s
[[nodiscard]] std::wstring format_seconds(double seconds);          // 0.31 s, 12 s, 1 min 5 s
[[nodiscard]] std::wstring format_clock(double seconds);            // 0:12, 1:02:33
[[nodiscard]] std::wstring format_date(std::uint64_t filetime);     // short date and time, local time
[[nodiscard]] std::wstring format_day(std::uint64_t filetime);      // Today, Yesterday, Tuesday, 3/12/2026
[[nodiscard]] std::wstring plural(std::uint64_t n, std::wstring_view one, std::wstring_view many);  // 3 files

// How much smaller `packed` is than `size`, 0 to 100. Files that did not shrink count as 0.
[[nodiscard]] int saved_percent(std::uint64_t size, std::uint64_t packed);
[[nodiscard]] std::wstring saved_text(std::uint64_t size, std::uint64_t packed);  // 80% smaller, or nothing

[[nodiscard]] std::uint64_t now_filetime();

}  // namespace furl::app
