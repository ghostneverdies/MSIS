// ca.cpp - custom action entry point (type 1, DLL from the Binary table) used for [Run]/[UninstallRun] entries.
// Running commands through this DLL (instead of a plain EXE custom action) gives us the original installer's
// behaviour: hidden windows, optional waiting, and the exact "Command failed with exit code N: path" message.
#include "msis.h"
#include <shlobj.h>
#include <wincrypt.h>

using namespace msis;

static str GetData(MSIHANDLE h)
{
    DWORD n = 0; wchar_t e[1] = L"";
    UINT r = MsiGetPropertyW(h, L"CustomActionData", e, &n);
    if (r != ERROR_MORE_DATA) return L"";
    std::vector<wchar_t> b(n + 2); n = (DWORD)b.size();
    MsiGetPropertyW(h, L"CustomActionData", b.data(), &n);
    return str(b.data(), n);
}

static void Report(MSIHANDLE h, const str& text)
{
    PMSIHANDLE rec = MsiCreateRecord(1);
    MsiRecordSetStringW(rec, 0, L"[1]");
    MsiRecordSetStringW(rec, 1, text.c_str());
    MsiProcessMessage(h, (INSTALLMESSAGE)(INSTALLMESSAGE_ERROR | MB_OK), rec);
}

static std::vector<str> Split(const str& s, wchar_t sep)
{
    std::vector<str> out; size_t p = 0;
    for (;;) { size_t e = s.find(sep, p); out.push_back(s.substr(p, e == str::npos ? str::npos : e - p)); if (e == str::npos) break; p = e + 1; }
    return out;
}

// CustomActionData: file \x1F parameters \x1F workingDir \x1F wait(1/0) \x1F hidden(1/0)
extern "C" __declspec(dllexport) UINT WINAPI MsisRun(MSIHANDLE h)
{
    std::vector<str> f = Split(GetData(h), L'\x1F');
    if (f.size() < 5 || f[0].empty()) { Report(h, L"Command failed: no program specified."); return ERROR_INSTALL_FAILURE; }
    str file = f[0], args = f[1], dir = f[2];
    bool wait = f[3] == L"1", hidden = f[4] == L"1";
    str cmd = L"\"" + file + L"\"" + (args.empty() ? L"" : L" " + args);
    std::vector<wchar_t> cl(cmd.begin(), cmd.end()); cl.push_back(0);
    STARTUPINFOW si = { sizeof(si) };
    DWORD flags = 0;
    if (hidden) { si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE; flags |= CREATE_NO_WINDOW; }
    PROCESS_INFORMATION pi = {};
    if (dir.empty())
    {
        size_t s = file.find_last_of(L'\\');
        if (s != str::npos && s > 2) { DWORD a = GetFileAttributesW(file.c_str()); if (a != INVALID_FILE_ATTRIBUTES) dir = file.substr(0, s); }
    }
    if (!CreateProcessW(nullptr, cl.data(), nullptr, nullptr, FALSE, flags, nullptr, dir.empty() ? nullptr : dir.c_str(), &si, &pi))
    {
        DWORD e = GetLastError();
        wchar_t* msg = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (LPWSTR)&msg, 0, nullptr);
        str m = msg ? msg : L"Unknown error"; if (msg) LocalFree(msg);
        while (!m.empty() && (m.back() == L'\r' || m.back() == L'\n' || m.back() == L' ')) m.pop_back();
        Report(h, L"Could not start " + file + L": " + m);
        return ERROR_INSTALL_FAILURE;
    }
    CloseHandle(pi.hThread);
    if (!wait) { CloseHandle(pi.hProcess); return ERROR_SUCCESS; }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (code != 0)
    {
        Report(h, Format(L"Command failed with exit code %lu: ", code) + file);
        return ERROR_INSTALL_FAILURE;
    }
    return ERROR_SUCCESS;
}


// =====================================================================================================
//  Downloads: curl.exe (built into Windows 10 1803+) wrapped with progress, errors, SHA-256 and extraction.
// =====================================================================================================

