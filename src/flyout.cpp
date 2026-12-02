// Halo - the tray panel (see flyout.h)
#include "flyout.h"
#include "ui.h"
#include "gfx.h"
#include "config.h"
#include "tray.h"
#include "util.h"
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <map>

using namespace gfx;

namespace flyout {

enum class Hit { None, Close, Refresh, DpiStep, DpiPreset, Poll, Profile, Tile, Quit };
struct Hot { D2D1_RECT_F r; Hit kind; int index; bool enabled; };

static HWND s_wnd = nullptr;
static ID2D1HwndRenderTarget* s_rt = nullptr;
static ID2D1SolidColorBrush* s_br = nullptr;
static Canvas s_c;
static std::vector<Hot> s_hot;
static Hot s_hover{{0, 0, 0, 0}, Hit::None, -1, false}, s_pressed{{0, 0, 0, 0}, Hit::None, -1, false};
static bool s_tracking = false;
static std::map<uint64_t, float> s_hoverAmt;
static float s_open = 0;             // 0 -> 1 as it opens
static float s_scale = 1;
static DWORD s_hiddenAt = 0;
static LARGE_INTEGER s_qpf{}, s_last{};
static float s_dt = 1.0f / 60;
static bool s_more = false;
static const float kW = 340;

static uint64_t Key(Hit k, int i) { return ((uint64_t)(uint32_t)k << 32) | (uint32_t)(i + 1); }
static float HoverAmt(Hit k, int i) { auto it = s_hoverAmt.find(Key(k, i)); return it == s_hoverAmt.end() ? 0.0f : it->second; }
static void Ease(float& v, float t, float speed, float settle = 0.004f) {
    v += (t - v) * (1.0f - std::exp(-speed * s_dt));
    if (std::fabs(t - v) < settle) v = t; else s_more = true;
}
static void AddHot(const D2D1_RECT_F& r, Hit k, int i = -1, bool en = true) { s_hot.push_back({r, k, i, en}); }

static std::wstring Thousands(int v) {
    std::wstring s = std::to_wstring(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, L",");
    return s;
}

static void Arc(float cx, float cy, float r, float frac, D2D1_COLOR_F col, float w) {
    frac = std::clamp(frac, 0.0f, 1.0f);
    if (frac < 0.002f) return;
    float a = frac * 6.2831853f;
    int steps = std::max(8, (int)(a * r / 2.5f));
    ID2D1PathGeometry* g = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&g))) return;
    ID2D1GeometrySink* k = nullptr;
    if (SUCCEEDED(g->Open(&k))) {
        k->BeginFigure(D2D1::Point2F(cx, cy - r), D2D1_FIGURE_BEGIN_HOLLOW);
        for (int i = 1; i <= steps; ++i) { float t = a * i / steps; k->AddLine(D2D1::Point2F(cx + r * std::sin(t), cy - r * std::cos(t))); }
        k->EndFigure(D2D1_FIGURE_END_OPEN);
        k->Close();
        k->Release();
        ID2D1StrokeStyle* st = nullptr;
        d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &st);
        s_br->SetColor(col);
        s_rt->DrawGeometry(g, s_br, w, st);
        if (st) st->Release();
    }
    g->Release();
}

// ---------------------------------------------------------------- drawing
static float Draw(bool measureOnly);

static void Discard() { SafeRelease(s_br); SafeRelease(s_rt); }

static bool EnsureTarget() {
    if (s_rt) return true;
    RECT rc;
    GetClientRect(s_wnd, &rc);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    float dpi = (float)GetDpiForWindow(s_wnd);
    props.dpiX = props.dpiY = dpi;
    if (FAILED(d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(s_wnd, D2D1::SizeU(std::max<LONG>(1, rc.right), std::max<LONG>(1, rc.bottom)),
                                           D2D1_PRESENT_OPTIONS_IMMEDIATELY), &s_rt))) return false;
    s_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    s_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &s_br);
    return true;
}

