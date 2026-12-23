// Direct3D 11 + Direct2D device, and the two things we draw to: a window (through DirectComposition, so Mica
// can show behind transparent pixels) and an offscreen bitmap.
#pragma once

#include <cstdint>
#include <vector>

#include "app/base/geom.hpp"
#include "app/base/win.hpp"

namespace furl::app {

class Gfx {
  public:
    explicit Gfx(bool software = false) : software_(software) {}

    // Creates whatever is missing. Cheap when the device is alive; call it at the start of every frame.
    HRESULT ensure();
    // Forgets the device after it was lost. The next ensure() builds a new one with a new generation.
    void drop();

    [[nodiscard]] ID2D1DeviceContext* dc() const { return dc_.Get(); }
    // A second context for recording command lists while the first one is busy drawing.
    [[nodiscard]] ID2D1DeviceContext* recorder() const { return recorder_.Get(); }
    [[nodiscard]] ID2D1Factory1* factory() const { return factory_.Get(); }
    [[nodiscard]] ID3D11Device* d3d() const { return d3d_.Get(); }
    [[nodiscard]] unsigned generation() const { return generation_; }
    [[nodiscard]] bool software() const { return software_; }

    // Resources shared by everything that draws.
    [[nodiscard]] ID2D1SolidColorBrush* brush() const { return brush_.Get(); }
    [[nodiscard]] ID2D1StrokeStyle* stroke(bool round_start, bool round_end) const {
        return strokes_[(round_start ? 1 : 0) | (round_end ? 2 : 0)].Get();
    }

  private:
    bool software_;
    unsigned generation_ = 0;
    ComPtr<ID2D1Factory1> factory_;
    ComPtr<ID3D11Device> d3d_;
    ComPtr<ID2D1Device> device_;
    ComPtr<ID2D1DeviceContext> dc_, recorder_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> strokes_[4];
};

class WindowSurface {
  public:
    WindowSurface() = default;
    WindowSurface(const WindowSurface&) = delete;
    WindowSurface& operator=(const WindowSurface&) = delete;
    ~WindowSurface() { reset(); }

    // Makes the surface match the window size and device. Does nothing when both are unchanged.
    HRESULT prepare(Gfx& gfx, HWND hwnd, UINT width, UINT height);
    // Blocks until the last frame was taken by the compositor, so input is sampled as late as possible.
    void wait() const;
    HRESULT present(Gfx& gfx, UINT interval);  // in monitor refreshes; 0 shows it at once
    void reset();
    [[nodiscard]] ID2D1Bitmap1* target() const { return target_.Get(); }

  private:
    HRESULT bind(Gfx& gfx);

    ComPtr<IDXGISwapChain2> swap_;
    ComPtr<IDCompositionDevice> composition_;
    ComPtr<IDCompositionTarget> composition_target_;
    ComPtr<IDCompositionVisual> visual_;
    ComPtr<ID2D1Bitmap1> target_;
    HANDLE latency_ = nullptr;
    UINT width_ = 0, height_ = 0;
    unsigned generation_ = 0;
};

// Pixels as premultiplied BGRA, top row first.
struct Image {
    UINT width = 0, height = 0;
    std::vector<std::uint32_t> pixels;
};

// Draws with `paint` into an offscreen bitmap and reads the pixels back.
template <class Paint>
HRESULT render_offscreen(Gfx& gfx, UINT width, UINT height, float dpi, Image& out, Paint&& paint);

HRESULT begin_offscreen(Gfx& gfx, UINT width, UINT height, ComPtr<ID2D1Bitmap1>& target);
HRESULT end_offscreen(Gfx& gfx, ID2D1Bitmap1* target, Image& out);

template <class Paint>
HRESULT render_offscreen(Gfx& gfx, UINT width, UINT height, float dpi, Image& out, Paint&& paint) {
    ComPtr<ID2D1Bitmap1> target;
    if (const HRESULT hr = begin_offscreen(gfx, width, height, target); FAILED(hr)) return hr;
    gfx.dc()->SetDpi(dpi, dpi);
    paint();
    return end_offscreen(gfx, target.Get(), out);
}

}  // namespace furl::app