static str Utf16(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    str w(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static bool DirExists(const str& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static bool FileExists(const str& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

static void DeleteTree(const str& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            str n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            str p = dir + L"\\" + n;
            SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) DeleteTree(p);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

static const wchar_t* kMarker = L".msis-extracted";

static bool Tick(MSIHANDLE h, int ticks)
{
    if (ticks <= 0) return true;
    PMSIHANDLE r = MsiCreateRecord(3);
    MsiRecordSetInteger(r, 1, 2); MsiRecordSetInteger(r, 2, ticks); MsiRecordSetInteger(r, 3, 0);
    return MsiProcessMessage(h, INSTALLMESSAGE_PROGRESS, r) != IDCANCEL;
}

// ACTIONDATA record: [1]=tag [2]=name [3]=percent [4]=amount [5]=speed
static bool Data(MSIHANDLE h, const wchar_t* tag, const str& name, int pct, const str& amount, const str& speed)
{
    PMSIHANDLE r = MsiCreateRecord(5);
    MsiRecordSetStringW(r, 1, tag); MsiRecordSetStringW(r, 2, name.c_str()); MsiRecordSetInteger(r, 3, pct);
    MsiRecordSetStringW(r, 4, amount.c_str()); MsiRecordSetStringW(r, 5, speed.c_str());
    return MsiProcessMessage(h, INSTALLMESSAGE_ACTIONDATA, r) != IDCANCEL;
}

static void Fail(MSIHANDLE h, const str& text) { Report(h, text); }

static str Human(const std::string& v, const wchar_t* unitSuffix)
{
    if (v.empty()) return L"";
    char last = v.back();
    str n = Utf16(v), unit = L"B";
    if (last == 'k' || last == 'K') { unit = L"KB"; n.pop_back(); }
    else if (last == 'M') { unit = L"MB"; n.pop_back(); }
    else if (last == 'G') { unit = L"GB"; n.pop_back(); }
    else if (last == 'T') { unit = L"TB"; n.pop_back(); }
    return n + L" " + unit + unitSuffix;
}

static bool ParseMeter(const std::string& line, int& pct, std::string& total, std::string& recv, std::string& speed)
{
    std::vector<std::string> t; std::string cur;
    for (char c : line) { if (c == ' ' || c == '\t') { if (!cur.empty()) t.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) t.push_back(cur);
    if (t.size() < 12) return false;
    for (char c : t[0]) if (c < '0' || c > '9') return false;
    pct = atoi(t[0].c_str()); total = t[1]; recv = t[3]; speed = t[11];
    return true;
}

// Runs a command with stdout+stderr captured. onData is called with every chunk; return false to cancel.
static bool RunCaptured(const str& cmd, const str& cwd, const std::function<bool(const std::string&)>& onData, DWORD& exitCode, bool& cancelled)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = wr;
    std::vector<wchar_t> cl(cmd.begin(), cmd.end()); cl.push_back(0);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    CloseHandle(wr); if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return false; }
    CloseHandle(pi.hThread);
    cancelled = false;
    for (;;)
    {
        DWORD avail = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail)
        {
            char buf[4096]; DWORD got = 0;
            if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || !got) break;
            if (!onData(std::string(buf, got))) { cancelled = true; break; }
        }
        if (cancelled) { TerminateProcess(pi.hProcess, 1); break; }
        if (WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0)
        {
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail)
            {
                char buf[4096]; DWORD got = 0;
                if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || !got) break;
                onData(std::string(buf, got));
            }
            break;
        }
    }
    WaitForSingleObject(pi.hProcess, 5000);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess); CloseHandle(rd);
    return true;
}

static str CurlReason(DWORD code)
{
    switch (code)
    {
    case 6: return L"couldn't resolve the server name (no internet connection or DNS problem)";
    case 7: return L"couldn't connect to the server";
    case 18: case 56: return L"the connection was interrupted";
    case 22: return L"the server refused the request (file not found or access denied)";
    case 23: return L"couldn't save the file (disk full or access denied)";
    case 28: return L"the connection timed out";
    case 35: return L"the secure connection could not be established";
    case 47: return L"too many redirects";
    case 52: return L"the server sent an empty reply";
    case 60: case 51: case 58: case 59: case 77: case 82: case 83: return L"the server's certificate could not be verified";
    case 1: return L"the URL scheme is not allowed";
    case 3: return L"the URL is malformed";
    }
    return Format(L"curl error %lu", code);
}

static bool Sha256Hex(const str& path, std::string& hex)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    HCRYPTPROV prov = 0; HCRYPTHASH hash = 0; bool ok = false;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) && CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash))
    {
        std::vector<BYTE> buf(1 << 16); DWORD got = 0; ok = true;
        while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) CryptHashData(hash, buf.data(), got, 0);
        BYTE d[32]; DWORD len = 32;
        if (CryptGetHashParam(hash, HP_HASHVAL, d, &len, 0)) { static const char* x = "0123456789abcdef"; hex.clear(); for (int i = 0; i < 32; i++) { hex += x[d[i] >> 4]; hex += x[d[i] & 15]; } }
        else ok = false;
        CryptDestroyHash(hash);
    }
    if (prov) CryptReleaseContext(prov, 0);
    CloseHandle(f);
    return ok;
}

