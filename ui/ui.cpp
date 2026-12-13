// ui.cpp - Direct2D/DirectWrite rendering and widget implementations.
#include "ui.h"
#include <cmath>
#include <cwchar>

namespace msis { namespace ui {

Theme T;
static Canvas* gC = nullptr;

Col Argb(unsigned v) { return { ((v >> 16) & 255) / 255.f, ((v >> 8) & 255) / 255.f, (v & 255) / 255.f, ((v >> 24) & 255) / 255.f }; }
Col Rgb(int r, int g, int b, float a) { return { r / 255.f, g / 255.f, b / 255.f, a }; }

// ---------------------------------------------------------------- theme
static void RgbToHsv(float r, float g, float b, float& h, float& s, float& v)
{
    float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn;
    v = mx; s = mx <= 0 ? 0 : d / mx; h = 0;
    if (d > 0)
    {
        if (mx == r) h = fmodf((g - b) / d, 6.f); else if (mx == g) h = (b - r) / d + 2; else h = (r - g) / d + 4;
        h *= 60; if (h < 0) h += 360;
    }
}
static Col HsvToRgb(float h, float s, float v)
{
    float c = v * s, x = c * (1 - fabsf(fmodf(h / 60.f, 2.f) - 1)), m = v - c, r = 0, g = 0, b = 0;
    int i = (int)(h / 60.f) % 6;
    switch (i) { case 0: r = c; g = x; break; case 1: r = x; g = c; break; case 2: g = c; b = x; break; case 3: g = x; b = c; break; case 4: r = x; b = c; break; default: r = c; b = x; }
    return { r + m, g + m, b + m, 1 };
}
static Col Shift(Col c, float dv, float ds)     // WPF-UI accent derivation: HSV value/saturation in percent
{
    float h, s, v; RgbToHsv(c.r, c.g, c.b, h, s, v);
    v = std::max(0.f, std::min(1.f, v + dv / 100.f)); s = std::max(0.f, std::min(1.f, s + ds / 100.f));
    return HsvToRgb(h, s, v);
}
static Col Sys(int idx) { DWORD c = GetSysColor(idx); return Rgb(GetRValue(c), GetGValue(c), GetBValue(c)); }
static Col A(Col c, float a) { c.a = a; return c; }
static Col Fade(Col c, float k) { c.a *= k; return c; }                       // scale the alpha
static Col Mix(Col a, Col b, float p) { return { a.r + (b.r - a.r) * p, a.g + (b.g - a.g) * p, a.b + (b.b - a.b) * p, a.a + (b.a - a.a) * p }; }

void Theme::Load(bool backdropActive)
{
    hc = HighContrastOn();
    dark = hc ? true : WantDark();
    backdrop = backdropActive && !hc;
    unsigned char r = 0, g = 0x78, b = 0xD4;
    AccentRgb(r, g, b);
    Col base = Rgb(r, g, b);
    white = Rgb(255, 255, 255);
    overlay = Argb(0x99000000);
    if (hc)
    {
        Col w = Sys(COLOR_WINDOW), t = Sys(COLOR_WINDOWTEXT), hi = Sys(COLOR_HIGHLIGHT), hit = Sys(COLOR_HIGHLIGHTTEXT);
        bg = w; text = t; textSec = t; textTer = t; textDis = Sys(COLOR_GRAYTEXT); onAccent = hit;
        ctrl = w; ctrlHover = A(t, .15f); ctrlPress = A(t, .3f); ctrlDis = w; ctrlStroke = t; ctrlStrong = t;
        card = w; cardStroke = t; accent = hi; accentHover = hi; accentPress = hi; accentSec = hi; accentText = Sys(COLOR_HOTLIGHT);
        success = Sys(COLOR_HOTLIGHT); critical = t; caution = t; checkFill = w; inputFocus = w; sidebarStroke = t;
        return;
    }
    if (dark)
    {
        text = Argb(0xFFFFFFFF); textSec = Argb(0xC5FFFFFF); textTer = Argb(0x87FFFFFF); textDis = Argb(0x5DFFFFFF); onAccent = Argb(0xFF000000);
        ctrl = Argb(0x0FFFFFFF); ctrlHover = Argb(0x15FFFFFF); ctrlPress = Argb(0x08FFFFFF); ctrlDis = Argb(0x0BFFFFFF);
        ctrlStroke = Argb(0x18FFFFFF); ctrlStrong = Argb(0x8BFFFFFF);
        card = Argb(0x0FFFFFFF); cardStroke = Argb(0x19000000);
        Col p = Shift(base, 15, -12), s = Shift(base, 30, -24), t3 = Shift(base, 45, -36);
        accent = p; accentSec = s; accentText = t3;
        success = Argb(0xFF6CCB5F); critical = Argb(0xFFFF99A4); caution = Argb(0xFFFCE100);
        bg = Argb(0xFF202020); checkFill = Argb(0x19000000); inputFocus = Argb(0xB31E1E1E); sidebarStroke = Argb(0x0AFFFFFF);
    }
    else
    {
        text = Argb(0xE4000000); textSec = Argb(0x9E000000); textTer = Argb(0x72000000); textDis = Argb(0x5C000000); onAccent = Argb(0xFFFFFFFF);
        ctrl = Argb(0xB3FFFFFF); ctrlHover = Argb(0x80F9F9F9); ctrlPress = Argb(0x4DF9F9F9); ctrlDis = Argb(0x4DF9F9F9);
        ctrlStroke = Argb(0x0F000000); ctrlStrong = Argb(0x72000000);
        card = Argb(0xB3FFFFFF); cardStroke = Argb(0x0F000000);
        Col p = Shift(base, -5, 0), s = Shift(base, -10, 0), t3 = Shift(base, -15, 0);
        accent = p; accentSec = s; accentText = t3;
        success = Argb(0xFF0F7B0F); critical = Argb(0xFFC42B1C); caution = Argb(0xFF9D5D00);
        bg = Argb(0xFFF3F3F3); checkFill = Argb(0x0F000000); inputFocus = Argb(0xFFFFFFFF); sidebarStroke = Argb(0x0F000000);
    }
    accentHover = A(accent, .9f); accentPress = A(accent, .8f);
}

// ---------------------------------------------------------------- canvas
struct FontSpec { float size; bool bold; float line; bool mono; };
static const FontSpec kFonts[FONT_COUNT] = {
    { 12, false, 16, false }, { 12, false, 16, true }, { 14, false, 19, false }, { 14, true, 19, false }, { 16, true, 21, false },
    { 17, true, 23, false }, { 18, true, 24, false }, { 20, true, 27, false }, { 22, true, 29, false }, { 26, true, 35, false }, { 30, true, 40, false } };

bool Canvas::Init(HWND hwnd, int w, int h, float dpi)
{
    gC = this;
    if (!fac && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void**)&fac))) return false;
    if (!dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dw))) return false;
    if (family.empty())
    {
        family = L"Segoe UI";
        IDWriteFontCollection* col = nullptr;
        if (SUCCEEDED(dw->GetSystemFontCollection(&col, FALSE)) && col)
        {
            UINT32 idx; BOOL ex = FALSE;
            if (SUCCEEDED(col->FindFamilyName(L"Segoe UI Variable Text", &idx, &ex)) && ex) family = L"Segoe UI Variable Text";
            col->Release();
        }
    }
    scale = dpi / 96.f; dpiV = dpi;
    // Direct3D device (hardware, WARP as fallback) shared by DXGI, DirectComposition and Direct2D.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr);
    if (FAILED(hr) || FAILED(d3d->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi))) return false;
    IDXGIAdapter* adapter = nullptr; IDXGIFactory2* factory = nullptr;
    if (FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory))) { if (adapter) adapter->Release(); return false; }
    adapter->Release();
    // The swap chain is presented through a DirectComposition visual: with premultiplied alpha, transparent pixels show
    // what DWM puts behind the window (Mica / Acrylic). A window with a GDI redirection surface would paint that over it.
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = std::max(1, w); d.Height = std::max(1, h); d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = opaque ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
    hr = factory->CreateSwapChainForComposition(dxgi, &d, nullptr, &sc);
    factory->Release();
    if (FAILED(hr)) return false;
    if (FAILED(DCompositionCreateDevice(dxgi, __uuidof(IDCompositionDevice), (void**)&dcomp))) return false;
    if (FAILED(dcomp->CreateTargetForHwnd(hwnd, TRUE, &dtarget)) || FAILED(dcomp->CreateVisual(&dvisual))) return false;
    if (FAILED(dvisual->SetContent(sc)) || FAILED(dtarget->SetRoot(dvisual)) || FAILED(dcomp->Commit())) return false;
    if (FAILED(fac->CreateDevice(dxgi, &d2dDev)) || FAILED(d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &rt))) return false;
    rt->SetDpi(dpi, dpi);
    rt->SetTextAntialiasMode(opaque ? D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE : D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br))) return false;
    return true;
}

