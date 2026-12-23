// Glyphs from Segoe Fluent Icons. All of these also exist in Segoe MDL2 Assets, the Windows 10 fallback.
#pragma once

#include "app/base/kinds.hpp"

namespace furl::app {

enum class Icon : wchar_t {
    none = 0,
    back = 0xE72B,
    up = 0xE74A,
    settings = 0xE713,
    minimize = 0xE921,
    maximize = 0xE922,
    restore = 0xE923,
    close = 0xE8BB,
    remove = 0xE711,  // thin cross
    add = 0xE710,
    folder = 0xE8B7,
    folder_fill = 0xE8D5,
    folder_open = 0xE838,
    folder_add = 0xE8F4,
    page = 0xE7C3,
    document = 0xE8A5,
    code = 0xE943,
    program = 0xE756,
    picture = 0xE91B,
    media = 0xE8D6,
    video = 0xE714,
    archive = 0xF012,
    del = 0xE74D,
    test = 0xE73E,  // check mark
    info = 0xE946,
    extract = 0xE896,  // arrow down to a line
    open_file = 0xE8E5,
    search = 0xE721,
    clear = 0xE894,
    chevron_down = 0xE70D,
    chevron_up = 0xE70E,
    chevron_right = 0xE76C,
    sort_up = 0xE70E,
    sort_down = 0xE70D,
    check = 0xE73E,
    eye = 0xE7B3,
    eye_off = 0xED1A,
    lock = 0xE72E,
    warning = 0xE7BA,
    error = 0xEA39,
    success = 0xE930,
    refresh = 0xE72C,
    copy = 0xE8C8,
    cut = 0xE8C6,
    paste = 0xE77F,
    undo = 0xE7A7,
    more = 0xE712,
    speed = 0xEC4A,
    history = 0xE81C,
};

[[nodiscard]] constexpr Icon icon_of(Kind kind) {
    switch (kind) {
        case Kind::text:
            return Icon::document;
        case Kind::code:
            return Icon::code;
        case Kind::program:
            return Icon::program;
        case Kind::picture:
            return Icon::picture;
        case Kind::media:
            return Icon::media;
        case Kind::other:
            break;
    }
    return Icon::page;
}

}  // namespace furl::app
