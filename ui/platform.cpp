// platform.cpp - paths, disk space, folder picker, theme/accent detection, logging.
#include "msis.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include <cstdarg>
#include <cwchar>

namespace msis {

str Format(const wchar_t* fmt, ...)
{
    wchar_t buf[2048];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf(buf, 2047, fmt, ap);
    va_end(ap);
    buf[2047] = 0;
    return buf;
}

str Lower(str s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }

bool Contains(const str& hay, const wchar_t* needle) { return Lower(hay).find(Lower(needle)) != str::npos; }

static str Env(const wchar_t* name, const str& fallback)
{
    wchar_t buf[32768];
    DWORD n = GetEnvironmentVariableW(name, buf, 32768);
    return (n == 0 || n >= 32768) ? fallback : str(buf, n);
}

static str Known(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    str r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

static bool Is64BitOs()
{
    SYSTEM_INFO si; GetNativeSystemInfo(&si);
    return si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 || si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64;
}

static str TrimSlash(str s) { while (!s.empty() && s.back() == L'\\') s.pop_back(); return s; }

str Expand(const str& input, bool normalize)
{
    if (input.empty()) return L"";
    str pf = Env(L"ProgramFiles", L"C:\\Program Files");
    str pf32 = Env(L"ProgramFiles(x86)", pf);
    str windir = Env(L"WINDIR", L"C:\\Windows");
    str sys64 = windir + L"\\System32";
    str sys32 = windir + (Is64BitOs() ? L"\\SysWOW64" : L"\\System32");
    str local = Known(FOLDERID_LocalAppData);
    str roaming = Known(FOLDERID_RoamingAppData);
    wchar_t tmp[MAX_PATH + 2]; GetTempPathW(MAX_PATH, tmp);
    str group = Known(FOLDERID_StartMenu);
    std::map<str, str> m = {
        { L"{app}", L"" }, { L"{pf}", pf }, { L"{pf32}", pf32 }, { L"{pf64}", pf }, { L"{commonpf}", pf },
        { L"{userpf}", local + L"\\Programs" }, { L"{win}", windir }, { L"{sys}", sys64 }, { L"{sys32}", sys32 }, { L"{sys64}", sys64 },
        { L"{desktop}", Known(FOLDERID_Desktop) }, { L"{commondesktop}", Known(FOLDERID_PublicDesktop) },
        { L"{startmenu}", group }, { L"{commonstartmenu}", Known(FOLDERID_CommonStartMenu) },
        { L"{startup}", Known(FOLDERID_Startup) }, { L"{commonstartup}", Known(FOLDERID_CommonStartup) },
        { L"{userappdata}", roaming }, { L"{appdata}", roaming }, { L"{commonappdata}", Known(FOLDERID_ProgramData) },
        { L"{localappdata}", local }, { L"{tmp}", TrimSlash(tmp) },
        { L"{group}", Known(FOLDERID_Programs) + L"\\" + (G.cfg.appName.empty() ? L"App" : G.cfg.appName) },
        { L"{autopf}", G.perUser ? local + L"\\Programs" : pf },
        { L"{autoappdata}", G.perUser ? roaming : Known(FOLDERID_ProgramData) },
        { L"{autodesktop}", G.perUser ? Known(FOLDERID_Desktop) : Known(FOLDERID_PublicDesktop) },
        { L"{autostartmenu}", G.perUser ? group : Known(FOLDERID_CommonStartMenu) },
        { L"{autostartup}", G.perUser ? Known(FOLDERID_Startup) : Known(FOLDERID_CommonStartup) },
    };
    str out;
    for (size_t i = 0; i < input.size();)
    {
        if (input[i] == L'{')
        {
            size_t j = i + 1;
            while (j < input.size() && iswalnum(input[j])) j++;
            if (j < input.size() && input[j] == L'}' && j > i + 1)
            {
                auto it = m.find(Lower(input.substr(i, j - i + 1)));
                out += it != m.end() ? it->second : input.substr(i, j - i + 1);
                i = j + 1;
                continue;
            }
        }
        out += input[i++];
    }
    if (normalize) std::replace(out.begin(), out.end(), L'/', L'\\');
    return out;
}

bool FullPath(const str& in, str& out)
{
    wchar_t buf[32768];
    DWORD n = GetFullPathNameW(in.c_str(), 32768, buf, nullptr);
    if (n == 0 || n >= 32768) return false;
    out.assign(buf, n);
    return true;
}

bool IsRooted(const str& p)
{
    if (p.empty()) return false;
    if (p[0] == L'\\' || p[0] == L'/') return true;
    return p.size() >= 2 && p[1] == L':' && iswalpha(p[0]);
}

static bool IsUnder(const str& path, const str& root)
{
    str a = Lower(path), r = Lower(root);
    return a == r || a.compare(0, r.size() + 1, r + L"\\") == 0;
}

bool IsProtectedPath(const str& fullPath)
{
    str n = TrimSlash(fullPath);
    str pf = TrimSlash(Env(L"ProgramFiles", L"C:\\Program Files"));
    str pf32 = TrimSlash(Env(L"ProgramFiles(x86)", pf));
    str win = TrimSlash(Env(L"WINDIR", L"C:\\Windows"));
    return IsUnder(n, pf) || IsUnder(n, pf32) || IsUnder(n, win);
}

static bool DirExists(const str& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static str ParentDir(const str& p)
{
    str t = TrimSlash(p);
    size_t s = t.find_last_of(L'\\');
    if (s == str::npos) return L"";
    if (s == 2 && t[1] == L':') return t.substr(0, 3);   // drive root
    if (s == 0) return L"";
    return t.substr(0, s);
}

str CheckWritable(const str& target)
{
    str dir = target;
    while (!dir.empty() && !DirExists(dir))
    {
        str up = ParentDir(dir);
        if (up == dir) { dir.clear(); break; }
        dir = up;
    }
    if (dir.empty()) return L"Drive or folder not found.";
    GUID g; CoCreateGuid(&g);
    // Probe by creating (and removing) a sub folder: that is what the installer does, and it also works in
    // places like C:\ where standard users may create folders but not files.
    str probe = TrimSlash(dir) + L"\\.msis-write-" + Format(L"%08lX", g.Data1);
    if (!CreateDirectoryW(probe.c_str(), nullptr))
    {
        DWORD e = GetLastError();
        wchar_t* msg = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (LPWSTR)&msg, 0, nullptr);
        str m = msg ? msg : L"Access denied.";
        if (msg) LocalFree(msg);
        while (!m.empty() && (m.back() == L'\r' || m.back() == L'\n' || m.back() == L' ')) m.pop_back();
        return L"Can't write to this folder: " + m;
    }
    RemoveDirectoryW(probe.c_str());
    return L"";
}

str DriveLabel(const str& path)
{
    str full;
    if (!FullPath(path, full)) return L"";
    wchar_t root[MAX_PATH];
    if (!GetVolumePathNameW(full.c_str(), root, MAX_PATH)) return L"";
    return root;
}

long long FreeBytes(const str& path)
{
    str full;
    if (!FullPath(path, full)) return -1;
    if (full.compare(0, 2, L"\\\\") == 0) return -1;
    if (full.size() < 3 || full[1] != L':') return -1;
    ULARGE_INTEGER avail;
    str root = full.substr(0, 3);
    if (!GetDiskFreeSpaceExW(root.c_str(), &avail, nullptr, nullptr)) return -1;
    return (long long)avail.QuadPart;
}

str FormatBytes(long long bytes)
{
    if (bytes < 0) return L"unknown";
    static const wchar_t* u[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
    double v = (double)bytes; int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    if (i == 0) return Format(L"%lld B", bytes);
    // .NET "0" rounds half away from zero; "0.#" keeps one decimal when needed.
    if (v >= 100) return Format(L"%.0f %s", v, u[i]);
    str s = Format(L"%.1f", v);
    if (s.size() > 2 && s.substr(s.size() - 2) == L".0") s.resize(s.size() - 2);
    return s + L" " + u[i];
}

static int CALLBACK BrowseCb(HWND h, UINT msg, LPARAM, LPARAM data)
{
    if (msg == BFFM_INITIALIZED && data) SendMessageW(h, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

bool BrowseFolder(HWND owner, str& path)
{
    str cur = Expand(path);
    BROWSEINFOW bi = {};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"Choose install folder";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (DirExists(cur)) { bi.lpfn = BrowseCb; bi.lParam = (LPARAM)cur.c_str(); }
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return false;
    wchar_t buf[MAX_PATH * 2];
    bool ok = SHGetPathFromIDListW(pidl, buf) != FALSE;
    CoTaskMemFree(pidl);
    if (ok) path = buf;
    return ok;
}

bool IsElevated()
{
    HANDLE tok = nullptr; bool el = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        TOKEN_ELEVATION e = {}; DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n)) el = e.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return el;
}

bool IsAdminCapable()
{
    HANDLE tok = nullptr; bool admin = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        TOKEN_ELEVATION_TYPE t = TokenElevationTypeDefault; DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevationType, &t, sizeof(t), &n) && (t == TokenElevationTypeFull || t == TokenElevationTypeLimited)) admin = true;
        CloseHandle(tok);
    }
    if (!admin)
    {
        SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY; PSID sid = nullptr; BOOL m = FALSE;
        if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &sid))
        { CheckTokenMembership(nullptr, sid, &m); FreeSid(sid); }
        admin = m != FALSE;
    }
    return admin;
}

