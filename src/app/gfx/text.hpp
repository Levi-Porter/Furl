// DirectWrite with a small type ramp and a cache of shaped lines, so a frame that repeats text (nearly all of
// them) costs no shaping.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "app/base/geom.hpp"
#include "app/base/win.hpp"
#include "app/gfx/icons.hpp"

namespace furl::app {

enum class Type : std::uint8_t {
    huge,            // 56 light: the percentage of a running job
    title,           // 28 semibold: view titles
    heading,         // 18 semibold
    body,            // 14
    body_strong,     // 14 semibold
    row,             // 13: list rows and buttons
    row_strong,      // 13 semibold
    caption,         // 12
    caption_strong,  // 12 semibold
    count
};

enum class Align : std::uint8_t { start, centre, end };

struct TextStyle {
    Type type = Type::body;
    Align align = Align::start;
    bool wrap = false;
    bool tabular = false;  // digits of equal width, for numbers that change or line up
    bool clip = false;     // cut off without an ellipsis (text fields)
};

class TextEngine {
  public:
    static constexpr float kUnlimited = 1e6f;

    struct Shaped {
        ComPtr<IDWriteTextLayout> layout;
        float width = 0, height = 0;
        float baseline = 0;
        std::uint32_t lines = 1;
        std::uint64_t used = 0;
        std::wstring text;
    };

    HRESULT init();

    // The returned reference stays valid until the next call to end_frame().
    const Shaped& shape(std::wstring_view text, const TextStyle& style, float max_width = kUnlimited);
    [[nodiscard]] Size measure(std::wstring_view text, const TextStyle& style, float max_width = kUnlimited);
    [[nodiscard]] float line_height(Type type) const { return line_height_[static_cast<std::size_t>(type)]; }

    // Shortens the middle so that the start and the end (the file name) both stay readable.
    [[nodiscard]] std::wstring fit_middle(std::wstring_view text, Type type, float width);

    // One icon glyph as a glyph run in an em box of `size`.
    struct IconGlyph {
        IDWriteFontFace* face = nullptr;
        std::uint16_t index = 0;
        float ascent = 0;  // em box top to baseline, as a fraction of the size
        float advance = 1;
    };
    [[nodiscard]] IconGlyph icon(Icon icon);

    void end_frame();  // drops lines that have not been used for a while
    [[nodiscard]] IDWriteFactory* factory() const { return factory_.Get(); }
    [[nodiscard]] std::size_t cached() const { return cache_.size(); }

  private:
    HRESULT create_formats();

    ComPtr<IDWriteFactory> factory_;
    ComPtr<IDWriteTypography> tabular_;
    ComPtr<IDWriteFontFace> icon_face_;
    float icon_ascent_ = 1;
    std::array<ComPtr<IDWriteTextFormat>, static_cast<std::size_t>(Type::count)> formats_;
    std::array<ComPtr<IDWriteInlineObject>, static_cast<std::size_t>(Type::count)> ellipsis_;
    std::array<float, static_cast<std::size_t>(Type::count)> line_height_{};
    std::unordered_map<std::uint64_t, Shaped> cache_;
    std::unordered_map<wchar_t, std::uint16_t> glyphs_;
    std::uint64_t frame_ = 1;
};

}  // namespace furl::app
