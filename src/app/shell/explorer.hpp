// Furl in Explorer: opening archives and the right-click entries. Per user only (HKCU\Software\Classes), only
// when switched on, and switching off removes exactly the values that were written, nothing else.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace furl::app {

enum class ExplorerPart : unsigned char {
    open_files,   // .furl files open with Furl
    menu,         // right-click entries for packing anything and for .furl files
    open_others,  // "Open with" offers Furl for archives of other kinds; what opens them stays as it is
    menu_others,  // right-click entries for extracting those
};

// One string value; `key` is relative to HKCU\Software\Classes, an empty `name` is the key's default value.
struct RegistryValue {
    std::wstring key, name, data;
    friend bool operator==(const RegistryValue&, const RegistryValue&) = default;
};

// Exactly what was put into the registry: the values, and the keys that did not exist before.
struct ExplorerRecord {
    std::vector<RegistryValue> values;
    std::vector<std::wstring> keys;  // outermost first
    [[nodiscard]] bool empty() const { return values.empty(); }
    friend bool operator==(const ExplorerRecord&, const ExplorerRecord&) = default;
};

// What the switches in the settings have written.
struct ExplorerState {
    ExplorerRecord open, menu;
    ExplorerRecord open_others, menu_others;  // what the third switch adds to each of the first two
    bool others = false;  // the third switch itself, which keeps its position while the first two are off
};

// The registry as these functions need it, so that tests can use a pretend one.
class RegistryStore {
  public:
    virtual ~RegistryStore() = default;
    [[nodiscard]] virtual bool exists(const std::wstring& key) const = 0;
    [[nodiscard]] virtual std::optional<std::wstring> read(const std::wstring& key,
                                                           const std::wstring& name) const = 0;
    virtual bool write(const RegistryValue& value) = 0;
    virtual void erase(const std::wstring& key, const std::wstring& name) = 0;
    virtual void prune(const std::wstring& key) = 0;  // deletes the key if nothing is left in it
};
[[nodiscard]] std::unique_ptr<RegistryStore> user_classes();  // the real one

// What each part writes for a program at `exe`.
[[nodiscard]] std::vector<RegistryValue> explorer_values(ExplorerPart part, const std::wstring& exe);

// Writes the values and returns the record for the settings file. All or nothing: empty when Windows refused.
[[nodiscard]] ExplorerRecord explorer_add(RegistryStore& store, const std::vector<RegistryValue>& values);
// Takes out recorded values that are still as we left them, then the keys we made, if nothing else is in
// them.
void explorer_remove(RegistryStore& store, const ExplorerRecord& record);
[[nodiscard]] bool explorer_intact(const RegistryStore& store, const ExplorerRecord& record);

// How the three switches are set.
struct ExplorerWish {
    bool open = false, menu = false, others = false;
};
// Brings the registry from what `state` says to what is wished. False when Windows refused a part of it; that
// part is off then.
bool explorer_apply(RegistryStore& store, const ExplorerWish& wish, const std::wstring& exe,
                    ExplorerState& state);

void explorer_notify();  // tells Explorer to look again

}  // namespace furl::app
