#include "app/base/json.hpp"

#include <charconv>
#include <cmath>
#include <format>

#include "app/base/win.hpp"

namespace furl::app {
namespace {

class Reader {
  public:
    explicit Reader(std::string_view text) : text_(text) {}

    std::optional<Json> document() {
        if (text_.starts_with("\xEF\xBB\xBF")) at_ = 3;
        auto value = this->value(0);
        space();
        if (at_ != text_.size()) return std::nullopt;
        return value;
    }

  private:
    static constexpr int kDeepest = 64;

    void space() {
        while (at_ < text_.size() &&
               (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\n' || text_[at_] == '\r'))
            ++at_;
    }
    bool take(char ch) {
        space();
        if (at_ >= text_.size() || text_[at_] != ch) return false;
        ++at_;
        return true;
    }
    bool word(std::string_view w) {
        if (!text_.substr(at_).starts_with(w)) return false;
        at_ += w.size();
        return true;
    }

    std::optional<Json> value(int depth) {
        space();
        if (at_ >= text_.size() || depth > kDeepest) return std::nullopt;
        switch (text_[at_]) {
            case '{':
                return object(depth);
            case '[':
                return array(depth);
            case '"': {
                auto text = string();
                if (!text) return std::nullopt;
                return Json(from_utf8(*text));
            }
            case 't':
                return word("true") ? std::optional(Json(true)) : std::nullopt;
            case 'f':
                return word("false") ? std::optional(Json(false)) : std::nullopt;
            case 'n':
                return word("null") ? std::optional(Json()) : std::nullopt;
            default:
                break;
        }
        double number = 0;
        const auto [end, error] = std::from_chars(text_.data() + at_, text_.data() + text_.size(), number);
        if (error != std::errc{}) return std::nullopt;
        at_ = static_cast<std::size_t>(end - text_.data());
        return Json(number);
    }

    std::optional<Json> object(int depth) {
        ++at_;
        Json::Object members;
        if (take('}')) return Json(std::move(members));
        do {
            space();
            if (at_ >= text_.size() || text_[at_] != '"') return std::nullopt;
            auto key = string();
            if (!key || !take(':')) return std::nullopt;
            auto item = value(depth + 1);
            if (!item) return std::nullopt;
            members.emplace_back(std::move(*key), std::move(*item));
        } while (take(','));
        if (!take('}')) return std::nullopt;
        return Json(std::move(members));
    }

    std::optional<Json> array(int depth) {
        ++at_;
        Json::Array items;
        if (take(']')) return Json(std::move(items));
        do {
            auto item = value(depth + 1);
            if (!item) return std::nullopt;
            items.push_back(std::move(*item));
        } while (take(','));
        if (!take(']')) return std::nullopt;
        return Json(std::move(items));
    }

    std::optional<unsigned> hex4() {
        if (at_ + 4 > text_.size()) return std::nullopt;
        unsigned code = 0;
        const auto [end, error] = std::from_chars(text_.data() + at_, text_.data() + at_ + 4, code, 16);
        if (error != std::errc{} || end != text_.data() + at_ + 4) return std::nullopt;
        at_ += 4;
        return code;
    }

    std::optional<std::string> string() {
        ++at_;
        std::string out;
        while (at_ < text_.size()) {
            const char ch = text_[at_++];
            if (ch == '"') return out;
            if (ch != '\\') {
                if (static_cast<unsigned char>(ch) < 0x20) return std::nullopt;
                out += ch;
                continue;
            }
            if (at_ >= text_.size()) return std::nullopt;
            switch (text_[at_++]) {
                case '"':
                    out += '"';
                    break;
                case '\\':
                    out += '\\';
                    break;
                case '/':
                    out += '/';
                    break;
                case 'b':
                    out += '\b';
                    break;
                case 'f':
                    out += '\f';
                    break;
                case 'n':
                    out += '\n';
                    break;
                case 'r':
                    out += '\r';
                    break;
                case 't':
                    out += '\t';
                    break;
                case 'u': {
                    const auto first = hex4();
                    if (!first) return std::nullopt;
                    std::wstring units(1, static_cast<wchar_t>(*first));
                    if (*first >= 0xD800 && *first < 0xDC00) {
                        if (!word("\\u")) return std::nullopt;
                        const auto second = hex4();
                        if (!second) return std::nullopt;
                        units += static_cast<wchar_t>(*second);
                    }
                    out += to_utf8(units);
                    break;
                }
                default:
                    return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::string_view text_;
    std::size_t at_ = 0;
};

void write_string(std::string& out, std::string_view text) {
    out += '"';
    for (const char ch : text) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(ch));
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
}

}  // namespace

std::string to_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int from = static_cast<int>(text.size());
    std::string out(static_cast<std::size_t>(
                        WideCharToMultiByte(CP_UTF8, 0, text.data(), from, nullptr, 0, nullptr, nullptr)),
                    0);
    WideCharToMultiByte(CP_UTF8, 0, text.data(), from, out.data(), static_cast<int>(out.size()), nullptr,
                        nullptr);
    return out;
}

std::wstring from_utf8(std::string_view text) {
    if (text.empty()) return {};
    const int from = static_cast<int>(text.size());
    std::wstring out(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), from, nullptr, 0)),
                     0);
    MultiByteToWideChar(CP_UTF8, 0, text.data(), from, out.data(), static_cast<int>(out.size()));
    return out;
}

Json::Json(std::wstring_view text) : value_(to_utf8(text)) {}

std::optional<Json> Json::parse(std::string_view utf8) {
    return Reader(utf8).document();
}

const Json& Json::operator[](std::string_view key) const {
    static const Json null;
    if (const auto* members = std::get_if<Object>(&value_)) {
        for (const auto& [name, value] : *members)
            if (name == key) return value;
    }
    return null;
}

bool Json::as_bool(bool fallback) const {
    const auto* v = std::get_if<bool>(&value_);
    return v ? *v : fallback;
}

double Json::as_number(double fallback) const {
    const auto* v = std::get_if<double>(&value_);
    return v ? *v : fallback;
}

std::uint64_t Json::as_u64(std::uint64_t fallback) const {
    const auto* v = std::get_if<double>(&value_);
    return v && *v >= 0 && *v < 1.8e19 ? static_cast<std::uint64_t>(*v) : fallback;
}

std::wstring Json::as_text(std::wstring_view fallback) const {
    const auto* v = std::get_if<std::string>(&value_);
    return v ? from_utf8(*v) : std::wstring(fallback);
}

const Json::Array& Json::items() const {
    static const Array none;
    const auto* v = std::get_if<Array>(&value_);
    return v ? *v : none;
}

void Json::set(std::string key, Json value) {
    if (std::holds_alternative<std::monostate>(value_)) value_ = Object{};
    if (auto* members = std::get_if<Object>(&value_)) members->emplace_back(std::move(key), std::move(value));
}

std::string Json::dump() const {
    std::string out;
    write(out, 0);
    out += '\n';
    return out;
}

void Json::write(std::string& out, int indent) const {
    const auto line = [&](int depth) { out += '\n', out.append(static_cast<std::size_t>(depth) * 2, ' '); };
    if (const auto* b = std::get_if<bool>(&value_)) {
        out += *b ? "true" : "false";
    } else if (const auto* n = std::get_if<double>(&value_)) {
        out += std::isfinite(*n) ? (std::floor(*n) == *n && std::abs(*n) < 1e18 ? std::format("{:.0f}", *n)
                                                                                : std::format("{}", *n))
                                 : "0";
    } else if (const auto* s = std::get_if<std::string>(&value_)) {
        write_string(out, *s);
    } else if (const auto* a = std::get_if<Array>(&value_)) {
        out += '[';
        for (std::size_t i = 0; i < a->size(); ++i) {
            if (i) out += ',';
            line(indent + 1);
            (*a)[i].write(out, indent + 1);
        }
        if (!a->empty()) line(indent);
        out += ']';
    } else if (const auto* o = std::get_if<Object>(&value_)) {
        out += '{';
        for (std::size_t i = 0; i < o->size(); ++i) {
            if (i) out += ',';
            line(indent + 1);
            write_string(out, (*o)[i].first);
            out += ": ";
            (*o)[i].second.write(out, indent + 1);
        }
        if (!o->empty()) line(indent);
        out += '}';
    } else {
        out += "null";
    }
}

}  // namespace furl::app
