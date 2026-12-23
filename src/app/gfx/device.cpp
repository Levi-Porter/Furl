#include "app/gfx/device.hpp"

#include <iterator>

namespace furl::app {
namespace {

constexpr D2D1_PIXEL_FORMAT kPixelFormat{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};

HRESULT create_d3d(bool software, ComPtr<ID3D11Device>& device) {
    static constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                   D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    return D3D11CreateDevice(nullptr, software ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED, levels,
                             static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, nullptr,
                             nullptr);
}

}  // namespace

HRESULT Gfx::ensure() {
    if (dc_) return S_OK;
    HRESULT hr = S_OK;
    if (!factory_) {
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory_));
        if (FAILED(hr)) return hr;
        for (int i = 0; i < 4; ++i) {
            const auto cap = [](bool round) { return round ? D2D1_CAP_STYLE_ROUND : D2D1_CAP_STYLE_FLAT; };
            const auto props = D2D1::StrokeStyleProperties(cap(i & 1), cap(i & 2), D2D1_CAP_STYLE_FLAT,
                                                           D2D1_LINE_JOIN_ROUND);
            hr = factory_->CreateStrokeStyle(props, nullptr, 0, &strokes_[i]);
            if (FAILED(hr)) return hr;
        }
    }
    hr = create_d3d(software_, d3d_);
    // No usable graphics driver (or a remote session without one): WARP draws the same pixels on the CPU.
    if (FAILED(hr) && !software_) hr = create_d3d(true, d3d_);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(hr = d3d_.As(&dxgi))) return hr;
    if (FAILED(hr = factory_->CreateDevice(dxgi.Get(), &device_))) return hr;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(hr = device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return hr;
    if (FAILED(hr = device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &recorder_))) return hr;
    if (FAILED(hr = dc->CreateSolidColorBrush(D2D1::ColorF(0), &brush_))) return hr;
    // ClearType needs an opaque background, which a window with Mica behind it does not have.
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc_ = dc;
    ++generation_;
    return S_OK;
}

void Gfx::drop() {
    if (dc_) dc_->SetTarget(nullptr);
    brush_.Reset();
    recorder_.Reset();
    dc_.Reset();
    device_.Reset();
    d3d_.Reset();
}

// ---------------------------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------------------------

HRESULT WindowSurface::prepare(Gfx& gfx, HWND hwnd, UINT width, UINT height) {
    width = std::max(width, 1u), height = std::max(height, 1u);
    if (generation_ != gfx.generation()) reset();
    if (swap_ && width == width_ && height == height_) return S_OK;

    HRESULT hr = S_OK;
    if (!swap_) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(hr = gfx.d3d()->QueryInterface(IID_PPV_ARGS(&dxgi)))) return hr;
        if (FAILED(hr = dxgi->GetAdapter(&adapter))) return hr;
        if (FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory)))) return hr;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width, desc.Height = height;
        desc.Format = kPixelFormat.format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ComPtr<IDXGISwapChain1> swap;
        if (FAILED(hr = factory->CreateSwapChainForComposition(gfx.d3d(), &desc, nullptr, &swap))) return hr;
        if (FAILED(hr = swap.As(&swap_))) return hr;
        swap_->SetMaximumFrameLatency(1);
        latency_ = swap_->GetFrameLatencyWaitableObject();

        if (FAILED(hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&composition_)))) return hr;
        if (FAILED(hr = composition_->CreateTargetForHwnd(hwnd, TRUE, &composition_target_))) return hr;
        if (FAILED(hr = composition_->CreateVisual(&visual_))) return hr;
        if (FAILED(hr = visual_->SetContent(swap_.Get()))) return hr;
        if (FAILED(hr = composition_target_->SetRoot(visual_.Get()))) return hr;
        if (FAILED(hr = composition_->Commit())) return hr;
        generation_ = gfx.generation();
    } else {
        gfx.dc()->SetTarget(nullptr);
        target_.Reset();
        hr = swap_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN,
                                  DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        if (FAILED(hr)) return hr;
    }
    width_ = width, height_ = height;
    return bind(gfx);
}

HRESULT WindowSurface::bind(Gfx& gfx) {
    ComPtr<IDXGISurface> buffer;
    if (const HRESULT hr = swap_->GetBuffer(0, IID_PPV_ARGS(&buffer)); FAILED(hr)) return hr;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                               kPixelFormat, 96, 96);
    return gfx.dc()->CreateBitmapFromDxgiSurface(buffer.Get(), props, target_.ReleaseAndGetAddressOf());
}

void WindowSurface::wait() const {
    if (latency_) WaitForSingleObjectEx(latency_, 100, FALSE);
}

HRESULT WindowSurface::present(Gfx& gfx, UINT interval) {
    gfx.dc()->SetTarget(nullptr);
    return swap_->Present(interval, 0);
}

void WindowSurface::reset() {
    target_.Reset();
    visual_.Reset();
    composition_target_.Reset();
    composition_.Reset();
    swap_.Reset();
    if (latency_) CloseHandle(latency_), latency_ = nullptr;
    width_ = height_ = 0;
    generation_ = 0;
}

// ---------------------------------------------------------------------------------------------
// Offscreen
// ---------------------------------------------------------------------------------------------

HRESULT begin_offscreen(Gfx& gfx, UINT width, UINT height, ComPtr<ID2D1Bitmap1>& target) {
    if (const HRESULT hr = gfx.ensure(); FAILED(hr)) return hr;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, kPixelFormat, 96, 96);
    const HRESULT hr =
        gfx.dc()->CreateBitmap({width, height}, nullptr, 0, props, target.ReleaseAndGetAddressOf());
    if (FAILED(hr)) return hr;
    gfx.dc()->SetTarget(target.Get());
    gfx.dc()->BeginDraw();
    return S_OK;
}

HRESULT end_offscreen(Gfx& gfx, ID2D1Bitmap1* target, Image& out) {
    HRESULT hr = gfx.dc()->EndDraw();
    gfx.dc()->SetTarget(nullptr);
    if (FAILED(hr)) return hr;
    const auto size = target->GetPixelSize();
    ComPtr<ID2D1Bitmap1> copy;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                               kPixelFormat, 96, 96);
    if (FAILED(hr = gfx.dc()->CreateBitmap(size, nullptr, 0, props, &copy))) return hr;
    if (FAILED(hr = copy->CopyFromBitmap(nullptr, target, nullptr))) return hr;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(hr = copy->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return hr;
    out.width = size.width, out.height = size.height;
    out.pixels.resize(static_cast<std::size_t>(size.width) * size.height);
    for (UINT y = 0; y < size.height; ++y) {
        std::memcpy(out.pixels.data() + static_cast<std::size_t>(y) * size.width,
                    mapped.bits + static_cast<std::size_t>(y) * mapped.pitch,
                    static_cast<std::size_t>(size.width) * 4);
    }
    return copy->Unmap();
}

}  // namespace furl::app
