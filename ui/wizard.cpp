// wizard.cpp - wizard flow and the pages (Welcome, License, Info, Scope, Options, Destination, Ready, Progress, Finish, Error).
// Coordinates are DIPs in window space; the page host starts at (g_L.left,138) and is g_L.width x 452.
#include "ui.h"
#include <cwchar>
#include <shellapi.h>

namespace msis {
using namespace ui;

Layout g_L;
#define HX (g_L.left)
#define HW (g_L.width)
static const float HY = 138, HH = 452;

void Page::CancelConfirmed() { wz->RequestExit(2); }
void Page::Changed() { wz->Changed(); }

// ---------------------------------------------------------------- helpers
static Label* Lbl(Page* p, const str& t, FontId f, Role r, float x, float y, float w, float h, bool wrap = false, int align = 0)
{
    Label* l = p->Add<Label>();
    l->text = t; l->font = f; l->role = r; l->r = { x, y, w, h }; l->wrap = wrap; l->align = align;
    return l;
}
static Card* AddCard(Page* p, float x, float y, float w, float h)
{
    Card* c = p->Add<Card>(); c->r = { x, y, w, h }; return c;
}
static str AppName() { return G.cfg.appName.empty() ? L"App" : G.cfg.appName; }
static str Plural(const str& s) { return s; }

// ---------------------------------------------------------------- action names
static bool StartsWith(const str& s, const wchar_t* prefix) { return s.compare(0, wcslen(prefix), prefix) == 0; }

// MsisDl<number> is a download; MsisDl<number>Data only carries its data and is not shown.
static bool IsDownloadAction(const str& a)
{
    const size_t n = wcslen(L"MsisDl");
    return a.size() > n && StartsWith(a, L"MsisDl") && iswdigit(a[n]) && a.compare(a.size() - 4, 4, L"Data") != 0;
}

// ---------------------------------------------------------------- text helpers
// A scrolling text card (license text, info pages). Returns the scroller.
static Scroller* TextCard(Page* p, const str& text, float ch)
{
    AddCard(p, HX, HY, HW, ch);
    Scroller* sc = p->Add<Scroller>();
    sc->r = { HX + 1, HY + 1, HW - 2, ch - 2 };
    float tw = sc->r.w - 36 - 10;
    float th = p->wz->cv->TextHeight(text, tw, F14);
    sc->contentH = th + 28;
    str t = text;
    sc->paintContent = [t, tw, th](Canvas& c) { c.Text(t, { 18, 14, tw, th + 2 }, F14, T.text, 0, true, false, false); };
    return sc;
}

str Subst(const str& s)
{
    str out;
    for (size_t i = 0; i < s.size(); i++)
    {
        if (s[i] == L'{')
        {
            size_t j = s.find(L'}', i);
            if (j != str::npos)
            {
                str n = Lower(s.substr(i + 1, j - i - 1));
                if (n == L"app") { out += AppName(); i = j; continue; }
                if (n == L"version") { out += G.cfg.appVersion; i = j; continue; }
                if (n == L"publisher") { out += G.cfg.publisher; i = j; continue; }
                if (n == L"dir") { out += G.destination.empty() ? Expand(G.cfg.defaultDir) : G.destination; i = j; continue; }
            }
        }
        out += s[i];
    }
    return out;
}

str Msg(const wchar_t* key, const str& def)
{
    auto it = G.cfg.messages.find(Lower(key));
    return Subst(it != G.cfg.messages.end() ? it->second : def);
}

str Page::NextLabel()
{
    if (wz && wz->BeforeInstall()) return G.repair ? Msg(L"ButtonRepair", L"Repair") : Msg(L"ButtonInstall", L"Install");
    return Msg(L"ButtonNext", L"Next");
}

// ---------------------------------------------------------------- Welcome
class WelcomePage : public Page
{
public:
    str Title() override { return G.repair ? PT(L"RepairTitle", L"Repair {app}") : PT(L"WelcomeTitle", L"Welcome to {app}"); }
    str Subtitle() override
    {
        return G.repair ? PS(L"RepairSubtitle", L"Setup will repair {app} on this PC.") : PS(L"WelcomeSubtitle", L"Setup will install {app} on this PC.");
    }
    bool ShowBack() override { return false; }
    void Build() override
    {
        str text = def && !def->text.empty() ? Subst(def->text)
            : G.repair ? Msg(L"RepairText", L"This wizard will repair your installation of {app}.\n\nClick Next to continue, or Cancel to exit Setup.")
                       : Msg(L"WelcomeText", L"This wizard will guide you through the installation of {app}.\n\n"
                                             L"It is recommended that you close all other applications before you continue.\n\n"
                                             L"Click Next to continue, or Cancel to exit Setup.");
        float h = wz->cv->TextHeight(text, HW - 4, F14);
        Lbl(this, text, F14, &Theme::text, HX + 2, HY + 2, HW - 4, std::min(h + 2, HH - 4), true);
    }
};

// ---------------------------------------------------------------- License (a script can have several)
class LicensePage : public Page
{
    Check* accept = nullptr;
    Scroller* sc = nullptr;
public:
    str Title() override { return PT(L"LicenseTitle", L"License"); }
    str Subtitle() override { return PS(L"LicenseSubtitle", L"Accept the terms to continue."); }
    bool CanNext() override { return accept && accept->on; }
    void Build() override
    {
        sc = TextCard(this, def && !def->text.empty() ? def->text : G.cfg.license, HH - 50);
        accept = Add<Check>();
        accept->r = { HX + 13, HY + HH - 36, 360, 36 };
        accept->text = Msg(L"LicenseAccept", L"I accept the license terms");
        str key = def ? def->id : str(L"license");
        accept->on = G.accepted[key];                      // still ticked when the user comes back to this page
        accept->changed = [this, key](bool v) { G.accepted[key] = v; Changed(); };
    }
    void Focusables(std::vector<Widget*>& out) override { out.push_back(accept); }
};

// ---------------------------------------------------------------- Info (read-only text page from the script)
class InfoPage : public Page
{
public:
    str Title() override { return def && !def->title.empty() ? Subst(def->title) : str(L"Information"); }
    str Subtitle() override { return def && !def->subtitle.empty() ? Subst(def->subtitle) : str(); }
    void Build() override { TextCard(this, def ? def->text : str(), HH); }
};

// ---------------------------------------------------------------- Scope (install for: just me / everyone)
struct RadioCard : Widget
{
    int icon = 0; str title, desc; bool selected = false; float descH = 0;
    RadioCard() { focusable = true; }
    void Draw(Canvas& c) override
    {
        Col tint = T.accent; tint.a = selected ? 0.14f : 0.f;
        c.Fill(r, T.card, 8);
        if (selected) c.Fill(r, tint, 8);
        else if (hover) c.Fill(r, T.ctrlHover, 8);
        c.Stroke(r, selected ? T.accent : T.cardStroke, 8, selected ? 2.f : 1.f);
        RectF badge{ r.x + 16, r.y + (r.h - 40) / 2, 40, 40 };
        c.Fill(badge, T.ctrl, 8); c.Stroke(badge, T.ctrlStroke, 8, 1);
        c.Glyph(icon, { badge.x + 9, badge.y + 9, 22, 22 }, T.accentText);
        float tx = badge.right() + 14, tw = r.right() - 16 - 20 - 14 - tx;
        c.Text(title, { tx, r.y + 16, tw, 19 }, F14B, T.text);
        c.Text(desc, { tx, r.y + 16 + 19 + 3, tw, descH }, F12, T.textSec, 0, true);
        float cx = r.right() - 16 - 10, cy = r.y + r.h / 2;
        if (selected) { c.Disc(cx, cy, 10, T.accent); c.Disc(cx, cy, 4, T.onAccent); }
        else c.Ring(cx, cy, 10, T.ctrlStrong, 1.5f);
        if (focused && c.focusVisible) c.Stroke({ r.x - 3, r.y - 3, r.w + 6, r.h + 6 }, T.text, 10, 2);
    }
    bool Key(UINT vk, bool, bool) override { if (vk == VK_SPACE || vk == VK_RETURN) { Activate(); return true; } return false; }
};

class ScopePage : public Page
{
    RadioCard* cards[2] = { nullptr, nullptr };
    void Pick(int i)
    {
        G.perUser = i == 0;
        for (int k = 0; k < 2; k++) cards[k]->selected = (k == i);
        Changed();
    }
public:
    str Title() override { return PT(L"ScopeTitle", L"Install for"); }
    str Subtitle() override { return PS(L"ScopeSubtitle", L"Choose who can use {app}."); }
    Label* note = nullptr;
    bool Next() override
    {
        if (!G.perUser && !IsElevated())            // all users needs administrator rights: restart this installer elevated
        {
            if (!RelaunchElevated())
            {
                note->text = L"Administrator permission was not granted. Choose 'Just me', or try again.";
                Changed();
                return false;
            }
            wz->RequestExit(2);                     // this window closes; the elevated copy carries on
            return false;
        }
        if (!G.destEdited) G.destination = Expand(G.cfg.defaultDir);
        return true;
    }
    void Build() override
    {
        str t[2] = { L"Just me", L"Everyone on this PC" };
        str d[2] = { L"Installs into your own profile. No administrator permission is needed, and other people who use this PC won't see it.",
                     L"Installs for every user of this PC. Windows will ask for administrator permission before it installs." };
        int ic[2] = { icons::I_person24, icons::I_people24 };
        float y = HY, w = HW - 2 - 16 - 40 - 14 - 16 - 20 - 14;
        for (int i = 0; i < 2; i++)
        {
            RadioCard* c = Add<RadioCard>();
            c->icon = ic[i]; c->title = t[i]; c->desc = d[i]; c->selected = (i == 0) == G.perUser;
            c->descH = wz->cv->TextHeight(d[i], w, F12);
            float h = std::max(76.f, 16 + 19 + 3 + c->descH + 16);
            c->r = { HX, y, HW, h };
            c->onClick = [this, i]() { Pick(i); };
            cards[i] = c; y += h + 12;
        }
        y += 4;
        IconW* ic2 = Add<IconW>(); ic2->icon = icons::I_info24; ic2->role = &Theme::textTer; ic2->r = { HX + 2, y + 1, 18, 18 };
        str text = IsAdminCapable()
            ? str(L"If you choose Everyone, Windows will ask for permission and setup will restart with administrator rights.")
            : str(L"You are signed in as a standard user. If you choose Everyone, Windows will ask for an administrator's password.");
        note = Lbl(this, text, F12, &Theme::textTer, HX + 28, y, HW - 30, 32, true);
    }
};

// ---------------------------------------------------------------- Options
struct TaskRow : Widget
{
    Toggle* tg = nullptr; Check* ck = nullptr; str title; int icon = 0; str header;
    float top = 0;    // offset of the header (if any); the card starts after it
    void Draw(Canvas& c) override
    {
        float y = r.y;
        if (!header.empty()) { c.Text(header, { r.x + 2, y + 6, r.w - 2, 19 }, F14B, T.text); y += 33; }
        RectF card{ r.x, y, r.w, 58 };
        c.Fill(card, T.card, 8); c.Stroke(card, T.cardStroke, 8, 1);
        RectF badge{ card.x + 15, card.y + 11, 36, 36 };
        c.Fill(badge, T.ctrl, 8); c.Stroke(badge, T.ctrlStroke, 8, 1);
        c.Glyph(icon, { badge.x + 8, badge.y + 8, 20, 20 }, T.accentText);
        c.Text(title, { card.x + 65, card.y, card.w - 65 - 12 - 40 - 15, 58 }, F14, T.text, 0, true, false, true);
        if (tg) tg->r = { card.right() - 15 - 40, card.y + 19, 40, 20 };
        if (ck) ck->r = { card.right() - 15 - 22, card.y + 18, 22, 22 };
    }
    bool Hit(float x, float y) const override { return visible && r.In(x, y); }
    void Activate() override { if (tg) tg->Activate(); else if (ck) ck->Activate(); }
};

class OptionsPage : public Page
{
    Scroller* sc = nullptr;
    static int PickIcon(const TaskDef& t)
    {
        str s = Lower(t.name + L" " + t.desc);
        auto has = [&](const wchar_t* n) { return s.find(n) != str::npos; };
        if (has(L"desktop")) return icons::I_desktop24;
        if (has(L"startup") || has(L"boot") || has(L"login")) return icons::I_play24;
        if (has(L"launch") || has(L"run") || has(L"start ")) return icons::I_rocket24;
        if (has(L"path") || has(L"folder")) return icons::I_folder24;
        return icons::I_settings24;
    }
public:
    str Title() override { return PT(L"OptionsTitle", L"Options"); }
    str Subtitle() override { return PS(L"OptionsSubtitle", L"Choose what to install. Defaults are selected."); }
    void Build() override
    {
        sc = Add<Scroller>();
        sc->r = { HX, HY, HW, HH };
        float y = 0; str last;
        for (const TaskDef& t : G.cfg.tasks)
        {
            TaskRow* row = new TaskRow(); own.emplace_back(row);
            Toggle* tg = nullptr; Check* ck = nullptr;
            if (G.cfg.taskCheckbox) { ck = new Check(); own.emplace_back(ck); } else { tg = new Toggle(); own.emplace_back(tg); }
            str header = (!t.group.empty() && t.group != last) ? t.group : L"";
            if (!t.group.empty()) last = t.group;
            row->header = header; row->title = t.desc.empty() ? t.name : t.desc; row->icon = PickIcon(t); row->tg = tg; row->ck = ck;
            float h = (header.empty() ? 0 : 33) + 58;
            row->r = { 0, y, HW - 8, h };
            bool on = true; auto it = G.sel.find(t.name); if (it != G.sel.end()) on = it->second; else on = t.defOn;
            str name = t.name;
            if (tg) { tg->on = on; tg->changed = [name](bool v) { G.sel[name] = v; }; }
            if (ck) { ck->on = on; ck->changed = [name](bool v) { G.sel[name] = v; }; }
            sc->kids.push_back(row); sc->kids.push_back(tg ? (Widget*)tg : (Widget*)ck);
            y += h + 8;
        }
        sc->contentH = y;
    }
    void Focusables(std::vector<Widget*>& out) override { for (Widget* k : sc->kids) if (k->focusable) out.push_back(k); }
};

// ---------------------------------------------------------------- Destination
class DestinationPage : public Page
{
    TextBox* box = nullptr; Button* browse = nullptr;
    Card* c1 = nullptr; Card* c2 = nullptr;
    Label *msg = nullptr, *reqV = nullptr, *availL = nullptr, *availV = nullptr, *noteT = nullptr;
    IconW *warn = nullptr, *info = nullptr; Label *reqL = nullptr, *title = nullptr;
    long long required = 0; bool valid = false; ULONGLONG deadline = 0;
    str error;

