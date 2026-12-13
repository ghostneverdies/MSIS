// session.cpp - MSI embedded UI entry points (InitializeEmbeddedUI / EmbeddedUIHandler / ShutdownEmbeddedUI),
// reading the Msis configuration out of the MSI database, and the glue between the MSI engine and the UI thread.
#include "ui.h"
#include <shellapi.h>

namespace msis {

Session G;
static std::atomic<bool> g_rollback{ false }, g_fatal{ false };
static str g_errors;
static CRITICAL_SECTION g_cs;
static bool g_csInit = false;

// ---------------------------------------------------------------- MSI helpers
static str GetProp(MSIHANDLE h, const wchar_t* name)
{
    DWORD n = 0; wchar_t empty[1] = L"";
    UINT r = MsiGetPropertyW(h, name, empty, &n);
    if (r != ERROR_MORE_DATA && r != ERROR_SUCCESS) return L"";
    std::vector<wchar_t> b(n + 2);
    n = (DWORD)b.size();
    if (MsiGetPropertyW(h, name, b.data(), &n) != ERROR_SUCCESS) return L"";
    return str(b.data(), n);
}

static str RecStr(MSIHANDLE rec, UINT f)
{
    if (!rec) return L"";
    DWORD n = 0; wchar_t e[1] = L"";
    UINT r = MsiRecordGetStringW(rec, f, e, &n);
    if (r != ERROR_MORE_DATA && r != ERROR_SUCCESS) return L"";
    std::vector<wchar_t> b(n + 2); n = (DWORD)b.size();
    if (MsiRecordGetStringW(rec, f, b.data(), &n) != ERROR_SUCCESS) return L"";
    return str(b.data(), n);
}

static bool ReadStream(MSIHANDLE rec, UINT field, std::vector<unsigned char>& out)
{
    for (;;)
    {
        char buf[16384]; DWORD got = sizeof(buf);
        if (MsiRecordReadStream(rec, field, buf, &got) != ERROR_SUCCESS) return !out.empty();
        if (!got) break;
        out.insert(out.end(), buf, buf + got);
    }
    return true;
}

static str Utf8(const std::vector<unsigned char>& b)
{
    size_t off = (b.size() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) ? 3 : 0;
    if (b.size() <= off) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char*)&b[off], (int)(b.size() - off), nullptr, 0);
    str s(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, (const char*)&b[off], (int)(b.size() - off), &s[0], n);
    return s;
}

static void ForEachRow(MSIHANDLE db, const wchar_t* sql, const std::function<void(MSIHANDLE)>& fn)
{
    MSIHANDLE view = 0;
    if (MsiDatabaseOpenViewW(db, sql, &view) != ERROR_SUCCESS) return;
    if (MsiViewExecute(view, 0) == ERROR_SUCCESS)
    {
        MSIHANDLE rec = 0;
        while (MsiViewFetch(view, &rec) == ERROR_SUCCESS) { fn(rec); MsiCloseHandle(rec); }
    }
    MsiViewClose(view); MsiCloseHandle(view);
}