bool Canvas::Begin()
{
    if (!rt || !sc) return false;
    IDXGISurface* surf = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf))) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, opaque ? D2D1_ALPHA_MODE_IGNORE : D2D1_ALPHA_MODE_PREMULTIPLIED), dpiV, dpiV);
    HRESULT hr = rt->CreateBitmapFromDxgiSurface(surf, &bp, &frame);
    surf->Release();
    if (FAILED(hr)) return false;
    rt->SetTarget(frame);
    rt->BeginDraw();
    return true;
}

HRESULT Canvas::End()
{
    HRESULT hr = rt->EndDraw();
    rt->SetTarget(nullptr);
    if (frame) { frame->Release(); frame = nullptr; }
    if (SUCCEEDED(hr)) hr = sc->Present(1, 0);
    return hr;
}

void Canvas::Release()
{
    if (rt) rt->SetTarget(nullptr);
    if (frame) { frame->Release(); frame = nullptr; }
    if (br) { br->Release(); br = nullptr; }
    for (auto& kv : iconCache) if (kv.second) kv.second->Release();
    iconCache.clear();
    if (rt) { rt->Release(); rt = nullptr; }
    if (d2dDev) { d2dDev->Release(); d2dDev = nullptr; }
    if (dvisual) { dvisual->Release(); dvisual = nullptr; }
    if (dtarget) { dtarget->Release(); dtarget = nullptr; }
    if (dcomp) { dcomp->Release(); dcomp = nullptr; }
    if (sc) { sc->Release(); sc = nullptr; }
    if (dxgi) { dxgi->Release(); dxgi = nullptr; }
    if (d3d) { d3d->Release(); d3d = nullptr; }
}