    str Validate(const str& target)
    {
        if (target.find_first_not_of(L" \t\r\n") == str::npos) return L"Enter a folder.";
        for (wchar_t ch : target) if (ch < 32 || ch == L'<' || ch == L'>' || ch == L'|' || ch == L'"') return L"Invalid folder path.";
        str full; if (!FullPath(target, full)) return L"Invalid folder path.";
        if (!IsRooted(target)) return L"Use a full path, like C:\\Apps\\Sample.";
        if (G.perUser && IsProtectedPath(full))
            return G.cfg.dual ? L"A just-me install can't write to Program Files or Windows. Use a folder in your profile, or go back and choose Everyone."
                              : L"This install can't write to Program Files or Windows. Use a folder in your profile.";
        if (G.perUser)
        {
            str w = CheckWritable(full); if (!w.empty()) return w;
        }
        long long free_ = FreeBytes(full);
        if (free_ >= 0 && required > free_)
            return L"Not enough space on " + DriveLabel(full) + L": " + FormatBytes(required) + L" needed, " + FormatBytes(free_) + L" available.";
        return L"";
    }
    void Layout()
    {
        float w = HW - 34;
        float msgH = 0;
        if (!error.empty()) msgH = std::max(18.f, wz->cv->TextHeight(error, w - 26, F14));
        float h1 = 1 + 14 + 19 + 10 + 34 + 14 + 1 + (error.empty() ? 0 : 12 + msgH);
        c1->r = { HX, HY, HW, h1 };
        title->r = { HX + 17, HY + 15, 300, 19 };
        box->r = { HX + 17, HY + 15 + 29, HW - 34 - 106, 34 };
        browse->r = { box->r.right() + 10, box->r.y, 96, 34 };
        warn->visible = msg->visible = !error.empty();
        warn->r = { HX + 17, HY + 15 + 29 + 34 + 12 + 1, 18, 18 };
        msg->r = { HX + 17 + 26, HY + 15 + 29 + 34 + 12, w - 26, msgH };
        msg->text = error;
        float y2 = HY + h1 + 12;
        c2->r = { HX, y2, HW, 69 };
        reqL->r = { HX + 17, y2 + 15, HW / 2 - 20, 16 }; reqV->r = { HX + 17, y2 + 35, HW / 2 - 20, 19 };
        availL->r = { HX + 1 + HW / 2 - 1 + 16, y2 + 15, HW / 2 - 20, 16 }; availV->r = { availL->r.x, y2 + 35, HW / 2 - 20, 19 };
        float y3 = y2 + 69 + 16;
        info->visible = noteT->visible = G.perUser;
        info->r = { HX + 2, y3 + 1, 18, 18 };
        noteT->r = { HX + 2 + 26, y3, HW - 30, 32 };
    }
    void Revalidate()
    {
        deadline = 0;
        str target = Expand(box->text);
        error = Validate(target);
        if (error.empty()) G.destination = target;
        valid = error.empty();
        long long free_ = -1; str drive;
        if (!target.empty() && IsRooted(target)) { free_ = FreeBytes(target); drive = DriveLabel(target); }
        availL->text = drive.empty() ? str(L"Space available") : L"Space available on " + drive;
        availV->text = free_ < 0 ? str(L"Unknown") : FormatBytes(free_);
        Layout(); Changed();
    }
public:
    str Title() override { return PT(L"LocationTitle", L"Install location"); }
    str Subtitle() override { return PS(L"LocationSubtitle", L"Pick a folder for {app}."); }
    bool CanNext() override { return valid; }
    void Build() override
    {
        c1 = AddCard(this, HX, HY, HW, 93);
        title = Lbl(this, L"Install location", F14B, &Theme::text, 0, 0, 0, 0);
        box = Add<TextBox>(); box->changed = [this]() { G.destEdited = true; if (valid) { valid = false; Changed(); } deadline = GetTickCount64() + 350; };
        browse = Add<Button>(); browse->text = L"Browse\u2026"; browse->look = Appearance::Secondary;
        browse->onClick = [this]()
        {
            str p = box->text;
            if (BrowseFolder(wz->hwnd, p)) { box->SetText(p, true); }
        };
        warn = Add<IconW>(); warn->icon = icons::I_warning24; warn->role = &Theme::critical;
        msg = Lbl(this, L"", F14, &Theme::critical, 0, 0, 0, 0, true);
        c2 = AddCard(this, HX, HY, HW, 69);
        reqL = Lbl(this, L"Space required", F12, &Theme::textTer, 0, 0, 0, 0);
        reqV = Lbl(this, L"", F14B, &Theme::text, 0, 0, 0, 0);
        availL = Lbl(this, L"Space available", F12, &Theme::textTer, 0, 0, 0, 0);
        availV = Lbl(this, L"", F14B, &Theme::text, 0, 0, 0, 0);
        info = Add<IconW>(); info->icon = icons::I_info24; info->role = &Theme::textTer;
        noteT = Lbl(this, L"This install is for your account. Use a folder in your profile. Program Files is not available.", F12, &Theme::textTer, 0, 0, 0, 0, true);
    }
    void Enter() override
    {
        required = G.RequiredBytes();
        reqV->text = FormatBytes(required);
        if (!G.destEdited) G.destination = Expand(G.cfg.defaultDir);
        Layout();                       // the text box needs its size before text is set (scroll position)
        box->SetText(G.destination, false);
        Revalidate();
    }
    bool Next() override { Revalidate(); return valid; }
    void Tick() override { if (deadline && GetTickCount64() >= deadline) Revalidate(); }
};

// ---------------------------------------------------------------- Ready
class ReadyPage : public Page
{
public:
    str Title() override { return PT(L"ReadyTitle", G.repair ? L"Ready to repair" : L"Ready to install"); }
    str Subtitle() override { return PS(L"ReadySubtitle", L"Check the choices. Nothing changes until you continue."); }
    str NextLabel() override { return G.repair ? Msg(L"ButtonRepair", L"Repair") : Msg(L"ButtonInstall", L"Install"); }
    void Build() override
    {
        const Config& c = G.cfg;
        str opts;
        for (const TaskDef& t : c.tasks)
            if (G.IsSelected(t.name)) { if (!opts.empty()) opts += L"\n"; opts += t.desc.empty() ? t.name : t.desc; }
        if (opts.empty()) opts = L"No extra options";
        struct R { int icon; const wchar_t* cap; str val; } rows[4] = {
            { icons::I_folder24, L"Install location", G.destination },
            { icons::I_settings24, L"Options", opts },
            { G.perUser ? icons::I_person24 : icons::I_people24, L"Install for", G.perUser ? str(L"Just you. No admin rights needed.") : str(L"Everyone on this PC. Windows will ask for administrator permission.") },
            { icons::I_arrow_download24, L"Disk space", FormatBytes(G.RequiredBytes()) + L" needed." } };
        float tw = HW - 2 - 18 - 22 - 14 - 18;
        float hs[4], total = 0;
        for (int i = 0; i < 4; i++) { hs[i] = 12 + 16 + 3 + wz->cv->TextHeight(rows[i].val, tw, F14) + 12; total += hs[i]; }
        AddCard(this, HX, HY, HW, total + 2 + 12);   // padding 18,6 => 6 top + 6 bottom
        float y = HY + 1 + 6;
        for (int i = 0; i < 4; i++)
        {
            IconW* ic = Add<IconW>(); ic->icon = rows[i].icon; ic->r = { HX + 1 + 18, y + 14, 22, 22 };
            Lbl(this, rows[i].cap, F12, &Theme::textTer, HX + 1 + 18 + 22 + 14, y + 12, tw, 16);
            Lbl(this, rows[i].val, F14, &Theme::text, HX + 1 + 18 + 22 + 14, y + 12 + 16 + 3, tw, hs[i] - 43, true);
            y += hs[i];
        }
        Lbl(this, str(L"Press ") + NextLabel() + L" to start.", F14, &Theme::textSec, HX + 2, y + 6 + 1 + 16, HW - 2, 19, true);
    }
};

// ---------------------------------------------------------------- Progress (a script can split the install over several pages)
class ProgressPage : public Page
{
    struct Line { str text; bool done; };
    std::vector<Line> lines;
    Label *status = nullptr, *sub = nullptr, *pct = nullptr; Bar* bar = nullptr; Scroller* sc = nullptr;
    ProgState& P() { return wz->ps; }
    bool Quiet() const { return def && (def->phase == L"downloads" || def->phase == L"commands"); }   // a page for one phase only logs that phase