bool Config::Load(MSIHANDLE h)
{
    productCode = GetProp(h, L"ProductCode"); upgradeCode = GetProp(h, L"UpgradeCode");
    appName = GetProp(h, L"ProductName"); appVersion = GetProp(h, L"MsisAppVersion"); publisher = GetProp(h, L"Manufacturer");
    str bd = GetProp(h, L"MsisBackdrop"); backdrop = bd.empty() ? L"mica" : Lower(bd);
    defaultDir = GetProp(h, L"MsisDefaultDir");
    str au = GetProp(h, L"ALLUSERS");
    dual = GetProp(h, L"MsisDual") == L"1";
    perUser = au.empty() || (au == L"2" && !GetProp(h, L"MSIINSTALLPERUSER").empty());
    showClose = GetProp(h, L"MsisShowClose") != L"0";
    noDirPage = GetProp(h, L"MsisNoDirPage") == L"1";
    sidebar = GetProp(h, L"MsisSidebar") != L"0";
    elevated = GetProp(h, L"MSISELEVATED") == L"1";
    { str t = Lower(GetProp(h, L"MsisTheme")); if (t == L"dark" || t == L"light") theme = t; }
    silent = GetProp(h, L"MsisSilent") == L"1";
    MSIHANDLE db = MsiGetActiveDatabase(h);
    if (!db) return false;
    ForEachRow(db, L"SELECT `Name`,`Description`,`GroupName`,`Property`,`DefaultOn` FROM `MsisTask` ORDER BY `Sequence`", [&](MSIHANDLE r)
    {
        TaskDef t; t.name = RecStr(r, 1); t.desc = RecStr(r, 2); t.group = RecStr(r, 3); t.prop = RecStr(r, 4);
        t.defOn = MsiRecordGetInteger(r, 5) != 0;
        tasks.push_back(t);
    });
    taskCheckbox = GetProp(h, L"MsisTaskStyle") != L"toggle";
    { str t = GetProp(h, L"MsisBackdropTint"); if (!t.empty()) backdropTint = std::max(0, std::min(90, _wtoi(t.c_str()))); }
    ForEachRow(db, L"SELECT `Id`,`Type`,`Title`,`Subtitle`,`Step`,`Text`,`Phase` FROM `MsisPage` ORDER BY `Sequence`", [&](MSIHANDLE r)
    {
        PageDef p; p.id = RecStr(r, 1); p.type = RecStr(r, 2); p.title = RecStr(r, 3); p.subtitle = RecStr(r, 4);
        p.step = RecStr(r, 5); p.text = RecStr(r, 6); p.phase = RecStr(r, 7);
        pages.push_back(p);
    });
    for (PageDef& p : pages)       // License / Info pages that load their text from a file
    {
        str sql = L"SELECT `Data` FROM `Binary` WHERE `Name`='MsisPage_" + p.id + L"'";
        ForEachRow(db, sql.c_str(), [&](MSIHANDLE r) { std::vector<unsigned char> b; if (ReadStream(r, 1, b)) p.text = Utf8(b); });
    }
    ForEachRow(db, L"SELECT `Key`,`Value` FROM `MsisMessage`", [&](MSIHANDLE r) { messages[Lower(RecStr(r, 1))] = RecStr(r, 2); });
    ForEachRow(db, L"SELECT `Id`,`Description`,`Filename`,`Parameters`,`WorkingDir`,`DefaultOn` FROM `MsisFinish` ORDER BY `Sequence`", [&](MSIHANDLE r)
    {
        FinishOpt f; f.id = RecStr(r, 1); f.desc = RecStr(r, 2); f.file = RecStr(r, 3); f.params = RecStr(r, 4); f.dir = RecStr(r, 5);
        f.defOn = MsiRecordGetInteger(r, 6) != 0;
        finish.push_back(f);
    });
    ForEachRow(db, L"SELECT `Data` FROM `Binary` WHERE `Name`='MsisLicense'", [&](MSIHANDLE r)
    {
        std::vector<unsigned char> b; if (ReadStream(r, 1, b)) license = Utf8(b);
    });
    ForEachRow(db, L"SELECT `Data` FROM `Icon` WHERE `Name`='AppIcon.ico'", [&](MSIHANDLE r) { ReadStream(r, 1, icon); });
    ForEachRow(db, L"SELECT `Component`.`Condition`,`File`.`FileSize` FROM `File`,`Component` WHERE `File`.`Component_`=`Component`.`Component`", [&](MSIHANDLE r)
    {
        CostRow c; c.condition = RecStr(r, 1); c.size = (unsigned long long)std::max(0, MsiRecordGetInteger(r, 2));
        costs.push_back(c);
    });
    MsiCloseHandle(db);
    return true;
}

// Tiny evaluator for the conditions msis generates:  PROP="1" [AND PROP<>"1" ...]
bool Session::IsSelected(const str& task) const
{
    auto it = sel.find(task);
    if (it != sel.end()) return it->second;
    for (const TaskDef& t : cfg.tasks) if (t.name == task) return t.defOn;
    return true;
}

static bool EvalCondition(const str& cond)
{
    if (cond.empty()) return true;
    size_t pos = 0;
    while (pos < cond.size())
    {
        size_t e = cond.find(L" AND ", pos);
        str clause = cond.substr(pos, e == str::npos ? str::npos : e - pos);
        pos = e == str::npos ? cond.size() : e + 5;
        bool neg = clause.find(L"<>") != str::npos;
        size_t op = clause.find(neg ? L"<>" : L"=");
        if (op == str::npos) continue;
        str prop = clause.substr(0, op);
        for (const TaskDef& t : G.cfg.tasks)
            if (t.prop == prop) { bool on = G.IsSelected(t.name); if (neg ? on : !on) return false; }
    }
    return true;
}

long long Session::RequiredBytes()
{
    unsigned long long total = 0;
    for (const CostRow& c : cfg.costs) if (EvalCondition(c.condition)) total += c.size;
    return (long long)total;
}

// An installer that is not elevated cannot install for all users (Windows Installer error 1925 and no prompt), so start it again
// with administrator rights. The new copy skips the "Install for" page (MSISELEVATED=1) and installs for everyone (ALLUSERS=1).
bool RelaunchElevated()
{
    str pkg = GetProp(G.h, L"OriginalDatabase");
    if (pkg.empty()) { Log(L"RelaunchElevated: OriginalDatabase is empty"); return false; }
    str args = L"/i \"" + pkg + L"\" ALLUSERS=1 MSISELEVATED=1";
    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas"; sei.lpFile = L"msiexec.exe"; sei.lpParameters = args.c_str(); sei.nShow = SW_SHOWNORMAL;
    bool ok = ShellExecuteExW(&sei) != FALSE;
    Log(ok ? L"RelaunchElevated: started the elevated installer" : Format(L"RelaunchElevated: failed (error %lu)", GetLastError()));
    return ok;
}