static void Button(const D2D1_RECT_F& r, wchar_t glyph, Hit k, int i, bool enabled, bool round, D2D1_COLOR_F bg, D2D1_COLOR_F hoverBg, D2D1_COLOR_F fg, float glyphSize = 13) {
    const Theme& t = ui::Theme();
    float h = enabled ? HoverAmt(k, i) : 0;
    float rad = round ? (r.bottom - r.top) / 2 : 8;
    s_c.FillRound(r, rad, Mix(bg, hoverBg, h));
    s_c.Glyph(glyph, Format(glyphSize, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false, true), r, enabled ? fg : t.faint);
    AddHot(r, k, i, enabled);
}

// Lays out and draws the panel; returns its height. With measureOnly, nothing is drawn.
static float Draw(bool measureOnly) {
    const Theme& t = ui::Theme();
    const mouse::State& ms = ui::Mouse();
    bool connected = ms.conn == mouse::State::Connected;
    bool live = connected && ms.t.linkState != 0;
    float pad = 16, x0 = pad, x1 = kW - pad, y = 0;
    if (!measureOnly) {
        s_hot.clear();
        s_rt->Clear(t.bg);
        // a soft accent glow at the top, like the rest of the suite's panels
        ID2D1GradientStopCollection* stops = nullptr;
        D2D1_GRADIENT_STOP gs[2] = {{0, Alpha(t.accent, t.dark ? 0.16f : 0.10f)}, {1, Alpha(t.accent, 0)}};
        s_rt->CreateGradientStopCollection(gs, 2, &stops);
        ID2D1RadialGradientBrush* rg = nullptr;
        if (stops) s_rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(60, 40), D2D1::Point2F(0, 0), 260, 200), stops, &rg);
        if (rg) { s_rt->FillRectangle(D2D1::RectF(0, 0, kW, 260), rg); rg->Release(); }
        if (stops) stops->Release();
        float e = 1 - (1 - s_open) * (1 - s_open) * (1 - s_open);
        s_rt->SetTransform(D2D1::Matrix3x2F::Translation(0, (1 - e) * 10));
    }
    auto draw = [&](auto fn) { if (!measureOnly) fn(); };

    // header: logo, name, status, close
    y = 14;
    draw([&] {
        D2D1_RECT_F logo = D2D1::RectF(x0, y + 2, x0 + 26, y + 28);
        s_c.FillRound(logo, 7, t.accent);
        s_br->SetColor(t.onAccent);
        s_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + 13, y + 15), 7.5f, 7.5f), s_br, 2.6f);
        s_c.Circle(x0 + 13, y + 15, 2.1f, t.onAccent);
        s_c.Text(L"Halo", Format(17, DWRITE_FONT_WEIGHT_BOLD), D2D1::RectF(x0 + 34, y, x0 + 120, y + 30), t.text);
        std::wstring st;
        D2D1_COLOR_F sc;
        if (!connected) { st = ms.wiredOnly ? L"On cable" : L"No dongle"; sc = t.faint; }
        else if (ms.t.linkState == 0) { st = L"Asleep"; sc = t.warn; }
        else if (ms.t.charging == 1) { st = L"Charging"; sc = t.good; }
        else { st = L"Connected"; sc = t.good; }
        auto* pf = Format(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        float pw = MeasureWidth(st, pf) + 30;
        D2D1_RECT_F pill = D2D1::RectF(x1 - 38 - pw, y + 4, x1 - 38, y + 26);
        s_c.FillRound(pill, 11, Alpha(sc, t.dark ? 0.14f : 0.12f));
        s_c.Circle(pill.left + 12, y + 15, 3.2f, sc);
        s_c.Text(st, pf, D2D1::RectF(pill.left + 20, pill.top, pill.right - 6, pill.bottom), Mix(sc, t.text, 0.35f));
        Button(D2D1::RectF(x1 - 30, y, x1, y + 30), icon::Cancel, Hit::Close, -1, true, false, Alpha(t.surface, 0), t.surfaceHover, t.subtext, 10);
    });
    y += 30 + 16;

    // battery hero: ring tile + text
    float heroH = 84;
    draw([&] {
        D2D1_RECT_F art = D2D1::RectF(x0, y, x0 + heroH, y + heroH);
        s_c.FillRound(art, 12, t.surface);
        int pct = connected ? ms.BatteryPercent() : -1;
        bool charging = ms.t.charging == 1;
        D2D1_COLOR_F col = !live ? t.faint : charging ? t.good : pct >= 0 && pct <= 10 ? t.bad : pct >= 0 && pct <= std::max(20, g_cfg.lowBattery) ? t.warn : t.good;
        float cx = (art.left + art.right) / 2, cy = (art.top + art.bottom) / 2, rr = 28;
        s_br->SetColor(Alpha(t.text, 0.10f));
        s_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rr, rr), s_br, 6);
        if (pct >= 0) Arc(cx, cy, rr, pct / 100.0f, col, 6);
        s_c.Glyph(charging ? icon::Bolt : icon::Mouse, Format(15, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false, true),
                  D2D1::RectF(cx - 14, cy - 14, cx + 14, cy + 14), pct >= 0 ? col : t.faint);
        float tx = art.right + 16;
        s_c.Text(L"BATTERY", Format(11.5f, DWRITE_FONT_WEIGHT_BOLD), D2D1::RectF(tx, y + 6, x1 - 40, y + 22), t.accent);
        std::wstring big, sub;
        if (!connected) { big = ms.wiredOnly ? L"On cable" : L"No dongle"; sub = ms.wiredOnly ? L"Plug in the dongle to change settings" : L"Plug in the UltralightX dongle"; }
        else if (ms.t.linkState == 0) { big = pct >= 0 ? std::to_wstring(pct) + L"%" : L"Asleep"; sub = L"Asleep · move the mouse to wake it"; }
        else if (pct < 0) { big = L"Reading…"; sub = L"UltralightX"; }
        else {
            big = std::to_wstring(pct) + L"%";
            std::wstring left = ui::TimeLeft();
            sub = charging ? L"Charging · reads high while charging" : left.empty() ? L"On battery" : left;
        }
        s_c.Text(big, Format(26, DWRITE_FONT_WEIGHT_BOLD), D2D1::RectF(tx, y + 20, x1 - 40, y + 56), t.text);
        s_c.Text(sub, Format(12.5f), D2D1::RectF(tx, y + 56, x1, y + 76), t.subtext);
        Button(D2D1::RectF(x1 - 30, y + 4, x1, y + 34), icon::Refresh, Hit::Refresh, -1, connected, true, Alpha(t.surface, 0), t.surfaceHover, t.subtext, 12);
    });
    y += heroH + 18;

    // DPI: value with - / +, then preset chips
    draw([&] {
        s_c.Text(L"DPI", Format(12, DWRITE_FONT_WEIGHT_SEMI_BOLD), D2D1::RectF(x0, y, x0 + 60, y + 34), t.subtext);
        Button(D2D1::RectF(x1 - 132, y, x1 - 98, y + 34), icon::Remove, Hit::DpiStep, -1, live && ms.t.dpi > ulx::kDpiMin, true, t.surface, t.surfaceHover, t.text, 11);
        s_c.Text(ms.t.dpi > 0 ? Thousands(ms.t.dpi) : L"—", Format(20, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER),
                 D2D1::RectF(x1 - 96, y, x1 - 36, y + 34), live ? t.text : t.faint);
        Button(D2D1::RectF(x1 - 34, y, x1, y + 34), icon::Add, Hit::DpiStep, 1, live && ms.t.dpi < ulx::kDpiMax, true, t.surface, t.surfaceHover, t.text, 11);
    });
    y += 34 + 10;
    {
        size_t n = std::min<size_t>(g_cfg.dpiPresets.size(), 6);
        if (n) {
            draw([&] {
                float gap = 6, w = (x1 - x0 - gap * (n - 1)) / n;
                auto* f = Format(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
                for (size_t k = 0; k < n; ++k) {
                    int v = g_cfg.dpiPresets[k];
                    bool sel = ms.t.dpi == v;
                    D2D1_RECT_F r = D2D1::RectF(x0 + k * (w + gap), y, x0 + k * (w + gap) + w, y + 30);
                    float h = live ? HoverAmt(Hit::DpiPreset, (int)k) : 0;
                    s_c.FillRound(r, 8, sel ? Alpha(t.accent, 0.20f) : Mix(t.surface, t.surfaceHover, h));
                    if (sel) s_c.StrokeRound(r, 8, Alpha(t.accent, 0.7f), 1.3f);
                    std::wstring l = v >= 10000 ? std::to_wstring(v / 1000) + L"K" : Thousands(v);
                    s_c.Text(l, f, r, !live ? t.faint : sel ? t.text : t.subtext);
                    AddHot(r, Hit::DpiPreset, (int)k, live);
                }
            });
            y += 30 + 14;
        }
    }

    // polling rate
    draw([&] {
        s_c.Text(L"POLLING", Format(11, DWRITE_FONT_WEIGHT_SEMI_BOLD), D2D1::RectF(x0, y, x1, y + 16), t.faint);
        float yy = y + 20, gap = 4, w = (x1 - x0 - gap * 4) / 5;
        D2D1_RECT_F track = D2D1::RectF(x0, yy, x1, yy + 30);
        s_c.FillRound(track, 9, t.surface);
        static const wchar_t* names[] = {L"500", L"1K", L"2K", L"4K", L"8K"};
        auto* f = Format(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        for (int k = 0; k < 5; ++k) {
            bool sel = ms.t.pollingHz == ulx::kPollingRates[k];
            D2D1_RECT_F r = D2D1::RectF(x0 + k * (w + gap), yy, x0 + k * (w + gap) + w, yy + 30);
            float h = live ? HoverAmt(Hit::Poll, k) : 0;
            if (sel) s_c.FillRound(D2D1::RectF(r.left + 2, r.top + 2, r.right - 2, r.bottom - 2), 7, live ? t.accent : Alpha(t.accent, 0.35f));
            else if (h > 0.01f) s_c.FillRound(D2D1::RectF(r.left + 2, r.top + 2, r.right - 2, r.bottom - 2), 7, Alpha(t.surfaceHover, h));
            s_c.Text(names[k], f, r, sel ? t.onAccent : live ? t.subtext : t.faint);
            AddHot(r, Hit::Poll, k, live);
        }
    });
    y += 20 + 30 + 14;

    // profiles
    if (!g_cfg.profiles.empty()) {
        draw([&] {
            int act = ui::ActiveProfile(), autoP = ui::AutoProfile();
            s_c.Text(autoP >= 0 ? L"PROFILES · AUTO-SWITCHED" : L"PROFILES", Format(11, DWRITE_FONT_WEIGHT_SEMI_BOLD), D2D1::RectF(x0, y, x1, y + 16), t.faint);
            float yy = y + 20, cx = x0;
            auto* f = Format(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            for (size_t k = 0; k < g_cfg.profiles.size() && k < 8; ++k) {
                const std::wstring& nm = g_cfg.profiles[k].name;
                float w = std::min(150.0f, MeasureWidth(nm, f) + 26);
                if (cx + w > x1) break;
                bool sel = (int)k == act;
                D2D1_RECT_F r = D2D1::RectF(cx, yy, cx + w, yy + 30);
                float h = live ? HoverAmt(Hit::Profile, (int)k) : 0;
                s_c.FillRound(r, 15, sel ? Alpha(t.accent, 0.20f) : Mix(t.surface, t.surfaceHover, h));
                if (sel) s_c.StrokeRound(r, 15, Alpha(t.accent, 0.7f), 1.3f);
                s_c.Text(nm, Format(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER), D2D1::RectF(r.left + 8, r.top, r.right - 8, r.bottom),
                         !live ? t.faint : sel ? t.text : t.subtext);
                AddHot(r, Hit::Profile, (int)k, live);
                cx += w + 6;
            }
        });
        y += 20 + 30 + 16;
    }

    // shortcut tiles
    draw([&] {
        struct T { wchar_t g; const wchar_t* l; };
        T tiles[] = {{icon::Home, L"Open"}, {icon::Speed, L"Poll test"}, {icon::Contact, L"Profiles"}, {icon::Settings, L"Settings"}};
        float gap = 8, w = (x1 - x0 - gap * 3) / 4, h = 66;
        for (int k = 0; k < 4; ++k) {
            D2D1_RECT_F r = D2D1::RectF(x0 + k * (w + gap), y, x0 + k * (w + gap) + w, y + h);
            float hv = HoverAmt(Hit::Tile, k);
            bool down = s_pressed.kind == Hit::Tile && s_pressed.index == k && s_hover.kind == Hit::Tile && s_hover.index == k;
            s_c.FillRound(r, 12, Mix(Mix(t.surface, t.surfaceHover, hv), t.surfaceStrong, down ? 0.6f : 0));
            s_c.StrokeRound(r, 12, Alpha(t.text, 0.06f + 0.06f * hv));
            s_c.Glyph(tiles[k].g, Format(17, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false, true), D2D1::RectF(r.left, r.top + 10, r.right, r.top + 36), t.text);
            s_c.Text(tiles[k].l, Format(12, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER), D2D1::RectF(r.left, r.top + 38, r.right, r.bottom - 8), t.subtext);
            AddHot(r, Hit::Tile, k);
        }
    });
    y += 66 + 14;

    // footer
    draw([&] {
        s_c.Line(0, y, kW, y, t.divider);
        s_c.Text(std::wstring(L"Halo ") + HALO_VERSION + L" · UltralightX", Format(12), D2D1::RectF(x0, y + 1, x1 - 90, y + 46), t.faint);
        D2D1_RECT_F q = D2D1::RectF(x1 - 78, y + 8, x1, y + 38);
        float h = HoverAmt(Hit::Quit, -1);
        s_c.FillRound(q, 8, Alpha(t.surfaceHover, h));
        s_c.Glyph(0xE7E8, Format(12, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false, true), D2D1::RectF(q.left + 4, q.top, q.left + 28, q.bottom), t.text);
        s_c.Text(L"Quit", Format(13, DWRITE_FONT_WEIGHT_SEMI_BOLD), D2D1::RectF(q.left + 30, q.top, q.right, q.bottom), t.text);
        AddHot(q, Hit::Quit);
    });
    y += 46;
    if (!measureOnly) s_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    return y;
}

static void Paint() {
    if (!EnsureTarget()) return;
    if (!s_qpf.QuadPart) QueryPerformanceFrequency(&s_qpf);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double gap = s_last.QuadPart ? double(now.QuadPart - s_last.QuadPart) / s_qpf.QuadPart : 1;
    s_dt = gap < 0.1 ? (float)std::clamp(gap, 0.001, 0.05) : 1.0f / 60;
    s_last = now;
    s_more = false;
    if (s_open < 1) { s_open = std::min(1.0f, s_open + s_dt / 0.18f); if (s_open < 1) s_more = true; }
    uint64_t hk = s_hover.kind != Hit::None && s_hover.enabled ? Key(s_hover.kind, s_hover.index) : 0;
    if (hk && !s_hoverAmt.count(hk)) s_hoverAmt[hk] = 0;
    for (auto it = s_hoverAmt.begin(); it != s_hoverAmt.end();) {
        float tg = it->first == hk ? 1.0f : 0.0f;
        Ease(it->second, tg, 18, 0.01f);
        if (it->second == 0 && tg == 0) it = s_hoverAmt.erase(it); else ++it;
    }
    s_c.rt = s_rt;
    s_c.br = s_br;
    s_rt->BeginDraw();
    s_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    Draw(false);
    if (s_rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET) { Discard(); s_more = true; }
    if (s_more) { DwmFlush(); InvalidateRect(s_wnd, nullptr, FALSE); }
}

// ---------------------------------------------------------------- placement
static void Place() {
    float h = Draw(true);
    UINT dpi = GetDpiForWindow(s_wnd);
    s_scale = dpi / 96.0f;
    RECT icon{};
    POINT anchor;
    if (tray::IconRect(&icon)) anchor = {(icon.left + icon.right) / 2, (icon.top + icon.bottom) / 2};
    else GetCursorPos(&anchor);
    HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    // the monitor's DPI decides the size
    UINT mdx = dpi, mdy = dpi;
    using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = GetModuleHandleW(L"shcore.dll")) if (auto f = (Fn)GetProcAddress(sh, "GetDpiForMonitor")) f(mon, 0, &mdx, &mdy);
    float s = mdx / 96.0f;
    int w = (int)std::ceil(kW * s), hh = (int)std::ceil(h * s), m = (int)(12 * s);
    RECT wa = mi.rcWork;
    int x, y;
    if (wa.bottom < mi.rcMonitor.bottom) { x = anchor.x - w / 2; y = wa.bottom - hh - m; }        // taskbar at the bottom
    else if (wa.top > mi.rcMonitor.top) { x = anchor.x - w / 2; y = wa.top + m; }                // top
    else if (wa.left > mi.rcMonitor.left) { x = wa.left + m; y = anchor.y - hh / 2; }            // left
    else if (wa.right < mi.rcMonitor.right) { x = wa.right - w - m; y = anchor.y - hh / 2; }     // right
    else { x = wa.right - w - m; y = wa.bottom - hh - m; }                                        // auto-hidden taskbar
    x = std::clamp(x, (int)wa.left + m, (int)wa.right - w - m);
    y = std::clamp(y, (int)wa.top + m, (int)wa.bottom - hh - m);
    SetWindowPos(s_wnd, HWND_TOPMOST, x, y, w, hh, SWP_NOACTIVATE);
}

// ---------------------------------------------------------------- input
static Hot HitAt(float x, float y) {
    for (auto it = s_hot.rbegin(); it != s_hot.rend(); ++it)
        if (x >= it->r.left && x < it->r.right && y >= it->r.top && y < it->r.bottom) return *it;
    return {{0, 0, 0, 0}, Hit::None, -1, false};
}

static void Click(const Hot& h) {
    if (!h.enabled) return;
    const mouse::State& ms = ui::Mouse();
    switch (h.kind) {
        case Hit::Close: Hide(); break;
        case Hit::Refresh: mouse::Refresh(); break;
        case Hit::DpiStep: {
            int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 50, v = ms.t.dpi;
            v = h.index > 0 ? (v / step + 1) * step : ((v + step - 1) / step - 1) * step;
            mouse::SetDpi(std::clamp(v, ulx::kDpiMin, ulx::kDpiMax));
            break;
        }
        case Hit::DpiPreset: if (h.index < (int)g_cfg.dpiPresets.size()) mouse::SetDpi(g_cfg.dpiPresets[h.index]); break;
        case Hit::Poll: mouse::SetPollingRate(ulx::kPollingRates[h.index]); break;
        case Hit::Profile: ui::ApplyProfile(h.index); break;
        case Hit::Tile:
            Hide();
            if (h.index == 0) ui::Open(-1);
            else if (h.index == 1) ui::PollingTest();
            else if (h.index == 2) ui::Open(3);
            else ui::Open(5);
            break;
        case Hit::Quit: Hide(); ui::Quit(); break;
        default: break;
    }
    if (s_wnd && IsWindowVisible(s_wnd)) InvalidateRect(s_wnd, nullptr, FALSE);
}

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            Paint();
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: if (s_rt) s_rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp))); return 0;
        case WM_DPICHANGED: if (s_rt) s_rt->SetDpi((float)HIWORD(wp), (float)HIWORD(wp)); s_scale = HIWORD(wp) / 96.0f; return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) Hide();   // clicked somewhere else
            return 0;
        case WM_MOUSEMOVE: {
            float x = GET_X_LPARAM(lp) / s_scale, y = GET_Y_LPARAM(lp) / s_scale;
            if (!s_tracking) { TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0}; TrackMouseEvent(&t); s_tracking = true; }
            Hot hit = HitAt(x, y);
            if (hit.kind != s_hover.kind || hit.index != s_hover.index) { s_hover = hit; InvalidateRect(h, nullptr, FALSE); }
            SetCursor(LoadCursorW(nullptr, hit.kind != Hit::None && hit.enabled ? IDC_HAND : IDC_ARROW));
            return 0;
        }
        case WM_SETCURSOR: if (LOWORD(lp) == HTCLIENT) return TRUE; break;
        case WM_MOUSELEAVE: s_tracking = false; s_hover = {{0, 0, 0, 0}, Hit::None, -1, false}; InvalidateRect(h, nullptr, FALSE); return 0;
        case WM_LBUTTONDOWN: {
            s_pressed = HitAt(GET_X_LPARAM(lp) / s_scale, GET_Y_LPARAM(lp) / s_scale);
            SetCapture(h);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            ReleaseCapture();
            Hot up = HitAt(GET_X_LPARAM(lp) / s_scale, GET_Y_LPARAM(lp) / s_scale), down = s_pressed;
            s_pressed = {{0, 0, 0, 0}, Hit::None, -1, false};
            if (up.kind == down.kind && up.index == down.index && up.kind != Hit::None) Click(up);
            if (s_wnd && IsWindowVisible(s_wnd)) InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            // scroll over the panel: DPI up / down by 50
            const mouse::State& ms = ui::Mouse();
            if (ms.conn == mouse::State::Connected && ms.t.linkState != 0 && ms.t.dpi > 0) {
                int dir = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1;
                Click({{0, 0, 0, 0}, Hit::DpiStep, dir, true});
            }
            return 0;
        }
        case WM_KEYDOWN: if (wp == VK_ESCAPE) Hide(); return 0;
        case WM_CLOSE: Hide(); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static bool EnsureWindow() {
    if (s_wnd) return true;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"Halo.larosa023.TrayPanel";
    RegisterClassExW(&wc);
    s_wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, wc.lpszClassName, L"Halo", WS_POPUP, 0, 0, 340, 400, nullptr, nullptr, wc.hInstance, nullptr);
    if (!s_wnd) return false;
    DWORD round = 2;   // DWMWCP_ROUND: Windows 11 rounds the corners and draws its own shadow
    DwmSetWindowAttribute(s_wnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &round, sizeof(round));
    s_scale = GetDpiForWindow(s_wnd) / 96.0f;
    return true;
}

