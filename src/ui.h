// Halo - main window
#pragma once
#include "common.h"
#include "selfupdate.h"

struct StartOptions {
    bool tray = false;                   // --tray: start hidden in the notification area
    std::wstring restoreState;           // --restore-state <file> (a Hangar live update)
    selfupdate::AfterUpdate after;       // --after-update (Halo's own updater)
};

HWND UiCreate(HINSTANCE inst, const StartOptions& opt);

// What the tray panel (flyout.cpp) reads from and asks of the main window.
#include "mouse.h"
#include "gfx.h"
namespace ui {
const mouse::State& Mouse();
const gfx::Theme& Theme();
std::wstring TimeLeft();            // "About 9 h left", or "" until there's an estimate
int ActiveProfile();                // the profile matching the mouse's settings, or -1
int AutoProfile();                  // the profile switched on for the app in front, or -1
void ApplyProfile(int index);
void Open(int page);                // 0 overview, 1 performance, 2 scroll & dongle, 3 profiles, 4 themes, 5 settings; -1 = as it was
void PollingTest();                 // open Performance and start the polling test
void Quit();
}