Canvas::~Canvas() { if (iconSrc) iconSrc->Release(); if (wic) wic->Release(); }

void Canvas::SetIcon(const std::vector<unsigned char>& d)
{
    if (d.empty() || iconSrc) return;
    if (!wic && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return;
    IWICStream* st = nullptr; IWICBitmapDecoder* dec = nullptr;
    if (SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)d.data(), (DWORD)d.size())) &&
        SUCCEEDED(wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)))
    {
        UINT n = 0; dec->GetFrameCount(&n);
        IWICBitmapFrameDecode* best = nullptr; UINT bw = 0;
        for (UINT i = 0; i < n; i++)
        {
            IWICBitmapFrameDecode* f = nullptr;
            if (FAILED(dec->GetFrame(i, &f))) continue;
            UINT w = 0, h = 0; f->GetSize(&w, &h);
            if (w > bw) { if (best) best->Release(); best = f; bw = w; } else f->Release();
        }
        if (best)
        {
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(best, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut)))
                wic->CreateBitmapFromSource(conv, WICBitmapCacheOnLoad, &iconSrc);
            if (conv) conv->Release();
            best->Release();
        }
    }
    if (dec) dec->Release();
    if (st) st->Release();
}

// Draws the app icon pre-scaled (Fant) to the exact device-pixel size so it stays sharp at any DPI.
void Canvas::DrawIcon(const RectF& d)
{
    if (!iconSrc || !rt || !wic) return;
    UINT sw = 0, sh = 0; iconSrc->GetSize(&sw, &sh);
    if (!sw || !sh) return;
    float fit = std::min(d.w * scale / sw, d.h * scale / sh);
    int pw = std::max(1, (int)(sw * fit + 0.5f)), ph = std::max(1, (int)(sh * fit + 0.5f));
    int key = pw * 10000 + ph;
    ID2D1Bitmap* bmp = nullptr;
    auto it = iconCache.find(key);
    if (it != iconCache.end()) bmp = it->second;
    else
    {
        IWICBitmapScaler* sc = nullptr;
        if (SUCCEEDED(wic->CreateBitmapScaler(&sc)))
        {
            if (SUCCEEDED(sc->Initialize(iconSrc, pw, ph, WICBitmapInterpolationModeFant))) rt->CreateBitmapFromWicBitmap(sc, nullptr, &bmp);
            sc->Release();
        }
        iconCache[key] = bmp;
    }
    if (!bmp) return;
    float x = Snap(d.x + (d.w - pw / scale) / 2), y = Snap(d.y + (d.h - ph / scale) / 2);
    rt->DrawBitmap(bmp, D2D1::RectF(x, y, x + pw / scale, y + ph / scale), alpha, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
}

void Canvas::Resize(int w, int h, float dpi)
{
    scale = dpi / 96.f; dpiV = dpi;
    if (!rt || !sc) return;
    rt->SetTarget(nullptr);
    if (frame) { frame->Release(); frame = nullptr; }
    rt->SetDpi(dpi, dpi);
    sc->ResizeBuffers(0, std::max(1, w), std::max(1, h), DXGI_FORMAT_UNKNOWN, 0);
}

void Canvas::Fill(const RectF& r, Col c, float rad)
{
    if (c.a <= 0 || r.w <= 0 || r.h <= 0) return;
    Brush(c);
    if (rad > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.right(), r.bottom()), rad, rad), br);
    else rt->FillRectangle(D2D1::RectF(r.x, r.y, r.right(), r.bottom()), br);
}