    void Line_(const str& t)
    {
        if (!lines.empty()) { if (lines.back().text == t) return; lines.back().done = true; }
        lines.push_back({ t, false });
        sc->contentH = 8 + lines.size() * 27.f; sc->ScrollToEnd();
    }
    void SetStatus(const str& t, bool log = true) { status->text = t; if (log) Line_(t); }
    void UpdatePercent()
    {
        ProgState& s = P();
        if (s.cancelling) return;
        float f = s.total > 0 ? std::max(0.f, std::min(1.f, (float)s.done / s.total)) : 0.f;
        float p = s.backward ? f * 100.f : (s.scripting ? 10.f + 90.f * f : 10.f * f);
        s.percent = (int)(p + 0.5f);
        pct->text = Format(L"%d%%", s.percent);
        bar->Set((float)s.percent);
    }
public:
    str Title() override
    {
        return G.repair ? PT(L"RepairingTitle", L"Repairing {app}") : PT(L"InstallingTitle", L"Installing {app}");
    }
    str Subtitle() override
    {
        return G.repair ? PS(L"RepairingSubtitle", L"Working\u2026") : PS(L"InstallingSubtitle", L"Working\u2026");
    }
    bool ShowBack() override { return false; }
    bool ShowNext() override { return false; }
    bool ShowCancel() override { return !P().cancelling && P().cancelAllowed; }
    str CancelPrompt() override { return L"Changes made so far will be undone."; }
    void Build() override
    {
        AddCard(this, HX, HY, HW, 100);
        float cx = HX + 21, cy = HY + 19, cw = HW - 42;
        status = Lbl(this, P().started ? str(L"Working\u2026") : Msg(L"InstallingStatus", L"Preparing\u2026"), F16B, &Theme::text, cx, cy, cw - 106, 21);
        status->ellipsis = true;
        sub = Lbl(this, P().cancelling ? L"Undoing changes\u2026" : L"Keep this window open.", F12, &Theme::textTer, cx, cy + 24, cw - 106, 16);
        pct = Lbl(this, Format(L"%d%%", P().percent), F30B, &Theme::accentText, cx + cw - 90, cy, 90, 40, false, 2);
        bar = Add<Bar>(); bar->r = { cx, cy + 58, cw, 6 };      // centred in the space under the text (card is 100 high)
        bar->value = bar->from = bar->to = (float)P().percent;       // a later page carries on from where the earlier one stopped
        AddCard(this, HX, HY + 112, HW, HH - 112);
        sc = Add<Scroller>();
        sc->r = { HX + 5, HY + 112 + 9, HW - 10, HH - 112 - 18 };
        sc->paintContent = [this](Canvas& c)
        {
            for (size_t i = 0; i < lines.size(); i++)
            {
                float y = 4 + i * 27.f, mid = y + 13.5f;
                if (lines[i].done) c.Glyph(icons::I_checkmark16, { 12, mid - 8, 16, 16 }, T.success);
                else { Spinner s; s.r = { 12, mid - 7, 14, 14 }; s.Draw(c); }
                c.Text(lines[i].text, { 38, mid - 9.5f, sc->r.w - 38 - 20, 19 }, F14, T.textSec, 0, false, true, false);
            }
        };
    }
    void Enter() override
    {
        if (!P().started) { P().started = true; UiRequestInstallStart(); }
    }
    void CancelConfirmed() override
    {
        P().cancelling = true; G.cancel = true;
        sub->text = L"Undoing changes\u2026";
        Changed();
    }
    void OnMsi(const MsiMsg& m) override
    {
        ProgState& s = P();
        switch (m.type)
        {
        case 0x0A000000:   // PROGRESS
        {
            switch (m.n[1])
            {
            case 0: s.total = m.n[2]; s.backward = m.n[3] == 1; s.scripting = m.n[4] == 1; s.done = s.backward ? s.total : 0; s.dataTicks = false;
                if (s.backward && !s.undoShown) { s.undoShown = true; sub->text = L"Undoing changes\u2026"; status->text = L"Undoing changes\u2026"; }
                break;
            case 1: s.ticksPerData = m.n[2]; s.dataTicks = m.n[3] == 1 && m.n[2] != 0; break;
            case 2: if (s.total > 0) s.done += s.backward ? -m.n[2] : m.n[2]; break;
            case 3: s.total += m.n[2]; break;
            }
            UpdatePercent();
            break;
        }
        case 0x08000000:   // ACTIONSTART
        {
            if (s.cancelling || s.backward || !s.scripting) break;      // only the execution phase drives the log
            s.curAction = m.f[1];
            const str& a = s.curAction;
            sub->text = L"Keep this window open.";
            bool quiet = Quiet();
            if (a == L"CreateFolders") { if (!quiet) SetStatus(L"Creating folders"); }
            else if (a == L"InstallFiles") { if (!quiet) status->text = L"Copying files"; }
            else if (a == L"WriteRegistryValues") { if (!quiet) SetStatus(L"Writing registry values"); }
            else if (a == L"CreateShortcuts") { if (!quiet) SetStatus(L"Creating shortcuts"); }
            else if (a == L"RemoveExistingProducts") { if (!quiet) SetStatus(L"Removing previous version"); }
            else if (a == L"RegisterProduct" || a == L"PublishProduct" || a == L"InstallFinalize")
            { if (!s.savingShown && !quiet) { s.savingShown = true; SetStatus(L"Saving install details"); } }
            else if (IsDownloadAction(a))
                SetStatus(m.f[2].empty() ? str(L"Downloading") : m.f[2]);
            else if (StartsWith(a, L"MsisRunInstall") || StartsWith(a, L"MsisRunPost"))
            {
                bool post = StartsWith(a, L"MsisRunPost");
                bool& shown = post ? s.phasePostShown : s.phaseInstallShown;
                if (!shown) { shown = true; SetStatus(post ? L"Running post-install commands" : L"Running install commands"); }
                SetStatus(m.f[2].empty() ? str(L"Running command") : m.f[2]);
            }
            break;
        }
        case 0x09000000:   // ACTIONDATA
            if (!s.cancelling && !s.backward && m.f[1] == L"MSISDL")        // download progress from the MsisDl custom action
            {
                status->text = L"Downloading " + m.f[2];
                sub->text = m.f[4] + (m.f[5].empty() ? L"" : L"  \u00B7  " + m.f[5]);
                break;
            }
            if (!s.cancelling && !s.backward && m.f[1] == L"MSISEX")
            {
                sub->text = L"Keep this window open.";
                SetStatus(L"Extracting " + m.f[2]);
                break;
            }
            if (!s.cancelling && !s.backward && s.scripting && s.curAction == L"InstallFiles" && !m.f[1].empty() && !Quiet()) SetStatus(L"Copying " + m.f[1]);
            if (!s.cancelling && !s.backward && s.dataTicks) { s.done += s.ticksPerData; UpdatePercent(); }
            break;
        case 0x0B000000:   // COMMONDATA
            if (m.n[1] == 2) { bool allow = m.n[2] != 0; if (allow != s.cancelAllowed) { s.cancelAllowed = allow; Changed(); } }
            break;
        }
    }
    void Complete()
    {
        for (auto& l : lines) l.done = true;
        if (status) { status->text = L"Install complete"; Line_(L"Install complete"); lines.back().done = true; }
        P().percent = 100;
        pct->text = L"100%"; bar->Set(100);
    }
};

// ---------------------------------------------------------------- Finish
static str ExpandOpt(const str& in)
{
    str s = in, out;
    for (size_t i = 0; i < s.size();)                          // {app} is the install folder here, everything else goes through Expand
    {
        if (s.size() - i >= 5 && _wcsnicmp(s.c_str() + i, L"{app}", 5) == 0) { out += G.destination; i += 5; }
        else out += s[i++];
    }
    return Expand(out);
}

class FinishPage : public Page
{
    std::vector<Check*> checks;
public:
    str Title() override { return PT(L"FinishTitle", L"Done"); }
    str Subtitle() override
    {
        return G.repair ? PS(L"RepairFinishSubtitle", L"Repair is complete.") : PS(L"FinishSubtitle", L"Install is complete.");
    }
    str NextLabel() override { return Msg(L"ButtonClose", L"Close"); }
    bool ShowBack() override { return false; }
    bool ShowCancel() override { return false; }
    bool Next() override
    {
        for (size_t i = 0; i < checks.size(); i++)                // the options the user left ticked
        {
            if (!checks[i]->on) continue;
            const FinishOpt& o = G.cfg.finish[i];
            str file = ExpandOpt(o.file), params = ExpandOpt(o.params), dir = ExpandOpt(o.dir);
            ShellExecuteW(wz->hwnd, L"open", file.c_str(), params.empty() ? nullptr : params.c_str(), dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL);
        }
        wz->RequestExit(0);
        return false;
    }
    void Build() override
    {
        AddCard(this, HX, HY, HW, 170);
        Disc* d = Add<Disc>(); d->r = { HX + 25, HY + 23, 56, 56 }; d->icon = icons::I_checkmark24; d->fill = &Theme::success; d->glyphSize = 28;
        Lbl(this, G.repair ? Msg(L"RepairFinishHeading", L"{app} was repaired") : Msg(L"FinishHeading", L"{app} is installed"),
            F20B, &Theme::text, HX + 25, HY + 23 + 56 + 16, HW - 50, 27, true)->ellipsis = true;
        Lbl(this, str(G.repair ? L"Repaired in " : L"Installed to ") + G.destination, F14, &Theme::textSec, HX + 25, HY + 23 + 56 + 16 + 27 + 6, HW - 50, 19, true);
        float y = HY + 170 + 16;
        for (const FinishOpt& o : G.cfg.finish)
        {
            Check* c = Add<Check>(); c->r = { HX + 2, y, HW - 4, 30 };
            c->text = o.desc; c->on = o.defOn;
            checks.push_back(c); y += 34;
        }
        DWORD a = GetFileAttributesW(G.destination.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY))
        {
            Button* b = Add<Button>(); b->text = L"Open folder"; b->look = Appearance::Secondary;
            b->r = { HX, y + (checks.empty() ? -2.f : 6.f), wz->cv->TextWidth(L"Open folder", F14) + 24, 30 };
            b->onClick = []() { OpenFolder(G.destination); };
        }
    }
};

