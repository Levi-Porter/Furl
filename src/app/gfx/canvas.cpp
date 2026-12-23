#include "app/gfx/canvas.hpp"

namespace furl::app {
namespace {

D2D1_RECT_F d2d(const Rect& r) {
    return {r.x, r.y, r.right(), r.bottom()};
}
D2D1_ROUNDED_RECT rounded(const Rect& r, float radius) {
    radius = std::min({radius, r.w / 2, r.h / 2});
    return {d2d(r), radius, radius};
}

}  // namespace

ID2D1SolidColorBrush* Canvas::brush(const Color& c) {
    auto* b = gfx_.brush();
    b->SetColor(c.d2d());
    return b;
}

void Canvas::fill(const Rect& r, const Color& c, float radius) {
    if (r.empty() || c.a <= 0) return;
    const Rect s = snap(r);
    if (s.empty()) return;
    if (radius > 0) {
        dc_->FillRoundedRectangle(rounded(s, radius), brush(c));
    } else {
        dc_->FillRectangle(d2d(s), brush(c));
    }
}

void Canvas::fill_exact(const Rect& r, const Color& c, float radius) {
    if (!r.empty() && c.a > 0) dc_->FillRoundedRectangle(rounded(r, radius), brush(c));
}

void Canvas::stroke(const Rect& r, const Color& c, float radius, float width) {
    if (r.empty() || c.a <= 0) return;
    const float w = width > 0 ? std::max(1.f, std::round(width * scale_)) / scale_ : hairline();
    const Rect s = snap(r).inset(w / 2);
    if (radius > 0) {
        dc_->DrawRoundedRectangle(rounded(s, radius - w / 2), brush(c), w);
    } else {
        dc_->DrawRectangle(d2d(s), brush(c), w);
    }
}

void Canvas::hline(float x0, float x1, float y, const Color& c) {
    const float t = snap(y);
    dc_->FillRectangle({snap(x0), t, snap(x1), t + hairline()}, brush(c));
}

void Canvas::vline(float x, float y0, float y1, const Color& c) {
    const float l = snap(x);
    dc_->FillRectangle({l, snap(y0), l + hairline(), snap(y1)}, brush(c));
}

void Canvas::line(Point a, Point b, const Color& c, float width) {
    dc_->DrawLine({a.x, a.y}, {b.x, b.y}, brush(c), width, gfx_.stroke(true, true));
}

void Canvas::circle(Point centre, float radius, const Color& c) {
    dc_->FillEllipse({{centre.x, centre.y}, radius, radius}, brush(c));
}

void Canvas::ring(Point centre, float radius, const Color& c, float width) {
    dc_->DrawEllipse({{centre.x, centre.y}, radius - width / 2, radius - width / 2}, brush(c), width);
}

void Canvas::path(ID2D1Geometry* g, const Color& c) {
    if (g) dc_->FillGeometry(g, brush(c));
}

void Canvas::path_stroke(ID2D1Geometry* g, const Color& c, float width, bool round_start, bool round_end) {
    if (g) dc_->DrawGeometry(g, brush(c), width, gfx_.stroke(round_start, round_end));
}

void Canvas::shadow(const Rect& r, float radius, float blur, float dy, float opacity) {
    auto* recorder = gfx_.recorder();
    ComPtr<ID2D1CommandList> shape;
    ComPtr<ID2D1Effect> effect;
    if (FAILED(recorder->CreateCommandList(&shape)) || FAILED(dc_->CreateEffect(CLSID_D2D1Shadow, &effect)))
        return;
    recorder->SetTarget(shape.Get());
    recorder->BeginDraw();
    recorder->FillRoundedRectangle(rounded(r, radius), brush({0, 0, 0, 1}));
    const HRESULT drawn = recorder->EndDraw();
    recorder->SetTarget(nullptr);
    if (FAILED(drawn) || FAILED(shape->Close())) return;
    effect->SetInput(0, shape.Get());
    effect->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, blur / 2);
    effect->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0, 0, 0, opacity));
    effect->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_BALANCED);
    dc_->DrawImage(effect.Get(), D2D1_POINT_2F{0, dy});
}

void Canvas::focus_ring(const Rect& r, float radius, float opacity) {
    stroke(r.inset(-3), theme_[Tok::focus].alpha(opacity), radius + 3, 2);
}

float Canvas::text(const Rect& r, std::wstring_view s, const TextStyle& style, const Color& c) {
    if (s.empty() || r.w <= 0) return 0;
    const auto& shaped = text_.shape(s, style, r.w);
    if (!shaped.layout) return 0;
    // The line box has more room above the capitals than below the baseline, which makes text in a control
    // look low; lift it by a fraction of a pixel per size and let the baseline land on a whole pixel.
    const float lift = text_.line_height(style.type) * 0.03f;
    const float top = snap(r.y + (r.h - shaped.height) / 2 - lift + shaped.baseline) - shaped.baseline;
    dc_->DrawTextLayout({style.align == Align::start ? snap(r.x) : r.x, top}, shaped.layout.Get(), brush(c),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT |
                            (style.clip ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE));
    return shaped.width;
}

float Canvas::text_top(const Rect& r, std::wstring_view s, const TextStyle& style, const Color& c) {
    if (s.empty() || r.w <= 0) return 0;
    const auto& shaped = text_.shape(s, style, r.w);
    if (!shaped.layout) return 0;
    const float top = snap(r.y + shaped.baseline) - shaped.baseline;
    dc_->DrawTextLayout({style.align == Align::start ? snap(r.x) : r.x, top}, shaped.layout.Get(), brush(c),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    return shaped.width;
}

void Canvas::icon(const Rect& r, Icon icon, const Color& c, float size) {
    const auto glyph = text_.icon(icon);
    if (!glyph.face) return;
    const float advance = size;
    const DWRITE_GLYPH_RUN run{glyph.face, size, 1, &glyph.index, &advance, nullptr, FALSE, 0};
    const float x = snap(r.x + (r.w - size) / 2), y = snap(r.y + (r.h - size) / 2);
    dc_->DrawGlyphRun({x, y + size * glyph.ascent}, &run, brush(c), DWRITE_MEASURING_MODE_NATURAL);
}

Canvas::Scope::~Scope() {
    switch (what_) {
        case What::none:
            break;
        case What::clip:
            canvas_->dc_->PopAxisAlignedClip();
            break;
        case What::layer:
            canvas_->dc_->PopLayer();
            break;
        case What::transform:
            canvas_->dc_->SetTransform(saved_);
            break;
    }
}

Canvas::Scope Canvas::clip(const Rect& r) {
    dc_->PushAxisAlignedClip(d2d(snap(r)), D2D1_ANTIALIAS_MODE_ALIASED);
    return {this, Scope::What::clip};
}

Canvas::Scope Canvas::layer(float opacity, const Rect& bounds) {
    if (opacity >= 0.999f) return {this, Scope::What::none};
    auto params = D2D1::LayerParameters1(d2d(bounds));
    params.opacity = std::max(0.f, opacity);
    params.maskAntialiasMode = D2D1_ANTIALIAS_MODE_ALIASED;
    dc_->PushLayer(params, nullptr);
    return {this, Scope::What::layer};
}

Canvas::Scope Canvas::transform(const D2D1_MATRIX_3X2_F& m) {
    Scope scope(this, Scope::What::transform);
    dc_->GetTransform(&scope.saved_);
    dc_->SetTransform(D2D1::Matrix3x2F::ReinterpretBaseType(&m)[0] *
                      D2D1::Matrix3x2F::ReinterpretBaseType(&scope.saved_)[0]);
    return scope;
}

}  // namespace furl::app
