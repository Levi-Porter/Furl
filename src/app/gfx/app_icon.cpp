#include "app/gfx/app_icon.hpp"

#include "app/gfx/roll.hpp"

namespace furl::app {
namespace {

constexpr Color kInk = Color::hex(0x141A21), kInkEdge = Color::hex(0x2A3440);
constexpr Color kCoral = Color::hex(0xFF7A4D), kCream = Color::hex(0xFFEBDD);
constexpr Color kPaper = Color::hex(0xFBF8F4), kPaperEdge = Color::hex(0xCFC6BB),
                kFold = Color::hex(0xE6DED3);

}  // namespace

void draw_app_icon(Canvas& c, float size) {
    const Rect all{0, 0, size, size};
    const float radius = size * 0.225f;
    c.fill(all, kInk, radius);
    // Fewer, thicker turns as the icon gets smaller, so that each keeps at least two pixels.
    const bool tiny = size <= 24;
    const float turns = size <= 16 ? 1.15f : tiny ? 1.4f : size <= 40 ? 1.75f : size <= 64 ? 2.1f : 2.6f;
    const float gap = size <= 16 ? 0.34f : tiny ? 0.30f : size <= 48 ? 0.24f : 0.20f;
    const float outer = size * (tiny ? 0.385f : 0.37f);
    // The ribbon runs in from the right edge of the square and is rolled up in the middle of it. Its flat
    // part covers whole pixels.
    const float core = tiny ? 0.62f : 0.72f,
                thickness = std::max(2.f, std::round(Roll(outer, turns, core, gap).thickness()));
    const Roll roll = Roll::of_thickness(outer, thickness, core, gap, 4);
    const std::vector<Band> bands = {{kCream, tiny ? 0.20f : 0.17f}, {kCoral, 0.80f}};
    ComPtr<ID2D1RoundedRectangleGeometry> square;
    c.gfx().factory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect({0, 0, size, size}, radius, radius),
                                                      &square);
    c.dc()->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), square.Get()), nullptr);
    const float bottom = std::round(size * 0.5f + outer);
    roll.draw(c, {size * 0.47f, bottom - roll.thickness() / 2}, roll.rest(), bands, size * 1.1f);
    c.dc()->PopLayer();
    if (size >= 32) c.stroke(all, kInkEdge, radius, std::max(1.f, size / 128));
}

void draw_document_icon(Canvas& c, float size) {
    // The outline is centred on half pixels so that its sides are crisp.
    const float line = std::max(1.f, std::round(size / 96));
    const float w = std::round(size * 0.74f / 2) * 2 - line, h = std::round(size * 0.94f) - line,
                fold = std::round(size * 0.22f);
    const float x = (size - w) / 2, y = std::floor((size - h) / 2) + line / 2, r = size * 0.05f;
    ComPtr<ID2D1PathGeometry1> sheet;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(c.gfx().factory()->CreatePathGeometry(&sheet)) || FAILED(sheet->Open(&sink))) return;
    const auto corner = [&](float px, float py) {
        sink->AddArc(
            D2D1::ArcSegment({px, py}, {r, r}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    };
    sink->BeginFigure({x + r, y}, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine({x + w - fold, y});
    sink->AddLine({x + w, y + fold});
    sink->AddLine({x + w, y + h - r}), corner(x + w - r, y + h);
    sink->AddLine({x + r, y + h}), corner(x, y + h - r);
    sink->AddLine({x, y + r}), corner(x + r, y);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    c.path(sheet.Get(), kPaper);

    ComPtr<ID2D1PathGeometry1> ear;
    sink.Reset();
    if (FAILED(c.gfx().factory()->CreatePathGeometry(&ear)) || FAILED(ear->Open(&sink))) return;
    sink->BeginFigure({x + w - fold, y}, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine({x + w, y + fold});
    sink->AddLine({x + w - fold, y + fold});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    c.path(ear.Get(), kFold);
    c.path_stroke(sheet.Get(), kPaperEdge, line);

    const float outer = size * 0.25f;
    const float turns = size <= 24 ? 1.15f : size <= 48 ? 1.7f : 2.4f, gap = size <= 32 ? 0.28f : 0.20f;
    const float thickness = std::max(1.5f, std::round(Roll(outer, turns, 0.7f, gap).thickness()));
    const Roll roll = Roll::of_thickness(outer, thickness, 0.7f, gap, 1.22f);
    const std::vector<Band> bands = {{Color::hex(0xFFC4A8), 0.20f}, {kCoral, 0.80f}};
    roll.draw_still(c, {x, y + h * 0.32f, w, h * 0.60f}, bands);
}

}  // namespace furl::app