int DetectInstalledContext(const str& productCode)
{
    wchar_t buf[8]; DWORD n = 8;
    UINT r = MsiGetProductInfoExW(productCode.c_str(), nullptr, MSIINSTALLCONTEXT_MACHINE, INSTALLPROPERTY_PRODUCTNAME, buf, &n);
    if (r == ERROR_SUCCESS || r == ERROR_MORE_DATA) return 2;
    n = 8;
    r = MsiGetProductInfoExW(productCode.c_str(), nullptr, MSIINSTALLCONTEXT_USERUNMANAGED, INSTALLPROPERTY_PRODUCTNAME, buf, &n);
    if (r == ERROR_SUCCESS || r == ERROR_MORE_DATA) return 1;
    return 0;
}

bool SystemUsesDark()
{
    DWORD v = 1, n = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS)
        return v == 0;
    return false;   // original falls back to Light when the value is missing
}

bool WantDark()
{
    if (G.cfg.theme == L"dark") return true;
    if (G.cfg.theme == L"light") return false;
    return SystemUsesDark();
}

bool HighContrastOn()
{
    HIGHCONTRASTW hc = { sizeof(hc) };
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
}

// The installer process can be told it runs on an old Windows (RtlGetVersion returned 6000, i.e. Vista, in msiexec), which
// switched every backdrop off. Ask several sources and trust the highest answer.
int WindowsBuild()
{
    int build = 0;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) return 0;
    typedef void(WINAPI * NtNumbersFn)(DWORD*, DWORD*, DWORD*);
    if (NtNumbersFn fn = (NtNumbersFn)GetProcAddress(nt, "RtlGetNtVersionNumbers"))   // not affected by compatibility shims
    {
        DWORD major = 0, minor = 0, b = 0;
        fn(&major, &minor, &b);
        build = (int)(b & 0xFFFF);                                                    // the top bits are flags
    }
    str reg = ReadRegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber", KEY_WOW64_64KEY);
    build = std::max(build, _wtoi(reg.c_str()));
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi = { sizeof(vi) };
    RtlGetVersionFn get = (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion");
    if (get && get(&vi) == 0) build = std::max(build, (int)vi.dwBuildNumber);
    return build;
}

