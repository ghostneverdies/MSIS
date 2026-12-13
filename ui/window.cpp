// window.cpp - the setup window: custom title bar, backdrop (Mica/Acrylic), sidebar, page host, confirm overlay,
// input routing, DPI handling and the UI thread's message loop.
#include "ui.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <cmath>

namespace msis {
using namespace ui;

void WizardCompleteProgress(Wizard* w);

static const float WIN_W = 920, WIN_H = 660, SIDEBAR_W = 260, DRAG_H = 50;
enum { WM_MSI = WM_APP + 1, WM_FINISHED = WM_APP + 2, TIMER_ID = 1, BACKDROP_TIMER_ID = 2 };
static HWND g_hwnd = nullptr;

struct FinishData { bool ok, cancelled; str err; };

void UiPost(MsiMsg* m)
{
    if (!g_hwnd || !PostMessageW(g_hwnd, WM_MSI, 0, (LPARAM)m)) delete m;
}

void UiFinish(bool ok, bool cancelled, const str& err)
{
    if (!g_hwnd) return;
    FinishData* d = new FinishData{ ok, cancelled, err };
    if (!PostMessageW(g_hwnd, WM_FINISHED, 0, (LPARAM)d)) { delete d; return; }
    if (G.evUiGone) WaitForSingleObject(G.evUiGone, INFINITE);   // keep the Finish page up until the user closes it
}

// ---------------------------------------------------------------- DWM / backdrop
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
struct ACCENT_POLICY { int state, flags; unsigned gradient; int animation; };
struct WCA_DATA { int attr; void* data; SIZE_T size; };

// Order matters (see kui/WinUI/Chromium implementations): set the system backdrop first, then extend the frame over the whole client
// area ("sheet of glass"). The window has no GDI redirection surface (WS_EX_NOREDIRECTIONBITMAP) and its content is a premultiplied-alpha
// DirectComposition swap chain, so wherever we draw alpha 0 the backdrop shows.
static bool ApplyBackdrop(HWND h, const str& kind, bool dark)
{
    int build = WindowsBuild();
    BOOL d = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof(d));
    // We draw our own title bar. Without this, "Show accent color on title bars" paints an accent strip across the top.
    COLORREF noCaption = 0xFFFFFFFE;                                  // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(h, 35, &noCaption, sizeof(noCaption));      // DWMWA_CAPTION_COLOR (Windows 11)
    if (kind == L"none" || kind.empty() || HighContrastOn()) return false;
    bool ok = false, accent = false;
    HRESULT hrType = E_NOTIMPL, hrFrame = E_NOTIMPL;      // E_NOTIMPL = not attempted
    if (build >= 22621)
    {
        // DWMSBT_MAINWINDOW = Mica, DWMSBT_TRANSIENTWINDOW = Acrylic, DWMSBT_TABBEDWINDOW = Mica Alt
        int type = kind == L"acrylic" ? 3 : (kind == L"micaalt" || kind == L"tabbed") ? 4 : 2;
        hrType = DwmSetWindowAttribute(h, 38, &type, sizeof(type));
        ok = SUCCEEDED(hrType);
    }
    else if (build >= 22000 && kind != L"acrylic")
    {
        BOOL on = TRUE;
        hrType = DwmSetWindowAttribute(h, 1029, &on, sizeof(on));              // DWMWA_MICA_EFFECT (Windows 11 21H2)
        ok = SUCCEEDED(hrType);
    }
    if (!ok && build >= 17763 && (kind == L"acrylic" || build < 22000))
    {
        typedef BOOL(WINAPI * SetWCA)(HWND, WCA_DATA*);
        SetWCA fn = (SetWCA)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
        if (fn)
        {
            ACCENT_POLICY p = { 4, 0, dark ? 0x99202020u : 0x99F3F3F3u, 0 };   // ACCENT_ENABLE_ACRYLICBLURBEHIND
            WCA_DATA wd = { 19, &p, sizeof(p) };
            ok = accent = fn(h, &wd) != FALSE;
        }
    }
    // The frame is extended only for the DWM materials; the accent-policy acrylic (Windows 10) draws behind the window by itself.
    if (ok && !accent) { MARGINS glass = { -1, -1, -1, -1 }; hrFrame = DwmExtendFrameIntoClientArea(h, &glass); }
    Log(Format(L"Backdrop: build=%d type=0x%08X frame=0x%08X accent=%d applied=%d", build, (unsigned)hrType, (unsigned)hrFrame, (int)accent, (int)ok));
    return ok;
}

static void ApplyBorder(HWND h, bool active);