void Canvas::Stroke(const RectF& r, Col c, float rad, float w)
{
    if (c.a <= 0) return;
    Brush(c);
    float h = w / 2;
    D2D1_RECT_F q = D2D1::RectF(r.x + h, r.y + h, r.right() - h, r.bottom() - h);
    if (rad > 0) rt->DrawRoundedRectangle(D2D1::RoundedRect(q, std::max(0.f, rad - h), std::max(0.f, rad - h)), br, w);
    else rt->DrawRectangle(q, br, w);
}

void Canvas::Line(float x1, float y1, float x2, float y2, Col c, float w)
{
    Brush(c); rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), br, w);
}

void Canvas::Disc(float cx, float cy, float rad, Col c)
{
    if (c.a <= 0) return;
    Brush(c); rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), br);
}

void Canvas::Ring(float cx, float cy, float rad, Col c, float w)
{
    Brush(c); rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad - w / 2, rad - w / 2), br, w);
}

void Canvas::Arc(float cx, float cy, float rad, float startDeg, float sweepDeg, Col c, float w)
{
    const float k = 3.14159265f / 180.f;
    D2D1_POINT_2F p0 = D2D1::Point2F(cx + rad * cosf(startDeg * k), cy + rad * sinf(startDeg * k));
    D2D1_POINT_2F p1 = D2D1::Point2F(cx + rad * cosf((startDeg + sweepDeg) * k), cy + rad * sinf((startDeg + sweepDeg) * k));
    ID2D1PathGeometry* g = nullptr;
    if (FAILED(fac->CreatePathGeometry(&g))) return;
    ID2D1GeometrySink* s = nullptr;
    if (SUCCEEDED(g->Open(&s)))
    {
        s->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
        s->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(rad, rad), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                  sweepDeg > 180 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        s->EndFigure(D2D1_FIGURE_END_OPEN);
        s->Close(); s->Release();
        ID2D1StrokeStyle* ss = nullptr;
        fac->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &ss);
        Brush(c); rt->DrawGeometry(g, br, w, ss);
        if (ss) ss->Release();
    }
    g->Release();
}

IDWriteTextFormat* Canvas::Format(FontId f)
{
    if (fmt[f]) return fmt[f];
    const FontSpec& s = kFonts[f];
    dw->CreateTextFormat(s.mono ? L"Consolas" : family.c_str(), nullptr, s.bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, s.size, L"en-us", &fmt[f]);
    return fmt[f];
}

IDWriteTextLayout* Canvas::Layout(const str& s, float w, float h, FontId f, bool wrap, bool ellipsis)
{
    IDWriteTextFormat* tf = Format(f);
    if (!tf) return nullptr;
    IDWriteTextLayout* l = nullptr;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), tf, std::max(1.f, w), std::max(1.f, h), &l))) return nullptr;
    l->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    float lh = kFonts[f].line;
    l->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lh, floorf(lh * 0.8f + 0.5f));
    if (ellipsis)
    {
        DWRITE_TRIMMING t = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        IDWriteInlineObject* sign = nullptr;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(tf, &sign))) { l->SetTrimming(&t, sign); sign->Release(); }
    }
    return l;
}

