#include "app/gfx/text.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>

namespace furl::app {
namespace {

struct Face {
    const wchar_t* family;
    const wchar_t* fallback;
    DWRITE_FONT_WEIGHT weight;
    float size;
};

constexpr std::array<Face, static_cast<std::size_t>(Type::count)> kRamp = {{
    {L"Segoe UI Variable Display", L"Segoe UI Light", DWRITE_FONT_WEIGHT_LIGHT, 56},
    {L"Segoe UI Variable Display", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 28},
    {L"Segoe UI Variable Display", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 18},
    {L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 14},
    {L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14},
    {L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 13},
    {L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 13},
    {L"Segoe UI Variable Small", L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 12},
    {L"Segoe UI Variable Small", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12},
}};

std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h ^= v;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

std::uint64_t key_of(std::wstring_view text, const TextStyle& s, float width) {
    std::uint64_t h = mix(0x2545F4914F6CDD1Dull, text.size());
    std::size_t i = 0;
    for (; i + 4 <= text.size(); i += 4) {
        std::uint64_t four;
        std::memcpy(&four, text.data() + i, sizeof four);
        h = mix(h, four);
    }
    for (; i < text.size(); ++i) h = mix(h, text[i]);
    const auto flags = static_cast<std::uint64_t>(s.type) | static_cast<std::uint64_t>(s.align) << 8 |
                       static_cast<std::uint64_t>(s.wrap) << 16 |
                       static_cast<std::uint64_t>(s.tabular) << 17 | static_cast<std::uint64_t>(s.clip) << 18;
    return mix(mix(h, flags), std::bit_cast<std::uint32_t>(width));
}

}  // namespace

HRESULT TextEngine::init() {
    if (factory_) return S_OK;
    HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(factory_.GetAddressOf()));
    if (FAILED(hr)) return hr;
    if (FAILED(hr = factory_->CreateTypography(&tabular_))) return hr;
    tabular_->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
    return create_formats();
}

HRESULT TextEngine::create_formats() {
    ComPtr<IDWriteFontCollection> fonts;
    HRESULT hr = factory_->GetSystemFontCollection(&fonts);
    if (FAILED(hr)) return hr;
    const auto installed = [&](const wchar_t* family) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(fonts->FindFamilyName(family, &index, &exists)) && exists;
    };
    for (std::size_t i = 0; i < kRamp.size(); ++i) {
        const auto& f = kRamp[i];
        hr = factory_->CreateTextFormat(installed(f.family) ? f.family : f.fallback, nullptr, f.weight,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, f.size,
                                        L"en-us", &formats_[i]);
        if (FAILED(hr)) return hr;
        if (FAILED(hr = factory_->CreateEllipsisTrimmingSign(formats_[i].Get(), &ellipsis_[i]))) return hr;
        ComPtr<IDWriteTextLayout> probe;
        if (FAILED(hr = factory_->CreateTextLayout(L"Xg", 2, formats_[i].Get(), 1000, 1000, &probe)))
            return hr;
        DWRITE_TEXT_METRICS m{};
        probe->GetMetrics(&m);
        line_height_[i] = m.height;
    }

    const wchar_t* icon_family =
        installed(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    UINT32 index = 0;
    BOOL exists = FALSE;
    ComPtr<IDWriteFontFamily> family;
    ComPtr<IDWriteFont> font;
    if (SUCCEEDED(fonts->FindFamilyName(icon_family, &index, &exists)) && exists &&
        SUCCEEDED(fonts->GetFontFamily(index, &family)) &&
        SUCCEEDED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                               DWRITE_FONT_STYLE_NORMAL, &font)) &&
        SUCCEEDED(font->CreateFontFace(&icon_face_))) {
        DWRITE_FONT_METRICS m{};
        icon_face_->GetMetrics(&m);
        icon_ascent_ = static_cast<float>(m.ascent) / static_cast<float>(m.ascent + m.descent);
    }
    return S_OK;
}