// The material applied before the window was first shown can stay invisible until the window is minimized and restored.
// Apply it again once the window is up, and make DWM redraw the frame.
static void RefreshBackdrop(HWND h, const str& kind, bool dark)
{
    int none = 1;                                                     // DWMSBT_NONE, so setting the type again is a change
    if (WindowsBuild() >= 22621) DwmSetWindowAttribute(h, 38, &none, sizeof(none));
    ApplyBackdrop(h, kind, dark);
    ApplyBorder(h, GetForegroundWindow() == h);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (GetForegroundWindow() == h)
    {
        SendMessageW(h, WM_NCACTIVATE, FALSE, 0);
        SendMessageW(h, WM_NCACTIVATE, TRUE, 0);
    }
    InvalidateRect(h, nullptr, FALSE);
}

// "Show accent color on title bars and window borders": DWM only draws the coloured border by itself for ordinary
// frames, so set it explicitly while the window is active.
static void ApplyBorder(HWND h, bool active)
{
    if (WindowsBuild() < 22000) return;                                // DWMWA_BORDER_COLOR needs Windows 11
    DWORD prevalence = 0, accent = 0, n = sizeof(DWORD);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"ColorPrevalence", RRF_RT_REG_DWORD, nullptr, &prevalence, &n);
    n = sizeof(DWORD);
    bool have = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", RRF_RT_REG_DWORD, nullptr, &accent, &n) == ERROR_SUCCESS;
    COLORREF c = 0xFFFFFFFF;                                           // DWMWA_COLOR_DEFAULT
    if (prevalence == 1 && have && active) c = accent & 0x00FFFFFF;    // AccentColor is 0xAABBGGRR, the same order as a COLORREF
    DwmSetWindowAttribute(h, 34, &c, sizeof(c));                       // DWMWA_BORDER_COLOR
}

// A window created by msiexec is usually not allowed to take the foreground. An inactive window shows Mica as a flat
// fallback colour, so make sure we really are the active window.
static void ForceForeground(HWND h)
{
    HWND fg = GetForegroundWindow();
    DWORD me = GetCurrentThreadId(), ft = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    bool attached = ft && ft != me && AttachThreadInput(me, ft, TRUE);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    SetActiveWindow(h);
    if (attached) AttachThreadInput(me, ft, FALSE);
}

// Windows draws a plain colour instead of the material in several situations that report no error, so record them.
static void LogBackdropState(HWND h, const str& kind)
{
    DWORD transparency = 1, n = sizeof(transparency);
    DWORD appsLight = 9, sysLight = 9, m = sizeof(DWORD), dwmDark = 9;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &appsLight, &m);
    m = sizeof(DWORD);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &sysLight, &m);
    BOOL dm = FALSE; if (SUCCEEDED(DwmGetWindowAttribute(h, 20, &dm, sizeof(dm)))) dwmDark = dm;
    Log(L"Theme setting: " + G.cfg.theme);
    Log(Format(L"Theme: AppsUseLightTheme=%d SystemUsesLightTheme=%d windowDarkAttribute=%d uiDark=%d acrylicTint=%d%%",
               (int)appsLight, (int)sysLight, (int)dwmDark, (int)T.dark, G.cfg.backdropTint));
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency",
                 RRF_RT_REG_DWORD, nullptr, &transparency, &n);
    SYSTEM_POWER_STATUS power = {};
    GetSystemPowerStatus(&power);
    Log(L"Backdrop state: requested=" + kind +
        Format(L" transparencyEffects=%d highContrast=%d batterySaver=%d remoteSession=%d foreground=%d",
               (int)transparency, (int)HighContrastOn(), (int)(((const BYTE*)&power)[3] == 1),
               GetSystemMetrics(SM_REMOTESESSION) != 0, (int)(GetForegroundWindow() == h)));
}

// ---------------------------------------------------------------- icon helpers
static HICON IconFromIco(const std::vector<unsigned char>& d, int want)
{
    if (d.size() < 22) return nullptr;
    int count = d[4] | (d[5] << 8);
    int best = -1, bestW = 0;
    for (int i = 0; i < count && 6 + (i + 1) * 16 <= (int)d.size(); i++)
    {
        const unsigned char* e = &d[6 + i * 16];
        int w = e[0] ? e[0] : 256;
        bool better = best < 0 || (bestW < want && w > bestW) || (w >= want && w < bestW);
        if (better) { best = i; bestW = w; }
    }
    if (best < 0) return nullptr;
    const unsigned char* e = &d[6 + best * 16];
    DWORD size = e[8] | (e[9] << 8) | (e[10] << 16) | ((DWORD)e[11] << 24), off = e[12] | (e[13] << 8) | (e[14] << 16) | ((DWORD)e[15] << 24);
    if (off + size > d.size()) return nullptr;
    return CreateIconFromResourceEx((PBYTE)&d[off], size, TRUE, 0x00030000, want, want, LR_DEFAULTCOLOR);
}