// ---------------------------------------------------------------- Error
class ErrorPage : public Page
{
    str details;
public:
    str Title() override { return wz->wasCancelled ? L"Setup cancelled" : L"Setup failed"; }
    str Subtitle() override { return wz->wasCancelled ? L"Nothing was installed." : L"Changes were undone."; }
    str NextLabel() override { return Msg(L"ButtonClose", L"Close"); }
    bool ShowBack() override { return false; }
    bool ShowCancel() override { return false; }
    bool Next() override { wz->RequestExit(wz->wasCancelled ? 2 : 5); return false; }
    void Build() override
    {
        bool canc = wz->wasCancelled;
        str head = canc ? str(L"Setup stopped") : (G.repair ? L"Repair failed" : L"Install failed");
        str summ = canc ? AppName() + L" was not installed." : str(L"Changes were undone. Try again or copy the details below.");
        details = wz->error.empty() ? str(L"No error details.") : wz->error;
        float tw = HW - 2 - 40 - 44 - 16;
        float th = wz->cv->TextHeight(head, tw, F17B) + 4 + wz->cv->TextHeight(summ, tw, F14);
        float ch = std::max(44.f, th) + 32 + 2;
        AddCard(this, HX, HY, HW, ch);
        Disc* d = Add<Disc>(); d->r = { HX + 21, HY + 17, 44, 44 }; d->icon = canc ? icons::I_info24 : icons::I_dismiss24;
        d->fill = canc ? &Theme::caution : &Theme::critical; d->glyphSize = 22;
        float ty = HY + 17 + (std::max(44.f, th) - th) / 2;
        Lbl(this, head, F17B, &Theme::text, HX + 21 + 44 + 16, ty, tw, 23, true);
        Lbl(this, summ, F14, &Theme::textSec, HX + 21 + 44 + 16, ty + wz->cv->TextHeight(head, tw, F17B) + 4, tw, 40, true);
        float by = HY + HH - 30;
        if (!canc)
        {
            float dy = HY + ch + 12, dh = by - 12 - dy;
            AddCard(this, HX, dy, HW, dh);
            Scroller* sc = Add<Scroller>(); sc->r = { HX + 1, dy + 1, HW - 2, dh - 2 };
            float w = sc->r.w - 32 - 10; float h = wz->cv->TextHeight(details, w, F12M);
            sc->contentH = h + 24; str t = details;
            sc->paintContent = [t, w, h](Canvas& c) { c.Text(t, { 16, 12, w, h + 2 }, F12M, T.textSec, 0, true, false, false); };
            Button* cp = Add<Button>(); cp->text = L"Copy details"; cp->r = { HX, by, wz->cv->TextWidth(cp->text, F14) + 24, 30 };
            cp->onClick = [this]()
            {
                if (!OpenClipboard(wz->hwnd)) return;
                EmptyClipboard();
                HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (details.size() + 1) * 2);
                if (g) { memcpy(GlobalLock(g), details.c_str(), (details.size() + 1) * 2); GlobalUnlock(g); SetClipboardData(CF_UNICODETEXT, g); }
                CloseClipboard();
            };
            Button* lg = Add<Button>(); lg->text = L"Open log"; lg->r = { cp->r.right() + 8, by, wz->cv->TextWidth(lg->text, F14) + 24, 30 };
            lg->onClick = []() { OpenTextFile(LogPath()); };
        }
        else
        {
            Button* lg = Add<Button>(); lg->text = L"Open log"; lg->r = { HX, HY + ch + 12, wz->cv->TextWidth(lg->text, F14) + 24, 30 };
            lg->onClick = []() { OpenTextFile(LogPath()); };
        }
    }
};

