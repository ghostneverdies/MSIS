// ui.h - small Direct2D/DirectWrite toolkit that reproduces the WPF-UI (Fluent) look used by the Msis wizard.
#pragma once
#include "msis.h"
#include "icons.h"
#include <wincodec.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <cmath>

namespace msis { namespace ui {

struct Col { float r = 0, g = 0, b = 0, a = 0; };
Col Argb(unsigned v);
Col Rgb(int r, int g, int b, float a = 1.0f);

struct RectF
{
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    bool In(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
    RectF Inset(float d) const { return { x + d, y + d, w - 2 * d, h - 2 * d }; }
};

struct Theme
{
    bool dark = true, hc = false, backdrop = false;
    Col text, textSec, textTer, textDis, onAccent, ctrl, ctrlHover, ctrlPress, ctrlDis, ctrlStroke, ctrlStrong,
        card, cardStroke, accent, accentHover, accentPress, accentSec, accentText, success, critical, caution,
        bg, overlay, checkFill, inputFocus, sidebarStroke, white;
    void Load(bool backdropActive);
};
extern Theme T;
typedef Col Theme::*Role;

enum FontId { F12, F12M, F14, F14B, F16B, F17B, F18B, F20B, F22B, F26B, F30B, FONT_COUNT };

class Canvas
{
public:
    ID2D1DeviceContext* rt = nullptr;     // draws into the DirectComposition swap chain
    ID2D1Factory1* fac = nullptr;
    IDWriteFactory* dw = nullptr;
    ID2D1SolidColorBrush* br = nullptr;
    bool opaque = false;       // window has no backdrop: opaque target + ClearType text
    float scale = 1.0f;        // device pixels per DIP
    float alpha = 1.0f;
    bool focusVisible = false;

    ~Canvas();
    bool Init(HWND hwnd, int pxW, int pxH, float dpi);
    void Release();
    bool Begin();                  // acquire the back buffer and start drawing
    HRESULT End();                 // finish drawing and present
    void SetIcon(const std::vector<unsigned char>& ico);
    bool HasIcon() const { return iconSrc != nullptr; }
    void DrawIcon(const RectF& dst);
    float Snap(float v) const { return floorf(v * scale + 0.5f) / scale; }
    void Resize(int pxW, int pxH, float dpi);

