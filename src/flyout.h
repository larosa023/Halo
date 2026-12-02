// Halo - the tray panel: a small themed popup above the tray icon with the battery, quick DPI and
// polling controls, profiles, shortcuts into the window, and Quit. Closes when it loses focus.
#pragma once
#include "common.h"

namespace flyout {

void Toggle();          // tray click: open it, or close it if it's open
void Hide();
bool Visible();
void Refresh();         // the mouse or the theme changed: redraw if it's open
void Destroy();

} // namespace flyout