// ---------------------------------------------------------------- wizard flow
std::unique_ptr<Page> Wizard::Create(const FlowItem& item)
{
    switch (item.type)
    {
    case PageId::Welcome: return std::unique_ptr<Page>(new WelcomePage());
    case PageId::License: return std::unique_ptr<Page>(new LicensePage());
    case PageId::Info: return std::unique_ptr<Page>(new InfoPage());
    case PageId::Scope: return std::unique_ptr<Page>(new ScopePage());
    case PageId::Options: return std::unique_ptr<Page>(new OptionsPage());
    case PageId::Destination: return std::unique_ptr<Page>(new DestinationPage());
    case PageId::Ready: return std::unique_ptr<Page>(new ReadyPage());
    case PageId::Progress: return std::unique_ptr<Page>(new ProgressPage());
    case PageId::Finish: return std::unique_ptr<Page>(new FinishPage());
    default: return std::unique_ptr<Page>(new ErrorPage());
    }
}

static bool TypeFromName(const str& n, PageId& out)
{
    static const struct { const wchar_t* name; PageId id; } map[] = {
        { L"welcome", PageId::Welcome }, { L"license", PageId::License }, { L"info", PageId::Info }, { L"scope", PageId::Scope },
        { L"options", PageId::Options }, { L"location", PageId::Destination }, { L"ready", PageId::Ready },
        { L"progress", PageId::Progress }, { L"finish", PageId::Finish } };
    for (auto& e : map) if (n == e.name) { out = e.id; return true; }
    return false;
}

