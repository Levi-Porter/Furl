// A small JSON value with a reader and a writer. Enough for a settings file, strict enough to notice a broken
// one, and it never throws.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace furl::app {

class Json {
  public:
    using Array = std::vector<Json>;
    using Object = std::vector<std::pair<std::string, Json>>;  // keeps the order it was written in

    Json() = default;
    Json(bool v) : value_(v) {}
    Json(double v) : value_(v) {}
    Json(int v) : value_(static_cast<double>(v)) {}
    Json(std::uint64_t v) : value_(static_cast<double>(v)) {}
    Json(std::wstring_view text);
    Json(const std::wstring& text) : Json(std::wstring_view(text)) {}
    Json(const wchar_t* text) : Json(std::wstring_view(text)) {}
    Json(Array items) : value_(std::move(items)) {}
    Json(Object members) : value_(std::move(members)) {}

    [[nodiscard]] static std::optional<Json> parse(std::string_view utf8);
    [[nodiscard]] std::string dump() const;

    // Reading with a fallback: a missing or mistyped value is never an error.
    [[nodiscard]] const Json& operator[](std::string_view key) const;  // null when absent
    [[nodiscard]] bool as_bool(bool fallback) const;
    [[nodiscard]] double as_number(double fallback) const;
    [[nodiscard]] std::uint64_t as_u64(std::uint64_t fallback) const;
    [[nodiscard]] std::wstring as_text(std::wstring_view fallback = {}) const;
    [[nodiscard]] const Array& items() const;  // empty when not an array

    void set(std::string key, Json value);  // turns null into an object

  private:
    void write(std::string& out, int indent) const;
    std::variant<std::monostate, bool, double, std::string, Array, Object> value_;
};

[[nodiscard]] std::string to_utf8(std::wstring_view text);
[[nodiscard]] std::wstring from_utf8(std::string_view text);

}  // namespace furl::app
