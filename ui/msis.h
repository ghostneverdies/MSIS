// msis.h - shared declarations for the Msis native installer UI (msisui.dll).
// msisui.dll is both the MSI embedded UI handler and a small custom-action DLL.
#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <msi.h>
#include <msiquery.h>
#include <d2d1.h>
#include <dwrite.h>
#include <atomic>
#include <cwctype>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace msis {

typedef std::wstring str;

// ---------------------------------------------------------------- configuration (read from the MSI)
struct TaskDef { str name, desc, group, prop; bool defOn = true; };
struct PageDef { str id, type, title, subtitle, step, text, phase; };      // one line of [Pages]
struct FinishOpt { str id, desc, file, params, dir; bool defOn = true; };  // checkbox on the finish page
struct CostRow { str condition; unsigned long long size = 0; };

struct Config
{
    str productCode, upgradeCode, appName, appVersion, publisher, backdrop = L"mica";
    str defaultDir;            // raw script value, may contain {constants}
    bool perUser = true;       // default install mode (per-user unless the package is admin-only)
    bool dual = false;         // user may choose per-user / all-users in the wizard
    bool showClose = true, noDirPage = false, silent = false;
    bool sidebar = true;       // [Setup] ShowSidebar=no drops the left panel and step list; the pages use the full window
    str license;
    str theme = L"system";                  // [Setup] Theme: system, dark or light
    bool elevated = false;                  // this is the elevated restart after choosing "Everyone": skip the scope page
    int backdropTint = 35;                  // [Setup] BackdropTint: how strongly acrylic is darkened, percent
    bool taskCheckbox = true;               // [Setup] TaskStyle: checkboxes (default) or toggles on the options page
    std::vector<PageDef> pages;             // empty = default flow
    std::map<str, str> messages;            // lower-case key -> text ([Messages])
    std::vector<FinishOpt> finish;
    std::vector<TaskDef> tasks;
    std::vector<CostRow> costs;
    std::vector<unsigned char> icon;   // .ico bytes (may be empty)
    bool Load(MSIHANDLE h);
};

enum class PageId { Welcome, License, Scope, Options, Destination, Ready, Progress, Finish, Error, Info };

// ---------------------------------------------------------------- platform helpers (platform.cpp)
str Expand(const str& in, bool normalizeSlashes = true);           // {userpf} etc. ({app} -> "")
bool FullPath(const str& in, str& out);
bool IsRooted(const str& p);
bool IsProtectedPath(const str& fullPath);
str CheckWritable(const str& target);                              // "" = ok, else message
long long FreeBytes(const str& path);                              // -1 unknown
str DriveLabel(const str& path);
str FormatBytes(long long bytes);
bool BrowseFolder(HWND owner, str& path);
bool SystemUsesDark();
bool WantDark();                                                    // [Setup] Theme: dark, light, or follow Windows (default)
bool HighContrastOn();
int  WindowsBuild();
bool AccentRgb(unsigned char& r, unsigned char& g, unsigned char& b);
bool IsElevated();                                                  // this process already runs with administrator rights
bool RelaunchElevated();                                            // restart the installer with a UAC prompt; false if the user said no
bool IsAdminCapable();                                              // user is an administrator (elevated or able to elevate)
int  DetectInstalledContext(const str& productCode);               // 0 = not installed, 1 = per-user, 2 = per-machine
str  ReadRegString(HKEY root, const str& key, const str& name, REGSAM view);
void OpenFolder(const str& path);
void OpenTextFile(const str& path);
void Log(const str& line);
const str& LogPath();
str  Format(const wchar_t* fmt, ...);
bool Contains(const str& hay, const wchar_t* needle);              // case-insensitive
str  Lower(str s);

// ---------------------------------------------------------------- session shared between MSI thread and UI thread
struct Session
{
    MSIHANDLE h = 0;
    Config cfg;
    bool repair = false;
    bool perUser = true;        // current install mode (changed by the Scope page when cfg.dual)
    bool destEdited = false;    // user typed/browsed a custom folder; don't replace it when the mode changes
    bool headless = false;      // no window: uninstall or silent
    bool progressOnly = false;  // /qb: skip wizard pages
    str destination;
    std::map<str, bool> sel;    // task name -> selected
    std::map<str, bool> accepted;   // license page id -> accepted (kept when going back)
    std::atomic<bool> cancel{ false };
    HANDLE evStart = nullptr;   // user pressed Install
    HANDLE evUiGone = nullptr;  // UI thread exited
    HANDLE uiThread = nullptr;
    int exitCode = 0;           // 0 ok, 2 cancelled, 5 failed (informational)
    str resourcePath;

    long long RequiredBytes();
    bool IsSelected(const str& task) const;
};
extern Session G;

// ---------------------------------------------------------------- MSI message plumbing (session.cpp)
struct MsiMsg
{
    unsigned type = 0;          // INSTALLMESSAGE value (high byte)
    unsigned flags = 0;         // MB_* bits
    str f[6];                   // string fields 0..5 (field 0 = formatted template when present)
    int n[6] = { 0, 0, 0, 0, 0, 0 };
    str formatted;              // MsiFormatRecord result when available
};
bool UiStart(bool progressOnly);          // spawn UI thread (session.cpp)
void UiPost(MsiMsg* m);                   // marshal MSI message to the UI thread
void UiFinish(bool success, bool cancelled, const str& error);  // show final page, block until closed
void UiRequestInstallStart();             // called by UI: user clicked Install
void UiRequestExit(int code);             // called by UI: window is closing
void ApplySelectionToMsi();               // push destination / tasks into MSI properties
void RunUiThread();                       // window.cpp: creates the window and runs its message loop

}  // namespace msis