void Canvas::Text(const str& s, const RectF& r, FontId f, Col c, int align, bool wrap, bool ellipsis, bool vcenter)
{
    if (s.empty() || c.a <= 0) return;
    IDWriteTextLayout* l = Layout(s, r.w, r.h, f, wrap, ellipsis);
    if (!l) return;
    l->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
    float y = r.y;
    if (vcenter)
    {
        DWRITE_TEXT_METRICS m; l->GetMetrics(&m);
        y = r.y + (r.h - m.height) / 2;
    }
    Brush(c);
    rt->DrawTextLayout(D2D1::Point2F(Snap(r.x), Snap(y)), l, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    l->Release();
}

float Canvas::TextHeight(const str& s, float width, FontId f)
{
    if (s.empty()) return kFonts[f].line;
    IDWriteTextLayout* l = Layout(s, width, 100000, f, true, false);
    if (!l) return kFonts[f].line;
    DWRITE_TEXT_METRICS m; l->GetMetrics(&m); l->Release();
    return m.height;
}

float Canvas::TextWidth(const str& s, FontId f)
{
    if (s.empty()) return 0;
    IDWriteTextLayout* l = Layout(s, 100000, 100, f, false, false);
    if (!l) return 0;
    DWRITE_TEXT_METRICS m; l->GetMetrics(&m); l->Release();
    return m.widthIncludingTrailingWhitespace;
}

ID2D1PathGeometry* Canvas::Geometry(int icon)
{
    if (geo[icon]) return geo[icon];
    const icons::Icon& ic = icons::kIcons[icon];
    ID2D1PathGeometry* g = nullptr;
    if (FAILED(fac->CreatePathGeometry(&g))) return nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(g->Open(&s))) { g->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    bool open = false; D2D1_POINT_2F start = {}, cur = {};
    auto begin = [&]() { if (!open) { s->BeginFigure(cur, D2D1_FIGURE_BEGIN_FILLED); start = cur; open = true; } };
    for (int i = 0; i < ic.n;)
    {
        int cmd = (int)ic.d[i++];
        if (cmd == 0) { if (open) { s->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; } cur = D2D1::Point2F(ic.d[i], ic.d[i + 1]); i += 2; begin(); }
        else if (cmd == 1) { begin(); cur = D2D1::Point2F(ic.d[i], ic.d[i + 1]); i += 2; s->AddLine(cur); }
        else if (cmd == 2) { begin(); s->AddBezier(D2D1::BezierSegment(D2D1::Point2F(ic.d[i], ic.d[i + 1]), D2D1::Point2F(ic.d[i + 2], ic.d[i + 3]), D2D1::Point2F(ic.d[i + 4], ic.d[i + 5]))); cur = D2D1::Point2F(ic.d[i + 4], ic.d[i + 5]); i += 6; }
        else { if (open) { s->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; cur = start; } }
    }
    if (open) s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close(); s->Release();
    geo[icon] = g;
    return g;
}

void Canvas::Glyph(int icon, const RectF& dst, Col c)
{
    ID2D1PathGeometry* g = Geometry(icon);
    if (!g) return;
    float box = icons::kIcons[icon].box, sx = dst.w / box, sy = dst.h / box;
    D2D1_MATRIX_3X2_F old; rt->GetTransform(&old);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(dst.x, dst.y) * old);
    Brush(c); rt->FillGeometry(g, br);
    rt->SetTransform(old);
}

void Canvas::Clip(const RectF& r) { rt->PushAxisAlignedClip(D2D1::RectF(r.x, r.y, r.right(), r.bottom()), D2D1_ANTIALIAS_MODE_ALIASED); }
void Canvas::Unclip() { rt->PopAxisAlignedClip(); }

// ---------------------------------------------------------------- widgets
static void FocusRing(Canvas& c, const RectF& r, float rad)
{
    if (!c.focusVisible) return;
    RectF o{ r.x - 3, r.y - 3, r.w + 6, r.h + 6 };
    c.Stroke(o, T.text, rad + 2, 2);
}

void Card::Draw(Canvas& c)
{
    if (!visible) return;
    c.Fill(r, T.card, 8);
    c.Stroke(r, T.cardStroke, 8, 1);
}

void Disc::Draw(Canvas& c)
{
    if (!visible) return;
    float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    c.Disc(cx, cy, r.w / 2, T.*fill);
    c.Glyph(icon, { cx - glyphSize / 2, cy - glyphSize / 2, glyphSize, glyphSize }, T.hc ? T.onAccent : T.white);
}

void AppIconW::Draw(Canvas& c)
{
    if (!visible) return;
    if (c.HasIcon()) c.DrawIcon(r);
    else
    {
        float g = r.w * 0.75f;
        c.Glyph(icons::I_box24, { r.x + (r.w - g) / 2, r.y + (r.h - g) / 2, g, g }, T.accentText);
    }
}

void Button::Draw(Canvas& c)
{
    if (!visible) return;
    Col fill{}, stroke{}, fg = T.text;
    bool dis = !enabled;
    switch (look)
    {
    case Appearance::Primary:
        fill = dis ? T.ctrlDis : (down ? T.accentPress : hover ? T.accentHover : T.accent);
        fg = dis ? T.textDis : (down ? A(T.onAccent, .7f) : T.onAccent);
        break;
    case Appearance::Danger:
        fill = dis ? T.ctrlDis : (down ? A(T.critical, .8f) : hover ? A(T.critical, .9f) : T.critical);
        fg = dis ? T.textDis : T.onAccent;
        break;
    case Appearance::Transparent:
        fill = dis ? Col{} : (down ? T.ctrlPress : hover ? T.ctrlHover : Col{});
        stroke = T.ctrlStroke; fg = dis ? T.textDis : (down ? T.textSec : T.text);
        break;
    default:
        fill = dis ? T.ctrlDis : (down ? T.ctrlPress : hover ? T.ctrlHover : T.ctrl);
        stroke = T.ctrlStroke; fg = dis ? T.textDis : (down ? T.textSec : T.text);
    }
    c.Fill(r, fill, 4);
    if (stroke.a > 0) c.Stroke(r, stroke, 4, 1);
    c.Text(text, r, F14, fg, 1, false, false, true);
    if (focused) FocusRing(c, r, 4);
}

