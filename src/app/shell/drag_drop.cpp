#include "app/shell/drag_drop.hpp"

#include <array>
#include <cstring>
#include <thread>

namespace furl::app {
namespace fs = std::filesystem;
namespace {

constexpr FORMATETC kFiles{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};

CLIPFORMAT preferred_effect() {
    static const auto format = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
    return format;
}

HGLOBAL make_file_list(const std::vector<fs::path>& paths) {
    std::wstring list;
    for (const auto& p : paths) list += p.wstring(), list += L'\0';
    list += L'\0';
    const auto bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!memory) return nullptr;
    auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
    files->pFiles = sizeof(DROPFILES);
    files->fWide = TRUE;
    std::memcpy(files + 1, list.data(), list.size() * sizeof(wchar_t));
    GlobalUnlock(memory);
    return memory;
}

class DropSource final : public IDropSource {
  public:
    explicit DropSource(DragData* data) : data_(data) {}
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (id != IID_IUnknown && id != IID_IDropSource) return *out = nullptr, E_NOINTERFACE;
        *out = static_cast<IDropSource*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --references_;
        if (!left) delete this;
        return left;
    }
    STDMETHODIMP QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape || keys & MK_RBUTTON) return DRAGDROP_S_CANCEL;
        if (keys & MK_LBUTTON) return S_OK;
        data_->released();
        return DRAGDROP_S_DROP;
    }
    STDMETHODIMP GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

  private:
    ~DropSource() = default;
    std::atomic<ULONG> references_{1};
    ComPtr<DragData> data_;
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// In
// ---------------------------------------------------------------------------------------------

std::vector<fs::path> dropped_files(IDataObject* data) {
    std::vector<fs::path> out;
    FORMATETC format = kFiles;
    STGMEDIUM medium{};
    if (!data || FAILED(data->GetData(&format, &medium))) return out;
    if (const auto drop = static_cast<HDROP>(medium.hGlobal)) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            std::wstring name(DragQueryFileW(drop, i, nullptr, 0) + 1, 0);
            name.resize(DragQueryFileW(drop, i, name.data(), static_cast<UINT>(name.size())));
            if (!name.empty()) out.emplace_back(std::move(name));
        }
    }
    ReleaseStgMedium(&medium);
    return out;
}

DropTarget::DropTarget(HWND window, Calls calls) : window_(window), calls_(std::move(calls)) {
    CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper_));
}

STDMETHODIMP DropTarget::QueryInterface(REFIID id, void** out) {
    if (id != IID_IUnknown && id != IID_IDropTarget) return *out = nullptr, E_NOINTERFACE;
    *out = static_cast<IDropTarget*>(this);
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) DropTarget::Release() {
    const auto left = --references_;
    if (!left) delete this;
    return left;
}

STDMETHODIMP DropTarget::DragEnter(IDataObject* data, DWORD, POINTL at, DWORD* effect) {
    try {
        auto files = dropped_files(data);
        wanted_ = !files.empty() && calls_.enter(std::move(files));
    } catch (...) {
        wanted_ = false;
    }
    *effect = wanted_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    POINT p{at.x, at.y};
    if (helper_) helper_->DragEnter(window_, data, &p, *effect);
    return S_OK;
}