const TextEngine::Shaped& TextEngine::shape(std::wstring_view text, const TextStyle& style, float max_width) {
    max_width = std::clamp(std::round(max_width * 4) / 4, 0.f, kUnlimited);
    const auto key = key_of(text, style, max_width);
    auto [it, fresh] = cache_.try_emplace(key);
    auto& shaped = it->second;
    if (!fresh && shaped.text == text) {
        shaped.used = frame_;
        return shaped;
    }
    shaped = {};
    shaped.used = frame_;
    shaped.text = text;
    const auto type = static_cast<std::size_t>(style.type);
    if (FAILED(factory_->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), formats_[type].Get(),
                                          max_width, kUnlimited, &shaped.layout))) {
        return shaped;
    }
    auto& layout = *shaped.layout.Get();
    const DWRITE_TEXT_RANGE all{0, static_cast<UINT32>(text.size())};
    layout.SetWordWrapping(style.wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (style.align != Align::start)
        layout.SetTextAlignment(style.align == Align::end ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                          : DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!style.clip && !style.wrap) {
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        layout.SetTrimming(&trimming, ellipsis_[type].Get());
    }
    if (style.tabular) layout.SetTypography(tabular_.Get(), all);
    DWRITE_TEXT_METRICS m{};
    layout.GetMetrics(&m);
    shaped.width = m.widthIncludingTrailingWhitespace;
    shaped.height = m.height;
    shaped.lines = m.lineCount;
    DWRITE_LINE_METRICS line{};
    UINT32 count = 0;
    layout.GetLineMetrics(&line, 1, &count);
    shaped.baseline = line.baseline;
    return shaped;
}

Size TextEngine::measure(std::wstring_view text, const TextStyle& style, float max_width) {
    const auto& s = shape(text, style, max_width);
    return {std::ceil(s.width), std::ceil(s.height)};
}

std::wstring TextEngine::fit_middle(std::wstring_view text, Type type, float width) {
    const TextStyle style{.type = type, .clip = true};
    const auto& shaped = shape(text, style);
    if (shaped.width <= width || text.size() < 5 || !shaped.layout) return std::wstring(text);

    std::vector<DWRITE_CLUSTER_METRICS> clusters(text.size());
    UINT32 count = 0;
    if (FAILED(
            shaped.layout->GetClusterMetrics(clusters.data(), static_cast<UINT32>(clusters.size()), &count)))
        return std::wstring(text);
    clusters.resize(count);
    const float room = width - measure(L"\x2026", style).w;
    // The end matters more than the start: it holds the file name and extension.
    const float tail_room = room * 0.6f;
    std::size_t tail = clusters.size(), tail_chars = 0;
    float used = 0;
    while (tail > 0 && used + clusters[tail - 1].width <= tail_room)
        used += clusters[--tail].width, tail_chars += clusters[tail].length;
    std::size_t head = 0, head_chars = 0;
    while (head < tail && used + clusters[head].width <= room)
        used += clusters[head].width, head_chars += clusters[head++].length;
    std::wstring out(text.substr(0, head_chars));
    out += L'\x2026';
    out += text.substr(text.size() - tail_chars);
    return out;
}

TextEngine::IconGlyph TextEngine::icon(Icon icon) {
    if (!icon_face_ || icon == Icon::none) return {};
    const auto code = static_cast<wchar_t>(icon);
    auto [it, fresh] = glyphs_.try_emplace(code);
    if (fresh) {
        const UINT32 point = code;
        icon_face_->GetGlyphIndices(&point, 1, &it->second);
    }
    return {icon_face_.Get(), it->second, icon_ascent_, 1};
}

void TextEngine::end_frame() {
    ++frame_;
    // Scrolling a list touches a lot of text once; keep a few seconds' worth and sweep rarely.
    if (cache_.size() > 3000)
        std::erase_if(cache_, [&](const auto& item) { return item.second.used + 120 < frame_; });
    if (cache_.size() > 12000) cache_.clear();
}

}  // namespace furl::app
