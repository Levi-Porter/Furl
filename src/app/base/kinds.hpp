// What a file is, judged by its extension: one of six content kinds, each with its own colour, plus the
// words shown in the Type column.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace furl::app {

enum class Kind : std::uint8_t { text, code, program, picture, media, other };
inline constexpr std::size_t kKinds = 6;

[[nodiscard]] Kind kind_of(std::wstring_view file_name);
[[nodiscard]] std::wstring_view kind_name(Kind kind);               // "Text", "Sound and video"
[[nodiscard]] std::wstring type_name(std::wstring_view file_name);  // "C++ source", "XYZ file"

// Bytes per kind.
using KindTotals = std::array<std::uint64_t, kKinds>;

}  // namespace furl::app
