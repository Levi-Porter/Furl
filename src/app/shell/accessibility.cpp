#include "app/shell/accessibility.hpp"

#include <atomic>
#include <functional>

#include "app/base/json.hpp"
#include "app/ui/controls.hpp"

namespace furl::app {
namespace {

using Key = Accessibility::Key;

CONTROLTYPEID control_type(Role role) {
    switch (role) {
        case Role::button:
            return UIA_ButtonControlTypeId;
        case Role::menu_button:
            return UIA_SplitButtonControlTypeId;
        case Role::toggle:
            return UIA_ButtonControlTypeId;
        case Role::checkbox:
            return UIA_CheckBoxControlTypeId;
        case Role::radio:
            return UIA_RadioButtonControlTypeId;
        case Role::edit:
            return UIA_EditControlTypeId;
        case Role::slider:
            return UIA_SliderControlTypeId;
        case Role::list:
            return UIA_ListControlTypeId;
        case Role::list_item:
            return UIA_ListItemControlTypeId;
        case Role::header:
            return UIA_HeaderItemControlTypeId;
        case Role::link:
            return UIA_HyperlinkControlTypeId;
        case Role::menu:
            return UIA_MenuControlTypeId;
        case Role::menu_item:
            return UIA_MenuItemControlTypeId;
        case Role::dialog:
            return UIA_WindowControlTypeId;
        case Role::progress:
            return UIA_ProgressBarControlTypeId;
        case Role::image:
            return UIA_ImageControlTypeId;
        case Role::text:
            return UIA_TextControlTypeId;
        case Role::title_bar:
            return UIA_TitleBarControlTypeId;
        case Role::none:
        case Role::group:
            break;
    }
    return UIA_GroupControlTypeId;
}

// Widgets without a role are only containers; what is in them moves up.
void flatten(Widget* w, std::vector<Key>& out) {
    if (!w->visible()) return;
    if (w->role() != Role::none) {
        out.push_back({w->id()});
        return;
    }
    for (const auto& child : w->children()) flatten(child.get(), out);
}

BSTR text(const std::wstring& s) {
    return SysAllocStringLen(s.data(), static_cast<UINT>(s.size()));
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// One element, as UI Automation sees it. It holds a key, not a widget: the widget may be gone by the next
// call.
// ---------------------------------------------------------------------------------------------

namespace {

// Lets elements that clients still hold notice that the window is gone.
struct Link {
    Accessibility* owner;
};
std::shared_ptr<Link>& current_link() {
    static std::shared_ptr<Link> link;
    return link;
}

class Element final : public IRawElementProviderSimple,
                      public IRawElementProviderFragment,
                      public IRawElementProviderFragmentRoot,
                      public IInvokeProvider,
                      public IToggleProvider,
                      public IValueProvider,
                      public IRangeValueProvider,
                      public ISelectionProvider,
                      public ISelectionItemProvider {
  public:
    Element(std::shared_ptr<Link> link, Key key) : link_(std::move(link)), key_(key) {}

    // ---- IUnknown
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple)) {
            *out = static_cast<IRawElementProviderSimple*>(this);
        } else if (id == __uuidof(IRawElementProviderFragment)) {
            *out = static_cast<IRawElementProviderFragment*>(this);
        } else if (id == __uuidof(IRawElementProviderFragmentRoot) && root()) {
            *out = static_cast<IRawElementProviderFragmentRoot*>(this);
        } else if (id == __uuidof(IInvokeProvider)) {
            *out = static_cast<IInvokeProvider*>(this);
        } else if (id == __uuidof(IToggleProvider)) {
            *out = static_cast<IToggleProvider*>(this);
        } else if (id == __uuidof(IValueProvider)) {
            *out = static_cast<IValueProvider*>(this);
        } else if (id == __uuidof(IRangeValueProvider)) {
            *out = static_cast<IRangeValueProvider*>(this);
        } else if (id == __uuidof(ISelectionProvider)) {
            *out = static_cast<ISelectionProvider*>(this);
        } else if (id == __uuidof(ISelectionItemProvider)) {
            *out = static_cast<ISelectionItemProvider*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --references_;
        if (!left) delete this;
        return left;
    }

    // ---- IRawElementProviderSimple
    STDMETHODIMP get_ProviderOptions(ProviderOptions* out) override {
        // Calls arrive on the thread that made this object: the UI thread.
        *out = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider |
                                            ProviderOptions_UseComThreading);
        return S_OK;
    }
    STDMETHODIMP GetPatternProvider(PATTERNID pattern, IUnknown** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!root() && supports(pattern)) {
            *out = static_cast<IRawElementProviderSimple*>(this);
            AddRef();
        }
        return S_OK;
    }
    STDMETHODIMP GetPropertyValue(PROPERTYID property, VARIANT* out) override {
        VariantInit(out);
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        try {
            property_value(property, *out);
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    STDMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return root() ? UiaHostProviderFromHwnd(link_->owner->window(), out) : S_OK;
    }

    // ---- IRawElementProviderFragment
    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        try {
            auto& owner = *link_->owner;
            if (direction == NavigateDirection_FirstChild || direction == NavigateDirection_LastChild) {
                const auto children = owner.children(key_);
                if (!children.empty())
                    *out = owner
                               .provider(direction == NavigateDirection_FirstChild ? children.front()
                                                                                   : children.back())
                               .Detach();
                return S_OK;
            }
            if (root()) return S_OK;
            const Key parent = owner.parent(key_);
            if (direction == NavigateDirection_Parent) {
                *out = owner.provider(parent).Detach();
                return S_OK;
            }
            const auto siblings = owner.children(parent);
            const auto it = std::ranges::find(siblings, key_);
            if (it == siblings.end()) return S_OK;
            if (direction == NavigateDirection_NextSibling && it + 1 != siblings.end())
                *out = owner.provider(*(it + 1)).Detach();
            if (direction == NavigateDirection_PreviousSibling && it != siblings.begin())
                *out = owner.provider(*(it - 1)).Detach();
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    STDMETHODIMP GetRuntimeId(SAFEARRAY** out) override {
        *out = nullptr;
        if (root()) return S_OK;  // the window supplies its own
        int id[] = {UiaAppendRuntimeId, static_cast<int>(key_.widget),
                    static_cast<int>(key_.item & 0x7FFFFFFF)};
        *out = SafeArrayCreateVector(VT_I4, 0, 3);
        if (!*out) return E_OUTOFMEMORY;
        for (LONG i = 0; i < 3; ++i) SafeArrayPutElement(*out, &i, &id[i]);
        return S_OK;
    }
    STDMETHODIMP get_BoundingRectangle(UiaRect* out) override {
        *out = {};
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = link_->owner->screen_rect(key_);
        return S_OK;
    }
    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** out) override { return *out = nullptr, S_OK; }
    STDMETHODIMP SetFocus() override {
        auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        if (w->focusable()) w->ui()->focus(w, true);
        return S_OK;
    }
    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return link_->owner->provider({})->QueryInterface(IID_PPV_ARGS(out));
    }