static str SysExe(const wchar_t* name)
{
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    return str(sys) + L"\\" + name;
}

// Immediate: reserves progress ticks and decides whether the extract folder is ours to remove on rollback.
// Property MSISDLPREP = rollbackName \x1F ticks \x1F destFile \x1F extractDir
extern "C" __declspec(dllexport) UINT WINAPI MsisDownloadPrepare(MSIHANDLE h)
{
    DWORD n = 0; wchar_t e[1] = L"";
    MsiGetPropertyW(h, L"MSISDLPREP", e, &n);
    std::vector<wchar_t> b(n + 2); n = (DWORD)b.size();
    MsiGetPropertyW(h, L"MSISDLPREP", b.data(), &n);
    std::vector<str> f = Split(str(b.data()), L'\x1F');
    if (f.size() < 4) return ERROR_SUCCESS;
    int ticks = _wtoi(f[1].c_str());
    if (ticks > 0)
    {
        PMSIHANDLE r = MsiCreateRecord(2);
        MsiRecordSetInteger(r, 1, 3); MsiRecordSetInteger(r, 2, ticks);
        MsiProcessMessage(h, INSTALLMESSAGE_PROGRESS, r);
    }
    bool ours = !f[3].empty() && !DirExists(f[3]);
    str data = f[2] + L"\x1F" + (ours ? f[3] : L"");
    for (const str& suffix : { str(L""), str(L"s") })
        MsiSetPropertyW(h, (f[0] + suffix).c_str(), data.c_str());
    return ERROR_SUCCESS;
}