STDMETHODIMP DropTarget::DragOver(DWORD, POINTL at, DWORD* effect) {
    *effect = wanted_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    POINT p{at.x, at.y};
    if (helper_) helper_->DragOver(&p, *effect);
    try {
        if (wanted_ && calls_.over) calls_.over(p);
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP DropTarget::DragLeave() {
    if (helper_) helper_->DragLeave();
    wanted_ = false;
    try {
        calls_.leave();
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP DropTarget::Drop(IDataObject* data, DWORD, POINTL at, DWORD* effect) {
    *effect = wanted_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    POINT p{at.x, at.y};
    if (helper_) helper_->Drop(data, &p, *effect);
    try {
        if (wanted_) {
            calls_.drop(dropped_files(data));
        } else {
            calls_.leave();
        }
    } catch (...) {
    }
    wanted_ = false;
    return S_OK;
}

// ---------------------------------------------------------------------------------------------
// Out
// ---------------------------------------------------------------------------------------------

DragData::~DragData() {
    for (auto& e : extras_) ReleaseStgMedium(&e.medium);
}

STDMETHODIMP DragData::QueryInterface(REFIID id, void** out) {
    if (id == IID_IUnknown || id == IID_IDataObject) {
        *out = static_cast<IDataObject*>(this);
    } else if (id == __uuidof(IDataObjectAsyncCapability)) {
        *out = static_cast<IDataObjectAsyncCapability*>(this);
    } else {
        return *out = nullptr, E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) DragData::Release() {
    const auto left = --references_;
    if (!left) delete this;
    return left;
}

STDMETHODIMP DragData::GetData(FORMATETC* format, STGMEDIUM* medium) {
    *medium = {};
    if (format->cfFormat == CF_HDROP && format->tymed & TYMED_HGLOBAL) {
        try {
            std::vector<fs::path> paths;
            if (released_ && !tried_) {
                tried_ = true;
                folder_ = drag_.extract();
                drag_.extract = {};  // lets go of the archive, however long the target keeps this object
            }
            if (released_ && !folder_) return E_ABORT;
            // Some targets look at the names while the drag is still going on; the files come later.
            const auto folder = folder_ ? *folder_ : fs::temp_directory_path() / L"Furl" / L"dragging";
            for (const auto& name : drag_.names) {
                auto path = (folder / name).make_preferred();
                std::error_code ignored;
                if (folder_ && !fs::exists(path, ignored)) continue;  // damaged; the app has said so
                paths.push_back(std::move(path));
            }
            if (paths.empty()) return E_ABORT;
            medium->tymed = TYMED_HGLOBAL;
            medium->hGlobal = make_file_list(paths);
            return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }
    if (format->cfFormat == preferred_effect() && format->tymed & TYMED_HGLOBAL) {
        const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (!memory) return E_OUTOFMEMORY;
        *static_cast<DWORD*>(GlobalLock(memory)) = DROPEFFECT_COPY;
        GlobalUnlock(memory);
        medium->tymed = TYMED_HGLOBAL, medium->hGlobal = memory;
        return S_OK;
    }
    for (const auto& e : extras_) {
        if (e.format.cfFormat != format->cfFormat || !(e.format.tymed & format->tymed)) continue;
        if (e.medium.tymed == TYMED_HGLOBAL) {
            medium->tymed = TYMED_HGLOBAL;
            medium->hGlobal = OleDuplicateData(e.medium.hGlobal, format->cfFormat, 0);
            return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
        }
        if (e.medium.tymed == TYMED_ISTREAM && e.medium.pstm) {
            *medium = e.medium;
            medium->pUnkForRelease = nullptr;
            medium->pstm->AddRef();
            return S_OK;
        }
    }
    return DV_E_FORMATETC;
}

STDMETHODIMP DragData::EndOperation(HRESULT, IBindCtx*, DWORD) {
    busy_ = false;
    // The target has its copies now. (Without this call nobody says when they are done; such leftovers are
    // cleared by a later run.)
    if (folder_) {
        std::thread([folder = *folder_] {
            std::error_code ignored;
            fs::remove_all(folder, ignored);
        }).detach();
    }
    return S_OK;
}

STDMETHODIMP DragData::QueryGetData(FORMATETC* format) {
    if ((format->cfFormat == CF_HDROP || format->cfFormat == preferred_effect()) &&
        format->tymed & TYMED_HGLOBAL)
        return S_OK;
    for (const auto& e : extras_)
        if (e.format.cfFormat == format->cfFormat && e.format.tymed & format->tymed) return S_OK;
    return DV_E_FORMATETC;
}

STDMETHODIMP DragData::GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) {
    out->ptd = nullptr;
    return E_NOTIMPL;
}

STDMETHODIMP DragData::SetData(FORMATETC* format, STGMEDIUM* medium, BOOL release) {
    if (!release) return E_NOTIMPL;  // the shell always hands its media over
    try {
        for (auto& e : extras_) {
            if (e.format.cfFormat != format->cfFormat) continue;
            ReleaseStgMedium(&e.medium);
            e = {*format, *medium};
            return S_OK;
        }
        extras_.push_back({*format, *medium});
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

STDMETHODIMP DragData::EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) {
    *out = nullptr;
    if (direction != DATADIR_GET) return E_NOTIMPL;
    FORMATETC effect = kFiles;
    effect.cfFormat = preferred_effect();
    const std::array formats = {kFiles, effect};
    return SHCreateStdEnumFmtEtc(static_cast<UINT>(formats.size()), formats.data(), out);
}

void run_drag(HWND window, DragOut drag, const Image& picture, POINT hot_spot) {
    ComPtr<DragData> data;
    data.Attach(new DragData(std::move(drag)));
    ComPtr<IDropSource> source;
    source.Attach(new DropSource(data.Get()));

    ComPtr<IDragSourceHelper> helper;
    if (!picture.pixels.empty() && SUCCEEDED(CoCreateInstance(CLSID_DragDropHelper, nullptr,
                                                              CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper)))) {
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER),
                          static_cast<LONG>(picture.width),
                          -static_cast<LONG>(picture.height),
                          1,
                          32,
                          BI_RGB,
                          0,
                          0,
                          0,
                          0,
                          0};
        void* bits = nullptr;
        if (const HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0)) {
            std::memcpy(bits, picture.pixels.data(), picture.pixels.size() * 4);
            SHDRAGIMAGE image{{static_cast<LONG>(picture.width), static_cast<LONG>(picture.height)},
                              hot_spot,
                              bitmap,
                              CLR_NONE};
            // On success the helper owns the bitmap.
            if (FAILED(helper->InitializeFromBitmap(&image, data.Get()))) DeleteObject(bitmap);
        }
    }
    DWORD effect = 0;
    (void)window;
    DoDragDrop(data.Get(), source.Get(), DROPEFFECT_COPY, &effect);
}

}  // namespace furl::app