void Toggle() {
    if (Visible()) { Hide(); return; }
    // the click on the tray icon is what just closed it: leave it closed
    if (GetTickCount() - s_hiddenAt < 400) return;
    if (!EnsureWindow()) return;
    const Theme& t = ui::Theme();
    BOOL dark = t.dark;
    DwmSetWindowAttribute(s_wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    // no border: the divider color is a faint translucent white, but DWM ignores alpha and drew it solid
    COLORREF border = 0xFFFFFFFE;   // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(s_wnd, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));
    s_open = 0;
    s_hover = s_pressed = {{0, 0, 0, 0}, Hit::None, -1, false};
    s_hoverAmt.clear();
    Place();
    ShowWindow(s_wnd, SW_SHOW);
    SetForegroundWindow(s_wnd);
    UpdateWindow(s_wnd);
    mouse::SetPollSeconds(10);
    mouse::Refresh();
}

void Hide() {
    if (!s_wnd || !IsWindowVisible(s_wnd)) return;
    ShowWindow(s_wnd, SW_HIDE);
    s_hiddenAt = GetTickCount();
}

bool Visible() { return s_wnd && IsWindowVisible(s_wnd); }

void Refresh() {
    if (!Visible()) return;
    // the height can change (profiles, presets): keep it in place, then redraw
    RECT r;
    GetWindowRect(s_wnd, &r);
    float h = Draw(true);
    int hh = (int)std::ceil(h * s_scale);
    if (hh != r.bottom - r.top) Place();
    InvalidateRect(s_wnd, nullptr, FALSE);
}

void Destroy() {
    Discard();
    if (s_wnd) DestroyWindow(s_wnd);
    s_wnd = nullptr;
}

} // namespace flyout