// ---------------------------------------------------------------- the window
class Window
{
public:
    HWND hwnd = nullptr; Canvas cv; Wizard wz;
    float dpi = 96, scale = 1;
    bool backdrop = false, allowClose = false, kbFocus = false, confirm = false, tracking = false;
    Button bCancel, bBack, bNext, cYes, cNo;
    Widget *hot = nullptr, *pressed = nullptr, *focus = nullptr;
    int capHover = 0, capDown = 0;           // 1 = minimize, 2 = close
    ULONGLONG fadeStart = 0;
    float stepScroll = 0, stepScrollTarget = 0; ULONGLONG stepLast = 0;      // sidebar step list scroll (when there are many steps)
    str confirmTitle, confirmMsg; std::function<void()> onYes;
    HICON hIconBig = nullptr, hIconSmall = nullptr;
    str title;

    bool Create();
    void Run();
    LRESULT Proc(UINT m, WPARAM w, LPARAM l);

private:
    typedef UINT(WINAPI* GetDpiFn)(HWND);
    void EnsureTarget();
    void Paint();
    void DrawSidebar();
    float DrawBrand();
    void DrawInstallNote();
    void DrawChrome();
    void DrawOverlay();
    RectF CloseRect() const { return { WIN_W - 46, 0, 46, 30 }; }
    RectF MinRect() const { return { WIN_W - 92, 0, 46, 30 }; }
    RectF PanelRect();
    void UpdateChrome();
    void Navigated();
    void SetFocus_(Widget* w);
    Widget* Pick(float x, float y);
    void Candidates(std::vector<Widget*>& out);
    bool NeedsAnim();
    void HandleClose(bool toggle);
    void AskToCancel();
    void ShowConfirm(const str& t, const str& m, const str& yes, const str& no, std::function<void()> y);
    void HideConfirm();
    void OnNext();
    void CycleFocus(bool back);
    void PtDip(LPARAM l, float& x, float& y) { x = (float)(short)LOWORD(l) / scale; y = (float)(short)HIWORD(l) / scale; }
    void Mouse(UINT m, WPARAM w, LPARAM l);
    bool Key(WPARAM vk);
};

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    Window* self = (Window*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_NCCREATE) { SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams); return DefWindowProcW(h, m, w, l); }
    if (!self) return DefWindowProcW(h, m, w, l);
    return self->Proc(m, w, l);
}

bool Window::Create()
{
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style = CS_DBLCLKS; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.lpszClassName = L"MsisSetupWindow";
    RegisterClassExW(&wc);
    const Config& c = G.cfg;
    title = (c.appName.empty() ? str(L"App") : c.appName) + L" Setup";
    // No WS_SYSMENU: with it, DWM draws its own caption buttons in the extended frame, and they show behind ours.
    hwnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, title.c_str(), WS_CAPTION | WS_MINIMIZEBOX,
                           CW_USEDEFAULT, CW_USEDEFAULT, (int)WIN_W, (int)WIN_H, nullptr, nullptr, wc.hInstance, this);
    if (!hwnd) return false;
    g_hwnd = hwnd;
    GetDpiFn gd = (GetDpiFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    dpi = gd ? (float)gd(hwnd) : 96.f; if (dpi < 48) dpi = 96;
    scale = dpi / 96.f;
    bool dark = HighContrastOn() ? true : WantDark();
    backdrop = ApplyBackdrop(hwnd, c.backdrop, dark);
    int corner = 2; DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));
    T.Load(backdrop);
    if (!c.icon.empty())
    {
        hIconBig = IconFromIco(c.icon, 32); hIconSmall = IconFromIco(c.icon, 16);
        if (hIconBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)hIconBig);
        if (hIconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSmall);
    }
    // size + center on the work area of the monitor under the cursor
    POINT pt; GetCursorPos(&pt);
    MONITORINFO mi = { sizeof(mi) }; GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    int pw = (int)(WIN_W * scale + .5f), ph = (int)(WIN_H * scale + .5f);
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pw) / 2, y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - ph) / 2;
    SetWindowPos(hwnd, nullptr, x, y, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);

    EnsureTarget();
    if (!cv.rt || !cv.dw) { DestroyWindow(hwnd); g_hwnd = nullptr; return false; }
    wz.cv = &cv; wz.hwnd = hwnd;
    wz.onNavigated = [this]() { Navigated(); };
    wz.onChanged = [this]() { UpdateChrome(); InvalidateRect(hwnd, nullptr, FALSE); };
    wz.onExit = [this](int code) { UiRequestExit(code); allowClose = true; DestroyWindow(hwnd); };

    bCancel.text = Msg(L"ButtonCancel", L"Cancel"); bCancel.look = Appearance::Transparent; bCancel.onClick = [this]() { AskToCancel(); };
    bBack.text = Msg(L"ButtonBack", L"Back"); bBack.look = Appearance::Secondary; bBack.onClick = [this]() { wz.Back(); };
    bNext.text = Msg(L"ButtonNext", L"Next"); bNext.look = Appearance::Primary; bNext.onClick = [this]() { OnNext(); };
    cYes.look = Appearance::Danger; cNo.look = Appearance::Secondary;
    cYes.onClick = [this]() { auto a = onYes; onYes = nullptr; HideConfirm(); if (a) a(); };
    cNo.onClick = [this]() { onYes = nullptr; HideConfirm(); };

    wz.Init();
    ShowWindow(hwnd, SW_SHOW);
    SetTimer(hwnd, TIMER_ID, 16, nullptr);
    if (backdrop) SetTimer(hwnd, BACKDROP_TIMER_ID, 150, nullptr);
    wz.Start();
    return true;
}