bool AccentRgb(unsigned char& r, unsigned char& g, unsigned char& b)
{
    DWORD c = 0; BOOL opaque = FALSE;
    if (FAILED(DwmGetColorizationColor(&c, &opaque))) return false;
    r = (c >> 16) & 0xFF; g = (c >> 8) & 0xFF; b = c & 0xFF;
    return true;
}

str ReadRegString(HKEY root, const str& key, const str& name, REGSAM view)
{
    HKEY k;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_QUERY_VALUE | view, &k) != ERROR_SUCCESS) return L"";
    wchar_t buf[2048]; DWORD n = sizeof(buf), type = 0;
    str r;
    if (RegQueryValueExW(k, name.c_str(), nullptr, &type, (LPBYTE)buf, &n) == ERROR_SUCCESS && type == REG_SZ)
        r.assign(buf, wcsnlen(buf, n / 2));
    RegCloseKey(k);
    return r;
}

void OpenFolder(const str& path)
{
    str args = L"\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void OpenTextFile(const str& path)
{
    str args = L"\"" + path + L"\"";
    HINSTANCE r = ShellExecuteW(nullptr, L"open", L"notepad.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
    {
        str sel = L"/select,\"" + path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", sel.c_str(), nullptr, SW_SHOWNORMAL);
    }
}

const str& LogPath()
{
    static str p;
    if (p.empty())
    {
        wchar_t t[MAX_PATH + 2]; GetTempPathW(MAX_PATH, t);
        p = str(t) + L"MsisSetup.log";
    }
    return p;
}

void Log(const str& line)
{
    SYSTEMTIME st; GetLocalTime(&st);
    str s = Format(L"%04d-%02d-%02dT%02d:%02d:%02d ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond) + line + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], n, nullptr, nullptr);
    HANDLE f = CreateFileW(LogPath().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w; WriteFile(f, u.data(), (DWORD)u.size(), &w, nullptr);
    CloseHandle(f);
}

}  // namespace msis
