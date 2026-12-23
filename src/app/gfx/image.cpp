#include "app/gfx/image.hpp"

#include <algorithm>
#include <fstream>

namespace furl::app {
namespace {

// Premultiplied to straight alpha, which is what files store.
std::vector<std::uint32_t> straight(const Image& image) {
    auto pixels = image.pixels;
    for (auto& p : pixels) {
        const auto a = p >> 24;
        if (a == 0 || a == 255) continue;
        const auto channel = [&](unsigned shift) {
            return std::min(255u, ((p >> shift & 255) * 255 + a / 2) / a) << shift;
        };
        p = a << 24 | channel(16) | channel(8) | channel(0);
    }
    return pixels;
}

HRESULT encode(const Image& image, IStream* stream) {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr =
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return hr;
    if (FAILED(hr = encoder->Initialize(stream, WICBitmapEncoderNoCache))) return hr;
    if (FAILED(hr = encoder->CreateNewFrame(&frame, nullptr))) return hr;
    if (FAILED(hr = frame->Initialize(nullptr))) return hr;
    if (FAILED(hr = frame->SetSize(image.width, image.height))) return hr;
    auto format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(hr = frame->SetPixelFormat(&format))) return hr;
    auto pixels = straight(image);
    hr = frame->WritePixels(image.height, image.width * 4, static_cast<UINT>(pixels.size() * 4),
                            reinterpret_cast<BYTE*>(pixels.data()));
    if (FAILED(hr)) return hr;
    if (FAILED(hr = frame->Commit())) return hr;
    return encoder->Commit();
}

template <class T>
void put(std::vector<std::byte>& out, T value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// A device-independent bitmap as icons store it: bottom row first, double height, then an AND mask.
std::vector<std::byte> icon_bitmap(const Image& image) {
    std::vector<std::byte> out;
    BITMAPINFOHEADER header{};
    header.biSize = sizeof header;
    header.biWidth = static_cast<LONG>(image.width);
    header.biHeight = static_cast<LONG>(image.height) * 2;
    header.biPlanes = 1;
    header.biBitCount = 32;
    put(out, header);
    const auto pixels = straight(image);
    for (UINT y = image.height; y-- > 0;) {
        const auto row =
            std::as_bytes(std::span(pixels).subspan(static_cast<std::size_t>(y) * image.width, image.width));
        out.insert(out.end(), row.begin(), row.end());
    }
    const std::size_t stride = (image.width + 31) / 32 * 4;
    for (UINT y = image.height; y-- > 0;) {
        std::vector<std::byte> mask(stride);
        for (UINT x = 0; x < image.width; ++x) {
            const bool clear = pixels[static_cast<std::size_t>(y) * image.width + x] >> 24 == 0;
            if (clear) mask[x / 8] |= static_cast<std::byte>(0x80 >> (x % 8));
        }
        out.insert(out.end(), mask.begin(), mask.end());
    }
    return out;
}

HRESULT write_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return file ? S_OK : E_FAIL;
}

}  // namespace

HRESULT encode_png(const Image& image, std::vector<std::byte>& out) {
    ComPtr<IStream> stream;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = encode(image, stream.Get()))) return hr;
    STATSTG stat{};
    if (FAILED(hr = stream->Stat(&stat, STATFLAG_NONAME))) return hr;
    out.resize(static_cast<std::size_t>(stat.cbSize.QuadPart));
    if (FAILED(hr = stream->Seek({}, STREAM_SEEK_SET, nullptr))) return hr;
    ULONG read = 0;
    return stream->Read(out.data(), static_cast<ULONG>(out.size()), &read);
}

HRESULT save_png(const Image& image, const std::filesystem::path& path) {
    std::vector<std::byte> bytes;
    if (const HRESULT hr = encode_png(image, bytes); FAILED(hr)) return hr;
    return write_file(path, bytes);
}

HRESULT save_ico(std::span<const Image> sizes, const std::filesystem::path& path) {
    std::vector<std::vector<std::byte>> payloads;
    for (const auto& image : sizes) {
        if (image.width >= 256) {
            std::vector<std::byte> png;
            if (const HRESULT hr = encode_png(image, png); FAILED(hr)) return hr;
            payloads.push_back(std::move(png));
        } else {
            payloads.push_back(icon_bitmap(image));
        }
    }
    std::vector<std::byte> out;
    put(out, std::uint16_t{0}), put(out, std::uint16_t{1}),
        put(out, static_cast<std::uint16_t>(sizes.size()));
    auto offset = static_cast<std::uint32_t>(6 + 16 * sizes.size());
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        put(out, static_cast<std::uint8_t>(sizes[i].width & 255)),
            put(out, static_cast<std::uint8_t>(sizes[i].height & 255));
        put(out, std::uint8_t{0}), put(out, std::uint8_t{0});
        put(out, std::uint16_t{1}), put(out, std::uint16_t{32});
        put(out, static_cast<std::uint32_t>(payloads[i].size())), put(out, offset);
        offset += static_cast<std::uint32_t>(payloads[i].size());
    }
    for (const auto& p : payloads) out.insert(out.end(), p.begin(), p.end());
    return write_file(path, out);
}

}  // namespace furl::app
