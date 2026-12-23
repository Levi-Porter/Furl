// UI Automation: tells screen readers and test tools what is on screen, and lets them press it.
#pragma once

#include <map>

#include "app/base/win.hpp"
#include "app/ui/ui.hpp"

namespace furl::app {

class Accessibility {
  public:
    static constexpr std::size_t kWhole = ~std::size_t{0};

    // One element: a widget, or one of its items (a row, a menu entry, a choice).
    struct Key {
        unsigned widget = 0;  // 0 is the window itself
        std::size_t item = kWhole;
        friend auto operator<=>(const Key&, const Key&) = default;
    };

    Accessibility(HWND hwnd, Ui& ui);
    ~Accessibility();
    Accessibility(const Accessibility&) = delete;
    Accessibility& operator=(const Accessibility&) = delete;

    [[nodiscard]] LRESULT root(WPARAM w, LPARAM l);  // the answer to WM_GETOBJECT
    void focus_moved();                              // the focus is somewhere else now
    void view_changed();
    void announce(const std::wstring& text);  // something finished, a message appeared
    void disconnect();                        // the window is going away

    // ---- For the providers
    [[nodiscard]] Ui* ui() const { return ui_; }
    [[nodiscard]] HWND window() const { return hwnd_; }
    [[nodiscard]] Widget* widget(unsigned id) const;  // null when it is gone
    [[nodiscard]] std::vector<Key> children(const Key& parent) const;
    [[nodiscard]] Key parent(const Key& child) const;
    [[nodiscard]] UiaRect screen_rect(const Key& key) const;
    [[nodiscard]] ComPtr<IRawElementProviderFragment> provider(const Key& key);

  private:
    HWND hwnd_;
    Ui* ui_;
};

}  // namespace furl::app