void Window::EnsureTarget()
{
    if (cv.rt) return;
    cv.opaque = !backdrop;
    RECT rc; GetClientRect(hwnd, &rc);
    if (!cv.Init(hwnd, rc.right - rc.left, rc.bottom - rc.top, dpi)) return;
    cv.SetIcon(G.cfg.icon);
}

void Window::Run()
{
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
}

// ---- layout of chrome buttons
void Window::UpdateChrome()
{
    Page* p = wz.page.get();
    if (!p) return;
    bCancel.visible = p->ShowCancel(); bBack.visible = p->ShowBack() && wz.idx > 0; bNext.visible = p->ShowNext();
    bNext.text = p->NextLabel(); bNext.enabled = p->CanNext();
    float by = 606, bh = 30;
    float right = g_L.left + g_L.width;
    bCancel.r = { g_L.left, by, cv.TextWidth(bCancel.text, F14) + 22, bh };
    float nw = std::max(110.f, cv.TextWidth(bNext.text, F14) + 22);
    bNext.r = { right - nw, by, nw, bh };
    float bw = std::max(92.f, cv.TextWidth(bBack.text, F14) + 22);
    bBack.r = { bNext.visible ? bNext.r.x - 10 - bw : right - bw, by, bw, bh };
    if (focus && (!focus->visible || !focus->enabled)) SetFocus_(nullptr);
}

