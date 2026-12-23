// OLE drag and drop, both ways.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "app/base/win.hpp"
#include "app/gfx/device.hpp"
#include "app/ui/host.hpp"

namespace furl::app {

// Files dragged from elsewhere onto the window.
class DropTarget final : public IDropTarget {
  public:
    struct Calls {
        std::function<bool(std::vector<std::filesystem::path>)>
            enter;                        // returns whether they may be dropped here
        std::function<void(POINT)> over;  // screen pixels; often
        std::function<void()> leave;
        std::function<void(std::vector<std::filesystem::path>)> drop;
    };
    DropTarget(HWND window, Calls calls);

    STDMETHODIMP QueryInterface(REFIID id, void** out) override;
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override;
    STDMETHODIMP DragEnter(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override;
    STDMETHODIMP DragOver(DWORD keys, POINTL at, DWORD* effect) override;
    STDMETHODIMP DragLeave() override;
    STDMETHODIMP Drop(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override;

  private:
    ~DropTarget() = default;
    std::atomic<ULONG> references_{1};
    HWND window_;
    Calls calls_;
    ComPtr<IDropTargetHelper> helper_;
    bool wanted_ = false;
};

[[nodiscard]] std::vector<std::filesystem::path> dropped_files(IDataObject* data);

// Archive entries on their way to Explorer. Until the button is released only their names exist; the files
// are extracted when the target asks for them after the drop, from a background thread of its own if it can.
class DragData final : public IDataObject, public IDataObjectAsyncCapability {
  public:
    explicit DragData(DragOut drag) : drag_(std::move(drag)) {}
    void released() { released_ = true; }  // the button came up over a target

    STDMETHODIMP QueryInterface(REFIID id, void** out) override;
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override;

    STDMETHODIMP GetData(FORMATETC* format, STGMEDIUM* medium) override;
    STDMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return DATA_E_FORMATETC; }
    STDMETHODIMP QueryGetData(FORMATETC* format) override;
    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override;
    STDMETHODIMP SetData(FORMATETC* format, STGMEDIUM* medium, BOOL release) override;
    STDMETHODIMP EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override;
    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    STDMETHODIMP SetAsyncMode(BOOL on) override { return async_ = on != FALSE, S_OK; }
    STDMETHODIMP GetAsyncMode(BOOL* on) override { return *on = async_, S_OK; }
    STDMETHODIMP StartOperation(IBindCtx*) override { return busy_ = true, S_OK; }
    STDMETHODIMP InOperation(BOOL* busy) override { return *busy = busy_, S_OK; }
    STDMETHODIMP EndOperation(HRESULT, IBindCtx*, DWORD) override;

  private:
    ~DragData();
    struct Extra {
        FORMATETC format;
        STGMEDIUM medium;
    };
    std::atomic<ULONG> references_{1};
    DragOut drag_;
    std::optional<std::filesystem::path> folder_;
    std::vector<Extra> extras_;  // whatever the shell attaches: drag image, drop description...
    bool released_ = false, tried_ = false, async_ = true, busy_ = false;
};

// Runs the drag loop. Returns when the button is up again.
void run_drag(HWND window, DragOut drag, const Image& picture, POINT hot_spot);

}  // namespace furl::app