void ApplySelectionToMsi()
{
    if (!G.h) return;
    str dir = G.destination;
    if (!dir.empty() && dir.back() != L'\\') dir += L"\\";
    if (!dir.empty()) MsiSetPropertyW(G.h, L"INSTALLFOLDER", dir.c_str());
    for (const TaskDef& t : G.cfg.tasks) MsiSetPropertyW(G.h, t.prop.c_str(), G.IsSelected(t.name) ? L"1" : L"0");
    if (G.cfg.dual)
    {
        // dual-purpose package: the wizard decides between a per-user and a per-machine install
        MsiSetPropertyW(G.h, L"ALLUSERS", G.perUser ? L"2" : L"1");
        MsiSetPropertyW(G.h, L"MSIINSTALLPERUSER", G.perUser ? L"1" : L"");
    }
    if (G.repair) { MsiSetPropertyW(G.h, L"REINSTALL", L"ALL"); MsiSetPropertyW(G.h, L"REINSTALLMODE", L"vamus"); }
    Log(L"Selection applied. Destination: " + dir);
}

// ---------------------------------------------------------------- UI thread control
static DWORD WINAPI UiThreadProc(LPVOID)
{
    RunUiThread();
    SetEvent(G.evUiGone);
    return 0;
}

bool UiStart(bool progressOnly)
{
    G.progressOnly = progressOnly;
    G.evStart = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    G.evUiGone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    G.uiThread = CreateThread(nullptr, 0, UiThreadProc, nullptr, 0, nullptr);
    return G.uiThread != nullptr;
}

void UiRequestInstallStart() { if (G.evStart) SetEvent(G.evStart); }
void UiRequestExit(int code) { G.exitCode = code; }

// ---------------------------------------------------------------- persisted selection (repair)
static void LoadPersisted()
{
    str key = L"Software\\Msis\\" + G.cfg.upgradeCode;
    HKEY root = G.perUser ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
    for (const TaskDef& t : G.cfg.tasks)
    {
        str v = ReadRegString(root, key, L"Task_" + t.name, KEY_WOW64_64KEY);
        if (v == L"1") G.sel[t.name] = true; else if (v == L"0") G.sel[t.name] = false;
    }
}

}  // namespace msis

// ---------------------------------------------------------------- exported embedded UI entry points
using namespace msis;

static const wchar_t* FriendlyError(int code)
{
    switch (code)
    {
    case 1601: return L"Windows Installer is not accessible.";
    case 1603: return L"Fatal error during installation.";
    case 1721: return L"A program required for this install to complete could not be run.";
    case 1722: return L"A program run as part of the setup did not finish as expected.";
    case 1925: return L"You do not have sufficient privileges to complete this installation for all users of the machine.";
    case 1303: return L"The installer has insufficient privileges to access this directory.";
    case 1304: return L"Error writing to file.";
    case 1311: return L"Source file not found.";
    case 1500: return L"Another installation is in progress. Complete that installation before proceeding with this install.";
    }
    return nullptr;
}