    void Fill(const RectF& r, Col c, float rad = 0);
    void Stroke(const RectF& r, Col c, float rad = 0, float w = 1);
    void Line(float x1, float y1, float x2, float y2, Col c, float w = 1);
    void Disc(float cx, float cy, float rad, Col c);
    void Ring(float cx, float cy, float rad, Col c, float w);
    void Arc(float cx, float cy, float rad, float startDeg, float sweepDeg, Col c, float w);
    void Text(const str& s, const RectF& r, FontId f, Col c, int align = 0, bool wrap = false, bool ellipsis = false, bool vcenter = false);
    float TextHeight(const str& s, float width, FontId f);
    float TextWidth(const str& s, FontId f);
    void Glyph(int icon, const RectF& dst, Col c);
    void Clip(const RectF& r);
    void Unclip();
    IDWriteTextLayout* Layout(const str& s, float w, float h, FontId f, bool wrap, bool ellipsis);
private:
    IDWriteTextFormat* fmt[FONT_COUNT] = {};
    ID2D1PathGeometry* geo[icons::I_COUNT] = {};
    IDWriteTextFormat* Format(FontId f);
    ID2D1PathGeometry* Geometry(int icon);
    void Brush(Col c) { br->SetColor(D2D1::ColorF(c.r, c.g, c.b, c.a * alpha)); }
    str family;
    float dpiV = 96.f;
    ID3D11Device* d3d = nullptr;
    IDXGIDevice* dxgi = nullptr;
    IDXGISwapChain1* sc = nullptr;
    IDCompositionDevice* dcomp = nullptr;
    IDCompositionTarget* dtarget = nullptr;
    IDCompositionVisual* dvisual = nullptr;
    ID2D1Device* d2dDev = nullptr;
    ID2D1Bitmap1* frame = nullptr;
    IWICImagingFactory* wic = nullptr;
    IWICBitmap* iconSrc = nullptr;
    std::map<int, ID2D1Bitmap*> iconCache;
};

// ---------------------------------------------------------------- widgets
struct Widget
{
    RectF r;
    bool visible = true, enabled = true, hover = false, down = false, focusable = false, focused = false;
    std::function<void()> onClick;
    virtual ~Widget() {}
    virtual void Draw(Canvas& c) = 0;
    virtual bool Hit(float x, float y) const { return visible && r.In(x, y); }
    virtual void Activate() { if (enabled && onClick) onClick(); }
    virtual void MouseDown(float, float, int) {}
    virtual void MouseMove(float, float, bool) {}
    virtual void MouseUp(float, float) {}
    virtual bool Key(UINT, bool, bool) { return false; }
    virtual bool Char(wchar_t) { return false; }
    virtual bool Wheel(float) { return false; }
    virtual void FocusChanged(bool) {}
    virtual bool Animating() const { return false; }
    virtual bool CaptureOnDown() const { return false; }
};

struct Label : Widget
{
    str text; FontId font = F14; Role role = &Theme::text; bool wrap = false, ellipsis = false; int align = 0; bool vcenter = false;
    Label(const str& t = L"", FontId f = F14, Role rl = &Theme::text) : text(t), font(f), role(rl) {}
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override { if (visible) c.Text(text, r, font, T.*role, align, wrap, ellipsis, vcenter); }
};

struct Card : Widget
{
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override;
};

struct IconW : Widget
{
    int icon = 0; Role role = &Theme::accentText;
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override { if (visible) c.Glyph(icon, r, T.*role); }
};

struct Disc : Widget       // WPF Ellipse + glyph (finish/error badges)
{
    int icon = 0; Role fill = &Theme::success; float glyphSize = 28;
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override;
};

struct AppIconW : Widget   // app icon (bitmap) or Box24 fallback glyph
{
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override;
};

enum class Appearance { Primary, Secondary, Transparent, Danger };
struct Button : Widget
{
    str text; Appearance look = Appearance::Secondary;
    Button() { focusable = true; }
    void Draw(Canvas& c) override;
    bool Key(UINT vk, bool, bool) override { if (vk == VK_SPACE || vk == VK_RETURN) { Activate(); return true; } return false; }
};

// 0..1 value that follows a target in about 0.18 s (used by toggles and checkboxes). The first call jumps straight to the target.
struct Anim
{
    float v = 0; ULONGLONG last = 0; bool init = false;
    float Step(bool on, float secs = 0.18f)
    {
        ULONGLONG now = GetTickCount64();
        if (!init) { init = true; v = on ? 1.f : 0.f; last = now; return v; }
        float dt = std::min(0.05f, (now - last) / 1000.f); last = now;
        float d = dt / secs;
        v = on ? std::min(1.f, v + d) : std::max(0.f, v - d);
        return v;
    }
    bool Active(bool on) const { return init && v != (on ? 1.f : 0.f); }
    static float Ease(float t) { float u = 1 - t; return 1 - u * u * u; }
};

struct Toggle : Widget
{
    bool on = false; std::function<void(bool)> changed; Anim anim;
    Toggle() { focusable = true; }
    bool Animating() const override { return anim.Active(on); }
    void Draw(Canvas& c) override;
    void Activate() override { if (!enabled) return; on = !on; if (changed) changed(on); }
    bool Key(UINT vk, bool, bool) override { if (vk == VK_SPACE) { Activate(); return true; } return false; }
};

struct Check : Widget
{
    bool on = false; str text; std::function<void(bool)> changed; Anim anim;
    Check() { focusable = true; }
    bool Animating() const override { return anim.Active(on); }
    void Draw(Canvas& c) override;
    void Activate() override { if (!enabled) return; on = !on; if (changed) changed(on); }
    bool Key(UINT vk, bool, bool) override { if (vk == VK_SPACE) { Activate(); return true; } return false; }
};

struct TextBox : Widget
{
    str text; int caret = 0, anchor = 0; float scroll = 0; std::function<void()> changed;
    ULONGLONG blinkBase = 0; bool dragging = false;
    TextBox() { focusable = true; }
    void SetText(const str& t, bool notify);
    void Draw(Canvas& c) override;
    void MouseDown(float x, float y, int clicks) override;
    void MouseMove(float x, float y, bool left) override;
    void MouseUp(float, float) override { dragging = false; }
    bool Key(UINT vk, bool ctrl, bool shift) override;
    bool Char(wchar_t ch) override;
    void FocusChanged(bool f) override { blinkBase = GetTickCount64(); (void)f; }
    bool Animating() const override { return focused; }
    bool CaptureOnDown() const override { return true; }
private:
    int IndexAt(float x);
    float XOf(int idx);
    void Insert(const str& s);
    void EraseSel();
    void Reveal();
    bool HasSel() const { return caret != anchor; }
    void Move(int to, bool extend) { caret = std::max(0, std::min((int)text.size(), to)); if (!extend) anchor = caret; blinkBase = GetTickCount64(); Reveal(); }
};

struct Bar : Widget        // ProgressBar, animated value
{
    float value = 0, from = 0, to = 0; ULONGLONG t0 = 0;
    bool Hit(float, float) const override { return false; }
    void Set(float v);
    void Draw(Canvas& c) override;
    bool Animating() const override;
};

struct Spinner : Widget
{
    bool Hit(float, float) const override { return false; }
    void Draw(Canvas& c) override;
    bool Animating() const override { return visible; }
};

// vertical scroll container; children live in content coordinates (origin at the container's top-left)
struct Scroller : Widget
{
    std::vector<Widget*> kids; float contentH = 0, offset = 0, target = 0; bool draggingThumb = false; float dragStartY = 0, dragStartOff = 0;
    ULONGLONG lastTick = 0;      // smooth (kinetic) scrolling: offset eases towards target
    std::function<void(Canvas&)> paintContent;   // optional custom content painter (origin translated)
    void Draw(Canvas& c) override;
    bool Hit(float x, float y) const override { return visible && r.In(x, y); }
    bool Wheel(float delta) override;
    void MouseDown(float x, float y, int) override;
    void MouseMove(float x, float y, bool left) override;
    void MouseUp(float, float) override { draggingThumb = false; }
    void ScrollToEnd() { target = std::max(0.0f, contentH - r.h); }
    void Clamp()
    {
        float mx = std::max(0.0f, contentH - r.h);
        offset = std::max(0.0f, std::min(offset, mx)); target = std::max(0.0f, std::min(target, mx));
    }
    bool Animating() const override
    {
        if (fabsf(target - offset) > 0.01f) return true;
        for (Widget* k : kids) if (k->Animating()) return true;
        return false;
    }
    Widget* Child(float x, float y);     // x,y in window coordinates
    bool CaptureOnDown() const override { return true; }
private:
    RectF Thumb() const;
};

}}  // namespace msis::ui

// Page area shared by the window and the pages (the sidebar can be removed from the script).
namespace msis {
struct Layout { float left = 296, width = 588; bool sidebar = true; };
extern Layout g_L;
}

// ---------------------------------------------------------------- wizard model (wizard.cpp) shared with window.cpp
namespace msis {

class Wizard;
struct Step { str key, title; int icon = 0; bool current = false, done = false, failed = false; };
struct FlowItem { PageId type = PageId::Welcome; const PageDef* def = nullptr; int step = -1; };

// install progress shared by all progress pages (several pages can show one install)
struct ProgState
{
    int total = 0, done = 0, ticksPerData = 0, percent = 0;
    bool backward = false, scripting = false, dataTicks = false, cancelling = false, cancelAllowed = true, started = false;
    bool phaseInstallShown = false, phasePostShown = false, savingShown = false, undoShown = false;
    str curAction;
};

// Wizard text: {app} {version} {publisher} {dir} are filled in. Msg() looks up [Messages] first, then uses the default.
str Subst(const str& s);
str Msg(const wchar_t* key, const str& def);

class Page
{
public:
    Wizard* wz = nullptr;
    const PageDef* def = nullptr;           // the [Pages] line this page came from (may be null)
    std::vector<std::unique_ptr<ui::Widget>> own;
    std::vector<ui::Widget*> top;           // hit-testable / drawn in order
    virtual ~Page() {}
    virtual str Title() = 0;
    virtual str Subtitle() { return L""; }
    virtual str NextLabel();
    str PT(const wchar_t* key, const str& d) { return def && !def->title.empty() ? Subst(def->title) : Msg(key, d); }     // title
    str PS(const wchar_t* key, const str& d) { return def && !def->subtitle.empty() ? Subst(def->subtitle) : Msg(key, d); } // subtitle
    virtual bool ShowBack() { return true; }
    virtual bool ShowNext() { return true; }
    virtual bool ShowCancel() { return true; }
    virtual bool CanNext() { return true; }
    virtual str CancelPrompt() { return L"Nothing is installed yet."; }
    virtual void Build() {}
    virtual void Enter() {}
    virtual bool Next() { return true; }
    virtual void CancelConfirmed();
    virtual void Tick() {}
    virtual void OnMsi(const MsiMsg&) {}
    virtual void Draw(ui::Canvas& c) { for (auto* w : top) if (w->visible) w->Draw(c); }
    virtual void Focusables(std::vector<ui::Widget*>& out) { for (auto* w : top) if (w->visible && w->enabled && w->focusable) out.push_back(w); }
    template <class T> T* Add() { T* w = new T(); own.emplace_back(w); top.push_back(w); return w; }
    template <class T> T* AddUnlisted() { T* w = new T(); own.emplace_back(w); return w; }
    void Changed();
};

class Wizard
{
public:
    std::vector<FlowItem> flow;
    std::vector<Step> steps;
    ProgState ps;
    int idx = -1;
    PageId cur = PageId::Welcome;
    std::unique_ptr<Page> page;
    str error; bool wasCancelled = false;
    ui::Canvas* cv = nullptr;
    HWND hwnd = nullptr;
    ULONGLONG finishAt = 0;
    std::function<void()> onNavigated, onChanged;
    std::function<void(int)> onExit;

    void Init();
    void Start();
    void Next();
    void Back();
    void ShowFinished();
    void ShowError(const str& msg, bool cancelled);
    void RequestExit(int code) { if (onExit) onExit(code); }
    void Changed() { if (onChanged) onChanged(); }
    void Tick();
    void OnMsi(const MsiMsg& m);
    bool BeforeInstall() const { return idx >= 0 && idx + 1 < (int)flow.size() && flow[idx + 1].type == PageId::Progress; }
private:
    void Go(int index);
    void UpdateSteps(bool error);
    void RouteProgress(int group);
    std::unique_ptr<Page> Create(const FlowItem& item);
};

}  // namespace msis