void Toggle::Draw(Canvas& c)
{
    if (!visible) return;
    float dim = enabled ? 1.f : .5f, old = c.alpha; c.alpha *= dim;
    RectF t{ r.x, r.y, 40, 20 };
    float p = Anim::Ease(anim.Step(on));                       // 0 = off, 1 = on; the thumb slides and the colours cross-fade
    c.Fill(t, hover ? T.ctrlHover : T.ctrl, 10);
    c.Fill(t, Fade(hover ? T.accentHover : T.accent, p), 10);
    c.Stroke(t, Fade(T.ctrlStrong, 1 - p), 10, 1);
    float thumb = (down ? 14.f : 12.f) + 2.f * sinf(p * 3.14159265f);     // stretches a little while it moves
    c.Disc(t.x + 10 + 20 * p, t.y + 10, thumb / 2, Mix(T.textSec, T.onAccent, p));
    if (focused) FocusRing(c, t, 10);
    c.alpha = old;
}

void Check::Draw(Canvas& c)
{
    if (!visible) return;
    RectF box{ r.x, r.y + (r.h - 22) / 2, 22, 22 };
    float p = Anim::Ease(anim.Step(on));                       // the box fills and the tick grows in
    float dimOld = c.alpha; if (!enabled) c.alpha *= .5f;
    c.Fill(box, Fade(hover ? T.ctrlHover : T.checkFill, 1 - p), 4);
    c.Stroke(box, Fade(T.ctrlStrong, 1 - p), 4, 1);
    c.Fill(box, Fade(down ? T.accentPress : hover ? T.accentHover : T.accent, p), 4);
    if (p > 0.01f)
    {
        float g = 14.f * (0.55f + 0.45f * p), a0 = c.alpha;
        c.alpha *= p;
        c.Glyph(icons::I_checkmark16, { box.x + 11 - g / 2, box.y + 11 - g / 2, g, g }, T.onAccent);
        c.alpha = a0;
    }
    c.alpha = dimOld;
    c.Text(text, { box.right() + 8, r.y, r.w - 30, r.h }, F14, enabled ? T.text : T.textDis, 0, false, false, true);
    if (focused) FocusRing(c, box, 4);
}

// ---- TextBox
static int PrevWord(const str& s, int i) { while (i > 0 && iswspace(s[i - 1])) i--; while (i > 0 && !iswspace(s[i - 1])) i--; return i; }
static int NextWord(const str& s, int i) { int n = (int)s.size(); while (i < n && !iswspace(s[i])) i++; while (i < n && iswspace(s[i])) i++; return i; }

float TextBox::XOf(int idx)
{
    IDWriteTextLayout* l = gC->Layout(text.empty() ? L" " : text, 100000, r.h, F14, false, false);
    if (!l) return 0;
    float x = 0, y = 0; DWRITE_HIT_TEST_METRICS m;
    if (!text.empty()) l->HitTestTextPosition((UINT32)idx, FALSE, &x, &y, &m);
    l->Release();
    return x;
}

int TextBox::IndexAt(float px)
{
    if (text.empty()) return 0;
    IDWriteTextLayout* l = gC->Layout(text, 100000, r.h, F14, false, false);
    if (!l) return 0;
    BOOL trailing = FALSE, inside = FALSE; DWRITE_HIT_TEST_METRICS m;
    l->HitTestPoint(px, 5, &trailing, &inside, &m);
    l->Release();
    int i = (int)m.textPosition + (trailing ? 1 : 0);
    return std::max(0, std::min((int)text.size(), i));
}

void TextBox::Reveal()
{
    if (r.w <= 22) { scroll = 0; return; }
    float vis = r.w - 22, x = XOf(caret);
    if (x - scroll > vis) scroll = x - vis;
    if (x - scroll < 0) scroll = x;
    if (scroll < 0) scroll = 0;
}

void TextBox::SetText(const str& t, bool notify)
{
    text = t; caret = anchor = (int)t.size(); scroll = 0; Reveal();
    if (notify && changed) changed();
}