    // ---- IRawElementProviderFragmentRoot
    STDMETHODIMP ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        try {
            auto& owner = *link_->owner;
            Key at{};
            for (bool deeper = true; deeper;) {
                deeper = false;
                for (const auto& child : owner.children(at)) {
                    const auto r = owner.screen_rect(child);
                    if (x < r.left || y < r.top || x >= r.left + r.width || y >= r.top + r.height) continue;
                    at = child, deeper = child.item == Accessibility::kWhole;
                    break;
                }
            }
            *out = owner.provider(at).Detach();
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    STDMETHODIMP GetFocus(IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (const Key key = focus_key(*link_->owner->ui()); key.widget)
            *out = link_->owner->provider(key).Detach();
        return S_OK;
    }

    // ---- Patterns
    STDMETHODIMP Invoke() override {
        auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!enabled()) return UIA_E_ELEMENTNOTENABLED;
        // Answer first, act after: what happens may take a while, or open a dialog.
        w->ui()->host().post([link = link_, key = key_] {
            auto* target = link->owner ? link->owner->widget(key.widget) : nullptr;
            if (!target) return;
            if (key.item == Accessibility::kWhole) {
                target->invoke();
            } else {
                target->invoke_item(key.item);
            }
        });
        return S_OK;
    }
    STDMETHODIMP Toggle() override { return Invoke(); }
    STDMETHODIMP get_ToggleState(ToggleState* out) override {
        const auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = w->checked() > 0 ? ToggleState_On : ToggleState_Off;
        return S_OK;
    }
    STDMETHODIMP SetValue(LPCWSTR value) override {
        auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        if (w->role() != Role::edit) return UIA_E_INVALIDOPERATION;
        w->set_value(value ? value : L"");
        return S_OK;
    }
    STDMETHODIMP get_Value(BSTR* out) override {
        const auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = text(w->value());
        return S_OK;
    }
    STDMETHODIMP get_IsReadOnly(BOOL* out) override {
        const auto* w = widget();
        *out = !w || (w->role() != Role::edit && w->role() != Role::slider);
        return S_OK;
    }
    STDMETHODIMP SetValue(double value) override {
        auto* s = dynamic_cast<Slider*>(widget());
        if (!s) return UIA_E_INVALIDOPERATION;
        s->change(static_cast<int>(std::lround(value)));
        return S_OK;
    }
    STDMETHODIMP get_Value(double* out) override {
        return slider(out, [](const Slider& s) { return s.get(); });
    }
    STDMETHODIMP get_Maximum(double* out) override {
        return slider(out, [](const Slider& s) { return s.high(); });
    }
    STDMETHODIMP get_Minimum(double* out) override {
        return slider(out, [](const Slider& s) { return s.low(); });
    }
    STDMETHODIMP get_LargeChange(double* out) override {
        return slider(out, [](const Slider&) { return 4; });
    }
    STDMETHODIMP get_SmallChange(double* out) override {
        return slider(out, [](const Slider&) { return 1; });
    }

