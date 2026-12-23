// Every Windows header the app uses, in an order that works, without the macros that clash with our names.
#pragma once

#include <windows.h>
#include <windowsx.h>

#include <ole2.h>

#include <d2d1_3.h>
#include <d2d1effects.h>
#include <d3d11_4.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dwrite_3.h>
#include <dxgi1_6.h>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <wincodec.h>
#include <wrl/client.h>

#undef small
#undef near
#undef far

namespace furl::app {

using Microsoft::WRL::ComPtr;

// Runs `fn` when the scope ends.
template <class F>
class Defer {
  public:
    explicit Defer(F fn) : fn_(std::move(fn)) {}
    Defer(const Defer&) = delete;
    Defer& operator=(const Defer&) = delete;
    ~Defer() { fn_(); }

  private:
    F fn_;
};

}  // namespace furl::app
