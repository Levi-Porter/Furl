// The app icon and the document icon, drawn in code at each size.
#pragma once

#include "app/gfx/canvas.hpp"

namespace furl::app {

void draw_app_icon(Canvas& c, float size);       // a coral roll on a deep ink rounded square
void draw_document_icon(Canvas& c, float size);  // a sheet of paper with the roll on it, for .furl files

}  // namespace furl::app