void TextBox::EraseSel()
{
    if (!HasSel()) return;
    int a = std::min(caret, anchor), b = std::max(caret, anchor);
    text.erase(a, b - a); caret = anchor = a;
}

void TextBox::Insert(const str& s)
{
    EraseSel();
    text.insert(caret, s); caret += (int)s.size(); anchor = caret;
    blinkBase = GetTickCount64(); Reveal();
    if (changed) changed();
}

bool TextBox::Char(wchar_t ch)
{
    if (ch < 32 || ch == 127) return false;
    Insert(str(1, ch));
    return true;
}

static str ClipGet()
{
    str s;
    if (OpenClipboard(nullptr))
    {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) { const wchar_t* p = (const wchar_t*)GlobalLock(h); if (p) { s = p; GlobalUnlock(h); } }
        CloseClipboard();
    }
    return s;
}
static void ClipSet(const str& s)
{
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (g) { memcpy(GlobalLock(g), s.c_str(), (s.size() + 1) * sizeof(wchar_t)); GlobalUnlock(g); SetClipboardData(CF_UNICODETEXT, g); }
    CloseClipboard();
}

bool TextBox::Key(UINT vk, bool ctrl, bool shift)
{
    int n = (int)text.size();
    switch (vk)
    {
    case VK_LEFT: Move(ctrl ? PrevWord(text, caret) : (HasSel() && !shift ? std::min(caret, anchor) : caret - 1), shift); return true;
    case VK_RIGHT: Move(ctrl ? NextWord(text, caret) : (HasSel() && !shift ? std::max(caret, anchor) : caret + 1), shift); return true;
    case VK_HOME: Move(0, shift); return true;
    case VK_END: Move(n, shift); return true;
    case VK_BACK:
        if (HasSel()) EraseSel(); else if (caret > 0) { int to = ctrl ? PrevWord(text, caret) : caret - 1; text.erase(to, caret - to); caret = anchor = to; } else return true;
        Reveal(); if (changed) changed(); return true;
    case VK_DELETE:
        if (HasSel()) EraseSel(); else if (caret < n) { int to = ctrl ? NextWord(text, caret) : caret + 1; text.erase(caret, to - caret); } else return true;
        Reveal(); if (changed) changed(); return true;
    case 'A': if (ctrl) { anchor = 0; caret = n; return true; } break;
    case 'C': if (ctrl) { if (HasSel()) ClipSet(text.substr(std::min(caret, anchor), std::abs(caret - anchor))); return true; } break;
    case 'X': if (ctrl) { if (HasSel()) { ClipSet(text.substr(std::min(caret, anchor), std::abs(caret - anchor))); EraseSel(); Reveal(); if (changed) changed(); } return true; } break;
    case 'V': if (ctrl) { str s = ClipGet(); str t; for (wchar_t ch : s) if (ch >= 32) t += ch; if (!t.empty()) Insert(t); return true; } break;
    }
    return false;
}

void TextBox::MouseDown(float x, float, int clicks)
{
    int i = IndexAt(x - r.x - 11 + scroll);
    if (clicks >= 2)
    {
        int a = i, b = i;
        while (a > 0 && !iswspace(text[a - 1])) a--;
        while (b < (int)text.size() && !iswspace(text[b])) b++;
        anchor = a; caret = b;
    }
    else { caret = i; if (!(GetKeyState(VK_SHIFT) & 0x8000)) anchor = i; }
    dragging = true; blinkBase = GetTickCount64();
}

void TextBox::MouseMove(float x, float, bool left)
{
    if (!dragging || !left) return;
    caret = IndexAt(x - r.x - 11 + scroll); Reveal();
}

void TextBox::Draw(Canvas& c)
{
    if (!visible) return;
    c.Fill(r, focused ? T.inputFocus : (hover ? T.ctrlHover : T.ctrl), 4);
    c.Stroke(r, T.ctrlStroke, 4, 1);
    if (focused) c.Fill({ r.x + 2, r.bottom() - 2, r.w - 4, 2 }, T.accent, 1);
    else c.Fill({ r.x + 3, r.bottom() - 1, r.w - 6, 1 }, T.ctrlStrong, 0);
    RectF inner{ r.x + 11, r.y + 1, r.w - 22, r.h - 3 };
    c.Clip(inner);
    float tx = inner.x - scroll, ty = r.y + (r.h - 19) / 2;
    if (focused && HasSel())
    {
        float a = XOf(std::min(caret, anchor)), b = XOf(std::max(caret, anchor));
        c.Fill({ tx + a, ty - 1, b - a, 21 }, A(T.accent, 0.55f), 2);
    }
    c.Text(text, { tx, ty, 100000, 19 }, F14, T.text, 0, false, false, false);
    if (focused && (((GetTickCount64() - blinkBase) / 530) % 2 == 0))
    {
        float cx = tx + XOf(caret);
        c.Fill({ std::floor(cx), ty, 1, 19 }, T.text, 0);
    }
    c.Unclip();
    if (focused) FocusRing(c, r, 4);
}