// Step label in the sidebar: the page's Step:, else the [Messages] name, else the default. Empty = no step for this page.
static str StepLabel(const FlowItem& it, int& icon)
{
    if (it.def && !it.def->step.empty())
    {
        str l = Lower(it.def->step);
        if (l == L"none") return L"";
    }
    str own = it.def && !it.def->step.empty() ? Subst(it.def->step) : str();
    switch (it.type)
    {
    case PageId::Welcome: icon = icons::I_home24; return !own.empty() ? own : Msg(L"StepWelcome", L"Welcome");
    case PageId::License: icon = icons::I_document_text24; return !own.empty() ? own : Msg(L"StepLicense", L"License");
    case PageId::Info: icon = icons::I_info24; return !own.empty() ? own : Msg(L"StepInfo", L"Info");
    case PageId::Scope: icon = icons::I_person24; return !own.empty() ? own : Msg(L"StepInstallFor", L"Install for");
    case PageId::Options: icon = icons::I_settings24; return !own.empty() ? own : Msg(L"StepOptions", L"Options");
    case PageId::Destination: icon = icons::I_folder24; return !own.empty() ? own : Msg(L"StepLocation", L"Location");
    case PageId::Ready: case PageId::Progress: icon = icons::I_arrow_download24; return !own.empty() ? own : Msg(L"StepInstall", L"Install");
    default: icon = icons::I_checkmark_circle24; return !own.empty() ? own : Msg(L"StepFinish", L"Finish");
    }
}