void Window::Navigated()
{
    hot = pressed = nullptr;
    SetFocus_(nullptr);
    fadeStart = GetTickCount64();
    UpdateChrome();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Window::SetFocus_(Widget* w)
{
    if (focus == w) return;
    if (focus) { focus->focused = false; focus->FocusChanged(false); }
    focus = w;
    if (focus) { focus->focused = true; focus->FocusChanged(true); }
}

RectF Window::PanelRect()
{
    float th = 24, mh = cv.TextHeight(confirmMsg, 380 - 2 - 48, F14);
    float h = 1 + 24 + th + 8 + mh + 22 + 30 + 24 + 1;
    return { (WIN_W - 380) / 2, (WIN_H - h) / 2, 380, h };
}

void Window::ShowConfirm(const str& t, const str& m, const str& yes, const str& no, std::function<void()> y)
{
    confirmTitle = t; confirmMsg = m; cYes.text = yes; cNo.text = no; onYes = y; confirm = true;
    RectF p = PanelRect();
    float by = p.bottom() - 25 - 30;
    float nw = std::max(110.f, cv.TextWidth(no, F14) + 22), yw = std::max(110.f, cv.TextWidth(yes, F14) + 22);
    cNo.r = { p.right() - 25 - nw, by, nw, 30 }; cYes.r = { cNo.r.x - 8 - yw, by, yw, 30 };
    cYes.visible = cNo.visible = true; cYes.enabled = cNo.enabled = true;
    hot = pressed = nullptr;
    SetFocus_(&cNo);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Window::HideConfirm()
{
    confirm = false; SetFocus_(nullptr); hot = pressed = nullptr;
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Window::AskToCancel()
{
    Page* p = wz.page.get();
    if (!p || !p->ShowCancel()) return;
    ShowConfirm(L"Cancel setup?", p->CancelPrompt(), L"Cancel setup", L"Continue", [this, p]() { if (wz.page.get() == p) { p->CancelConfirmed(); UpdateChrome(); } });
}

void Window::HandleClose(bool toggle)
{
    Page* p = wz.page.get();
    if (!p) return;
    if (!p->ShowCancel()) { if (p->CanNext()) { if (p->Next()) wz.Next(); UpdateChrome(); } return; }
    if (toggle && confirm) HideConfirm(); else AskToCancel();
}

void Window::OnNext()
{
    Page* p = wz.page.get();
    if (!p || !bNext.enabled) return;
    if (p->Next()) wz.Next();
    UpdateChrome();
}

// ---- candidate list / hit-testing
void Window::Candidates(std::vector<Widget*>& out)
{
    if (confirm) { out.push_back(&cYes); out.push_back(&cNo); return; }
    if (wz.page) wz.page->Focusables(out);
    for (Button* b : { &bCancel, &bBack, &bNext }) if (b->visible && b->enabled) out.push_back(b);
}

Widget* Window::Pick(float x, float y)
{
    if (confirm)
    {
        for (Widget* b : { (Widget*)&cYes, (Widget*)&cNo }) if (b->Hit(x, y)) return b;
        return nullptr;
    }
    for (Button* b : { &bNext, &bBack, &bCancel }) if (b->visible && b->Hit(x, y)) return b;
    if (!wz.page) return nullptr;
    auto& t = wz.page->top;
    for (size_t i = t.size(); i-- > 0;)
    {
        Widget* w = t[i];
        if (!w->visible) continue;
        if (Scroller* sc = dynamic_cast<Scroller*>(w))
        {
            if (!sc->r.In(x, y)) continue;
            if (Widget* k = sc->Child(x, y)) return k;
            return sc;
        }
        if (w->Hit(x, y)) return w;
    }
    return nullptr;
}

void Window::CycleFocus(bool back)
{
    std::vector<Widget*> c; Candidates(c);
    if (c.empty()) return;
    int i = -1; for (size_t k = 0; k < c.size(); k++) if (c[k] == focus) i = (int)k;
    i = back ? (i <= 0 ? (int)c.size() - 1 : i - 1) : (i + 1) % (int)c.size();
    SetFocus_(c[i]);
    kbFocus = true;
}

bool Window::NeedsAnim()
{
    if (GetTickCount64() - fadeStart < 220) return true;
    if (wz.cur == PageId::Progress) return true;
    if (fabsf(stepScrollTarget - stepScroll) > 0.01f) return true;
    if (focus && focus->Animating()) return true;
    if (wz.page) for (Widget* w : wz.page->top) if (w->Animating()) return true;
    return false;
}

// ---- mouse
void Window::Mouse(UINT m, WPARAM w, LPARAM l)
{
    float x, y; PtDip(l, x, y);
    if (m == WM_MOUSEMOVE && !tracking)
    {
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, hwnd, 0 }; TrackMouseEvent(&t); tracking = true;
    }
    if (m == WM_MOUSELEAVE) { tracking = false; x = y = -100; }
    // caption buttons
    int ch = 0;
    if (!confirm) { if (CloseRect().In(x, y)) ch = 2; else if (MinRect().In(x, y)) ch = 1; }
    if (ch != capHover) { capHover = ch; InvalidateRect(hwnd, nullptr, FALSE); }
    if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK)
    {
        if (ch) { capDown = ch; SetCapture(hwnd); return; }
        kbFocus = false;
        Widget* t = Pick(x, y);
        pressed = t;
        if (t)
        {
            SetCapture(hwnd);
            if (t->enabled)
            {
                t->down = true;
                if (t->focusable) SetFocus_(t); else if (!dynamic_cast<Scroller*>(t)) {}
                if (t->CaptureOnDown()) t->MouseDown(x, y, m == WM_LBUTTONDBLCLK ? 2 : 1);
            }
        }
        else if (!confirm) SetFocus_(nullptr);
    }
    else if (m == WM_LBUTTONUP)
    {
        if (capDown) {
            int d = capDown; capDown = 0; ReleaseCapture();
            if (d == ch)
            {
                if (d == 1) ShowWindow(hwnd, SW_MINIMIZE);
                else if (G.cfg.showClose) PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
        else if (pressed)
        {
            Widget* p = pressed; pressed = nullptr; ReleaseCapture();
            p->down = false; p->MouseUp(x, y);
            Widget* under = Pick(x, y);
            if (under == p && p->enabled && !p->CaptureOnDown()) p->Activate();
        }
    }
    else if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE)
    {
        Widget* t = (pressed ? pressed : Pick(x, y));
        Widget* under = Pick(x, y);
        if (hot && hot != under) hot->hover = false;
        hot = under; if (hot) hot->hover = hot->enabled;
        if (pressed) { pressed->down = (under == pressed); pressed->MouseMove(x, y, (w & MK_LBUTTON) != 0); }
        else if (t) t->MouseMove(x, y, (w & MK_LBUTTON) != 0);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

bool Window::Key(WPARAM vk)
{
    bool ctrl = GetKeyState(VK_CONTROL) & 0x8000, shift = GetKeyState(VK_SHIFT) & 0x8000;
    if (vk == VK_ESCAPE) { HandleClose(true); return true; }
    if (vk == VK_TAB) { CycleFocus(shift); return true; }
    kbFocus = true;
    if (focus && focus->Key((UINT)vk, ctrl, shift)) return true;
    if (vk == VK_RETURN)
    {
        if (confirm) { if (focus) focus->Activate(); return true; }
        if (dynamic_cast<Button*>(focus)) { focus->Activate(); return true; }
        if (bNext.visible && bNext.enabled) { OnNext(); return true; }
        return true;
    }
    return false;
}

LRESULT Window::Proc(UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_NCCALCSIZE: if (w) return 0; break;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST:
    {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) }; ScreenToClient(hwnd, &p);
        float x = p.x / scale, y = p.y / scale;
        if (x < 0 || y < 0 || x >= WIN_W || y >= WIN_H) return HTCLIENT;
        if (!confirm && (CloseRect().In(x, y) || MinRect().In(x, y))) return HTCLIENT;
        if (y < DRAG_H && !confirm) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT)
        {
            SetCursor(LoadCursorW(nullptr, dynamic_cast<TextBox*>(hot) ? IDC_IBEAM : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_SIZE: if (cv.rt && w != SIZE_MINIMIZED) cv.Resize(LOWORD(l), HIWORD(l), dpi); return 0;
    case WM_DPICHANGED:
    {
        dpi = (float)LOWORD(w); scale = dpi / 96.f;
        RECT* r = (RECT*)l;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        RECT rc; GetClientRect(hwnd, &rc); cv.Resize(rc.right, rc.bottom, dpi);
        UpdateChrome(); InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_SETTINGCHANGE: case WM_THEMECHANGED: case WM_DWMCOLORIZATIONCOLORCHANGED:
    {
        bool dark = HighContrastOn() ? true : WantDark();
        BOOL d = dark; DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof(d));
        T.Load(backdrop); ApplyBorder(hwnd, GetForegroundWindow() == hwnd); InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case WM_PAINT: Paint(); return 0;
    case WM_ACTIVATE: ApplyBorder(hwnd, LOWORD(w) != WA_INACTIVE); InvalidateRect(hwnd, nullptr, FALSE); break;
    case WM_DISPLAYCHANGE: InvalidateRect(hwnd, nullptr, FALSE); return 0;
    case WM_TIMER:
        if (w == BACKDROP_TIMER_ID)
        {
            KillTimer(hwnd, BACKDROP_TIMER_ID);
            RefreshBackdrop(hwnd, G.cfg.backdrop, HighContrastOn() ? true : WantDark());
        }
        if (w == TIMER_ID) { wz.Tick(); if (NeedsAnim()) InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: case WM_MOUSELEAVE:
        Mouse(m, w, l); return 0;
    case WM_CAPTURECHANGED: capDown = 0; return 0;
    case WM_MOUSEWHEEL:
    {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) }; ScreenToClient(hwnd, &p);
        float x = p.x / scale, y = p.y / scale, d = (float)GET_WHEEL_DELTA_WPARAM(w) / 120.f * 48.f;
        if (!confirm && wz.page) for (Widget* t : wz.page->top) if (t->visible && t->r.In(x, y) && t->Wheel(d)) { InvalidateRect(hwnd, nullptr, FALSE); break; }
        return 0;
    }
    case WM_KEYDOWN: if (Key(w)) { InvalidateRect(hwnd, nullptr, FALSE); return 0; } break;
    case WM_SYSKEYDOWN:
        if (w == VK_F4) { HandleClose(true); return 0; }
        break;
    case WM_CHAR: if (focus && focus->Char((wchar_t)w)) { InvalidateRect(hwnd, nullptr, FALSE); return 0; } break;
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
    case WM_MSI:
    {
        MsiMsg* mm = (MsiMsg*)l;
        wz.OnMsi(*mm); delete mm;
        UpdateChrome(); InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_FINISHED:
    {
        FinishData* d = (FinishData*)l;
        if (d->ok) { WizardCompleteProgress(&wz); wz.finishAt = GetTickCount64() + 500; }
        else wz.ShowError(d->err, d->cancelled);
        delete d; UpdateChrome(); InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_CLOSE:
        if (!allowClose) { HandleClose(false); return 0; }
        break;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        g_hwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, m, w, l);
}

// ---------------------------------------------------------------- painting
static str InstallNote()
{
    return G.perUser ? str(L"Install for: Just you. No admin rights needed.") : str(L"Install for: Everyone on this PC. Windows will ask for administrator permission.");
}

void Window::DrawSidebar()
{
    const Config& c = G.cfg;
    cv.Fill({ 0, 0, SIDEBAR_W, WIN_H }, T.ctrl);
    cv.Fill({ SIDEBAR_W - 1, 0, 1, WIN_H }, T.sidebarStroke);
    str name = c.appName.empty() ? str(L"App") : c.appName;
    AppIconW ic; ic.r = { 24, 56, 52, 52 }; ic.Draw(cv);
    float y = 56 + 52 + 14, w = SIDEBAR_W - 44;
    float nh = cv.TextHeight(name, w, F18B);
    cv.Text(name, { 24, y, w, nh }, F18B, T.text, 0, true);
    y += nh + 3;
    if (!c.appVersion.empty()) { cv.Text(L"Version " + c.appVersion, { 24, y, w, 16 }, F12, T.textSec, 0, true); y += 16; }
    if (!c.publisher.empty()) { str pub = L"Publisher: " + c.publisher; float ph = cv.TextHeight(pub, w, F12); cv.Text(pub, { 24, y, w, ph }, F12, T.textTer, 0, true); y += ph; }
    float iy = std::max(211.f, y + 30);
    if (nh <= 24) iy = 211;
    str note = InstallNote();
    float fw = SIDEBAR_W - 52 - 20, fh = cv.TextHeight(note, fw, F12), fy = 633 - fh;
    // Many steps do not fit: keep the current one in view by scrolling the list smoothly.
    float visH = (fy - 14) - iy, total = (float)wz.steps.size() * 38.f, maxScroll = std::max(0.f, total - visH);
    int cs = -1;
    for (size_t i = 0; i < wz.steps.size(); i++) if (wz.steps[i].current || wz.steps[i].failed) cs = (int)i;
    if (cs < 0 && !wz.steps.empty()) cs = (int)wz.steps.size() - 1;
    stepScrollTarget = std::max(0.f, std::min(maxScroll, cs * 38.f + 19.f - visH * 0.5f));
    {
        ULONGLONG now = GetTickCount64();
        float dt = stepLast ? std::min(0.05f, (now - stepLast) / 1000.f) : 0.f; stepLast = now;
        float diff = stepScrollTarget - stepScroll;
        if (fabsf(diff) < 0.3f) { stepScroll = stepScrollTarget; stepLast = 0; }
        else { stepScroll += diff * (1.f - expf(-dt * 7.f)); if (dt == 0.f) stepScroll += diff * 0.04f; }
    }
    bool clipSteps = maxScroll > 0;
    if (clipSteps) cv.Clip({ 0, iy - 8, SIDEBAR_W - 1, visH + 8 });
    iy -= stepScroll;
    for (const Step& s : wz.steps)
    {
        float cy = iy + 19;
        RectF d{ 24, cy - 14, 28, 28 };
        Col fill{}; int glyph = s.icon; Col gc = T.textTer; bool ring = false;
        if (s.failed) { fill = T.critical; glyph = icons::I_dismiss16; gc = T.white; }
        else if (s.done) { fill = T.success; glyph = icons::I_checkmark16; gc = T.hc ? T.onAccent : T.white; }
        else if (s.current) { fill = T.accentSec; gc = T.onAccent; }
        else { ring = true; }
        if (ring) { cv.Fill(d, T.ctrl, 14); cv.Stroke(d, T.ctrlStrong.a ? Rgb((int)(T.ctrlStrong.r * 255), (int)(T.ctrlStrong.g * 255), (int)(T.ctrlStrong.b * 255), 0.35f) : T.ctrlStroke, 14, 1.5f); }
        else cv.Disc(d.x + 14, d.y + 14, 14, fill);
        cv.Glyph(glyph, { d.x + 6, d.y + 6, 16.f, 16.f }, gc);
        Col tc = s.current || s.failed ? T.text : (s.done ? T.textSec : T.textTer);
        cv.Text(s.title, { 64, cy - 12, SIDEBAR_W - 64 - 16, 24 }, s.current ? F14B : F14, tc, 0, false, true, true);
        iy += 38;
    }
    if (clipSteps) cv.Unclip();
    // footer
    cv.Glyph(G.perUser ? icons::I_person24 : icons::I_people24, { 24, fy + 1, 18, 18 }, T.textTer);
    cv.Text(note, { 52, fy, fw, fh }, F12, T.textTer, 0, true);
}

// Without the sidebar, the app icon, name, version and publisher sit at the top right, level with the page title.
// Returns the left edge of the block so the title can stop before it.
float Window::DrawBrand()
{
    const Config& c = G.cfg;
    str name = c.appName.empty() ? str(L"App") : c.appName;
    str ver = c.appVersion.empty() ? str() : L"Version " + c.appVersion;
    str pub = c.publisher.empty() ? str() : L"Publisher: " + c.publisher;
    float tw = std::max(cv.TextWidth(name, F14B), std::max(cv.TextWidth(ver, F12), cv.TextWidth(pub, F12)));
    tw = std::min(280.f, ceilf(tw) + 2);
    float tx = g_L.left + g_L.width - tw, ix = tx - 12 - 52, iy = 62;
    AppIconW ic; ic.r = { ix, iy, 52, 52 }; ic.Draw(cv);
    float y = iy + (52 - (19.f + (ver.empty() ? 0 : 16) + (pub.empty() ? 0 : 16))) / 2;
    cv.Text(name, { tx, y, tw, 19 }, F14B, T.text, 0, false, true);
    y += 19;
    if (!ver.empty()) { cv.Text(ver, { tx, y, tw, 16 }, F12, T.textSec, 0, false, true); y += 16; }
    if (!pub.empty()) cv.Text(pub, { tx, y, tw, 16 }, F12, T.textTer, 0, false, true);
    return ix;
}

// Without the sidebar, the "Install for" note sits in the button row, between Cancel and Back.
void Window::DrawInstallNote()
{
    float x = bCancel.visible ? bCancel.r.right() + 16 : g_L.left;
    float end = bBack.visible ? bBack.r.x - 16 : bNext.visible ? bNext.r.x - 16 : g_L.left + g_L.width;
    cv.Glyph(G.perUser ? icons::I_person24 : icons::I_people24, { x, 612, 18, 18 }, T.textTer);
    cv.Text(InstallNote(), { x + 26, 605, end - x - 26, 32 }, F12, T.textTer, 0, true, false, true);
}

void Window::DrawChrome()
{
    RectF mr = MinRect(), cr = CloseRect();
    if (capHover == 1) cv.Fill(mr, capDown == 1 ? T.ctrlPress : T.ctrlHover);
    cv.Line(mr.x + 18, 15.5f, mr.x + 28, 15.5f, T.text, 1);
    bool cen = G.cfg.showClose;
    if (capHover == 2 && cen) cv.Fill(cr, capDown == 2 ? Rgb(0xC4, 0x2B, 0x1C, .8f) : Rgb(0xC4, 0x2B, 0x1C));
    Col xc = !cen ? T.textDis : (capHover == 2 ? T.white : T.text);
    float cx = cr.x + 23, cy = 15.f;
    cv.Line(cx - 5, cy - 5, cx + 5, cy + 5, xc, 1);
    cv.Line(cx - 5, cy + 5, cx + 5, cy - 5, xc, 1);
}

void Window::DrawOverlay()
{
    cv.Fill({ 0, 0, WIN_W, WIN_H }, T.overlay);
    RectF p = PanelRect();
    cv.Fill(p, T.hc ? T.bg : Rgb((int)(T.bg.r * 255), (int)(T.bg.g * 255), (int)(T.bg.b * 255)), 10);
    cv.Stroke(p, T.dark ? T.ctrlStroke : T.cardStroke, 10, 1);
    cv.Text(confirmTitle, { p.x + 25, p.y + 25, 330, 24 }, F18B, T.text);
    float mh = cv.TextHeight(confirmMsg, 330, F14);
    cv.Text(confirmMsg, { p.x + 25, p.y + 25 + 24 + 8, 330, mh }, F14, T.textSec, 0, true);
    cYes.Draw(cv); cNo.Draw(cv);
}

void Window::Paint()
{
    PAINTSTRUCT ps; BeginPaint(hwnd, &ps); EndPaint(hwnd, &ps);
    EnsureTarget();
    if (!cv.rt) return;
    if (!cv.Begin()) { cv.Release(); EnsureTarget(); return; }
    cv.focusVisible = kbFocus;
    cv.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    cv.alpha = 1;
    if (backdrop) cv.rt->Clear(D2D1::ColorF(0, 0, 0, 0));             // alpha 0: the system backdrop shows through
    else cv.rt->Clear(D2D1::ColorF(T.bg.r, T.bg.g, T.bg.b, 1));
    // Acrylic lets the wallpaper through at full strength, which is bright on colourful wallpapers and hurts text contrast.
    // A light layer of the theme background calms it; raise or lower kAcrylicTint (0 = system acrylic as is).
    // The strength comes from [Setup] BackdropTint (percent, default 35).
    if (backdrop && !T.hc && G.cfg.backdropTint > 0 && _wcsicmp(G.cfg.backdrop.c_str(), L"acrylic") == 0)
        cv.Fill({ 0, 0, WIN_W, WIN_H }, Col{ T.bg.r, T.bg.g, T.bg.b, G.cfg.backdropTint / 100.f });
    float headRight = g_L.left + g_L.width;           // where the page title and subtitle must end
    if (g_L.sidebar) DrawSidebar();
    else headRight = DrawBrand() - 24;
    DrawChrome();
    Page* p = wz.page.get();
    if (p)
    {
        float f = std::min(1.f, (GetTickCount64() - fadeStart) / 180.f);
        cv.alpha = f;
        cv.Text(p->Title(), { g_L.left, 60, headRight - g_L.left, 35 }, F26B, T.text, 0, false, true);
        str sub = p->Subtitle();
        if (!sub.empty()) cv.Text(sub, { g_L.left, 99, headRight - g_L.left, 19 }, F14, T.textSec, 0, false, true);
        p->Draw(cv);
        cv.alpha = 1;
        for (Button* b : { &bCancel, &bBack, &bNext }) if (b->visible) b->Draw(cv);
        if (!g_L.sidebar) DrawInstallNote();
    }
    if (confirm) DrawOverlay();
    HRESULT hr = cv.End();
    if (hr == (HRESULT)D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
    { cv.Release(); EnsureTarget(); InvalidateRect(hwnd, nullptr, FALSE); }
}

// ---------------------------------------------------------------- UI thread entry
void RunUiThread()
{
    g_L.sidebar = G.cfg.sidebar;
    g_L.left = g_L.sidebar ? 296.f : 36.f;
    g_L.width = g_L.sidebar ? 588.f : 848.f;             // same window size; without the sidebar the pages use all of it
    typedef BOOL(WINAPI * SetCtxFn)(HANDLE);
    SetCtxFn fn = (SetCtxFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext");
    if (fn) fn((HANDLE)-4);    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    {
        Window* w = new Window();
        if (w->Create()) { ForceForeground(w->hwnd); LogBackdropState(w->hwnd, G.cfg.backdrop); w->Run(); }
        else UiRequestExit(5);
        w->cv.Release();
        delete w;
    }
    CoUninitialize();
}

}  // namespace msis