extern "C" __declspec(dllexport) UINT WINAPI InitializeEmbeddedUI(MSIHANDLE hInstall, LPCWSTR szResourcePath, int* pUILevel)
{
    if (!g_csInit) { InitializeCriticalSection(&g_cs); g_csInit = true; }
    G.h = hInstall; G.resourcePath = szResourcePath ? szResourcePath : L"";
    Log(L"InitializeEmbeddedUI");
    if (!G.cfg.Load(hInstall)) { Log(L"No Msis configuration; declining embedded UI."); return ERROR_NO_MORE_ITEMS; }
    int level = pUILevel ? (*pUILevel & 0x0007) : INSTALLUILEVEL_FULL;
    bool uninstall = !GetProp(hInstall, L"REMOVE").empty();
    bool installed = !GetProp(hInstall, L"Installed").empty();
    G.repair = installed && !uninstall;
    if (uninstall || G.cfg.silent || level == INSTALLUILEVEL_NONE)
    {
        G.headless = true;
        if (pUILevel) *pUILevel = INSTALLUILEVEL_NONE;
        return ERROR_SUCCESS;
    }
    // default selection and destination
    for (const TaskDef& t : G.cfg.tasks) G.sel[t.name] = t.defOn;
    G.perUser = G.cfg.perUser;
    if (G.repair)
    {
        int ctx = DetectInstalledContext(G.cfg.productCode);
        if (ctx) G.perUser = ctx == 1;
    }
    G.destination = Expand(G.cfg.defaultDir);
    if (G.repair)
    {
        LoadPersisted();
        wchar_t loc[MAX_PATH * 2]; DWORD n = MAX_PATH * 2;
        if (MsiGetProductInfoW(G.cfg.productCode.c_str(), INSTALLPROPERTY_INSTALLLOCATION, loc, &n) == ERROR_SUCCESS && loc[0])
        {
            str d = loc; while (d.size() > 3 && d.back() == L'\\') d.pop_back();
            G.destination = d;
        }
    }
    bool progressOnly = level != INSTALLUILEVEL_FULL && level != INSTALLUILEVEL_DEFAULT;
    if (progressOnly && G.destination.empty()) G.destination = Expand(G.cfg.defaultDir);
    if (!UiStart(progressOnly)) return ERROR_INSTALL_FAILURE;
    HANDLE hs[2] = { G.evStart, G.evUiGone };
    DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
    if (w != WAIT_OBJECT_0)
    {
        if (G.exitCode == 5) { Log(L"UI could not start; falling back to the default installer UI."); WaitForSingleObject(G.uiThread, 5000); return ERROR_NO_MORE_ITEMS; }
        Log(L"User left the wizard before installation started.");
        WaitForSingleObject(G.uiThread, 5000);
        return ERROR_INSTALL_USEREXIT;
    }
    ApplySelectionToMsi();
    if (pUILevel) *pUILevel = INSTALLUILEVEL_NONE;      // our window replaces the built-in progress UI
    return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) INT WINAPI EmbeddedUIHandler(UINT uiMessageType, MSIHANDLE hRecord)
{
    unsigned type = uiMessageType & 0xFF000000u;
    unsigned flags = uiMessageType & 0x00FFFFFFu;
    MsiMsg* m = new MsiMsg();
    m->type = type; m->flags = flags;
    UINT fc = hRecord ? MsiRecordGetFieldCount(hRecord) : 0;
    for (UINT i = 0; i < 6 && i <= fc; i++)
    {
        m->f[i] = RecStr(hRecord, i);
        int v = MsiRecordGetInteger(hRecord, i);
        m->n[i] = (unsigned)v == (unsigned)MSI_NULL_INTEGER ? 0 : v;
    }
    if (hRecord && (type == 0x01000000 || type == 0x02000000 || type == INSTALLMESSAGE_FATALEXIT))
    {
        DWORD n = 0; wchar_t e[1] = L"";
        if (MsiFormatRecordW(0, hRecord, e, &n) == ERROR_MORE_DATA)
        {
            std::vector<wchar_t> b(n + 2); n = (DWORD)b.size();
            if (MsiFormatRecordW(0, hRecord, b.data(), &n) == ERROR_SUCCESS) m->formatted = str(b.data(), n);
        }
    }
    if (type == 0x0A000000 && m->n[1] == 0 && m->n[3] == 1) g_rollback = true;
    if (type == INSTALLMESSAGE_FATALEXIT) g_fatal = true;
    if (type == 0x01000000 || type == INSTALLMESSAGE_FATALEXIT)
    {
        str text = m->formatted;
        if (m->f[0].empty() && FriendlyError(m->n[1])) text = str(FriendlyError(m->n[1])) + L"\n" + text;
        if (!text.empty())
        {
            Log(L"MSI error: " + text);
            EnterCriticalSection(&g_cs);
            if (g_errors.find(text) == str::npos) g_errors += (g_errors.empty() ? L"" : L"\n") + text;
            LeaveCriticalSection(&g_cs);
        }
    }
    else if (type == 0x08000000) Log(L"Action: " + m->f[1] + L" " + m->f[2]);

    bool needsAnswer = type == 0x01000000 || type == 0x02000000 || type == 0x03000000 || type == 0x05000000 ||
                       type == 0x06000000 || type == 0x07000000 || type == 0x19000000 || type == INSTALLMESSAGE_FATALEXIT;
    if (G.headless || !G.evStart) { delete m; return needsAnswer ? 0 : IDOK; }
    UiPost(m);
    if (G.cancel.load() && !needsAnswer) return IDCANCEL;
    return needsAnswer ? 0 : IDOK;
}

extern "C" __declspec(dllexport) void WINAPI ShutdownEmbeddedUI()
{
    Log(L"ShutdownEmbeddedUI");
    if (G.headless || !G.uiThread) return;
    bool cancelled = G.cancel.load();
    bool ok = !cancelled && !g_rollback.load() && !g_fatal.load() && g_errors.empty();
    str err = g_errors;
    if (!ok && err.empty()) err = cancelled ? L"" : L"Setup could not finish. Open the log for details.";
    UiFinish(ok, cancelled && !ok, err);
    WaitForSingleObject(G.uiThread, 10000);
    CloseHandle(G.uiThread); G.uiThread = nullptr;
}