void Wizard::Init()
{
    const Config& c = G.cfg;
    flow.clear(); steps.clear();
    std::vector<FlowItem> raw;
    if (c.pages.empty())              // default flow: who it's for, welcome, license, options, location, install, finish
    {
        if (c.dual && !G.repair && !c.elevated) raw.push_back({ PageId::Scope });
        raw.push_back({ PageId::Welcome });
        if (!c.license.empty()) raw.push_back({ PageId::License });
        if (!c.tasks.empty()) raw.push_back({ PageId::Options });
        if (!c.noDirPage) raw.push_back({ PageId::Destination });
        raw.push_back({ PageId::Progress });
        raw.push_back({ PageId::Finish });
    }
    else
    {
        for (const PageDef& p : c.pages)
        {
            FlowItem it; it.def = &p;
            if (!TypeFromName(p.type, it.type)) continue;
            if (it.type == PageId::Scope && !(c.dual && !G.repair && !c.elevated)) continue;
            if (it.type == PageId::Options && c.tasks.empty()) continue;
            if (it.type == PageId::Destination && c.noDirPage) continue;
            if (it.type == PageId::License && p.text.empty() && c.license.empty()) continue;
            raw.push_back(it);
        }
    }
    int curStep = -1; str lastLabel;                       // consecutive pages with the same step name share one step
    for (FlowItem& it : raw)
    {
        int icon = 0;
        str label = StepLabel(it, icon);
        if (!label.empty())
        {
            if (curStep < 0 || Lower(label) != Lower(lastLabel)) { steps.push_back({ L"", label, icon }); curStep = (int)steps.size() - 1; lastLabel = label; }
        }
        it.step = curStep;                               // pages without a step belong to the previous one
        flow.push_back(it);
    }
}