// Deferred: CustomActionData = url \x1F destFile \x1F sha256 \x1F extractDir \x1F flags \x1F displayName \x1F ticks
extern "C" __declspec(dllexport) UINT WINAPI MsisDownload(MSIHANDLE h)
{
    std::vector<str> f = Split(GetData(h), L'\x1F');
    if (f.size() < 7) { Report(h, L"Download failed: invalid download data."); return ERROR_INSTALL_FAILURE; }
    str url = f[0], dest = f[1], sha = Lower(f[2]), extract = f[3], flags = f[4], name = f[5];
    int ticks = _wtoi(f[6].c_str());
    bool keep = flags.find(L'k') != str::npos, http = flags.find(L'h') != str::npos, ignore = flags.find(L'i') != str::npos, norevoke = flags.find(L'r') != str::npos;
    int used = 0;
    auto fail = [&](const str& why) -> UINT {
        Log(L"Download failed: " + name + L": " + why);
        if (ignore) { Tick(h, ticks - used); return ERROR_SUCCESS; }
        Report(h, L"Download failed: " + name + L" - " + why);
        return ERROR_INSTALL_FAILURE;
    };

    str curl = SysExe(L"curl.exe");
    if (!FileExists(curl)) return fail(L"curl.exe was not found (Windows 10 version 1803 or later is required)");
    size_t slash = dest.find_last_of(L'\\');
    if (slash != str::npos) SHCreateDirectoryExW(nullptr, dest.substr(0, slash).c_str(), nullptr);
    str part = dest + L".part";
    DeleteFileW(part.c_str());

    str cmd = L"\"" + curl + L"\" --location --fail --retry 3 --retry-delay 2 --connect-timeout 30 --speed-limit 1024 --speed-time 60"
              L" --proto " + (http ? L"=https,http" : L"=https") + L" --proto-redir " + (http ? L"=https,http" : L"=https") +
              (norevoke ? L" --ssl-no-revoke" : L"") + L" --user-agent \"Msis-Installer\" --output \"" + part + L"\" \"" + url + L"\"";
    Log(L"Download: " + url + L" -> " + dest);
    if (!Data(h, L"MSISDL", name, 0, L"Connecting\u2026", L"")) return ERROR_INSTALL_USEREXIT;

    std::string acc, lastErr; int lastPct = -1; ULONGLONG lastSend = 0; bool cancel = false;
    DWORD code = 0; bool cancelled = false;
    auto onData = [&](const std::string& chunk) -> bool
    {
        acc += chunk;
        size_t start = 0;
        for (size_t i = 0; i < acc.size(); i++)
        {
            if (acc[i] != '\r' && acc[i] != '\n') continue;
            std::string line = acc.substr(start, i - start); start = i + 1;
            int pct; std::string total, recv, speed;
            if (line.rfind("curl:", 0) == 0) lastErr = line;
            else if (ParseMeter(line, pct, total, recv, speed))
            {
                ULONGLONG now = GetTickCount64();
                if (pct != lastPct && (now - lastSend >= 200 || pct == 100))
                {
                    str amount = Human(recv, L"") + (total.empty() || total == "0" ? str(L"") : L" of " + Human(total, L""));
                    if (!Data(h, L"MSISDL", name, pct, amount, Human(speed, L"/s"))) { cancel = true; return false; }
                    int want = std::min(ticks, pct * ticks / 100);
                    if (want > used) { if (!Tick(h, want - used)) { cancel = true; return false; } used = want; }
                    lastPct = pct; lastSend = now;
                }
            }
        }
        acc.erase(0, start);
        return true;
    };
    if (!RunCaptured(cmd, L"", onData, code, cancelled)) { DeleteFileW(part.c_str()); return fail(L"could not start curl.exe"); }
    if (cancelled || cancel) { DeleteFileW(part.c_str()); return ERROR_INSTALL_USEREXIT; }
    if (code != 0)
    {
        DeleteFileW(part.c_str());
        str why = CurlReason(code);
        if (!lastErr.empty()) { str d = Utf16(lastErr); size_t p = d.find(L')'); if (p != str::npos && p + 2 < d.size()) why += L" (" + d.substr(p + 2) + L")"; }
        return fail(why);
    }
    DeleteFileW(dest.c_str());
    if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) return fail(L"couldn't save the downloaded file");
    if (!Tick(h, ticks * 9 / 10 - used > 0 ? ticks * 9 / 10 - used : 0)) return ERROR_INSTALL_USEREXIT;
    used = std::max(used, ticks * 9 / 10);

    if (!sha.empty())
    {
        Data(h, L"MSISDL", name, 100, L"Verifying\u2026", L"");
        std::string hex;
        if (!Sha256Hex(dest, hex)) { DeleteFileW(dest.c_str()); return fail(L"couldn't verify the downloaded file"); }
        if (Utf16(hex) != sha) { DeleteFileW(dest.c_str()); return fail(L"the downloaded file doesn't match its expected SHA-256 checksum, so it was discarded"); }
    }

    if (!extract.empty())
    {
        Data(h, L"MSISEX", name, 100, L"", L"");
        bool created = !DirExists(extract);
        SHCreateDirectoryExW(nullptr, extract.c_str(), nullptr);
        if (!DirExists(extract)) { DeleteFileW(dest.c_str()); return fail(L"couldn't create the folder " + extract); }
        if (created)
        {
            HANDLE m = CreateFileW((extract + L"\\" + kMarker).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
            if (m != INVALID_HANDLE_VALUE) CloseHandle(m);
        }
        str tar = SysExe(L"tar.exe");
        if (!FileExists(tar)) { DeleteFileW(dest.c_str()); return fail(L"tar.exe was not found, so the archive can't be extracted"); }
        std::string out; DWORD tc = 0; bool tcancel = false;
        str tcmd = L"\"" + tar + L"\" -xf \"" + dest + L"\" -C \"" + extract + L"\"";
        bool started = RunCaptured(tcmd, L"", [&](const std::string& s) { out += s; return out.size() < 65536; }, tc, tcancel);
        if (!started || tc != 0)
        {
            DeleteFileW(dest.c_str());
            str detail = Utf16(out.substr(0, 300));
            while (!detail.empty() && (detail.back() == L'\r' || detail.back() == L'\n')) detail.pop_back();
            return fail(L"couldn't extract the archive" + (detail.empty() ? str(L"") : L" (" + detail + L")"));
        }
    }
    if (!keep) DeleteFileW(dest.c_str());
    Tick(h, ticks - used);
    Data(h, L"MSISDL", name, 100, L"Done", L"");
    return ERROR_SUCCESS;
}

// Rollback: CustomActionData = destFile \x1F extractDirIfCreatedByThisInstall
extern "C" __declspec(dllexport) UINT WINAPI MsisDownloadRollback(MSIHANDLE h)
{
    std::vector<str> f = Split(GetData(h), L'\x1F');
    if (f.size() < 2) return ERROR_SUCCESS;
    DeleteFileW(f[0].c_str()); DeleteFileW((f[0] + L".part").c_str());
    if (!f[1].empty() && FileExists(f[1] + L"\\" + kMarker)) DeleteTree(f[1]);
    return ERROR_SUCCESS;
}

// Uninstall: CustomActionData = extractDir. Only folders that Msis created (marker file) are removed.
extern "C" __declspec(dllexport) UINT WINAPI MsisRemoveTree(MSIHANDLE h)
{
    str dir = GetData(h);
    if (dir.size() > 3 && FileExists(dir + L"\\" + kMarker)) DeleteTree(dir);
    return ERROR_SUCCESS;
}