    STDMETHODIMP GetSelection(SAFEARRAY** out) override {
        *out = nullptr;
        const auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        try {
            std::vector<ComPtr<IRawElementProviderFragment>> chosen;
            const auto [first, last] = w->items();
            for (auto i = first; i < last; ++i)
                if (w->item(i).selected) chosen.push_back(link_->owner->provider({key_.widget, i}));
            *out = SafeArrayCreateVector(VT_UNKNOWN, 0, static_cast<ULONG>(chosen.size()));
            if (!*out) return E_OUTOFMEMORY;
            for (LONG i = 0; i < static_cast<LONG>(chosen.size()); ++i)
                SafeArrayPutElement(*out, &i, chosen[static_cast<std::size_t>(i)].Get());
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    STDMETHODIMP get_CanSelectMultiple(BOOL* out) override { return *out = FALSE, S_OK; }
    STDMETHODIMP get_IsSelectionRequired(BOOL* out) override { return *out = FALSE, S_OK; }

    STDMETHODIMP Select() override {
        auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        w->select_item(key_.item);
        return S_OK;
    }
    STDMETHODIMP AddToSelection() override { return Select(); }
    STDMETHODIMP RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
    STDMETHODIMP get_IsSelected(BOOL* out) override {
        const auto* w = widget();
        if (!w) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = w->item(key_.item).selected;
        return S_OK;
    }
    STDMETHODIMP get_SelectionContainer(IRawElementProviderSimple** out) override {
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return link_->owner->provider({key_.widget})->QueryInterface(IID_PPV_ARGS(out));
    }

    static Key focus_key(const Ui& ui) {
        const Widget* w = ui.focused();
        if (!w) w = ui.top();
        if (!w) return {};
        const auto item = w->focused_item();
        const auto [first, last] = w->items();
        return {w->id(), item >= first && item < last ? item : Accessibility::kWhole};
    }

  private:
    ~Element() = default;
    [[nodiscard]] bool root() const { return key_.widget == 0; }
    [[nodiscard]] bool item() const { return key_.item != Accessibility::kWhole; }
    [[nodiscard]] Widget* widget() const {
        return link_->owner && key_.widget ? link_->owner->widget(key_.widget) : nullptr;
    }
    [[nodiscard]] bool alive() const {
        if (!link_->owner) return false;
        if (root()) return true;
        const auto* w = widget();
        if (!w) return false;
        const auto [first, last] = w->items();
        return !item() || (key_.item >= first && key_.item < last);
    }
    [[nodiscard]] Role role() const { return item() ? widget()->item(key_.item).role : widget()->role(); }
    [[nodiscard]] bool enabled() const {
        return widget()->enabled() && (!item() || widget()->item(key_.item).enabled);
    }

    [[nodiscard]] bool supports(PATTERNID pattern) const {
        const Role r = role();
        switch (pattern) {
            case UIA_InvokePatternId:
                return r == Role::button || r == Role::menu_button || r == Role::list_item ||
                       r == Role::menu_item || r == Role::link;
            case UIA_TogglePatternId:
                return r == Role::toggle || r == Role::checkbox;
            case UIA_ValuePatternId:
                return r == Role::edit || r == Role::progress || (r == Role::radio && !item());
            case UIA_RangeValuePatternId:
                return r == Role::slider;
            case UIA_SelectionPatternId:
                return !item() && (r == Role::list || r == Role::radio);
            case UIA_SelectionItemPatternId:
                return item() && (r == Role::list_item || r == Role::radio);
            default:
                return false;
        }
    }

    void property_value(PROPERTYID property, VARIANT& out) const {
        const auto set_text = [&](const std::wstring& s) {
            if (!s.empty()) out.vt = VT_BSTR, out.bstrVal = text(s);
        };
        const auto set_bool = [&](bool on) {
            out.vt = VT_BOOL, out.boolVal = on ? VARIANT_TRUE : VARIANT_FALSE;
        };
        const auto set_int = [&](int v) { out.vt = VT_I4, out.lVal = v; };
        if (root()) {
            if (property == UIA_ControlTypePropertyId) set_int(UIA_WindowControlTypeId);
            if (property == UIA_AutomationIdPropertyId) set_text(L"Furl");
            return;
        }
        const auto& w = *widget();
        const auto part = item() ? w.item(key_.item) : Widget::Item{};
        const Role r = role();
        switch (property) {
            // A group of choices is a list of radio buttons.
            case UIA_ControlTypePropertyId:
                set_int(r == Role::radio && !item() ? UIA_ListControlTypeId : control_type(r));
                break;
            case UIA_NamePropertyId:
                set_text(item() ? part.name : w.label());
                break;
            case UIA_AutomationIdPropertyId:
                set_text(item() ? std::to_wstring(key_.item) : from_utf8(w.tag()));
                break;
            case UIA_FrameworkIdPropertyId:
                set_text(L"Furl");
                break;
            case UIA_HelpTextPropertyId:
                set_text(item() ? part.help : w.tooltip());
                break;
            case UIA_FullDescriptionPropertyId:
                if (r == Role::group || r == Role::dialog) set_text(w.value());
                break;
            case UIA_IsEnabledPropertyId:
                set_bool(enabled());
                break;
            case UIA_IsKeyboardFocusablePropertyId:
                set_bool(w.focusable() && w.enabled());
                break;
            case UIA_HasKeyboardFocusPropertyId:
                set_bool(focus_key(*link_->owner->ui()) == key_);
                break;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                set_bool(true);
                break;
            case UIA_IsPasswordPropertyId:
                if (r == Role::edit) set_bool(w.tag() == "password" || w.tag() == "repeat");
                break;
            case UIA_IsDialogPropertyId:
                if (r == Role::dialog) set_bool(true);
                break;
            case UIA_IsOffscreenPropertyId: {
                const auto rect = item() ? part.rect : w.rect();
                set_bool(rect.empty());
                break;
            }
            case UIA_PositionInSetPropertyId:
                if (item() && part.count) set_int(static_cast<int>(part.position));
                break;
            case UIA_SizeOfSetPropertyId:
                if (item() && part.count) set_int(static_cast<int>(part.count));
                break;
            default:
                break;
        }
    }

    template <class F>
    HRESULT slider(double* out, F&& read) const {
        const auto* s = dynamic_cast<const Slider*>(widget());
        if (!s) return UIA_E_INVALIDOPERATION;
        *out = read(*s);
        return S_OK;
    }

    std::atomic<ULONG> references_{1};
    std::shared_ptr<Link> link_;
    Key key_;
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// The tree
// ---------------------------------------------------------------------------------------------

Accessibility::Accessibility(HWND hwnd, Ui& ui) : hwnd_(hwnd), ui_(&ui) {
    current_link() = std::make_shared<Link>(Link{this});
}

Accessibility::~Accessibility() {
    disconnect();
}

void Accessibility::disconnect() {
    if (current_link()) current_link()->owner = nullptr, current_link().reset();
    if (hwnd_)
        UiaReturnRawElementProvider(std::exchange(hwnd_, nullptr), 0, 0,
                                    nullptr);  // drops what clients still hold
}

LRESULT Accessibility::root(WPARAM w, LPARAM l) {
    ComPtr<IRawElementProviderSimple> simple;
    if (FAILED(provider({}).As(&simple))) return 0;
    return UiaReturnRawElementProvider(hwnd_, w, l, simple.Get());
}

ComPtr<IRawElementProviderFragment> Accessibility::provider(const Key& key) {
    ComPtr<IRawElementProviderFragment> out;
    out.Attach(new Element(current_link(), key));
    return out;
}

Widget* Accessibility::widget(unsigned id) const {
    return ui_->by_id(id);
}

std::vector<Key> Accessibility::children(const Key& parent) const {
    std::vector<Key> out;
    ui_->layout_now();
    if (parent.widget == 0) {
        if (auto* overlay = ui_->top()) {
            flatten(overlay, out);
        } else if (ui_->view()) {
            flatten(ui_->view(), out);
        }
        if (ui_->frame()) flatten(ui_->frame(), out);
        return out;
    }
    auto* w = widget(parent.widget);
    if (!w || parent.item != kWhole) return out;
    for (const auto& child : w->children()) flatten(child.get(), out);
    const auto [first, last] = w->items();
    for (auto i = first; i < last; ++i)
        if (w->item(i).role != Role::none) out.push_back({parent.widget, i});
    return out;
}

Key Accessibility::parent(const Key& child) const {
    if (child.item != kWhole) return {child.widget};
    const auto* w = widget(child.widget);
    for (w = w ? w->parent() : nullptr; w; w = w->parent())
        if (w->role() != Role::none) return {w->id()};
    return {};
}

UiaRect Accessibility::screen_rect(const Key& key) const {
    const float s = ui_->scale();
    Rect r{0, 0, ui_->size().w, ui_->size().h};
    if (key.widget) {
        const auto* w = widget(key.widget);
        if (!w) return {};
        r = key.item == kWhole ? w->rect() : w->item(key.item).rect;
    }
    POINT origin{};
    ClientToScreen(hwnd_, &origin);
    return {origin.x + static_cast<double>(r.x * s), origin.y + static_cast<double>(r.y * s),
            static_cast<double>(r.w * s), static_cast<double>(r.h * s)};
}

// ---------------------------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------------------------

void Accessibility::focus_moved() {
    if (!hwnd_ || !UiaClientsAreListening()) return;
    const Key key = Element::focus_key(*ui_);
    ComPtr<IRawElementProviderSimple> simple;
    if (key.widget && SUCCEEDED(provider(key).As(&simple)))
        UiaRaiseAutomationEvent(simple.Get(), UIA_AutomationFocusChangedEventId);
}

void Accessibility::view_changed() {
    if (!hwnd_ || !UiaClientsAreListening()) return;
    ComPtr<IRawElementProviderSimple> simple;
    if (SUCCEEDED(provider({}).As(&simple)))
        UiaRaiseStructureChangedEvent(simple.Get(), StructureChangeType_ChildrenInvalidated, nullptr, 0);
}

void Accessibility::announce(const std::wstring& message) {
    if (!hwnd_ || !UiaClientsAreListening()) return;
    ComPtr<IRawElementProviderSimple> simple;
    if (FAILED(provider({}).As(&simple))) return;
    const BSTR words = text(message), activity = SysAllocString(L"Furl");
    UiaRaiseNotificationEvent(simple.Get(), NotificationKind_ActionCompleted,
                              NotificationProcessing_MostRecent, words, activity);
    SysFreeString(words), SysFreeString(activity);
}

}  // namespace furl::app