void Wizard::Start()
{
    if (G.progressOnly)
    {
        for (int i = 0; i < (int)flow.size(); i++) if (flow[i].type == PageId::Progress) { Go(i); return; }
    }
    Go(0);
}

void Wizard::Next() { if (idx >= 0 && idx < (int)flow.size() - 1) Go(idx + 1); }
void Wizard::Back()
{
    if (idx > 0 && cur != PageId::Progress && cur != PageId::Finish && cur != PageId::Error) Go(idx - 1);
}
void Wizard::ShowFinished()
{
    for (int i = 0; i < (int)flow.size(); i++) if (flow[i].type == PageId::Finish) { Go(i); return; }
}

void Wizard::ShowError(const str& msg, bool cancelled)
{
    error = msg; wasCancelled = cancelled; cur = PageId::Error;
    UpdateSteps(true);
    FlowItem it; it.type = PageId::Error;
    page = Create(it); page->wz = this; page->Build(); page->Enter();
    if (onNavigated) onNavigated();
}

void Wizard::Go(int index)
{
    idx = index; cur = flow[index].type;
    UpdateSteps(false);
    page = Create(flow[index]); page->def = flow[index].def; page->wz = this; page->Build(); page->Enter();
    if (onNavigated) onNavigated();
}

void Wizard::UpdateSteps(bool error)
{
    int cs = idx >= 0 && idx < (int)flow.size() ? flow[idx].step : -1;
    bool finished = cur == PageId::Finish;
    for (int i = 0; i < (int)steps.size(); i++)
    {
        Step& s = steps[i];
        s.failed = error && i == cs;
        s.current = !error && !finished && i == cs;
        s.done = finished || i < cs;
    }
}

void Wizard::Tick()
{
    if (finishAt && GetTickCount64() >= finishAt) { finishAt = 0; ShowFinished(); }
    if (page) page->Tick();
}

// Which part of the install an MSI action belongs to: 0 files/registry/shortcuts, 1 downloads, 2 commands, -1 anything else.
static int GroupOf(const str& a)
{
    if (a == L"InstallFiles" || a == L"CreateFolders" || a == L"WriteRegistryValues" || a == L"CreateShortcuts" || a == L"RemoveExistingProducts") return 0;
    if (IsDownloadAction(a)) return 1;
    if (StartsWith(a, L"MsisRunInstall") || StartsWith(a, L"MsisRunPost")) return 2;
    return -1;
}

static int PhaseIndex(const str& p) { return p == L"files" ? 0 : p == L"downloads" ? 1 : p == L"commands" ? 2 : -1; }

// With several progress pages, move on to the page that shows the part of the install that is starting (never backwards).
void Wizard::RouteProgress(int group)
{
    int best = -1;
    for (int i = 0; i < (int)flow.size(); i++)
        if (flow[i].type == PageId::Progress && PhaseIndex(flow[i].def ? flow[i].def->phase : str()) <= group) best = i;
    if (best > idx) Go(best);
}

void Wizard::OnMsi(const MsiMsg& m)
{
    if (m.type == 0x08000000 && cur == PageId::Progress && ps.scripting && !ps.backward && !ps.cancelling)
    {
        int g = GroupOf(m.f[1]);
        if (g >= 0) RouteProgress(g);
    }
    if (page) page->OnMsi(m);
}

void WizardCompleteProgress(Wizard* w)
{
    if (w->cur != PageId::Progress || !w->page) return;
    static_cast<ProgressPage*>(w->page.get())->Complete();
}

}  // namespace msis