// ---- Bar / Spinner
void Bar::Set(float v)
{
    float cur = value; if (t0) { float p = std::min(1.f, (GetTickCount64() - t0) / 260.f); p = 1 - powf(1 - p, 3); cur = from + (to - from) * p; }
    from = cur; to = v; t0 = GetTickCount64();
}
bool Bar::Animating() const { return t0 && GetTickCount64() - t0 < 300; }
void Bar::Draw(Canvas& c)
{
    if (!visible) return;
    float cur = to;
    if (t0) { float p = std::min(1.f, (GetTickCount64() - t0) / 260.f); p = 1 - powf(1 - p, 3); cur = from + (to - from) * p; }
    value = cur;
    float cy = r.y + r.h / 2;
    c.Fill({ r.x, cy - 1, r.w, 2 }, T.ctrlStrong, 1);
    float w = r.w * std::max(0.f, std::min(100.f, cur)) / 100.f;
    if (w > 0.5f) c.Fill({ r.x, cy - 2, std::max(w, 4.f), 4 }, T.accent, 2);
}

void Spinner::Draw(Canvas& c)
{
    if (!visible) return;
    float t = (GetTickCount64() % 1400) / 1400.f;
    float start = t * 360.f, sweep = 60.f + 180.f * (0.5f - 0.5f * cosf(t * 6.2831853f));
    c.Arc(r.x + r.w / 2, r.y + r.h / 2, r.w / 2 - 1.5f, start, sweep, T.accent, 2.f);
}

// ---- Scroller
RectF Scroller::Thumb() const
{
    if (contentH <= r.h + 0.5f) return {};
    float th = std::max(24.f, r.h * r.h / contentH);
    float ty = r.y + (r.h - th) * (offset / (contentH - r.h));
    return { r.right() - 8, ty, 6, th };
}

void Scroller::Draw(Canvas& c)
{
    if (!visible) return;
    Clamp();
    // Smooth, kinetic scrolling like Notepad: the wheel moves a target and the view glides to it, so quick flicks add up.
    {
        ULONGLONG now = GetTickCount64();
        float dt = lastTick ? std::min(0.05f, (now - lastTick) / 1000.f) : 0.f; lastTick = now;
        float diff = target - offset;
        if (draggingThumb || fabsf(diff) < 0.3f) { offset = target; lastTick = 0; }
        else offset += diff * (1.f - expf(-dt * 15.f));
        if (offset != target && dt == 0.f) offset += diff * 0.05f;       // first frame of a glide: get moving
    }
    c.Clip(r);
    D2D1_MATRIX_3X2_F old; c.rt->GetTransform(&old);
    c.rt->SetTransform(D2D1::Matrix3x2F::Translation(r.x, r.y - offset) * old);
    if (paintContent) paintContent(c);
    for (Widget* k : kids) if (k->visible) k->Draw(c);
    c.rt->SetTransform(old);
    c.Unclip();
    RectF t = Thumb();
    if (t.h > 0) c.Fill({ t.x + 3, t.y, 2, t.h }, A(T.ctrlStrong, hover || draggingThumb ? .9f : .55f), 1);
}

bool Scroller::Wheel(float d) { if (contentH <= r.h) return false; target -= d * 1.15f; Clamp(); return true; }

void Scroller::MouseDown(float x, float y, int)
{
    RectF t = Thumb();
    if (t.h > 0 && x >= t.x - 4 && x <= r.right() && y >= t.y && y <= t.bottom()) { draggingThumb = true; dragStartY = y; dragStartOff = offset; target = offset; }
}

void Scroller::MouseMove(float, float y, bool left)
{
    if (!draggingThumb || !left) return;
    float th = std::max(24.f, r.h * r.h / contentH), range = r.h - th;
    if (range > 0) { offset = dragStartOff + (y - dragStartY) * (contentH - r.h) / range; target = offset; Clamp(); }
}

Widget* Scroller::Child(float x, float y)
{
    float cx = x - r.x, cy = y - r.y + offset;
    for (size_t i = kids.size(); i-- > 0;) if (kids[i]->visible && kids[i]->r.In(cx, cy)) return kids[i];
    return nullptr;
}

}}  // namespace msis::ui
