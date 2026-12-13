// msisc - the MSIS compiler: turns a .msis script into an MSI installer.
// Builds a native Windows Installer package: payload in File/Component/Directory tables with an embedded cabinet,
// shortcuts/registry/run commands as MSI tables and custom actions, and the wizard as an MsiEmbeddedUI DLL (msisui.dll).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <msi.h>
#include <msidefs.h>
#include <msiquery.h>
#include <objbase.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <ncrypt.h>
#include <fci.h>
#include <io.h>
#include <fcntl.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <cwctype>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _MSC_VER
#pragma comment(lib, "msi.lib")
#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "ncrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace fs = std::filesystem;

static const int EXIT_SCRIPT = 1;
static const int EXIT_BUILD = 2;
static const int EXIT_MSI = 3;

struct MsisError : std::runtime_error
{
    int line;
    std::string help;      // optional: what to do about it (may span several lines)
    MsisError(const std::string& m, int ln = 0, const std::string& h = "") : std::runtime_error(m), line(ln), help(h) {}
};

struct ScriptLine
{
    std::wstring text;
    int number;
};

struct Entry
{
    std::wstring section;
    std::map<std::wstring, std::wstring> fields;
    int line;
};

// One row of [Pages] after validation (what the wizard DLL reads from the MsisPage table).
struct PageRow
{
    std::wstring id, type, title, subtitle, step, text, phase;
    std::filesystem::path file;      // text file embedded as a stream (License/Info pages)
    bool hasFile = false;
    int line = 0;
};

// A checkbox on the finish page ([Run] entry with Phase: finish).
struct FinishRow { std::wstring id, desc, file, params, dir; bool defOn = true; int line = 0; };

struct Model
{
    std::map<std::wstring, std::wstring> setup;
    std::map<std::wstring, int> setupLines;                 // lower-case directive -> script line
    std::map<std::wstring, std::wstring> setupNames;        // lower-case directive -> as written
    std::vector<Entry> tasks, dirs, files, icons, registry, run, uninstallRun, downloads, pages;
    std::map<std::wstring, std::pair<std::wstring, int>> messages;     // lower-case key -> (value, line)
    std::map<std::wstring, std::wstring> messageNames;
};

struct PayloadItem
{
    std::wstring source;
    std::wstring destDir;
    std::wstring destName;
    std::wstring tasks;
    std::wstring flags;
};

struct SignOptions
{
    std::wstring pfx;
    std::wstring thumbprint;
    std::wstring passwordEnv;
    bool passwordStdin = false;
    std::wstring timestampUrl;
    std::wstring timestampKind = L"rfc3161";
    std::wstring hash = L"sha256";
    bool noSignEmbeddedExe = false;
    bool noVerifySignature = false;
};
static std::wstring trim(const std::wstring& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) b++;
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

static std::wstring lower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::tolower((unsigned char)c); });
    return s;
}

static std::wstring unquote(std::wstring s)
{
    s = trim(s);
    if (s.size() >= 2 && ((s.front() == L'"' && s.back() == L'"') || (s.front() == L'\'' && s.back() == L'\'')))
        return s.substr(1, s.size() - 2);
    return s;
}

static std::vector<std::wstring> splitSemi(const std::wstring& line, int lineNo)
{
    (void)lineNo;
    std::vector<std::wstring> out;
    std::wstring cur;
    bool quote = false;
    wchar_t q = 0;
    for (wchar_t c : line)
    {
        if ((c == L'"' || c == L'\'') && (!quote || c == q))
        {
            quote = !quote;
            q = quote ? c : 0;
            cur.push_back(c);
        }
        else if (c == L';' && !quote)
        {
            out.push_back(trim(cur));
            cur.clear();
        }
        else cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

static std::vector<std::wstring> splitTokens(const std::wstring& s)
{
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s)
    {
        if (std::isspace((unsigned char)c) || c == L',')
        {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        }
        else cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static bool startsWith(const std::wstring& s, const wchar_t* prefix) { return s.compare(0, wcslen(prefix), prefix) == 0; }

static std::string narrow(const std::wstring& s)
{
    if (s.empty()) return "";
    int size = WideCharToMultiByte(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_ACP, 0, s.c_str(), (int)s.size(), &out[0], size, nullptr, nullptr);
    return out;
}

static std::string utf8(const std::wstring& s)
{
    if (s.empty()) return "";
    int size = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], size, nullptr, nullptr);
    return out;
}

static std::wstring fromUtf8(const std::string& s)
{
    if (s.empty()) return L"";
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], size);
    return out;
}

static std::string jsonEscape(const std::wstring& s)
{
    std::string raw = utf8(s);
    std::string out = "\"";
    for (unsigned char c : raw)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                std::ostringstream os;
                os << "\\u" << std::hex << std::setw(4) << std::setfill('0') << (int)c;
                out += os.str();
            }
            else out.push_back((char)c);
        }
    }
    out += "\"";
    return out;
}

static std::string g_scriptName;                  // shown in error messages
static std::vector<std::string> g_srcLines;       // the script as written (for the source excerpt)

static void printError(const MsisError& e)
{
    std::cerr << "\nmsis: error: " << e.what() << "\n";
    if (e.line > 0)
    {
        std::cerr << "  --> " << (g_scriptName.empty() ? "script" : g_scriptName) << ":" << e.line << "\n";
        if ((size_t)e.line <= g_srcLines.size())
        {
            std::string num = std::to_string(e.line), pad(num.size(), ' '), text = g_srcLines[e.line - 1];
            while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
            if (e.line == 1 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
            std::cerr << pad << " |\n" << num << " | " << text << "\n" << pad << " |\n";
        }
    }
    if (!e.help.empty())
    {
        std::istringstream in(e.help); std::string l; bool first = true;
        while (std::getline(in, l)) { std::cerr << (first ? "  = help: " : "          ") << l << "\n"; first = false; }
    }
    std::cerr << "\n";
}

// ---- "did you mean" support for the error messages
static size_t editDistance(const std::wstring& a, const std::wstring& b)
{
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) prev[j] = j;
    for (size_t i = 1; i <= a.size(); i++)
    {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); j++)
        {
            size_t sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min(std::min(prev[j] + 1, cur[j - 1] + 1), sub);
        }
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

// "Did you mean 'x'?" for the closest option, or "" when nothing is close.
static std::string closest(const std::wstring& word, const std::vector<std::wstring>& options)
{
    std::wstring w = lower(word), best; size_t bd = 99;
    for (const std::wstring& o : options) { size_t d = editDistance(w, lower(o)); if (d < bd) { bd = d; best = o; } }
    size_t limit = std::max<size_t>(2, w.size() / 3);
    return bd <= limit ? "Did you mean '" + narrow(best) + "'?\n" : "";
}

static std::string joinNames(const std::vector<std::wstring>& v, const char* sep = ", ")
{
    std::string out;
    for (const std::wstring& x : v) { if (!out.empty()) out += sep; out += narrow(x); }
    return out;
}

// A long list over several lines (about 70 characters each), so help text stays readable.
static std::string wrapNames(const std::vector<std::wstring>& v, const char* sep = ", ")
{
    std::string out, line;
    for (size_t i = 0; i < v.size(); i++)
    {
        std::string item = narrow(v[i]) + (i + 1 < v.size() ? std::string(sep) : "");
        if (!line.empty() && line.size() + item.size() > 70) { while (!line.empty() && line.back() == ' ') line.pop_back(); out += line + "\n"; line.clear(); }
        line += item;
    }
    return out + line;
}

static std::wstring stripComments(const std::wstring& line, bool& inBlock, int& blockStartLine, int lineNo)
{
    std::wstring out;
    wchar_t quote = 0;
    for (size_t i = 0; i < line.size();)
    {
        wchar_t c = line[i];

        if (inBlock)
        {
            if (c == L'*' && i + 1 < line.size() && line[i + 1] == L'/')
            {
                inBlock = false;
                i += 2;
            }
            else
            {
                i++;
            }
            continue;
        }

        if (quote)
        {
            out.push_back(c);
            if (c == L'\\' && i + 1 < line.size())
            {
                out.push_back(line[i + 1]);
                i += 2;
            }
            else
            {
                if (c == quote) quote = 0;
                i++;
            }
            continue;
        }

        if (c == L'"' || c == L'\'')
        {
            quote = c;
            out.push_back(c);
            i++;
            continue;
        }

        if (c == L'/' && i + 1 < line.size() && line[i + 1] == L'/') break;

        if (c == L'/' && i + 1 < line.size() && line[i + 1] == L'*')
        {
            inBlock = true;
            blockStartLine = lineNo;
            i += 2;
            continue;
        }

        out.push_back(c);
        i++;
    }
    return out;
}

static std::vector<ScriptLine> readLines(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) throw MsisError("cannot open script: " + narrow(path.wstring()));
    std::vector<ScriptLine> lines;
    std::string raw;
    int number = 0;
    g_srcLines.clear();
    g_scriptName = narrow(path.filename().wstring());
    bool inBlock = false;
    int blockStartLine = 0;
    while (std::getline(in, raw))
    {
        number++;
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        g_srcLines.push_back(raw);
        if (number == 1 && raw.compare(0, 3, "\xEF\xBB\xBF") == 0) raw.erase(0, 3);      // UTF-8 byte-order mark (Notepad and some editors add it)
        std::wstring code = stripComments(fromUtf8(raw), inBlock, blockStartLine, number);
        if (trim(code).empty()) continue;
        lines.push_back({ code, number });
    }
    if (inBlock) throw MsisError("unterminated /* comment", blockStartLine);
    return lines;
}

static const wchar_t* kSections[] = { L"setup", L"messages", L"pages", L"tasks", L"files", L"dirs", L"icons", L"registry", L"run", L"uninstallrun", L"downloads" };

static bool knownSection(const std::wstring& s)
{
    for (auto n : kSections) if (s == n) return true;
    return false;
}

static Model parseScript(const fs::path& path)
{
    Model model;
    std::wstring section;
    for (const ScriptLine& sl : readLines(path))
    {
        std::wstring line = trim(sl.text);
        if (line.front() == L'[' && line.back() == L']')
        {
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (!knownSection(section))
            {
                std::vector<std::wstring> all = { L"Setup", L"Messages", L"Pages", L"Tasks", L"Files", L"Dirs", L"Icons", L"Registry", L"Run", L"UninstallRun", L"Downloads" };
                std::string hint = closest(section, all);
                throw MsisError("unknown section [" + narrow(section) + "]", sl.number,
                                hint + "Sections: [Setup] [Messages] [Pages] [Tasks] [Files] [Dirs] [Icons] [Registry] [Run] [UninstallRun] [Downloads]");
            }
            continue;
        }
        if (section.empty()) throw MsisError("this line is not inside a section", sl.number, "Start with a section header such as [Setup] on its own line, then put this line under it.");

        Entry entry;
        entry.section = section;
        entry.line = sl.number;
        if (section == L"setup")
        {
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) throw MsisError("expected Name=Value in [Setup]", sl.number, "Example:  AppName=My App");
            std::wstring key = lower(trim(line.substr(0, eq)));
            if (model.setupLines.count(key)) throw MsisError("[Setup] directive '" + narrow(trim(line.substr(0, eq))) + "' is set twice", sl.number,
                                                              "It was already set on line " + std::to_string(model.setupLines[key]) + ". Remove one of them.");
            model.setup[key] = unquote(line.substr(eq + 1));
            model.setupLines[key] = sl.number;
            model.setupNames[key] = trim(line.substr(0, eq));
            continue;
        }
        if (section == L"messages")
        {
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) throw MsisError("expected Key=Value in [Messages]", sl.number, "Example:  InstallingTitle=Installing {app}");
            std::wstring key = lower(trim(line.substr(0, eq)));
            if (model.messages.count(key)) throw MsisError("message '" + narrow(trim(line.substr(0, eq))) + "' is set twice", sl.number,
                                                           "It was already set on line " + std::to_string(model.messages[key].second) + ".");
            std::wstring value = unquote(line.substr(eq + 1)), out;
            for (size_t i = 0; i < value.size(); i++)            // \n in a message is a line break
                if (value[i] == L'\\' && i + 1 < value.size() && value[i + 1] == L'n') { out += L'\n'; i++; }
                else out += value[i];
            model.messages[key] = { out, sl.number };
            model.messageNames[key] = trim(line.substr(0, eq));
            continue;
        }

        for (const std::wstring& part : splitSemi(line, sl.number))
        {
            size_t colon = part.find(L':');
            if (colon == std::wstring::npos)
                throw MsisError("expected Field: Value, but found '" + narrow(trim(part)) + "'", sl.number,
                                "Entries are written as  Field: value; Field: value  . Put values that contain a semicolon in quotes.");
            std::wstring key = lower(trim(part.substr(0, colon)));
            entry.fields[key] = unquote(part.substr(colon + 1));
        }

        if (section == L"tasks") model.tasks.push_back(entry);
        else if (section == L"dirs") model.dirs.push_back(entry);
        else if (section == L"files") model.files.push_back(entry);
        else if (section == L"icons") model.icons.push_back(entry);
        else if (section == L"registry") model.registry.push_back(entry);
        else if (section == L"run") model.run.push_back(entry);
        else if (section == L"uninstallrun") model.uninstallRun.push_back(entry);
        else if (section == L"downloads") model.downloads.push_back(entry);
        else if (section == L"pages") model.pages.push_back(entry);
    }
    return model;
}

static std::wstring setupValue(const Model& m, const wchar_t* key, const std::wstring& fallback = L"")
{
    auto it = m.setup.find(lower(key));
    return it == m.setup.end() ? fallback : it->second;
}

static bool hasFlag(const std::wstring& flags, const wchar_t* flag)
{
    for (const std::wstring& token : splitTokens(flags))
        if (lower(token) == lower(flag)) return true;
    return false;
}

static std::wstring env(const wchar_t* name, const std::wstring& fallback)
{
    DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return fallback;
    std::wstring value(size, L'\0');
    GetEnvironmentVariableW(name, &value[0], size);
    value.resize(size - 1);
    return value;
}

static std::wstring expandCompileConstants(std::wstring s)
{
    std::wstring pf = env(L"ProgramFiles", L"C:\\Program Files");
    std::wstring pf32 = env(L"ProgramFiles(x86)", pf);
    std::wstring local = env(L"LOCALAPPDATA", L"C:\\Users\\Default\\AppData\\Local");
    std::wstring win = env(L"WINDIR", L"C:\\Windows");
    std::vector<std::pair<std::wstring, std::wstring>> map = {
        {L"{commonstartup}", env(L"ProgramData", L"C:\\ProgramData") + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
        {L"{commonstartmenu}", env(L"ProgramData", L"C:\\ProgramData") + L"\\Microsoft\\Windows\\Start Menu\\Programs"},
        {L"{commondesktop}", env(L"PUBLIC", L"C:\\Users\\Public") + L"\\Desktop"},
        {L"{commonpf}", pf}, {L"{userpf}", local + L"\\Programs"},
        {L"{localappdata}", local}, {L"{userappdata}", env(L"APPDATA", local)},
        {L"{commonappdata}", env(L"ProgramData", L"C:\\ProgramData")},
        {L"{startmenu}", local + L"\\Microsoft\\Windows\\Start Menu\\Programs"},
        {L"{desktop}", env(L"USERPROFILE", local) + L"\\Desktop"},
        {L"{startup}", local + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
        {L"{win}", win}, {L"{sys32}", win + L"\\SysWOW64"}, {L"{sys64}", win + L"\\System32"},
        {L"{sys}", win + L"\\System32"}, {L"{pf32}", pf32}, {L"{pf64}", pf}, {L"{pf}", pf},
        {L"{tmp}", env(L"TEMP", L"C:\\Windows\\Temp")}
    };
    for (auto& pair : map)
    {
        size_t pos;
        while ((pos = s.find(pair.first)) != std::wstring::npos)
            s.replace(pos, pair.first.size(), pair.second);
    }
    return s;
}

static bool containsProtectedConstant(const std::wstring& s)
{
    static const wchar_t* bad[] = { L"{pf}", L"{pf32}", L"{pf64}", L"{commonpf}", L"{win}", L"{sys}", L"{sys32}", L"{sys64}", L"{commondesktop}", L"{commonstartmenu}", L"{commonstartup}", L"{commonappdata}" };
    std::wstring l = lower(s);
    for (auto b : bad) if (l.find(b) != std::wstring::npos) return true;
    return false;
}

static bool isProtectedExpanded(const std::wstring& path)
{
    std::wstring p = lower(path);
    std::wstring pf = lower(env(L"ProgramFiles", L"C:\\Program Files"));
    std::wstring win = lower(env(L"WINDIR", L"C:\\Windows"));
    return p.rfind(pf, 0) == 0 || p.rfind(win, 0) == 0;
}

static void validate(const Model& m)
{
    for (const wchar_t* key : { L"appname", L"appversion", L"outputdatabasefilename", L"defaultdirname" })
    {
        if (setupValue(m, key).empty())
        {
            if (std::wstring(key) == L"outputdatabasefilename" && !setupValue(m, L"outputbasefilename").empty()) continue;
            std::wstring k = key;
            std::string example = k == L"appname" ? "AppName=My App" : k == L"appversion" ? "AppVersion=1.0.0" : k == L"defaultdirname" ? "DefaultDirName={autopf}\\My App" : "OutputBaseFilename=MyApp-Setup";
            throw MsisError("[Setup] is missing a required directive: " + example.substr(0, example.find('=')), 0,
                            "Add a line like this under [Setup]:\n" + example);
        }
    }
    if (setupValue(m, L"outputbasefilename").empty())
        throw MsisError("[Setup] is missing a required directive: OutputBaseFilename", 0, "Add a line like this under [Setup]:\nOutputBaseFilename=MyApp-Setup");

    std::wstring priv = lower(setupValue(m, L"privilegesrequired", L"lowest"));
    auto at = [&](const wchar_t* key) { auto it = m.setupLines.find(key); return it == m.setupLines.end() ? 0 : it->second; };
    if (priv != L"admin" && priv != L"lowest")
        throw MsisError("PrivilegesRequired must be 'admin' or 'lowest', not '" + narrow(priv) + "'", at(L"privilegesrequired"),
                        "lowest = no administrator rights needed (per-user install)\nadmin  = always asks for administrator permission");
    std::wstring overrides = lower(setupValue(m, L"privilegesrequiredoverridesallowed"));
    bool dialog = false;
    {
        std::wstring tok;
        for (wchar_t c : overrides + L" ")
        {
            if (c == L',' || c == L' ' || c == L';') { if (tok == L"dialog") dialog = true; else if (!tok.empty() && tok != L"commandline") throw MsisError("PrivilegesRequiredOverridesAllowed has an unknown value '" + narrow(tok) + "'", at(L"privilegesrequiredoverridesallowed"), "Use 'dialog' (ask the user), 'commandline', or both separated by a comma."); tok.clear(); }
            else tok += c;
        }
    }
    if (priv == L"admin" && dialog)
        throw MsisError("PrivilegesRequired=admin always asks for elevation, so it cannot be combined with PrivilegesRequiredOverridesAllowed=dialog "
                        "(letting the user pick 'just me' would break the no-admin promise). Use PrivilegesRequired=lowest with the dialog, or remove the dialog.");
    bool perUserPossible = priv == L"lowest";          // lowest or dual: a per-user install can happen

    std::wstring closeButton = lower(setupValue(m, L"showclosebutton", L"yes"));
    if (closeButton != L"yes" && closeButton != L"no")
        throw MsisError("ShowCloseButton must be 'yes' or 'no', not '" + narrow(closeButton) + "'", at(L"showclosebutton"));
    std::wstring sidebar = lower(setupValue(m, L"showsidebar", L"yes"));
    if (sidebar != L"yes" && sidebar != L"no")
        throw MsisError("ShowSidebar must be 'yes' or 'no', not '" + narrow(sidebar) + "'", at(L"showsidebar"));
    std::wstring backdropKind = lower(setupValue(m, L"backdrop", L"mica"));
    if (backdropKind != L"mica" && backdropKind != L"micaalt" && backdropKind != L"tabbed" && backdropKind != L"acrylic" && backdropKind != L"none")
        throw MsisError("Backdrop '" + narrow(backdropKind) + "' is not a known style", at(L"backdrop"),
                        closest(backdropKind, { L"mica", L"micaalt", L"tabbed", L"acrylic", L"none" }) + "Valid styles: mica, micaalt, tabbed, acrylic, none");

    // fixed path on the system drive (usually C:\) needs admin rights
    std::wstring sysDrive = env(L"SystemDrive", L"C:");
    auto onSystemDrive = [&](const std::wstring& p) {
        std::wstring t = trim(p);
        return t.size() >= 2 && t[1] == L':' && ::towupper(t[0]) == ::towupper(sysDrive[0]);
    };
    auto systemDriveError = [&](const std::wstring& p, int line) {
        throw MsisError("'" + narrow(p) + "' is on the system drive (" + narrow(sysDrive) + "\\). Writing there needs administrator rights, so an install that "
                        "doesn't require admin can't use it. Use {autopf}, {userpf} or {localappdata}, choose another drive, or set PrivilegesRequired=admin.", line);
    };

    auto check = [&](const std::vector<Entry>& entries, const wchar_t* field) {
        for (const Entry& e : entries)
        {
            auto it = e.fields.find(field);
            if (it == e.fields.end()) continue;
            if (perUserPossible && containsProtectedConstant(it->second))
                throw MsisError(dialog ? "this path needs admin rights but the user may pick a per-user install; use {autopf} (or {autoappdata}/{userpf})"
                                       : "a per-user (lowest) install cannot target a protected location; use {userpf} or {autopf}", e.line);
            if (perUserPossible && onSystemDrive(it->second)) systemDriveError(it->second, e.line);
        }
    };
    check(m.files, L"destdir");
    check(m.dirs, L"name");
    check(m.icons, L"name");
    check(m.registry, L"subkey");
    check(m.downloads, L"destdir");
    check(m.downloads, L"extractto");

    if (perUserPossible)
    {
        std::wstring raw = setupValue(m, L"defaultdirname");
        if (containsProtectedConstant(raw)) throw MsisError(dialog ? "DefaultDirName needs admin rights" : "DefaultDirName cannot be in a protected location for a per-user install", at(L"defaultdirname"),
                                                              dialog ? "Use {autopf}\\<name>: it becomes a folder in your profile for 'Just me' and Program Files for 'Everyone'." : "Use {userpf}\\<name> or {autopf}\\<name>.");
        if (onSystemDrive(raw)) systemDriveError(raw, 0);
        std::wstring def = expandCompileConstants(raw);
        if (isProtectedExpanded(def))
            throw MsisError("DefaultDirName resolves to a protected location", at(L"defaultdirname"), "Use {userpf}\\<name> (or {autopf}\\<name>) for installs that don't need admin rights.");
        if (dialog && lower(raw).find(L"{userpf}") != std::wstring::npos)
            throw MsisError("DefaultDirName uses {userpf}, but the user can also pick 'Everyone'", at(L"defaultdirname"),
                            "{userpf} would put an all-users install in the user's profile.\nUse {autopf}\\<name> instead: it becomes a folder in your profile for 'Just me' and Program Files for 'Everyone'.");
        for (const Entry& e : m.registry)
        {
            std::wstring root = lower(e.fields.count(L"root") ? e.fields.at(L"root") : L"");
            if (root == L"hklm") throw MsisError(dialog ? "HKLM registry entries need admin rights but the user may pick a per-user install; use Root: HKA (HKCU for just-me, HKLM for everyone)"
                                                        : "HKLM registry entries require PrivilegesRequired=admin (or use Root: HKA)", e.line);
        }
        for (const Entry& e : m.icons)
        {
            std::wstring flags = e.fields.count(L"flags") ? e.fields.at(L"flags") : L"";
            std::wstring name = e.fields.count(L"name") ? e.fields.at(L"name") : L"";
            if (hasFlag(flags, L"common") || lower(name).find(L"{common") != std::wstring::npos)
                throw MsisError("common shortcuts require PrivilegesRequired=admin; use {autodesktop}/{autostartmenu} to follow the install mode", e.line);
        }
    }

    for (const Entry& e : m.downloads)
    {
        std::wstring url = trim(e.fields.count(L"url") ? e.fields.at(L"url") : L"");
        std::wstring flags = e.fields.count(L"flags") ? e.fields.at(L"flags") : L"";
        if (url.empty()) throw MsisError("[Downloads] entry is missing Url", e.line);
        std::wstring lu = lower(url);
        if (lu.rfind(L"https://", 0) != 0 && !(lu.rfind(L"http://", 0) == 0 && hasFlag(flags, L"allowhttp")))
            throw MsisError("download Url must start with https:// (add Flags: allowhttp to permit plain http)", e.line);
        std::wstring sha = lower(trim(e.fields.count(L"sha256") ? e.fields.at(L"sha256") : L""));
        if (!sha.empty())
        {
            bool ok = sha.size() == 64; for (wchar_t c : sha) if (!iswxdigit(c)) ok = false;
            if (!ok) throw MsisError("Sha256 must be 64 hexadecimal characters", e.line);
        }
        else std::cerr << "msisc: warning at line " << e.line << ": download has no Sha256; the file will not be verified\n";
        for (const wchar_t* k : { L"keepfile", L"allowhttp", L"ignorefailure", L"uninstalldelete", L"norevoke" }) (void)k;
        std::wstring f = lower(flags);
        std::wstring tok;
        for (wchar_t c : f + L" ")
        {
            if (c == L' ' || c == L',' || c == L';') { if (!tok.empty() && tok != L"keepfile" && tok != L"allowhttp" && tok != L"ignorefailure" && tok != L"uninstalldelete" && tok != L"norevoke")
                throw MsisError("unknown download flag: " + narrow(tok), e.line); tok.clear(); }
            else tok += c;
        }
        if (!e.fields.count(L"destname"))
        {
            std::wstring leaf = url.substr(url.find_last_of(L'/') + 1);
            leaf = leaf.substr(0, leaf.find_first_of(L"?#"));
            if (leaf.empty()) throw MsisError("cannot derive a file name from the Url; set DestName", e.line);
        }
    }

    for (const Entry& e : m.run)
    {
        std::wstring phase = lower(e.fields.count(L"phase") ? e.fields.at(L"phase") : L"install");
        if (phase != L"install" && phase != L"postinstall" && phase != L"finish")
            throw MsisError("Phase '" + narrow(phase) + "' is not valid for a [Run] entry", e.line,
                            "install     = runs during setup, before it finishes\npostinstall = runs during setup, after everything else\nfinish      = a checkbox on the last page (for example 'Launch the app')");
        std::wstring wait = lower(e.fields.count(L"wait") ? e.fields.at(L"wait") : L"yes");
        if (wait != L"yes" && wait != L"no" && wait != L"true" && wait != L"false")
            throw MsisError("Wait must be yes or no", e.line);
    }
}

static std::wstring newGuid()
{
    GUID guid;
    CoCreateGuid(&guid);
    wchar_t buffer[64];
    StringFromGUID2(guid, buffer, 64);
    return buffer;
}

static std::wstring ensureUpgradeCode(const fs::path& scriptPath, Model& model)
{
    std::wstring code = setupValue(model, L"upgradecode");
    if (!code.empty() && lower(code) != L"{generated-on-first-build}") return code;
    code = newGuid();
    model.setup[L"upgradecode"] = code;

    std::ifstream in(scriptPath, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    std::ofstream out(scriptPath, std::ios::binary | std::ios::trunc);
    bool replaced = false;
    for (std::string& l : lines)
    {
        std::string probe = l;
        size_t p = probe.find_first_not_of(" \t\r\n");
        if (!replaced && p != std::string::npos && probe.compare(p, 12, "UpgradeCode=") == 0)
        {
            out << "UpgradeCode=" << narrow(code) << "\n";
            replaced = true;
        }
        else out << l << "\n";
    }
    if (!replaced) out << "UpgradeCode=" << narrow(code) << "\n";
    return code;
}

static bool wildMatch(const std::wstring& value, const std::wstring& pattern)
{
    if (pattern == L"*") return true;
    size_t star = pattern.find(L'*');
    if (star == std::wstring::npos) return value == pattern;
    std::wstring first = pattern.substr(0, star);
    std::wstring last = pattern.substr(star + 1);
    return value.rfind(first, 0) == 0 && (last.empty() || value.size() >= last.size() && value.compare(value.size() - last.size(), last.size(), last) == 0);
}

static std::vector<PayloadItem> collectPayload(const Model& m, const fs::path& scriptDir)
{
    std::vector<PayloadItem> result;
    for (const Entry& e : m.files)
    {
        std::wstring source = e.fields.count(L"source") ? e.fields.at(L"source") : L"";
        std::wstring destDir = e.fields.count(L"destdir") ? e.fields.at(L"destdir") : L"{app}";
        std::wstring destName = e.fields.count(L"destname") ? e.fields.at(L"destname") : L"";
        std::wstring tasks = e.fields.count(L"tasks") ? e.fields.at(L"tasks") : L"";
        std::wstring flags = e.fields.count(L"flags") ? e.fields.at(L"flags") : L"";
        if (source.empty()) throw MsisError("[Files] entry is missing Source", e.line);

        fs::path full = scriptDir / source;
        bool recursive = hasFlag(flags, L"recursesubdirs") || hasFlag(flags, L"createallsubdirs");
        std::vector<fs::path> files;
        if (source.find(L'*') != std::wstring::npos)
        {
            fs::path dir = full.parent_path();
            std::wstring pattern = full.filename().wstring();
            if (fs::exists(dir))
            {
                if (recursive)
                {
                    for (fs::recursive_directory_iterator it(dir), end; it != end; ++it)
                        if (it->is_regular_file() && wildMatch(it->path().filename().wstring(), pattern))
                            files.push_back(it->path());
                }
                else
                {
                    for (fs::directory_iterator it(dir), end; it != end; ++it)
                        if (it->is_regular_file() && wildMatch(it->path().filename().wstring(), pattern))
                            files.push_back(it->path());
                }
            }
        }
        else if (fs::exists(full) && fs::is_regular_file(full)) files.push_back(full);

        if (files.empty()) throw MsisError("source not found or matched no files: " + narrow(source), e.line);
        for (const fs::path& file : files)
        {
            std::wstring rel = file.filename().wstring();
            if (recursive && source.find(L'*') != std::wstring::npos)
            {
                std::wstring r = file.lexically_relative(full.parent_path()).generic_wstring();
                std::replace(r.begin(), r.end(), L'/', L'\\');
                rel = r;
            }
            PayloadItem item;
            item.source = file.wstring();
            item.destDir = destDir;
            item.destName = destName.empty() ? rel : destName;
            item.tasks = tasks;
            item.flags = flags;
            result.push_back(item);
        }
    }
    return result;
}

static std::wstring readLicenseText(const fs::path& scriptDir, const Model& m)
{
    std::wstring file = setupValue(m, L"licensefile");
    if (file.empty()) return L"";
    fs::path path = scriptDir / file;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw MsisError("LicenseFile not found: " + narrow(path.wstring()));
    std::ostringstream ss;
    ss << in.rdbuf();
    return fromUtf8(ss.str());
}

static void copyFileForce(const fs::path& from, const fs::path& to)
{
    fs::create_directories(to.parent_path());
    if (!CopyFileW(from.c_str(), to.c_str(), FALSE))
        throw MsisError("cannot copy " + narrow(from.wstring()) + " to " + narrow(to.wstring()));
}
struct SqlValue
{
    bool isInt;
    std::wstring s;
    int i;
    SqlValue(const std::wstring& v) : isInt(false), s(v), i(0) {}
    SqlValue(const wchar_t* v) : isInt(false), s(v), i(0) {}
    SqlValue(int v) : isInt(true), s(L""), i(v) {}
};

static void msiCheck(UINT rc, const wchar_t* what)
{
    if (rc != ERROR_SUCCESS) throw MsisError(std::string(narrow(what)) + " failed with MSI error " + std::to_string(rc));
}

static void exec(MSIHANDLE db, const wchar_t* sql)
{
    MSIHANDLE view = 0;
    msiCheck(MsiDatabaseOpenViewW(db, sql, &view), sql);
    msiCheck(MsiViewExecute(view, 0), sql);
    MsiViewClose(view);
    MsiCloseHandle(view);
}

static void insert(MSIHANDLE db, const wchar_t* sql, const std::vector<SqlValue>& values)
{
    MSIHANDLE view = 0;
    msiCheck(MsiDatabaseOpenViewW(db, sql, &view), sql);
    MSIHANDLE record = MsiCreateRecord((UINT)values.size());
    for (size_t i = 0; i < values.size(); i++)
    {
        UINT field = (UINT)(i + 1);
        if (values[i].isInt) msiCheck(MsiRecordSetInteger(record, field, values[i].i), sql);
        else msiCheck(MsiRecordSetStringW(record, field, values[i].s.c_str()), sql);
    }
    msiCheck(MsiViewExecute(view, record), sql);
    MsiCloseHandle(record);
    MsiViewClose(view);
    MsiCloseHandle(view);
}

static void insertStream(MSIHANDLE db, const wchar_t* table, const wchar_t* keyField,
                         const std::wstring& name, const fs::path& file)
{
    std::wstring sql = std::wstring(L"INSERT INTO `") + table + L"` (`" + keyField + L"`,`Data`) VALUES (?,?)";
    MSIHANDLE view = 0;
    msiCheck(MsiDatabaseOpenViewW(db, sql.c_str(), &view), sql.c_str());
    MSIHANDLE record = MsiCreateRecord(2);
    msiCheck(MsiRecordSetStringW(record, 1, name.c_str()), sql.c_str());
    msiCheck(MsiRecordSetStreamW(record, 2, file.c_str()), sql.c_str());
    msiCheck(MsiViewExecute(view, record), sql.c_str());
    MsiCloseHandle(record);
    MsiViewClose(view);
    MsiCloseHandle(view);
}

static std::vector<unsigned char> readStream(MSIHANDLE record, UINT field)
{
    std::vector<unsigned char> result;
    char buffer[65536];
    for (;;)
    {
        DWORD length = sizeof(buffer);
        UINT rc = MsiRecordReadStream(record, field, buffer, &length);
        if (rc != ERROR_SUCCESS) throw MsisError("failed to read MSI stream");
        if (length == 0) break;
        result.insert(result.end(), buffer, buffer + length);
    }
    return result;
}


typedef struct _SIGNER_FILE_INFO
{
    DWORD cbSize;
    LPCWSTR pwszFileName;
    HANDLE hFile;
} SIGNER_FILE_INFO, *PSIGNER_FILE_INFO;

typedef struct _SIGNER_SUBJECT_INFO
{
    DWORD cbSize;
    DWORD* pdwIndex;
    DWORD dwSubjectChoice;
    union
    {
        PSIGNER_FILE_INFO pSignerFileInfo;
        void* pSignerBlobInfo;
    };
} SIGNER_SUBJECT_INFO, *PSIGNER_SUBJECT_INFO;

#define SIGNER_SUBJECT_FILE 0x01

typedef struct _SIGNER_ATTR_AUTHCODE
{
    DWORD cbSize;
    BOOL fCommercial;
    BOOL fIndividual;
    LPCWSTR pwszName;
    LPCWSTR pwszInfo;
} SIGNER_ATTR_AUTHCODE, *PSIGNER_ATTR_AUTHCODE;

typedef struct _SIGNER_SIGNATURE_INFO
{
    DWORD cbSize;
    ALG_ID algidHash;
    DWORD dwAttrChoice;
    union
    {
        PSIGNER_ATTR_AUTHCODE pAttrAuthcode;
    };
    PCRYPT_ATTRIBUTES psAuthenticated;
    PCRYPT_ATTRIBUTES psUnauthenticated;
} SIGNER_SIGNATURE_INFO, *PSIGNER_SIGNATURE_INFO;

#define SIGNER_NO_ATTR 0x00

typedef struct _SIGNER_PROVIDER_INFO
{
    DWORD cbSize;
    LPCWSTR pwszProviderName;
    DWORD dwProviderType;
    DWORD dwKeySpec;
    DWORD dwPvkChoice;
    union
    {
        LPWSTR pwszPvkFileName;
        LPWSTR pwszKeyContainer;
    };
} SIGNER_PROVIDER_INFO, *PSIGNER_PROVIDER_INFO;

typedef struct _SIGNER_SPC_CHAIN_INFO
{
    DWORD cbSize;
    LPCWSTR pwszSpcFile;
    DWORD dwCertPolicy;
    HCERTSTORE hCertStore;
} SIGNER_SPC_CHAIN_INFO, *PSIGNER_SPC_CHAIN_INFO;

typedef struct _SIGNER_CERT_STORE_INFO
{
    DWORD cbSize;
    PCCERT_CONTEXT pSigningCert;
    DWORD dwCertPolicy;
    HCERTSTORE hCertStore;
} SIGNER_CERT_STORE_INFO, *PSIGNER_CERT_STORE_INFO;

#define SIGNER_CERT_POLICY_CHAIN_NO_ROOT 0x08
#define SIGNER_CERT_POLICY_STORE        0x01

typedef struct _SIGNER_CERT
{
    DWORD cbSize;
    DWORD dwCertChoice;
    union
    {
        LPCWSTR pwszSpcFile;
        PSIGNER_CERT_STORE_INFO pCertStoreInfo;
        PSIGNER_SPC_CHAIN_INFO pSpcChainInfo;
    };
    HWND hwnd;
} SIGNER_CERT, *PSIGNER_CERT;

#define SIGNER_CERT_STORE 0x02

typedef struct _SIGNER_CONTEXT
{
    DWORD cbSize;
    DWORD cbBlob;
    BYTE* pbBlob;
} SIGNER_CONTEXT, *PSIGNER_CONTEXT;

typedef struct _SIGNER_SIGN_EX2_PARAMS
{
    DWORD dwFlags;
    PSIGNER_SUBJECT_INFO pSubjectInfo;
    PSIGNER_CERT pSigningCert;
    PSIGNER_SIGNATURE_INFO pSignatureInfo;
    PSIGNER_PROVIDER_INFO pProviderInfo;
    DWORD dwTimestampFlags;
    PCSTR pszAlgorithmOid;
    PCWSTR pwszTimestampURL;
    PCRYPT_ATTRIBUTES pCryptAttrs;
    void* pSipData;
    PSIGNER_CONTEXT* pSignerContext;
    void* pCryptoPolicy;
    void* pReserved;
} SIGNER_SIGN_EX2_PARAMS, *PSIGNER_SIGN_EX2_PARAMS;

#define SIGNER_TIMESTAMP_AUTHENTICODE 1
#define SIGNER_TIMESTAMP_RFC3161      2

typedef HRESULT(WINAPI* PFN_SIGNER_SIGN_EX2)(
    DWORD,
    PSIGNER_SUBJECT_INFO,
    PSIGNER_CERT,
    PSIGNER_SIGNATURE_INFO,
    PSIGNER_PROVIDER_INFO,
    DWORD,
    PCSTR,
    PCWSTR,
    PCRYPT_ATTRIBUTES,
    void*,
    PSIGNER_CONTEXT*,
    PCERT_STRONG_SIGN_PARA,
    void*);

typedef HRESULT(WINAPI* PFN_SIGNER_FREE_SIGNER_CONTEXT)(PSIGNER_CONTEXT);

struct CertStoreHolder
{
    HCERTSTORE store = nullptr;
    ~CertStoreHolder() { if (store) CertCloseStore(store, CERT_CLOSE_STORE_FORCE_FLAG); }
};

struct CertContextHolder
{
    PCCERT_CONTEXT cert = nullptr;
    ~CertContextHolder() { if (cert) CertFreeCertificateContext(cert); }
};

struct SigningCert
{
    CertStoreHolder store;
    CertContextHolder cert;

    bool deleteImportedKey = false;
    std::wstring keyContainer;
    std::wstring keyProvider;
    DWORD keyProviderType = 0;
    DWORD keySpec = 0;

    ~SigningCert()
    {
        if (cert.cert)
        {
            CertFreeCertificateContext(cert.cert);
            cert.cert = nullptr;
        }
        if (store.store)
        {
            CertCloseStore(store.store, CERT_CLOSE_STORE_FORCE_FLAG);
            store.store = nullptr;
        }
        if (!deleteImportedKey || keyContainer.empty()) return;

        if (keySpec == CERT_NCRYPT_KEY_SPEC || keyProviderType == 0)
        {
            NCRYPT_PROV_HANDLE provider = 0;
            if (SUCCEEDED(NCryptOpenStorageProvider(&provider, keyProvider.empty() ? nullptr : keyProvider.c_str(), 0)))
            {
                NCRYPT_KEY_HANDLE key = 0;
                if (SUCCEEDED(NCryptOpenKey(provider, &key, keyContainer.c_str(), 0, 0)))
                {
                    NCryptDeleteKey(key, 0);
                    NCryptFreeObject(key);
                }
                NCryptFreeObject(provider);
            }
        }
        else
        {
            HCRYPTPROV unused = 0;
            CryptAcquireContextW(
                &unused,
                keyContainer.c_str(),
                keyProvider.empty() ? nullptr : keyProvider.c_str(),
                keyProviderType,
                CRYPT_DELETEKEYSET);
        }
    }
};

struct MssignHolder
{
    HMODULE module = nullptr;
    PFN_SIGNER_SIGN_EX2 signEx2 = nullptr;
    PFN_SIGNER_FREE_SIGNER_CONTEXT freeContext = nullptr;

    ~MssignHolder() { if (module) FreeLibrary(module); }

    void load()
    {
        if (module) return;
        module = LoadLibraryExW(L"Mssign32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) throw MsisError("cannot load Mssign32.dll: " + std::to_string(GetLastError()));
        signEx2 = reinterpret_cast<PFN_SIGNER_SIGN_EX2>(GetProcAddress(module, "SignerSignEx2"));
        freeContext = reinterpret_cast<PFN_SIGNER_FREE_SIGNER_CONTEXT>(GetProcAddress(module, "SignerFreeSignerContext"));
        if (!signEx2 || !freeContext) throw MsisError("Mssign32.dll is missing SignerSignEx2/SignerFreeSignerContext");
    }
};

static std::string hresultMessage(HRESULT hr)
{
    LPWSTR buffer = nullptr;
    DWORD count = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        (DWORD)hr,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPWSTR)&buffer,
        0,
        nullptr);
    std::wstring text = count && buffer ? buffer : L"unknown HRESULT";
    if (buffer) LocalFree(buffer);
    std::ostringstream os;
    os << narrow(text) << " (HRESULT 0x" << std::hex << std::uppercase << (uint32_t)hr << ")";
    return os.str();
}

static bool hexToBytes(const std::wstring& text, std::vector<unsigned char>& bytes)
{
    std::wstring clean;
    for (wchar_t c : text)
    {
        if (std::isspace((unsigned char)c)) continue;
        if (!std::isxdigit((unsigned char)c)) return false;
        clean.push_back(c);
    }
    if (clean.size() != 40) return false;
    bytes.clear();
    for (size_t i = 0; i < clean.size(); i += 2)
    {
        wchar_t pair[3] = { clean[i], clean[i + 1], 0 };
        bytes.push_back((unsigned char)std::wcstoul(pair, nullptr, 16));
    }
    return true;
}

static bool certIsCurrentlyValid(PCCERT_CONTEXT cert)
{
    return cert && CertVerifyTimeValidity(nullptr, cert->pCertInfo) == 0;
}

static bool certHasCodeSigningEku(PCCERT_CONTEXT cert)
{
    if (!cert) return false;
    DWORD size = 0;
    if (!CertGetEnhancedKeyUsage(cert, 0, nullptr, &size)) return false;
    std::vector<unsigned char> buffer(size);
    PCERT_ENHKEY_USAGE usage = reinterpret_cast<PCERT_ENHKEY_USAGE>(buffer.data());
    if (!CertGetEnhancedKeyUsage(cert, 0, usage, &size)) return false;
    for (DWORD i = 0; i < usage->cUsageIdentifier; i++)
    {
        std::string oid = usage->rgpszUsageIdentifier[i] ? usage->rgpszUsageIdentifier[i] : "";
        if (oid == szOID_PKIX_KP_CODE_SIGNING || oid == "2.5.29.37.0") return true;
    }
    return false;
}

static bool certHasPrivateKey(PCCERT_CONTEXT cert)
{
    if (!cert) return false;
    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE key = 0;
    DWORD keySpec = 0;
    BOOL callerFree = FALSE;
    if (!CryptAcquireCertificatePrivateKey(
            cert,
            CRYPT_ACQUIRE_SILENT_FLAG,
            nullptr,
            &key,
            &keySpec,
            &callerFree))
        return false;
    if (callerFree)
    {
        if (keySpec == CERT_NCRYPT_KEY_SPEC) NCryptFreeObject((NCRYPT_KEY_HANDLE)key);
        else CryptReleaseContext(key, 0);
    }
    return true;
}

static std::wstring readSigningPassword(const SignOptions& options)
{
    if (!options.passwordEnv.empty())
    {
        DWORD size = GetEnvironmentVariableW(options.passwordEnv.c_str(), nullptr, 0);
        if (size == 0) return L"";
        std::wstring value(size, L'\0');
        GetEnvironmentVariableW(options.passwordEnv.c_str(), &value[0], size);
        value.resize(size - 1);
        return value;
    }
    if (options.passwordStdin)
    {
        std::string line;
        std::getline(std::cin, line);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::wstring value = fromUtf8(line);
        std::fill(line.begin(), line.end(), '\0');
        return value;
    }
    return L"";
}

static void rememberImportedKey(SigningCert& signing, PCCERT_CONTEXT cert)
{
    DWORD size = 0;
    if (!CertGetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &size) || size == 0) return;
    std::vector<unsigned char> buffer(size);
    if (!CertGetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, buffer.data(), &size)) return;
    CRYPT_KEY_PROV_INFO* info = reinterpret_cast<CRYPT_KEY_PROV_INFO*>(buffer.data());
    if (!info->pwszContainerName || !*info->pwszContainerName) return;
    signing.keyContainer = info->pwszContainerName;
    signing.keyProvider = info->pwszProvName ? info->pwszProvName : L"";
    signing.keyProviderType = info->dwProvType;
    signing.keySpec = info->dwKeySpec;
    signing.deleteImportedKey = true;
}

static std::unique_ptr<SigningCert> loadSigningCert(const SignOptions& options, const std::wstring& password)
{
    if (!options.pfx.empty() && !options.thumbprint.empty())
        throw MsisError("--sign-pfx and --sign-thumbprint are mutually exclusive");
    if (options.pfx.empty() && options.thumbprint.empty())
        throw MsisError("signing requires --sign-pfx or --sign-thumbprint");

    std::unique_ptr<SigningCert> result(new SigningCert());

    if (!options.pfx.empty())
    {
        if (!fs::exists(options.pfx)) throw MsisError("signing certificate not found: " + narrow(options.pfx));
        std::ifstream in(fs::path(options.pfx), std::ios::binary);
        std::vector<unsigned char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CRYPT_DATA_BLOB blob = { (DWORD)raw.size(), raw.data() };
        result->store.store = PFXImportCertStore(
            &blob,
            password.empty() ? nullptr : password.c_str(),
            CRYPT_SILENT);
        if (!result->store.store)
            throw MsisError("PFXImportCertStore failed: " + std::to_string(GetLastError()));

        if (!options.thumbprint.empty())
        {
            std::vector<unsigned char> hash;
            if (!hexToBytes(options.thumbprint, hash)) throw MsisError("--sign-thumbprint must be a 40-character SHA-1 hex value");
            CRYPT_HASH_BLOB hashBlob = { (DWORD)hash.size(), hash.data() };
            result->cert.cert = CertFindCertificateInStore(
                result->store.store,
                X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                0,
                CERT_FIND_SHA1_HASH,
                &hashBlob,
                nullptr);
        }
        else
        {
            PCCERT_CONTEXT candidate = nullptr;
            while ((candidate = CertEnumCertificatesInStore(result->store.store, candidate)) != nullptr)
            {
                if (certIsCurrentlyValid(candidate) && certHasCodeSigningEku(candidate) && certHasPrivateKey(candidate))
                {
                    result->cert.cert = CertDuplicateCertificateContext(candidate);
                    break;
                }
            }
            if (candidate) CertEnumCertificatesInStore(result->store.store, candidate);
        }
        if (result->cert.cert) rememberImportedKey(*result, result->cert.cert);
    }
    else
    {
        result->store.store = CertOpenStore(
            CERT_STORE_PROV_SYSTEM_W,
            0,
            0,
            CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_READONLY_FLAG,
            L"My");
        if (!result->store.store)
            throw MsisError("cannot open CurrentUser\\My certificate store: " + std::to_string(GetLastError()));

        std::vector<unsigned char> hash;
        if (!hexToBytes(options.thumbprint, hash)) throw MsisError("--sign-thumbprint must be a 40-character SHA-1 hex value");
        CRYPT_HASH_BLOB hashBlob = { (DWORD)hash.size(), hash.data() };
        result->cert.cert = CertFindCertificateInStore(
            result->store.store,
            X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
            0,
            CERT_FIND_SHA1_HASH,
            &hashBlob,
            nullptr);
    }

    if (!result->cert.cert)
    {
        if (!options.pfx.empty() && options.thumbprint.empty())
            throw MsisError("no valid code-signing certificate with a private key was found in the PFX");
        throw MsisError("certificate not found by thumbprint in the selected certificate store");
    }
    if (!certIsCurrentlyValid(result->cert.cert)) throw MsisError("signing certificate is not currently valid");
    if (!certHasCodeSigningEku(result->cert.cert)) throw MsisError("signing certificate does not have the code-signing EKU");
    if (!certHasPrivateKey(result->cert.cert)) throw MsisError("signing certificate does not have an accessible private key");
    return result;
}

static void signFileWithCert(const fs::path& file, SigningCert& signing, const SignOptions& options)
{
    if (!fs::exists(file)) throw MsisError("cannot sign missing file: " + narrow(file.wstring()));

    MssignHolder mssign;
    mssign.load();

    DWORD signerIndex = 0;
    SIGNER_FILE_INFO fileInfo = {};
    fileInfo.cbSize = sizeof(fileInfo);
    fileInfo.pwszFileName = file.c_str();

    SIGNER_SUBJECT_INFO subject = {};
    subject.cbSize = sizeof(subject);
    subject.pdwIndex = &signerIndex;
    subject.dwSubjectChoice = SIGNER_SUBJECT_FILE;
    subject.pSignerFileInfo = &fileInfo;

    SIGNER_CERT_STORE_INFO storeInfo = {};
    storeInfo.cbSize = sizeof(storeInfo);
    storeInfo.pSigningCert = signing.cert.cert;
    storeInfo.dwCertPolicy = SIGNER_CERT_POLICY_CHAIN_NO_ROOT;
    storeInfo.hCertStore = signing.store.store;

    SIGNER_CERT cert = {};
    cert.cbSize = sizeof(cert);
    cert.dwCertChoice = SIGNER_CERT_STORE;
    cert.pCertStoreInfo = &storeInfo;

    SIGNER_SIGNATURE_INFO signature = {};
    signature.cbSize = sizeof(signature);
    signature.algidHash = CALG_SHA_256;
    signature.dwAttrChoice = SIGNER_NO_ATTR;

    SIGNER_SIGN_EX2_PARAMS params = {};
    params.pSubjectInfo = &subject;
    params.pSigningCert = &cert;
    params.pSignatureInfo = &signature;

    std::string algorithmOid;
    if (!options.timestampUrl.empty())
    {
        if (lower(options.timestampKind) == L"rfc3161")
        {
            params.dwTimestampFlags = SIGNER_TIMESTAMP_RFC3161;
            algorithmOid = "2.16.840.1.101.3.4.2.1";
            params.pszAlgorithmOid = algorithmOid.c_str();
        }
        else
        {
            params.dwTimestampFlags = SIGNER_TIMESTAMP_AUTHENTICODE;
        }
        params.pwszTimestampURL = options.timestampUrl.c_str();
    }

    PSIGNER_CONTEXT signerContext = nullptr;
    HRESULT hr = mssign.signEx2(
        0,
        params.pSubjectInfo,
        params.pSigningCert,
        params.pSignatureInfo,
        nullptr,
        params.dwTimestampFlags,
        params.pszAlgorithmOid,
        params.pwszTimestampURL,
        nullptr,
        nullptr,
        &signerContext,
        nullptr,
        nullptr);

    if (signerContext)
    {
        HRESULT freeHr = mssign.freeContext(signerContext);
        if (SUCCEEDED(hr) && FAILED(freeHr)) hr = freeHr;
    }
    if (FAILED(hr))
        throw MsisError("SignerSignEx2 failed for " + narrow(file.wstring()) + ": " + hresultMessage(hr));
}

static LONG verifyAuthenticode(const fs::path& file)
{
    GUID action = {
        0x00AAC56B, 0xCD44, 0x11d0, { 0x8C, 0xC2, 0x00, 0xC0, 0x4F, 0xC2, 0x95, 0xEE }
    };

    WINTRUST_FILE_INFO fileInfo = {};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = file.c_str();

    WINTRUST_DATA data = {};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = 0;
    data.dwUIContext = WTD_UICONTEXT_EXECUTE;

    LONG status = WinVerifyTrust(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    return status;
}
static void publishFile(const fs::path& from, const fs::path& to)
{
    fs::create_directories(to.parent_path());
    fs::path staging = to.parent_path() / (to.filename().wstring() + L".msis-tmp");
    if (fs::exists(staging)) fs::remove(staging);
    copyFileForce(from, staging);
    if (fs::exists(to)) fs::remove(to);
    fs::rename(staging, to);
}

static std::wstring msiVersion(const std::wstring& version)
{
    std::vector<std::wstring> parts;
    std::wstring cur;
    for (wchar_t c : version)
    {
        if (c == L'.') { parts.push_back(cur); cur.clear(); }
        else if (std::isdigit((unsigned char)c)) cur.push_back(c);
    }
    parts.push_back(cur);
    while (parts.size() < 3) parts.push_back(L"0");
    return parts[0] + L"." + parts[1] + L"." + parts[2];
}


// =====================================================================================================
//  Native MSI generation (File / Component / Directory / Registry / Shortcut / Media(cab) tables,
//  MsiEmbeddedUI for the wizard, Msis* tables for wizard configuration).
// =====================================================================================================

static std::wstring upperW(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::toupper((unsigned char)c); });
    return s;
}

static std::wstring stripBraces(std::wstring g)
{
    g.erase(std::remove(g.begin(), g.end(), L'{'), g.end());
    g.erase(std::remove(g.begin(), g.end(), L'}'), g.end());
    return g;
}

// Deterministic GUID (SHA-1 based, version 5 style) so ComponentIds stay stable between builds of the same product.
static std::wstring stableGuid(const std::wstring& seed)
{
    HCRYPTPROV prov = 0; HCRYPTHASH hash = 0;
    unsigned char d[20] = {};
    std::string u = utf8(seed);
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT) &&
        CryptCreateHash(prov, CALG_SHA1, 0, 0, &hash))
    {
        CryptHashData(hash, (const BYTE*)u.data(), (DWORD)u.size(), 0);
        DWORD len = 20; CryptGetHashParam(hash, HP_HASHVAL, d, &len, 0);
        CryptDestroyHash(hash);
    }
    if (prov) CryptReleaseContext(prov, 0);
    d[6] = (d[6] & 0x0F) | 0x50; d[8] = (d[8] & 0x3F) | 0x80;
    wchar_t b[64];
    swprintf(b, 64, L"{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
    return b;
}

static bool valid83Part(const std::wstring& s, size_t maxLen)
{
    if (s.empty() || s.size() > maxLen) return false;
    for (wchar_t c : s)
        if (!(iswalnum(c) && c < 128) && !wcschr(L"_$~!#%&'()-@^`{}", c)) return false;
    return true;
}

static bool valid83(const std::wstring& n)
{
    size_t dot = n.rfind(L'.');
    if (dot == std::wstring::npos) return valid83Part(n, 8);
    if (n.find(L'.') != dot) return false;
    return valid83Part(n.substr(0, dot), 8) && valid83Part(n.substr(dot + 1), 3);
}

// "SHORT~1.EXT|Long name.ext" or the plain name when it already is a valid 8.3 name.
static std::wstring msiName(const std::wstring& name, std::set<std::wstring>& usedShort)
{
    if (name == L".") return name;
    if (valid83(name) && !usedShort.count(upperW(name))) { usedShort.insert(upperW(name)); return name; }
    size_t dot = name.rfind(L'.');
    std::wstring base = dot == std::wstring::npos ? name : name.substr(0, dot);
    std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot + 1);
    auto clean = [](const std::wstring& s, size_t n) {
        std::wstring r;
        for (wchar_t c : s) if (iswalnum(c) && c < 128) { r += (wchar_t)std::toupper((unsigned char)c); if (r.size() >= n) break; }
        return r;
    };
    std::wstring e = clean(ext, 3), b = clean(base, 6);
    if (b.empty()) b = L"F";
    for (int n = 1; n < 100000; n++)
    {
        std::wstring tail = L"~" + std::to_wstring(n);
        std::wstring bb = b.substr(0, std::min(b.size(), 8 - tail.size())) + tail;
        std::wstring s = e.empty() ? bb : bb + L"." + e;
        if (!usedShort.count(s)) { usedShort.insert(s); return s + L"|" + name; }
    }
    throw MsisError("cannot generate a short name for " + narrow(name));
}

// -------------------------------------------------------------------- constants -> MSI
struct ConstInfo { std::wstring prop; std::wstring suffix; };

static bool lookupConst(const std::wstring& raw, bool x64, const std::wstring& group, int mode, ConstInfo& out)
{
    std::wstring c = lower(raw);
    // Inno-style {auto*} constants follow the install mode (0 = per-user, 1 = all users, 2 = chosen by the user at run time)
    if (c == L"{autopf}")
    {
        out.suffix = L"";
        out.prop = mode == 2 ? L"MSISAUTOPF" : mode == 1 ? (x64 ? L"ProgramFiles64Folder" : L"ProgramFilesFolder") : L"LocalAppDataFolder";
        if (mode == 0) out.suffix = L"Programs";
        return true;
    }
    if (c == L"{autoappdata}") { out.suffix = L""; out.prop = mode == 2 ? L"MSISAUTOAPPDATA" : mode == 1 ? L"CommonAppDataFolder" : L"AppDataFolder"; return true; }
    if (c == L"{autodesktop}") { out.suffix = L""; out.prop = L"DesktopFolder"; return true; }
    if (c == L"{autostartmenu}") { out.suffix = L""; out.prop = L"StartMenuFolder"; return true; }
    if (c == L"{autostartup}") { out.suffix = L""; out.prop = L"StartupFolder"; return true; }
    struct Row { const wchar_t* name; const wchar_t* p64; const wchar_t* p32; const wchar_t* suffix; };
    static const Row rows[] = {
        { L"{app}", L"INSTALLFOLDER", L"INSTALLFOLDER", L"" },
        { L"{pf}", L"ProgramFiles64Folder", L"ProgramFilesFolder", L"" },
        { L"{commonpf}", L"ProgramFiles64Folder", L"ProgramFilesFolder", L"" },
        { L"{pf64}", L"ProgramFiles64Folder", L"ProgramFilesFolder", L"" },
        { L"{pf32}", L"ProgramFilesFolder", L"ProgramFilesFolder", L"" },
        { L"{userpf}", L"LocalAppDataFolder", L"LocalAppDataFolder", L"Programs" },
        { L"{win}", L"WindowsFolder", L"WindowsFolder", L"" },
        { L"{sys}", L"System64Folder", L"SystemFolder", L"" },
        { L"{sys64}", L"System64Folder", L"SystemFolder", L"" },
        { L"{sys32}", L"SystemFolder", L"SystemFolder", L"" },
        { L"{desktop}", L"DesktopFolder", L"DesktopFolder", L"" },
        { L"{commondesktop}", L"DesktopFolder", L"DesktopFolder", L"" },
        { L"{startmenu}", L"StartMenuFolder", L"StartMenuFolder", L"" },
        { L"{commonstartmenu}", L"StartMenuFolder", L"StartMenuFolder", L"" },
        { L"{startup}", L"StartupFolder", L"StartupFolder", L"" },
        { L"{commonstartup}", L"StartupFolder", L"StartupFolder", L"" },
        { L"{userappdata}", L"AppDataFolder", L"AppDataFolder", L"" },
        { L"{appdata}", L"AppDataFolder", L"AppDataFolder", L"" },
        { L"{commonappdata}", L"CommonAppDataFolder", L"CommonAppDataFolder", L"" },
        { L"{localappdata}", L"LocalAppDataFolder", L"LocalAppDataFolder", L"" },
        { L"{tmp}", L"TempFolder", L"TempFolder", L"" },
        { L"{group}", L"ProgramMenuFolder", L"ProgramMenuFolder", nullptr },
    };
    for (const Row& r : rows)
        if (c == r.name)
        {
            out.prop = x64 ? r.p64 : r.p32;
            out.suffix = r.suffix ? r.suffix : group;
            return true;
        }
    return false;
}

static std::vector<std::wstring> splitPath(std::wstring p)
{
    std::replace(p.begin(), p.end(), L'/', L'\\');
    std::vector<std::wstring> out; std::wstring cur;
    for (wchar_t c : p) { if (c == L'\\') { if (!cur.empty()) out.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static bool isConstToken(const std::wstring& s) { return s.size() > 2 && s.front() == L'{' && s.back() == L'}'; }

// task name -> property / condition
static std::wstring taskProp(const std::wstring& name)
{
    std::wstring r = L"MSISTASK_";
    for (wchar_t c : name) r += (iswalnum(c) && c < 128) ? (wchar_t)std::toupper((unsigned char)c) : L'_';
    return r;
}

struct DirRow { std::wstring id, parent, def; };
struct CompRow { std::wstring id, guid, dir; int attrs = 0; std::wstring cond, key; };
struct FileRow { std::wstring key, comp, name; unsigned long long size = 0; int seq = 0; fs::path source; };
struct RegRow { std::wstring id; int root; std::wstring key, name, value, comp; };
struct ShortcutRow { std::wstring id, dir, name, comp, target, args, desc, icon, wkdir; int iconIndex = 0; bool hasIcon = false; };
struct CaRow { std::wstring name; int type; std::wstring source, target; };
struct SeqRow2 { std::wstring action, cond; int seq; };
struct IconRow { std::wstring name; fs::path file; };

struct Build
{
    const Model* m = nullptr;
    fs::path scriptDir;
    bool x64 = true, admin = false;
    int mode = 0;                                            // 0 per-user, 1 admin, 2 dual (user chooses)
    std::set<std::wstring> autoUsed;                         // MSISAUTOPF / MSISAUTOAPPDATA directories in use
    std::wstring upgradeCode, productCode, group, appName;
    std::map<std::wstring, std::wstring> taskProps;          // task name -> property
    std::vector<DirRow> dirs;
    std::map<std::wstring, std::wstring> dirIndex;           // parent|lowername -> id
    std::map<std::wstring, std::set<std::wstring>> shortNames;  // parent -> used short names
    std::set<std::wstring> stdUsed;
    std::vector<std::pair<std::wstring, std::wstring>> dirProps;   // property rows that override directory paths
    std::vector<CompRow> comps; std::vector<FileRow> files; std::vector<RegRow> regs;
    std::vector<std::wstring> createFolders, createFolderComps; std::vector<std::array<std::wstring, 4>> removeFolders;
    std::vector<ShortcutRow> shortcuts; std::vector<CaRow> cas; std::vector<SeqRow2> execSeq, uiSeq;
    std::vector<std::array<std::wstring, 3>> actionText; std::vector<IconRow> icons;
    std::map<std::wstring, std::wstring> destToFile;         // normalised destination path -> File key
    std::map<std::wstring, fs::path> destToSource;
    int counter = 0;
    std::vector<PageRow> pageRows;                           // [Pages]
    std::vector<FinishRow> finishRows;                       // [Run] entries with Phase: finish
    std::wstring regKeyRoot;                                 // Software\Msis\<UpgradeCode>

    std::wstring nextId(const wchar_t* p) { return std::wstring(p) + std::to_wstring(++counter); }

    std::wstring stdDir(const std::wstring& id)
    {
        if (id == L"INSTALLFOLDER") return id;
        if (startsWith(id, L"MSISAUTO")) autoUsed.insert(id);
        if (!stdUsed.count(id)) { stdUsed.insert(id); dirs.push_back({ id, L"TARGETDIR", L"." }); }
        return id;
    }
    std::wstring childDir(const std::wstring& parent, const std::wstring& name, const wchar_t* forceId = nullptr)
    {
        std::wstring key = parent + L"|" + lower(name);
        auto it = dirIndex.find(key);
        if (it != dirIndex.end()) return it->second;
        std::wstring id = forceId ? std::wstring(forceId) : nextId(L"MsisDir");
        dirIndex[key] = id;
        dirs.push_back({ id, parent, msiName(name, shortNames[parent]) });
        return id;
    }

    // Resolves a path such as {app}\bin, {group}, {userappdata}\Vendor to a Directory table id.
    // forceId names the last directory (used for INSTALLFOLDER).
    std::wstring dirFor(const std::wstring& path, int line, const wchar_t* forceId = nullptr)
    {
        std::vector<std::wstring> segs = splitPath(path);
        std::wstring cur = L"INSTALLFOLDER";
        size_t i = 0;
        std::vector<std::wstring> chain;
        if (!segs.empty() && isConstToken(segs[0]))
        {
            ConstInfo ci;
            if (!lookupConst(segs[0], x64, group, mode, ci)) throw MsisError("unknown constant " + narrow(segs[0]), line);
            if (ci.prop != L"INSTALLFOLDER" || forceId) cur = ci.prop != L"INSTALLFOLDER" ? stdDir(ci.prop) : L"INSTALLFOLDER";
            if (ci.prop == L"INSTALLFOLDER" && forceId) throw MsisError("DefaultDirName cannot start with {app}", line);
            if (!ci.suffix.empty()) chain.push_back(ci.suffix);
            i = 1;
        }
        else if (!segs.empty() && segs[0].size() == 2 && segs[0][1] == L':')
        {
            // absolute path: one Directory row whose path is supplied through a property
            std::wstring id = forceId ? std::wstring(forceId) : nextId(L"MsisAbs");
            std::wstring full = segs[0];
            for (size_t k = 1; k < segs.size(); k++) full += L"\\" + segs[k];
            std::wstring key = L"ABS|" + lower(full);
            if (!forceId && dirIndex.count(key)) return dirIndex[key];
            dirIndex[key] = id;
            std::wstring nm = segs.size() > 1 ? segs.back() : L".";
            dirs.push_back({ id, L"TARGETDIR", segs.size() > 1 ? msiName(nm, shortNames[L"TARGETDIR"]) : L"." });
            dirProps.push_back({ id, full + L"\\" });
            return id;
        }
        else if (forceId) throw MsisError("DefaultDirName must start with a constant such as {userpf} or be a full path", line);
        for (; i < segs.size(); i++) chain.push_back(segs[i]);
        for (size_t k = 0; k < chain.size(); k++)
        {
            if (isConstToken(chain[k])) throw MsisError("a constant is only allowed at the start of a path: " + narrow(path), line);
            bool last = k + 1 == chain.size();
            cur = childDir(cur, chain[k], last ? forceId : nullptr);
        }
        if (chain.empty() && forceId)
        {
            // INSTALLFOLDER is exactly a standard folder: it still needs its own row
            dirs.push_back({ forceId, cur, L"." });
            return forceId;
        }
        return cur;
    }

    // Formatted text (Registry values, shortcut targets, command lines): {app}\x -> [INSTALLFOLDER]x
    std::wstring formatted(const std::wstring& text, int line)
    {
        std::wstring out;
        for (size_t i = 0; i < text.size();)
        {
            if (text[i] == L'{')
            {
                size_t j = text.find(L'}', i);
                if (j != std::wstring::npos)
                {
                    std::wstring tok = text.substr(i, j - i + 1);
                    ConstInfo ci;
                    if (lookupConst(tok, x64, group, mode, ci))
                    {
                        stdDirNoRow(ci.prop);
                        std::wstring rep = L"[" + ci.prop + L"]" + escape(ci.suffix);
                        bool slash = j + 1 < text.size() && (text[j + 1] == L'\\' || text[j + 1] == L'/');
                        if (ci.suffix.empty()) { out += rep; if (slash) j++; }
                        else out += rep;
                        i = j + 1;
                        continue;
                    }
                    throw MsisError("unknown constant " + narrow(tok), line);
                }
            }
            out += escapeChar(text[i]);
            i++;
        }
        return out;
    }
    void stdDirNoRow(const std::wstring& id) { if (startsWith(id, L"MSISAUTO")) autoUsed.insert(id); }
    static std::wstring escapeChar(wchar_t c)
    {
        if (c == L'[') return L"[\\[]";
        if (c == L']') return L"[\\]]";
        return std::wstring(1, c);
    }
    static std::wstring escape(const std::wstring& s) { std::wstring r; for (wchar_t c : s) r += escapeChar(c); return r; }

    // Task expression -> MSI condition. Returns false if it references an unknown task (entry is skipped).
    bool taskCondition(const std::wstring& tasks, std::wstring& cond, int line)
    {
        cond.clear();
        std::wstring t = trim(tasks);
        if (t.empty()) return true;
        std::vector<std::wstring> parts; std::wstring cur;
        for (wchar_t c : t) { if (c == L',') { parts.push_back(cur); cur.clear(); } else cur += c; }
        parts.push_back(cur);
        for (std::wstring raw : parts)
        {
            std::wstring name = trim(raw);
            if (name.empty()) continue;
            bool neg = name[0] == L'!';
            if (neg) name = trim(name.substr(1));
            auto it = taskProps.find(name);
            if (it == taskProps.end())
            {
                std::cerr << "msisc: warning at line " << line << ": unknown task '" << narrow(name) << "' - entry will never install\n";
                return false;
            }
            if (!cond.empty()) cond += L" AND ";
            cond += it->second + (neg ? L"<>\"1\"" : L"=\"1\"");
        }
        return true;
    }

    int compAttrs(bool registryKey) const { return (registryKey ? 4 : 0) | (x64 ? 256 : 0); }
    int regRoot() const { return mode == 2 ? -1 : (mode == 1 ? 2 : 1); }
};

static std::wstring normDest(std::wstring s)
{
    std::replace(s.begin(), s.end(), L'/', L'\\');
    std::wstring r; bool slash = false;
    for (wchar_t c : s) { if (c == L'\\') { if (slash) continue; slash = true; } else slash = false; r += (wchar_t)std::tolower((unsigned char)c); }
    while (!r.empty() && r.back() == L'\\') r.pop_back();
    return r;
}

static std::wstring field(const Entry& e, const wchar_t* k, const std::wstring& def = L"")
{
    auto it = e.fields.find(k);
    return it == e.fields.end() ? def : it->second;
}

static bool yes(const std::wstring& v) { std::wstring l = lower(trim(v)); return l == L"yes" || l == L"true" || l == L"1"; }

// =====================================================================================================
//  Wizard pages, wizard text and finish options: validation with friendly errors
// =====================================================================================================
static const wchar_t* kSetupKeys[] = {
    L"appname", L"appversion", L"apppublisher", L"appicon", L"defaultdirname", L"defaultgroupname", L"upgradecode",
    L"outputbasefilename", L"outputdatabasefilename", L"outputdir", L"compression", L"architecture", L"backdrop", L"showclosebutton",
    L"showsidebar", L"taskstyle", L"backdroptint", L"theme", L"disabledirpage", L"licensefile", L"uninstallable", L"createuninstallregkey",
    L"privilegesrequired", L"privilegesrequiredoverridesallowed" };

static void checkSetupKeys(const Model& m)
{
    std::vector<std::wstring> known(std::begin(kSetupKeys), std::end(kSetupKeys));
    std::vector<std::wstring> all = { L"AppName", L"AppVersion", L"AppPublisher", L"AppIcon", L"DefaultDirName", L"DefaultGroupName", L"UpgradeCode",
        L"OutputBaseFilename", L"OutputDatabaseFilename", L"OutputDir", L"Compression", L"Architecture", L"Backdrop", L"ShowCloseButton", L"ShowSidebar",
        L"TaskStyle", L"BackdropTint", L"Theme", L"DisableDirPage", L"LicenseFile", L"Uninstallable", L"CreateUninstallRegKey", L"PrivilegesRequired", L"PrivilegesRequiredOverridesAllowed" };
    for (const auto& kv : m.setup)
    {
        if (std::find(known.begin(), known.end(), kv.first) != known.end()) continue;
        std::string hint = closest(kv.first, all);
        throw MsisError("unknown [Setup] directive '" + narrow(m.setupNames.at(kv.first)) + "'", m.setupLines.at(kv.first),
                        hint + "Directives:\n" + wrapNames(all));
    }
    std::wstring tint = trim(setupValue(m, L"backdroptint", L"35"));
    int tintLine = m.setupLines.count(L"backdroptint") ? m.setupLines.at(L"backdroptint") : 0;
    bool tintOk = !tint.empty() && tint.size() <= 3;
    for (wchar_t c : tint) if (c < L'0' || c > L'9') tintOk = false;
    if (!tintOk || std::stoi(narrow(tint)) > 90)
        throw MsisError("BackdropTint must be a number from 0 to 90, not '" + narrow(tint) + "'", tintLine,
                        "It is how strongly acrylic is darkened (light in light mode), in percent. 0 = plain system acrylic, default 35.\nExample:  BackdropTint=60");
    std::wstring theme = lower(setupValue(m, L"theme", L"system"));
    if (theme != L"system" && theme != L"dark" && theme != L"light")
        throw MsisError("Theme must be 'system', 'dark' or 'light', not '" + narrow(theme) + "'", m.setupLines.count(L"theme") ? m.setupLines.at(L"theme") : 0,
                        closest(theme, { L"system", L"dark", L"light" }) + "system = follow the Windows setting (default)\ndark   = always dark\nlight  = always light");
    std::wstring style = lower(setupValue(m, L"taskstyle", L"checkbox"));
    if (style != L"checkbox" && style != L"toggle")
        throw MsisError("TaskStyle must be 'checkbox' or 'toggle', not '" + narrow(style) + "'", m.setupLines.count(L"taskstyle") ? m.setupLines.at(L"taskstyle") : 0,
                        "checkbox = animated checkboxes on the options page (default)\ntoggle   = switches");
}

// Wizard text that scripts may change ([Messages]). max = longest allowed result in characters (after placeholders are filled in),
// chosen so the text still fits the window.
enum MsgKind { MK_TITLE, MK_SUBTITLE, MK_BODY, MK_BUTTON, MK_STEP, MK_LINE };
struct MsgSpec { const wchar_t* key; MsgKind kind; size_t max; };
static const MsgSpec kMessages[] = {
    { L"WelcomeTitle", MK_TITLE, 36 }, { L"WelcomeSubtitle", MK_SUBTITLE, 64 }, { L"WelcomeText", MK_BODY, 800 },
    { L"RepairTitle", MK_TITLE, 36 }, { L"RepairSubtitle", MK_SUBTITLE, 64 }, { L"RepairText", MK_BODY, 800 },
    { L"ScopeTitle", MK_TITLE, 36 }, { L"ScopeSubtitle", MK_SUBTITLE, 64 },
    { L"LicenseTitle", MK_TITLE, 36 }, { L"LicenseSubtitle", MK_SUBTITLE, 64 }, { L"LicenseAccept", MK_LINE, 60 },
    { L"OptionsTitle", MK_TITLE, 36 }, { L"OptionsSubtitle", MK_SUBTITLE, 64 },
    { L"LocationTitle", MK_TITLE, 36 }, { L"LocationSubtitle", MK_SUBTITLE, 64 },
    { L"ReadyTitle", MK_TITLE, 36 }, { L"ReadySubtitle", MK_SUBTITLE, 64 },
    { L"InstallingTitle", MK_TITLE, 36 }, { L"InstallingSubtitle", MK_SUBTITLE, 64 }, { L"InstallingStatus", MK_LINE, 40 },
    { L"RepairingTitle", MK_TITLE, 36 }, { L"RepairingSubtitle", MK_SUBTITLE, 64 },
    { L"FinishTitle", MK_TITLE, 36 }, { L"FinishSubtitle", MK_SUBTITLE, 64 }, { L"FinishHeading", MK_LINE, 44 },
    { L"RepairFinishSubtitle", MK_SUBTITLE, 64 }, { L"RepairFinishHeading", MK_LINE, 44 },
    { L"ButtonNext", MK_BUTTON, 16 }, { L"ButtonBack", MK_BUTTON, 16 }, { L"ButtonCancel", MK_BUTTON, 16 },
    { L"ButtonInstall", MK_BUTTON, 16 }, { L"ButtonRepair", MK_BUTTON, 16 }, { L"ButtonClose", MK_BUTTON, 16 },
    { L"StepWelcome", MK_STEP, 22 }, { L"StepLicense", MK_STEP, 22 }, { L"StepInstallFor", MK_STEP, 22 }, { L"StepOptions", MK_STEP, 22 },
    { L"StepLocation", MK_STEP, 22 }, { L"StepInstall", MK_STEP, 22 }, { L"StepFinish", MK_STEP, 22 }, { L"StepInfo", MK_STEP, 22 },
};

static const char* kindName(MsgKind k)
{
    switch (k) { case MK_TITLE: return "page title"; case MK_SUBTITLE: return "page subtitle"; case MK_BODY: return "text";
                 case MK_BUTTON: return "button label"; case MK_STEP: return "sidebar step name"; default: return "line of text"; }
}

// Fills in {app} {version} {publisher} {dir} with the script's values (a typical folder for {dir}) so lengths can be checked.
// Any other {word} is an error.
static std::wstring expandPlaceholders(const Model& m, const std::wstring& s, int line, const std::string& what)
{
    std::wstring out;
    for (size_t i = 0; i < s.size(); i++)
    {
        if (s[i] != L'{') { out += s[i]; continue; }
        size_t j = s.find(L'}', i);
        if (j == std::wstring::npos) throw MsisError(what + " has a '{' without a matching '}'", line, "Placeholders look like {app}. Use {app}, {version}, {publisher} or {dir}.");
        std::wstring name = lower(s.substr(i + 1, j - i - 1));
        if (name == L"app") out += setupValue(m, L"appname");
        else if (name == L"version") out += setupValue(m, L"appversion");
        else if (name == L"publisher") out += setupValue(m, L"apppublisher");
        else if (name == L"dir") out += L"C:\\Users\\name\\AppData\\Programs";
        else throw MsisError(what + " uses an unknown placeholder {" + narrow(name) + "}", line,
                             closest(name, { L"app", L"version", L"publisher", L"dir" }) + "Available placeholders: {app}  {version}  {publisher}  {dir}");
        i = j;
    }
    return out;
}

static void checkLength(const Model& m, const std::wstring& raw, MsgKind kind, size_t max, int line, const std::string& what)
{
    std::wstring ex = expandPlaceholders(m, raw, line, what);
    if (kind != MK_BODY && ex.find(L'\n') != std::wstring::npos)
        throw MsisError(what + " must be a single line", line, "Remove the line break. Only longer texts (like WelcomeText) can have several lines.");
    if (ex.size() <= max) return;
    bool hasPh = raw.find(L'{') != std::wstring::npos;
    std::string fits = kind == MK_TITLE ? "Titles share one line with the app icon area, so they must stay short."
                     : kind == MK_SUBTITLE ? "Subtitles must fit on one line under the title."
                     : kind == MK_BUTTON ? "Button labels must fit the button."
                     : kind == MK_STEP ? "Step names must fit in the sidebar."
                     : "It would not fit in the window.";
    throw MsisError(what + " is too long: " + std::to_string(ex.size()) + " characters, the limit is " + std::to_string(max) +
                    (hasPh ? " (after placeholders like {app} are filled in)" : ""), line,
                    "Shorten it by " + std::to_string(ex.size() - max) + " character(s) or more. " + fits);
}

static void validateMessages(const Model& m)
{
    std::vector<std::wstring> keys;
    for (const MsgSpec& sp : kMessages) keys.push_back(sp.key);
    for (const auto& kv : m.messages)
    {
        const MsgSpec* spec = nullptr;
        for (const MsgSpec& sp : kMessages) if (lower(sp.key) == kv.first) spec = &sp;
        std::string name = narrow(m.messageNames.at(kv.first));
        if (!spec)
        {
            std::string hint = closest(kv.first, keys);
            throw MsisError("unknown message '" + name + "'", kv.second.second,
                            hint + "Messages you can change:\n" + wrapNames(keys));
        }
        if (trim(kv.second.first).empty()) throw MsisError("message '" + name + "' is empty", kv.second.second, "Remove the line to keep the default text.");
        checkLength(m, kv.second.first, spec->kind, spec->max, kv.second.second, name + " (" + kindName(spec->kind) + ")");
    }
}

static void validateTasks(const Model& m)
{
    for (const Entry& e : m.tasks)
    {
        std::wstring name = field(e, L"name");
        if (name.empty()) throw MsisError("[Tasks] entry is missing Name", e.line, "Example:  Name: desktopicon; Description: \"Add a desktop shortcut\"");
        std::wstring desc = field(e, L"description"), grp = field(e, L"groupdescription");
        if (desc.size() > 80) throw MsisError("Description of task '" + narrow(name) + "' is too long: " + std::to_string(desc.size()) + " characters, the limit is 80", e.line,
                                              "Shorten it by " + std::to_string(desc.size() - 80) + " character(s) or more so it fits next to its checkbox.");
        if (grp.size() > 36) throw MsisError("GroupDescription of task '" + narrow(name) + "' is too long: " + std::to_string(grp.size()) + " characters, the limit is 36", e.line);
    }
}

static std::vector<FinishRow> collectFinish(const Model& m)
{
    std::vector<FinishRow> rows;
    for (const Entry& e : m.run)
    {
        if (lower(field(e, L"phase", L"install")) != L"finish") continue;
        FinishRow r; r.line = e.line;
        r.desc = field(e, L"description"); r.file = field(e, L"filename"); r.params = field(e, L"parameters"); r.dir = field(e, L"workingdir");
        if (r.desc.empty()) throw MsisError("a Phase: finish entry needs a Description", e.line, "It is the checkbox text. Example:\nFilename: \"{app}\\app.exe\"; Phase: finish; Description: \"Launch the app\"");
        if (r.file.empty()) throw MsisError("a Phase: finish entry needs a Filename", e.line, "It is what gets opened: a program, or a file such as {app}\\readme.txt");
        if (r.desc.size() > 60) throw MsisError("Description of a finish option is too long: " + std::to_string(r.desc.size()) + " characters, the limit is 60", e.line,
                                                 "Shorten it by " + std::to_string(r.desc.size() - 60) + " character(s) or more.");
        if (!field(e, L"tasks").empty()) throw MsisError("finish options cannot use Tasks", e.line, "The checkbox on the finish page already lets the user decide. Remove 'Tasks:'.");
        if (e.fields.count(L"wait")) throw MsisError("finish options cannot use Wait", e.line, "They are started without waiting. Remove 'Wait:'.");
        std::wstring flags = lower(field(e, L"flags"));
        std::wstring tok;
        for (wchar_t c : flags + L" ")
        {
            if (c == L' ' || c == L',' || c == L';') { if (tok == L"unchecked") r.defOn = false; else if (!tok.empty() && tok != L"runhidden")
                throw MsisError("unknown flag '" + narrow(tok) + "' on a finish option", e.line, "The only flag is 'unchecked' (the box starts empty)."); tok.clear(); }
            else tok += c;
        }
        r.id = L"F" + std::to_wstring(rows.size() + 1);
        rows.push_back(r);
    }
    if (rows.size() > 5) throw MsisError("too many finish options: " + std::to_string(rows.size()) + ", the limit is 5", rows[5].line, "Remove some, or combine them. The finish page has room for five checkboxes.");
    return rows;
}

struct PageSpec { const wchar_t* name; bool multi; const wchar_t* fields; };
static const PageSpec kPageSpecs[] = {
    { L"welcome", false, L"id title subtitle step text" },
    { L"scope", false, L"id title subtitle step" },
    { L"license", true, L"id title subtitle step file" },
    { L"options", false, L"id title subtitle step" },
    { L"location", false, L"id title subtitle step" },
    { L"ready", false, L"id title subtitle step" },
    { L"info", true, L"id title subtitle step text file" },
    { L"progress", true, L"id title subtitle step phase" },
    { L"finish", false, L"id title subtitle step" },
};

static std::vector<std::wstring> splitWords(const std::wstring& s)
{
    std::vector<std::wstring> out; std::wstring cur;
    for (wchar_t c : s + L" ") { if (c == L' ') { if (!cur.empty()) out.push_back(cur); cur.clear(); } else cur += c; }
    return out;
}

static int phaseOrder(const std::wstring& p) { return p == L"files" ? 0 : p == L"downloads" ? 1 : p == L"commands" ? 2 : -1; }

// Checks [Pages] and returns the rows for the MsisPage table (empty when the script has no [Pages]: the wizard uses its default flow).
static std::vector<PageRow> resolvePages(const Model& m, const fs::path& scriptDir, bool dual, bool noDirPage)
{
    std::vector<PageRow> rows;
    if (m.pages.empty()) return rows;
    std::vector<std::wstring> typeNames; for (const PageSpec& sp : kPageSpecs) typeNames.push_back(sp.name);
    std::map<std::wstring, int> idLine; std::map<std::wstring, int> typeCount, typeLine;

    for (const Entry& e : m.pages)
    {
        std::wstring type = lower(trim(field(e, L"page")));
        if (type.empty()) throw MsisError("a [Pages] line must start with Page: <type>", e.line, "Example:  Page: welcome\nTypes: " + joinNames(typeNames));
        if (type == L"install") type = L"progress";
        const PageSpec* spec = nullptr;
        for (const PageSpec& sp : kPageSpecs) if (type == sp.name) spec = &sp;
        if (!spec) throw MsisError("unknown page type '" + narrow(type) + "'", e.line, closest(type, typeNames) + "Page types: " + joinNames(typeNames));
        std::vector<std::wstring> allowed = splitWords(spec->fields);
        for (const auto& kv : e.fields)
        {
            if (kv.first == L"page") continue;
            if (std::find(allowed.begin(), allowed.end(), kv.first) == allowed.end())
                throw MsisError("a '" + narrow(type) + "' page has no field '" + narrow(kv.first) + "'", e.line,
                                closest(kv.first, allowed) + "Fields of a '" + narrow(type) + "' page: " + joinNames(allowed));
        }
        if (!spec->multi && typeCount[type]++ > 0)
            throw MsisError("the '" + narrow(type) + "' page is listed twice", e.line, "It was already listed on line " + std::to_string(typeLine[type]) + ". Only license, info and progress pages can repeat.");
        typeLine[type] = typeLine.count(type) ? typeLine[type] : e.line;

        PageRow r; r.type = type; r.line = e.line;
        int n = ++typeCount[type + L"#"];
        r.id = trim(field(e, L"id"));
        if (r.id.empty()) r.id = n == 1 ? type : type + std::to_wstring(n);
        for (wchar_t c : r.id) if (!(iswalnum(c) && c < 128) && c != L'_')
            throw MsisError("page Id '" + narrow(r.id) + "' may only contain letters, digits and underscores", e.line, "Example:  Id: eula_2");
        if (r.id.size() > 40) throw MsisError("page Id '" + narrow(r.id) + "' is too long (limit 40 characters)", e.line);
        if (idLine.count(lower(r.id))) throw MsisError("page Id '" + narrow(r.id) + "' is used twice", e.line, "It was already used on line " + std::to_string(idLine[lower(r.id)]) + ". Give this page its own Id:.");
        idLine[lower(r.id)] = e.line;

        r.title = field(e, L"title"); r.subtitle = field(e, L"subtitle"); r.step = field(e, L"step"); r.text = field(e, L"text");
        std::wstring unesc;
        for (size_t i = 0; i < r.text.size(); i++) { if (r.text[i] == L'\\' && i + 1 < r.text.size() && r.text[i + 1] == L'n') { unesc += L'\n'; i++; } else unesc += r.text[i]; }
        r.text = unesc;
        std::string where = "page '" + narrow(r.id) + "'";
        if (!r.title.empty()) checkLength(m, r.title, MK_TITLE, 36, e.line, "the Title of " + where);
        if (!r.subtitle.empty()) checkLength(m, r.subtitle, MK_SUBTITLE, 64, e.line, "the Subtitle of " + where);
        std::wstring stepLower = lower(trim(r.step));
        if (!r.step.empty() && stepLower != L"none") checkLength(m, r.step, MK_STEP, 22, e.line, "the Step of " + where);
        if (!r.text.empty()) checkLength(m, r.text, MK_BODY, type == L"info" ? 6000 : 800, e.line, "the Text of " + where);

        std::wstring file = field(e, L"file");
        if (!file.empty())
        {
            fs::path p = scriptDir / file;
            if (!fs::exists(p)) throw MsisError("File not found for " + where + ": " + narrow(p.wstring()), e.line, "The path is relative to the folder of the script.");
            if (fs::file_size(p) == 0) throw MsisError("File for " + where + " is empty: " + narrow(file), e.line);
            r.file = p; r.hasFile = true;
        }
        if (type == L"license" && !r.hasFile && setupValue(m, L"licensefile").empty())
            throw MsisError("license " + where + " has no text", e.line, "Add  File: \"license.txt\"  to this line, or set  LicenseFile=license.txt  under [Setup].");
        if (type == L"info")
        {
            if (r.text.empty() && !r.hasFile) throw MsisError("info " + where + " has no text", e.line, "Add  Text: \"...\"  or  File: \"notes.txt\"  to this line.");
            if (!r.text.empty() && r.hasFile) throw MsisError("info " + where + " has both Text and File", e.line, "Use one of them.");
        }
        if (type == L"progress")
        {
            r.phase = lower(trim(field(e, L"phase", L"all")));
            if (r.phase != L"all" && phaseOrder(r.phase) < 0)
                throw MsisError("unknown progress phase '" + narrow(r.phase) + "'", e.line,
                                closest(r.phase, { L"all", L"files", L"downloads", L"commands" }) +
                                "all       = one page for everything (default)\nfiles     = copying files, registry, shortcuts\ndownloads = the [Downloads] section\ncommands  = [Run] entries");
        }
        rows.push_back(r);
    }

    // ---- structure: ... pages, then the progress page(s), then finish
    int firstProg = -1, nProg = 0, finishAt = -1;
    for (size_t i = 0; i < rows.size(); i++)
    {
        if (rows[i].type == L"progress") { if (firstProg < 0) firstProg = (int)i; nProg++; }
        if (rows[i].type == L"finish") finishAt = (int)i;
    }
    int firstLine = m.pages.front().line;
    if (nProg == 0) throw MsisError("[Pages] needs a progress page", firstLine, "That is the page that shows the install running. Add it after your other pages:\nPage: progress\nPage: finish");
    if (finishAt < 0) throw MsisError("[Pages] needs a finish page", rows[firstProg].line, "Add this as the last line of [Pages]:\nPage: finish");
    if (finishAt != (int)rows.size() - 1) throw MsisError("the 'finish' page must be the last page", rows[finishAt].line, "Move it to the end of [Pages].");
    for (int i = firstProg; i < finishAt; i++)
        if (rows[i].type != L"progress")
            throw MsisError("page '" + narrow(rows[i].id) + "' is between progress pages", rows[i].line,
                            "Setup starts installing at the first progress page, so wizard pages must come before it.\nOrder:  your pages, then the progress page(s), then finish.");
    if (finishAt != firstProg + nProg) throw MsisError("progress pages must come right before the 'finish' page", rows[finishAt].line);

    if (nProg > 1)
    {
        int last = -1; bool hasDownloads = !m.downloads.empty(), hasCommands = false;
        for (const Entry& e : m.run) { std::wstring ph = lower(field(e, L"phase", L"install")); if (ph != L"finish") hasCommands = true; }
        for (int i = firstProg; i < finishAt; i++)          // order first, then whether each phase has anything to show
        {
            int o = phaseOrder(rows[i].phase);
            if (o < 0) throw MsisError("with several progress pages every page needs its own Phase", rows[i].line,
                                       "Example:\nPage: progress; Id: deps; Phase: downloads\nPage: progress; Id: setup; Phase: files");
            if (o <= last) throw MsisError("progress pages are out of order", rows[i].line,
                                           "Setup always runs these in this order: files, then downloads, then commands.\nList the pages in that order, with each phase at most once.");
            last = o;
        }
        for (int i = firstProg; i < finishAt; i++)
        {
            int o = phaseOrder(rows[i].phase);
            if (o == 1 && !hasDownloads) throw MsisError("page '" + narrow(rows[i].id) + "' shows downloads, but the script has no [Downloads]", rows[i].line, "Add a [Downloads] section, or remove this page.");
            if (o == 2 && !hasCommands) throw MsisError("page '" + narrow(rows[i].id) + "' shows commands, but the script has no [Run] entries", rows[i].line, "Add [Run] entries, or remove this page.");
        }
    }

    for (const PageRow& r : rows)
    {
        if (r.type == L"scope" && !dual) std::cerr << "msisc: warning at line " << r.line << ": the 'scope' page is skipped because PrivilegesRequiredOverridesAllowed does not include 'dialog'\n";
        if (r.type == L"options" && m.tasks.empty()) std::cerr << "msisc: warning at line " << r.line << ": the 'options' page is skipped because the script has no [Tasks]\n";
        if (r.type == L"location" && noDirPage) std::cerr << "msisc: warning at line " << r.line << ": the 'location' page is skipped because DisableDirPage=yes\n";
    }
    return rows;
}

static std::wstring registryValue(Build& b, const Entry& e)
{
    std::wstring type = lower(field(e, L"valuetype", L"string"));
    std::wstring data = field(e, L"valuedata");
    if (type == L"dword")
    {
        unsigned long long v = 0; bool ok = !data.empty();
        for (wchar_t c : data) { if (c < L'0' || c > L'9') ok = false; }
        if (ok) { v = std::stoull(data); if (v > 0xFFFFFFFFull) v = 0; }
        return L"#" + std::to_wstring((long long)(int)(unsigned)v);
    }
    if (type == L"qword")
        throw MsisError("ValueType: qword cannot be written by the MSI Registry table; use dword, string or binary", e.line);
    std::wstring f = b.formatted(data, e.line);
    if (type == L"expandstring") return L"#%" + f;
    if (type == L"multistring") return L"[~]" + f + L"[~]";
    if (!f.empty() && f[0] == L'#') f = L"#" + f;
    return f;
}

// -------------------------------------------------------------------- cabinet (FCI)
static std::vector<std::wstring> g_cabSources;
static fs::path g_cabTemp;
struct CabHandle { HANDLE h; };

static void* DIAMONDAPI fciAlloc(ULONG cb) { return std::malloc(cb); }
static void DIAMONDAPI fciFree(void* p) { std::free(p); }

static std::wstring cabPathFromToken(const char* name)
{
    if (name && name[0] == '#') return g_cabSources[(size_t)atoi(name + 1)];
    int n = MultiByteToWideChar(CP_ACP, 0, name, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_ACP, 0, name, -1, &w[0], n);
    return w;
}

static INT_PTR DIAMONDAPI fciOpen(char* name, int oflag, int, int* err, void*)
{
    std::wstring p = cabPathFromToken(name);
    DWORD access = (oflag & (_O_WRONLY | _O_RDWR)) ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    DWORD disp = (oflag & _O_CREAT) ? ((oflag & _O_EXCL) ? CREATE_NEW : CREATE_ALWAYS) : OPEN_EXISTING;
    HANDLE h = CreateFileW(p.c_str(), access, FILE_SHARE_READ, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { *err = (int)GetLastError(); return -1; }
    return (INT_PTR)h;
}
static UINT DIAMONDAPI fciRead(INT_PTR hf, void* mem, UINT cb, int* err, void*)
{
    DWORD got = 0;
    if (!ReadFile((HANDLE)hf, mem, cb, &got, nullptr)) { *err = (int)GetLastError(); return (UINT)-1; }
    return got;
}
static UINT DIAMONDAPI fciWrite(INT_PTR hf, void* mem, UINT cb, int* err, void*)
{
    DWORD put = 0;
    if (!WriteFile((HANDLE)hf, mem, cb, &put, nullptr) || put != cb) { *err = (int)GetLastError(); return (UINT)-1; }
    return put;
}
static int DIAMONDAPI fciClose(INT_PTR hf, int* err, void*)
{
    if (!CloseHandle((HANDLE)hf)) { *err = (int)GetLastError(); return -1; }
    return 0;
}
static LONG DIAMONDAPI fciSeek(INT_PTR hf, LONG dist, int type, int* err, void*)
{
    DWORD m = type == SEEK_SET ? FILE_BEGIN : type == SEEK_CUR ? FILE_CURRENT : FILE_END;
    DWORD r = SetFilePointer((HANDLE)hf, dist, nullptr, m);
    if (r == INVALID_SET_FILE_POINTER) { *err = (int)GetLastError(); return -1; }
    return (LONG)r;
}
static int DIAMONDAPI fciDelete(char* name, int* err, void*)
{
    std::wstring p = cabPathFromToken(name);
    if (!DeleteFileW(p.c_str())) { *err = (int)GetLastError(); return -1; }
    return 0;
}
static BOOL DIAMONDAPI fciFilePlaced(PCCAB, char*, LONG, BOOL, void*) { return TRUE; }
static BOOL DIAMONDAPI fciGetTempFile(char* name, int cb, void*)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, g_cabTemp.c_str(), -1, dir, MAX_PATH, nullptr, nullptr);
    char tmp[MAX_PATH];
    if (!GetTempFileNameA(dir, "wsp", 0, tmp)) return FALSE;
    DeleteFileA(tmp);
    if ((int)strlen(tmp) >= cb) return FALSE;
    strcpy(name, tmp);
    return TRUE;
}
static BOOL DIAMONDAPI fciGetNextCabinet(PCCAB, ULONG, void*) { return FALSE; }
static LONG DIAMONDAPI fciStatus(UINT, ULONG, ULONG, void*) { return 0; }
static INT_PTR DIAMONDAPI fciGetOpenInfo(char* name, USHORT* date, USHORT* time, USHORT* attribs, int* err, void*)
{
    std::wstring p = cabPathFromToken(name);
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { *err = (int)GetLastError(); return -1; }
    BY_HANDLE_FILE_INFORMATION info;
    FILETIME local;
    if (!GetFileInformationByHandle(h, &info) || !FileTimeToLocalFileTime(&info.ftLastWriteTime, &local) || !FileTimeToDosDateTime(&local, date, time))
    { CloseHandle(h); *err = (int)GetLastError(); return -1; }
    *attribs = (USHORT)(info.dwFileAttributes & (_A_RDONLY | _A_HIDDEN | _A_SYSTEM | _A_ARCH));
    return (INT_PTR)h;
}

static void buildCabinet(const std::vector<FileRow>& files, const fs::path& cabFile, const std::wstring& compression)
{
    g_cabTemp = cabFile.parent_path();
    g_cabSources.clear();
    for (const FileRow& f : files) g_cabSources.push_back(f.source.wstring());

    wchar_t shortDir[MAX_PATH];
    if (!GetShortPathNameW(g_cabTemp.c_str(), shortDir, MAX_PATH)) wcscpy(shortDir, g_cabTemp.c_str());
    char dirA[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, shortDir, -1, dirA, MAX_PATH, nullptr, nullptr);

    CCAB ccab = {};
    ccab.cb = 0x7FFFFFFF; ccab.cbFolderThresh = 0x7FFFFFFF; ccab.iCab = 1; ccab.iDisk = 0; ccab.setID = 1;
    std::string cabNameA = narrow(cabFile.filename().wstring());
    strcpy(ccab.szCab, cabNameA.c_str());
    strcpy(ccab.szCabPath, dirA);
    size_t dl = strlen(ccab.szCabPath);
    if (dl && ccab.szCabPath[dl - 1] != '\\') strcat(ccab.szCabPath, "\\");

    TCOMP comp = tcompTYPE_NONE;
    std::wstring c = lower(compression);
    if (c == L"zip" || c == L"mszip") comp = tcompTYPE_MSZIP;
    else if (c != L"none") comp = TCOMPfromLZXWindow(21);

    ERF erf = {};
    HFCI hfci = FCICreate(&erf, fciFilePlaced, fciAlloc, fciFree, fciOpen, fciRead, fciWrite, fciClose, fciSeek, fciDelete,
                          fciGetTempFile, &ccab, nullptr);
    if (!hfci) throw MsisError("FCICreate failed (error " + std::to_string(erf.erfOper) + ")");
    for (size_t i = 0; i < files.size(); i++)
    {
        std::string token = "#" + std::to_string(i);
        std::string key = narrow(files[i].key);
        if (!FCIAddFile(hfci, (char*)token.c_str(), (char*)key.c_str(), FALSE, fciGetNextCabinet, fciStatus, fciGetOpenInfo, comp))
        {
            FCIDestroy(hfci);
            throw MsisError("cannot add to cabinet: " + narrow(files[i].source.wstring()));
        }
    }
    if (!FCIFlushCabinet(hfci, FALSE, fciGetNextCabinet, fciStatus)) { FCIDestroy(hfci); throw MsisError("cabinet creation failed"); }
    FCIDestroy(hfci);
}

// -------------------------------------------------------------------- model -> tables
struct TaskInfo { std::wstring name, desc, group, prop; bool defOn; };
struct RunInfo { std::wstring id; bool post; int line; };

static void assemble(Build& b, const std::vector<PayloadItem>& payload, const std::wstring& defaultDirRaw,
                     std::vector<TaskInfo>& tasks, const fs::path& appIcon, std::wstring& arpIcon)
{
    const Model& m = *b.m;
    b.regKeyRoot = L"Software\\Msis\\" + b.upgradeCode;

    // ---- tasks
    for (const Entry& e : m.tasks)
    {
        TaskInfo t;
        t.name = trim(field(e, L"name")); t.desc = field(e, L"description"); t.group = field(e, L"groupdescription");
        t.defOn = !hasFlag(field(e, L"flags"), L"unchecked");
        if (t.name.empty()) throw MsisError("[Tasks] entry is missing Name", e.line);
        if (b.taskProps.count(t.name)) throw MsisError("duplicate task: " + narrow(t.name), e.line);
        t.prop = taskProp(t.name);
        for (const TaskInfo& o : tasks) if (o.prop == t.prop) throw MsisError("task names collide after normalisation: " + narrow(t.name), e.line);
        b.taskProps[t.name] = t.prop;
        tasks.push_back(t);
    }

    // ---- install folder
    b.dirFor(defaultDirRaw, 0, L"INSTALLFOLDER");

    // ---- marker component: install location, persisted task selection
    {
        CompRow c; c.id = L"MsisMarker"; c.guid = stableGuid(b.upgradeCode + L"|marker"); c.dir = L"INSTALLFOLDER";
        c.attrs = b.compAttrs(true); c.key = L"MsisMarkerReg";
        b.comps.push_back(c);
        b.regs.push_back({ L"MsisMarkerReg", b.regRoot(), b.regKeyRoot, L"Installed", L"1", c.id });
        b.regs.push_back({ L"MsisMarkerLoc", b.regRoot(), b.regKeyRoot, L"InstallLocation", L"[INSTALLFOLDER]", c.id });
        for (const TaskInfo& t : tasks)
            b.regs.push_back({ b.nextId(L"MsisMarkerTask"), b.regRoot(), b.regKeyRoot, L"Task_" + t.name, L"[" + t.prop + L"]", c.id });
        b.createFolders.push_back(L"INSTALLFOLDER"); b.createFolderComps.push_back(c.id);
    }

    // ---- files
    std::set<std::wstring> seenDest;
    for (const PayloadItem& p : payload)
    {
        std::wstring destDir = p.destDir.empty() ? L"{app}" : p.destDir;
        std::wstring name = p.destName;
        std::vector<std::wstring> parts = splitPath(name);
        if (parts.empty()) throw MsisError("empty destination file name");
        std::wstring effDir = destDir;
        for (size_t i = 0; i + 1 < parts.size(); i++) effDir += L"\\" + parts[i];
        std::wstring fname = parts.back();
        std::wstring full = normDest(effDir + L"\\" + fname);
        if (!seenDest.insert(full).second) throw MsisError("two [Files] entries install to the same path: " + narrow(effDir + L"\\" + fname));
        std::wstring cond;
        if (!b.taskCondition(p.tasks, cond, 0)) continue;
        std::wstring dir = b.dirFor(effDir, 0);
        FileRow f; f.key = b.nextId(L"F"); f.source = p.source;
        f.name = msiName(fname, b.shortNames[dir]);
        std::error_code ec; f.size = fs::file_size(p.source, ec);
        if (ec) throw MsisError("cannot read " + narrow(p.source));
        if (f.size > 0x7FFFFFFFull) throw MsisError("file is larger than 2 GB: " + narrow(p.source));
        CompRow c; c.id = b.nextId(L"C"); c.guid = stableGuid(b.upgradeCode + L"|file|" + full); c.dir = dir;
        c.attrs = b.compAttrs(false); c.cond = cond; c.key = f.key;
        f.comp = c.id; f.seq = (int)b.files.size() + 1;
        b.comps.push_back(c); b.files.push_back(f);
        b.destToFile[full] = f.key; b.destToSource[full] = p.source;
    }

    // ---- directories
    for (const Entry& e : m.dirs)
    {
        std::wstring cond;
        if (!b.taskCondition(field(e, L"tasks"), cond, e.line)) continue;
        std::wstring name = field(e, L"name");
        if (name.empty()) throw MsisError("[Dirs] entry is missing Name", e.line);
        std::wstring dir = b.dirFor(name, e.line);
        CompRow c; c.id = b.nextId(L"C"); c.guid = stableGuid(b.upgradeCode + L"|dir|" + normDest(name)); c.dir = dir;
        c.attrs = b.compAttrs(false); c.cond = cond; c.key = L"";
        b.comps.push_back(c);
        b.createFolders.push_back(dir); b.createFolderComps.push_back(c.id);
    }

    // ---- registry (one component per task filter)
    std::map<std::wstring, size_t> regComps;
    for (const Entry& e : m.registry)
    {
        std::wstring cond;
        if (!b.taskCondition(field(e, L"tasks"), cond, e.line)) continue;
        std::wstring root = lower(field(e, L"root"));
        int rootId = root == L"hkcu" ? 1 : root == L"hklm" ? 2 : root == L"hkcr" ? 0 : root == L"hka" ? b.regRoot() : -99;
        if (rootId == -99) throw MsisError("unsupported registry root: " + narrow(field(e, L"root")), e.line);
        std::wstring key = b.formatted(field(e, L"subkey"), e.line);
        if (key.empty()) throw MsisError("[Registry] entry is missing Subkey", e.line);
        std::wstring value = registryValue(b, e);
        auto it = regComps.find(cond);
        if (it == regComps.end())
        {
            CompRow c; c.id = b.nextId(L"C"); c.guid = stableGuid(b.upgradeCode + L"|registry|" + cond);
            c.dir = L"INSTALLFOLDER"; c.attrs = b.compAttrs(true); c.cond = cond;
            b.comps.push_back(c);
            regComps[cond] = b.comps.size() - 1;
            it = regComps.find(cond);
        }
        CompRow& c = b.comps[it->second];
        RegRow r{ b.nextId(L"R"), rootId, key, field(e, L"valuename"), value, c.id };
        if (c.key.empty()) c.key = r.id;
        b.regs.push_back(r);
    }

    // ---- shortcuts
    int iconCounter = 0;
    std::set<std::wstring> shortcutKeys;
    for (const Entry& e : m.icons)
    {
        std::wstring cond;
        if (!b.taskCondition(field(e, L"tasks"), cond, e.line)) continue;
        std::wstring rawName = field(e, L"name"), fileRaw = field(e, L"filename");
        if (rawName.empty() || fileRaw.empty()) throw MsisError("[Icons] entry needs Name and Filename", e.line);
        std::vector<std::wstring> segs = splitPath(rawName);
        std::wstring leaf = segs.back();
        if (lower(leaf).size() > 4 && lower(leaf).compare(lower(leaf).size() - 4, 4, L".lnk") == 0) leaf.resize(leaf.size() - 4);
        std::wstring dirPath;
        for (size_t i = 0; i + 1 < segs.size(); i++) dirPath += (i ? L"\\" : L"") + segs[i];
        if (dirPath.empty()) throw MsisError("shortcut Name must include a folder, for example {group}\\" + narrow(leaf), e.line);
        std::wstring dir = b.dirFor(dirPath, e.line);
        if (!shortcutKeys.insert(lower(dir + L"|" + leaf)).second) throw MsisError("duplicate shortcut " + narrow(rawName), e.line);

        CompRow c; c.id = b.nextId(L"C"); c.guid = stableGuid(b.upgradeCode + L"|shortcut|" + normDest(rawName)); c.dir = dir;
        c.attrs = b.compAttrs(true); c.cond = cond;
        ShortcutRow s; s.id = b.nextId(L"S"); s.dir = dir; s.comp = c.id;
        s.name = msiName(leaf + L".lnk", b.shortNames[dir]);
        std::wstring nd = normDest(fileRaw);
        auto ft = b.destToFile.find(nd);
        s.target = ft != b.destToFile.end() ? L"[#" + ft->second + L"]" : b.formatted(fileRaw, e.line);
        s.args = b.formatted(field(e, L"parameters"), e.line);
        std::wstring wd = field(e, L"workingdir");
        if (!wd.empty()) s.wkdir = b.dirFor(wd, e.line);
        std::wstring ic = field(e, L"iconfilename");
        int idx = 0; try { idx = std::stoi(field(e, L"iconindex", L"0")); } catch (...) { idx = 0; }
        if (!ic.empty() && !(normDest(ic) == nd && idx == 0))
        {
            fs::path src; std::wstring ext = L".ico";
            auto ds = b.destToSource.find(normDest(ic));
            if (ds != b.destToSource.end()) src = ds->second;
            else if (!isConstToken(splitPath(ic).empty() ? L"" : splitPath(ic)[0]) && fs::exists(b.scriptDir / ic)) src = b.scriptDir / ic;
            if (src.empty()) std::cerr << "msisc: warning at line " << e.line << ": IconFilename must be the target, an installed payload file, or a script-relative .ico; using the target's icon\n";
            else
            {
                ext = lower(src.extension().wstring());
                if (ext != L".ico" && ext != L".exe" && ext != L".dll") throw MsisError("IconFilename must be .ico, .exe or .dll", e.line);
                s.icon = L"ShortcutIcon" + std::to_wstring(++iconCounter) + ext; s.iconIndex = idx; s.hasIcon = true;
                b.icons.push_back({ s.icon, src });
            }
        }
        b.regs.push_back({ b.nextId(L"RS"), b.regRoot(), b.regKeyRoot + L"\\Shortcuts", s.id, L"1", c.id });
        c.key = b.regs.back().id;
        b.comps.push_back(c); b.shortcuts.push_back(s);
        if (startsWith(dir, L"MsisDir")) b.removeFolders.push_back({ b.nextId(L"RF"), c.id, dir, L"2" });
    }

    // ---- ARP icon
    if (!appIcon.empty()) { arpIcon = L"AppIcon.ico"; }
    else
        for (const auto& kv : b.destToSource)
            if (lower(kv.second.extension().wstring()) == L".exe") { arpIcon = L"AppExe.exe"; b.icons.push_back({ arpIcon, kv.second }); break; }
}

// Run / UninstallRun / Downloads -> custom actions
static std::wstring condJoin(const std::wstring& a, const std::wstring& c) { return a.empty() ? c : (c.empty() ? a : a + L" AND " + c); }
static const wchar_t* kMachineCond = L"(ALLUSERS=1 OR (ALLUSERS=2 AND NOT MSIINSTALLPERUSER))";

// Adds a deferred DLL custom action (plus its "set data" action). In dual mode two variants are created: the per-user one runs
// impersonated, the all-users one runs as SYSTEM (no impersonation), selected by condition.
static void addDeferred(Build& b, const std::wstring& name, const wchar_t* entry, const std::wstring& data, bool dataFromProperty,
                        const std::wstring& cond, int& seq, int extraType)
{
    struct V { std::wstring name; int type; std::wstring cond; };
    std::vector<V> vars;
    int base = 1 + 1024 + extraType;
    if (b.mode == 0) vars.push_back({ name, base, cond });
    else if (b.mode == 1) vars.push_back({ name, base + 2048, cond });
    else
    {
        vars.push_back({ name, base, condJoin(cond, std::wstring(L"NOT ") + kMachineCond) });
        vars.push_back({ name + L"s", base + 2048, condJoin(cond, kMachineCond) });
    }
    for (const V& v : vars)
    {
        if (!dataFromProperty)
        {
            b.cas.push_back({ v.name + L"Data", 51, v.name, data });
            b.execSeq.push_back({ v.name + L"Data", v.cond, seq++ });
        }
        b.cas.push_back({ v.name, v.type, L"MsisDll", entry });
        b.execSeq.push_back({ v.name, v.cond, seq++ });
    }
}

static void addRunActions(Build& b, const std::vector<TaskInfo>& tasks, bool)
{
    const Model& m = *b.m;
    int seqDownload = 5010, seqInstall = 6410, seqUn = 1510;
    std::wstring installCond = L"(NOT Installed OR REINSTALL) AND NOT REMOVE~=\"ALL\"";
    std::wstring uninstallCond = L"Installed AND REMOVE~=\"ALL\" AND NOT UPGRADINGPRODUCTCODE";
    const wchar_t SEP = L'\x1F';

    // ---- downloads (run before the install-phase commands, after files and registry are written)
    int dn = 0;
    for (const Entry& e : m.downloads)
    {
        std::wstring cond;
        if (!b.taskCondition(field(e, L"tasks"), cond, e.line)) continue;
        std::wstring url = trim(field(e, L"url"));
        std::wstring flagsRaw = field(e, L"flags");
        std::wstring destName = field(e, L"destname");
        if (destName.empty())
        {
            destName = url.substr(url.find_last_of(L'/') + 1);
            destName = destName.substr(0, destName.find_first_of(L"?#"));
        }
        std::wstring destDir = field(e, L"destdir", L"{tmp}");
        std::wstring display = field(e, L"description", destName);
        std::wstring extract = field(e, L"extractto");
        std::wstring destF = b.formatted(destDir + L"\\" + destName, e.line);
        std::wstring extractF = extract.empty() ? L"" : b.formatted(extract, e.line);
        std::wstring sha = lower(trim(field(e, L"sha256")));
        std::wstring fl;
        if (hasFlag(flagsRaw, L"keepfile")) fl += L"k";
        if (hasFlag(flagsRaw, L"allowhttp")) fl += L"h";
        if (hasFlag(flagsRaw, L"ignorefailure")) fl += L"i";
        if (hasFlag(flagsRaw, L"norevoke")) fl += L"r";
        std::wstring id = std::to_wstring(++dn);
        std::wstring full = condJoin(installCond, cond);
        if (seqDownload > 5900) throw MsisError("too many [Downloads] entries", e.line);

        // 1) immediate: reserve progress ticks, remember whether the extract folder is ours (for rollback)
        std::wstring prepName = L"MsisDlPrepare" + id;
        std::wstring rbName = L"MsisDlRb" + id;
        b.cas.push_back({ prepName + L"Data", 51, L"MSISDLPREP", rbName + SEP + L"1000" + SEP + destF + SEP + extractF });
        b.execSeq.push_back({ prepName + L"Data", full, seqDownload++ });
        b.cas.push_back({ prepName, 1, L"MsisDll", L"MsisDownloadPrepare" });
        b.execSeq.push_back({ prepName, full, seqDownload++ });
        // 2) rollback action (scheduled before the download so it is armed first)
        addDeferred(b, rbName, L"MsisDownloadRollback", L"", true, full, seqDownload, 256);
        // 3) the download itself
        std::wstring data = url + SEP + destF + SEP + sha + SEP + extractF + SEP + fl + SEP + display + SEP + L"1000";
        addDeferred(b, L"MsisDl" + id, L"MsisDownload", data, false, full, seqDownload, 0);
        b.actionText.push_back({ L"MsisDl" + id, L"Downloading " + display, L"" });
        b.actionText.push_back({ L"MsisDl" + id + L"s", L"Downloading " + display, L"" });
        // 4) optional clean-up of the extracted folder on uninstall (only if Msis created it)
        if (hasFlag(flagsRaw, L"uninstalldelete") && !extractF.empty())
            addDeferred(b, L"MsisDlRm" + id, L"MsisRemoveTree", extractF, false, condJoin(uninstallCond, cond), seqUn, 0);
        seqDownload = (seqDownload + 9) / 10 * 10;
    }

    // ---- run commands
    auto add = [&](const Entry& e, const std::wstring& name, const std::wstring& baseCond, int& seq, bool uninstall)
    {
        std::wstring cond;
        if (!b.taskCondition(field(e, L"tasks"), cond, e.line)) return;
        std::wstring file = field(e, L"filename");
        if (file.empty()) throw MsisError("run entry is missing Filename", e.line);
        std::wstring data = b.formatted(file, e.line) + SEP + b.formatted(field(e, L"parameters"), e.line) + SEP +
                            b.formatted(field(e, L"workingdir"), e.line) + SEP +
                            (yes(field(e, L"wait", L"yes")) ? L"1" : L"0") + SEP +
                            (hasFlag(field(e, L"flags"), L"runhidden") ? L"1" : L"0");
        if (seq > (uninstall ? 1598 : 6585)) throw MsisError("too many run entries", e.line);
        addDeferred(b, name, L"MsisRun", data, false, condJoin(baseCond, cond), seq, 0);
        std::wstring leaf = splitPath(file).empty() ? file : splitPath(file).back();
        b.actionText.push_back({ name, L"Running " + leaf, L"" });
        b.actionText.push_back({ name + L"s", L"Running " + leaf, L"" });
    };
    int n = 0;
    for (int pass = 0; pass < 2; pass++)       // install phase first, then postinstall
        for (const Entry& e : m.run)
        {
            if (lower(field(e, L"phase", L"install")) == L"finish") continue;      // shown on the finish page by the wizard
            bool post = lower(field(e, L"phase", L"install")) == L"postinstall";
            if (post != (pass == 1)) continue;
            add(e, std::wstring(post ? L"MsisRunPost" : L"MsisRunInstall") + std::to_wstring(++n), installCond, seqInstall, false);
        }
    n = 0;
    for (const Entry& e : m.uninstallRun) add(e, L"MsisRunUninstall" + std::to_wstring(++n), uninstallCond, seqUn, true);
}

// -------------------------------------------------------------------- MSI writer

static void writeMsi(const fs::path& output, Build& b, const std::vector<TaskInfo>& tasks, const std::wstring& defaultDirRaw,
                     const fs::path& cabFile, const fs::path& uiDll, const fs::path& licenseFile, const fs::path& appIcon,
                     const std::wstring& arpIcon, bool silent, bool embeddedSigned, const std::wstring& compression)
{
    const Model& m = *b.m;
    if (fs::exists(output)) fs::remove(output);
    MSIHANDLE db = 0;
    msiCheck(MsiOpenDatabaseW(output.c_str(), MSIDBOPEN_CREATE, &db), L"MsiOpenDatabase");

    static const wchar_t* tables[] = {
        L"CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, `Value` CHAR(0) NOT NULL PRIMARY KEY `Property`)",
        L"CREATE TABLE `Directory` (`Directory` CHAR(72) NOT NULL, `Directory_Parent` CHAR(72), `DefaultDir` CHAR(255) NOT NULL LOCALIZABLE PRIMARY KEY `Directory`)",
        L"CREATE TABLE `Feature` (`Feature` CHAR(38) NOT NULL, `Feature_Parent` CHAR(38), `Title` CHAR(64) LOCALIZABLE, `Description` CHAR(255) LOCALIZABLE, `Display` INTEGER, `Level` INTEGER NOT NULL, `Directory_` CHAR(72), `Attributes` INTEGER NOT NULL PRIMARY KEY `Feature`)",
        L"CREATE TABLE `FeatureComponents` (`Feature_` CHAR(38) NOT NULL, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Feature_`, `Component_`)",
        L"CREATE TABLE `Component` (`Component` CHAR(72) NOT NULL, `ComponentId` CHAR(38), `Directory_` CHAR(72) NOT NULL, `Attributes` INTEGER NOT NULL, `Condition` CHAR(255), `KeyPath` CHAR(72) PRIMARY KEY `Component`)",
        L"CREATE TABLE `File` (`File` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL LOCALIZABLE, `FileSize` LONG NOT NULL, `Version` CHAR(72), `Language` CHAR(20), `Attributes` INTEGER, `Sequence` LONG NOT NULL PRIMARY KEY `File`)",
        L"CREATE TABLE `Registry` (`Registry` CHAR(72) NOT NULL, `Root` INTEGER NOT NULL, `Key` CHAR(255) NOT NULL LOCALIZABLE, `Name` CHAR(255) LOCALIZABLE, `Value` CHAR(0) LOCALIZABLE, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Registry`)",
        L"CREATE TABLE `Media` (`DiskId` INTEGER NOT NULL, `LastSequence` LONG, `DiskPrompt` CHAR(64) LOCALIZABLE, `Cabinet` CHAR(255), `VolumeLabel` CHAR(32), `Source` CHAR(72) PRIMARY KEY `DiskId`)",
        L"CREATE TABLE `CreateFolder` (`Directory_` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Directory_`, `Component_`)",
        L"CREATE TABLE `RemoveFolder` (`FileKey` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `DirProperty` CHAR(72) NOT NULL, `InstallMode` INTEGER NOT NULL PRIMARY KEY `FileKey`)",
        L"CREATE TABLE `Shortcut` (`Shortcut` CHAR(72) NOT NULL, `Directory_` CHAR(72) NOT NULL, `Name` CHAR(128) NOT NULL LOCALIZABLE, `Component_` CHAR(72) NOT NULL, `Target` CHAR(255) NOT NULL, `Arguments` CHAR(255), `Description` CHAR(255) LOCALIZABLE, `Hotkey` INTEGER, `Icon_` CHAR(72), `IconIndex` INTEGER, `ShowCmd` INTEGER, `WkDir` CHAR(72) PRIMARY KEY `Shortcut`)",
        L"CREATE TABLE `Binary` (`Name` CHAR(72) NOT NULL, `Data` OBJECT NOT NULL PRIMARY KEY `Name`)",
        L"CREATE TABLE `Icon` (`Name` CHAR(72) NOT NULL, `Data` OBJECT NOT NULL PRIMARY KEY `Name`)",
        L"CREATE TABLE `CustomAction` (`Action` CHAR(72) NOT NULL, `Type` INTEGER NOT NULL, `Source` CHAR(72), `Target` CHAR(0) PRIMARY KEY `Action`)",
        L"CREATE TABLE `InstallExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` INTEGER PRIMARY KEY `Action`)",
        L"CREATE TABLE `InstallUISequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` INTEGER PRIMARY KEY `Action`)",
        L"CREATE TABLE `Upgrade` (`UpgradeCode` CHAR(38) NOT NULL, `VersionMin` CHAR(20), `VersionMax` CHAR(20), `Language` CHAR(255), `Attributes` LONG NOT NULL, `Remove` CHAR(255), `ActionProperty` CHAR(72) NOT NULL PRIMARY KEY `UpgradeCode`, `VersionMin`, `VersionMax`, `Language`, `Attributes`)",
        L"CREATE TABLE `LaunchCondition` (`Condition` CHAR(255) NOT NULL, `Description` CHAR(255) NOT NULL LOCALIZABLE PRIMARY KEY `Condition`)",
        L"CREATE TABLE `ActionText` (`Action` CHAR(72) NOT NULL, `Description` CHAR(255) LOCALIZABLE, `Template` CHAR(255) LOCALIZABLE PRIMARY KEY `Action`)",
        L"CREATE TABLE `RegLocator` (`Signature_` CHAR(72) NOT NULL, `Root` INTEGER NOT NULL, `Key` CHAR(255) NOT NULL, `Name` CHAR(255), `Type` INTEGER PRIMARY KEY `Signature_`)",
        L"CREATE TABLE `AppSearch` (`Property` CHAR(72) NOT NULL, `Signature_` CHAR(72) NOT NULL PRIMARY KEY `Property`, `Signature_`)",
        L"CREATE TABLE `MsiEmbeddedUI` (`MsiEmbeddedUI` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL, `Attributes` INTEGER NOT NULL, `MessageFilter` LONG, `Data` OBJECT NOT NULL PRIMARY KEY `MsiEmbeddedUI`)",
        L"CREATE TABLE `MsisPage` (`Id` CHAR(72) NOT NULL, `Type` CHAR(32) NOT NULL, `Title` CHAR(255), `Subtitle` CHAR(255), `Step` CHAR(255), `Text` CHAR(0), `Phase` CHAR(32), `Sequence` INTEGER NOT NULL PRIMARY KEY `Id`)",
        L"CREATE TABLE `MsisMessage` (`Key` CHAR(72) NOT NULL, `Value` CHAR(0) NOT NULL PRIMARY KEY `Key`)",
        L"CREATE TABLE `MsisFinish` (`Id` CHAR(72) NOT NULL, `Description` CHAR(255) NOT NULL, `Filename` CHAR(255) NOT NULL, `Parameters` CHAR(255), `WorkingDir` CHAR(255), `DefaultOn` INTEGER NOT NULL, `Sequence` INTEGER NOT NULL PRIMARY KEY `Id`)",
        L"CREATE TABLE `MsisTask` (`Name` CHAR(72) NOT NULL, `Description` CHAR(255), `GroupName` CHAR(255), `Property` CHAR(72) NOT NULL, `DefaultOn` INTEGER NOT NULL, `Sequence` INTEGER NOT NULL PRIMARY KEY `Name`)",
    };
    for (const wchar_t* t : tables) exec(db, t);

    std::wstring name = setupValue(m, L"appname"), publisher = setupValue(m, L"apppublisher");
    std::wstring version = msiVersion(setupValue(m, L"appversion"));
    auto prop = [&](const std::wstring& key, const std::wstring& value) {
        insert(db, L"INSERT INTO `Property` (`Property`,`Value`) VALUES (?,?)", { key, value });
    };
    prop(L"ProductCode", b.productCode); prop(L"ProductName", name); prop(L"ProductVersion", version);
    prop(L"ProductLanguage", L"1033"); prop(L"Manufacturer", publisher.empty() ? L"Unknown" : publisher);
    prop(L"UpgradeCode", b.upgradeCode);
    prop(L"ARPINSTALLLOCATION", L"[INSTALLFOLDER]");
    prop(L"ARPNOMODIFY", L"1");
    prop(L"REINSTALLMODE", L"amus");
    if (b.mode == 1) prop(L"ALLUSERS", L"1");
    if (b.mode == 2) { prop(L"ALLUSERS", L"2"); prop(L"MSIINSTALLPERUSER", L"1"); prop(L"MsisDual", L"1"); }
    if (!yes(setupValue(m, L"uninstallable", L"yes"))) prop(L"ARPNOREMOVE", L"1");
    if (!yes(setupValue(m, L"createuninstallregkey", L"yes"))) prop(L"ARPSYSTEMCOMPONENT", L"1");
    if (!arpIcon.empty()) prop(L"ARPPRODUCTICON", arpIcon);
    prop(L"MsisAppVersion", setupValue(m, L"appversion"));
    prop(L"MsisBackdrop", lower(setupValue(m, L"backdrop", L"mica")));
    prop(L"MsisDefaultDir", defaultDirRaw);
    prop(L"MsisShowClose", yes(setupValue(m, L"showclosebutton", L"yes")) ? L"1" : L"0");
    if (yes(setupValue(m, L"disabledirpage", L"no"))) prop(L"MsisNoDirPage", L"1");
    if (!yes(setupValue(m, L"showsidebar", L"yes"))) prop(L"MsisSidebar", L"0");
    prop(L"MsisTaskStyle", lower(setupValue(m, L"taskstyle", L"checkbox")));
    prop(L"MsisTheme", lower(setupValue(m, L"theme", L"system")));
    prop(L"MsisBackdropTint", trim(setupValue(m, L"backdroptint", L"35")));
    if (silent) prop(L"MsisSilent", L"1");
    std::wstring secure = L"INSTALLFOLDER";
    for (const TaskInfo& t : tasks) { prop(t.prop, t.defOn ? L"1" : L"0"); secure += L";" + t.prop; }
    prop(L"SecureCustomProperties", secure);
    for (auto& dp : b.dirProps) prop(dp.first, dp.second);

    // ---- directories (parents before children)
    {
        std::set<std::wstring> written; std::vector<DirRow> pending = b.dirs;
        insert(db, L"INSERT INTO `Directory` (`Directory`,`Directory_Parent`,`DefaultDir`) VALUES (?,?,?)", { L"TARGETDIR", L"", L"SourceDir" });
        written.insert(L"TARGETDIR");
        while (!pending.empty())
        {
            size_t before = pending.size();
            for (auto it = pending.begin(); it != pending.end();)
            {
                if (written.count(it->parent)) {
                    insert(db, L"INSERT INTO `Directory` (`Directory`,`Directory_Parent`,`DefaultDir`) VALUES (?,?,?)", { it->id, it->parent, it->def });
                    written.insert(it->id); it = pending.erase(it);
                } else ++it;
            }
            if (pending.size() == before) throw MsisError("internal error: unresolved directory parent " + narrow(pending[0].parent));
        }
    }

    // ---- feature / components
    insert(db, L"INSERT INTO `Feature` (`Feature`,`Feature_Parent`,`Title`,`Description`,`Display`,`Level`,`Directory_`,`Attributes`) VALUES (?,?,?,?,?,?,?,?)",
           { L"MainFeature", L"", name.substr(0, 64), L"Application files", 0, 1, L"INSTALLFOLDER", 0 });
    for (const CompRow& c : b.comps)
    {
        insert(db, L"INSERT INTO `Component` (`Component`,`ComponentId`,`Directory_`,`Attributes`,`Condition`,`KeyPath`) VALUES (?,?,?,?,?,?)",
               { c.id, c.guid, c.dir, c.attrs, c.cond, c.key });
        insert(db, L"INSERT INTO `FeatureComponents` (`Feature_`,`Component_`) VALUES (?,?)", { L"MainFeature", c.id });
    }
    for (const FileRow& f : b.files)
        insert(db, L"INSERT INTO `File` (`File`,`Component_`,`FileName`,`FileSize`,`Version`,`Language`,`Attributes`,`Sequence`) VALUES (?,?,?,?,?,?,?,?)",
               { f.key, f.comp, f.name, (int)f.size, L"", L"", 16384, f.seq });
    for (const RegRow& r : b.regs)
        insert(db, L"INSERT INTO `Registry` (`Registry`,`Root`,`Key`,`Name`,`Value`,`Component_`) VALUES (?,?,?,?,?,?)",
               { r.id, r.root, r.key, r.name, r.value, r.comp });
    for (size_t i = 0; i < b.createFolders.size(); i++)
        insert(db, L"INSERT INTO `CreateFolder` (`Directory_`,`Component_`) VALUES (?,?)", { b.createFolders[i], b.createFolderComps[i] });
    for (auto& rf : b.removeFolders)
        insert(db, L"INSERT INTO `RemoveFolder` (`FileKey`,`Component_`,`DirProperty`,`InstallMode`) VALUES (?,?,?,?)", { rf[0], rf[1], rf[2], 2 });
    for (const ShortcutRow& s : b.shortcuts)
        insert(db, L"INSERT INTO `Shortcut` (`Shortcut`,`Directory_`,`Name`,`Component_`,`Target`,`Arguments`,`Description`,`Hotkey`,`Icon_`,`IconIndex`,`ShowCmd`,`WkDir`) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
               { s.id, s.dir, s.name, s.comp, s.target, s.args, L"", L"", s.icon, s.hasIcon ? SqlValue(s.iconIndex) : SqlValue(L""), L"", s.wkdir });

    // ---- media / cabinet
    insert(db, L"INSERT INTO `Media` (`DiskId`,`LastSequence`,`DiskPrompt`,`Cabinet`,`VolumeLabel`,`Source`) VALUES (?,?,?,?,?,?)",
           { 1, (int)b.files.size(), L"", b.files.empty() ? L"" : L"#files.cab", L"", L"" });
    if (!b.files.empty()) insertStream(db, L"_Streams", L"Name", L"files.cab", cabFile);

    // ---- binaries / icons / embedded UI
    insertStream(db, L"Binary", L"Name", L"MsisDll", uiDll);
    if (!licenseFile.empty()) insertStream(db, L"Binary", L"Name", L"MsisLicense", licenseFile);
    if (!appIcon.empty()) insertStream(db, L"Icon", L"Name", L"AppIcon.ico", appIcon);
    for (const IconRow& ic : b.icons) insertStream(db, L"Icon", L"Name", ic.name, ic.file);
    {
        MSIHANDLE view = 0;
        const wchar_t* sql = L"INSERT INTO `MsiEmbeddedUI` (`MsiEmbeddedUI`,`FileName`,`Attributes`,`MessageFilter`,`Data`) VALUES (?,?,?,?,?)";
        msiCheck(MsiDatabaseOpenViewW(db, sql, &view), sql);
        MSIHANDLE rec = MsiCreateRecord(5);
        MsiRecordSetStringW(rec, 1, L"MsisUI"); MsiRecordSetStringW(rec, 2, L"msisui.dll");
        MsiRecordSetInteger(rec, 3, 3);                       // 1 = UI handler DLL, 2 = also used for basic UI
        MsiRecordSetInteger(rec, 4, 0x02007FEF);              // all messages except INFO
        msiCheck(MsiRecordSetStreamW(rec, 5, uiDll.c_str()), sql);
        msiCheck(MsiViewExecute(view, rec), sql);
        MsiCloseHandle(rec); MsiViewClose(view); MsiCloseHandle(view);
    }
    {
        int seq = 0;
        for (const TaskInfo& t : tasks)
            insert(db, L"INSERT INTO `MsisTask` (`Name`,`Description`,`GroupName`,`Property`,`DefaultOn`,`Sequence`) VALUES (?,?,?,?,?,?)",
                   { t.name, t.desc, t.group, t.prop, t.defOn ? 1 : 0, ++seq });
    }

    {
        int seq = 0;
        for (const PageRow& p : b.pageRows)
        {
            insert(db, L"INSERT INTO `MsisPage` (`Id`,`Type`,`Title`,`Subtitle`,`Step`,`Text`,`Phase`,`Sequence`) VALUES (?,?,?,?,?,?,?,?)",
                   { p.id, p.type, p.title, p.subtitle, p.step, p.text, p.phase, ++seq });
            if (p.hasFile) insertStream(db, L"Binary", L"Name", L"MsisPage_" + p.id, p.file);
        }
        for (const auto& kv : m.messages)
            insert(db, L"INSERT INTO `MsisMessage` (`Key`,`Value`) VALUES (?,?)", { kv.first, kv.second.first });
        seq = 0;
        for (const FinishRow& f : b.finishRows)
            insert(db, L"INSERT INTO `MsisFinish` (`Id`,`Description`,`Filename`,`Parameters`,`WorkingDir`,`DefaultOn`,`Sequence`) VALUES (?,?,?,?,?,?,?)",
                   { f.id, f.desc, f.file, f.params, f.dir, f.defOn ? 1 : 0, ++seq });
    }

    // ---- upgrade / launch condition
    insert(db, L"INSERT INTO `Upgrade` (`UpgradeCode`,`VersionMin`,`VersionMax`,`Language`,`Attributes`,`Remove`,`ActionProperty`) VALUES (?,?,?,?,?,?,?)",
           { b.upgradeCode, L"0.0.0", version, L"", 768, L"", L"MSISOLDERFOUND" });
    insert(db, L"INSERT INTO `Upgrade` (`UpgradeCode`,`VersionMin`,`VersionMax`,`Language`,`Attributes`,`Remove`,`ActionProperty`) VALUES (?,?,?,?,?,?,?)",
           { b.upgradeCode, version, L"", L"", 2, L"", L"MSISNEWERFOUND" });
    insert(db, L"INSERT INTO `LaunchCondition` (`Condition`,`Description`) VALUES (?,?)",
           { L"Installed OR NOT MSISNEWERFOUND", L"A newer version of [ProductName] is already installed." });

    // ---- registry search for uninstall-time task selection
    bool needSearch = false;
    for (const Entry& e : m.uninstallRun) if (!trim(field(e, L"tasks")).empty()) needSearch = true;
    if (needSearch)
        for (const TaskInfo& t : tasks)
        {
            std::wstring sig = L"MsisLoc_" + t.prop;
            for (int hive = (b.mode == 2 ? 1 : b.regRoot()); hive <= (b.mode == 2 ? 2 : b.regRoot()); hive++)
            {
                std::wstring sg = sig + L"_" + std::to_wstring(hive);
                insert(db, L"INSERT INTO `RegLocator` (`Signature_`,`Root`,`Key`,`Name`,`Type`) VALUES (?,?,?,?,?)",
                       { sg, hive, b.regKeyRoot, L"Task_" + t.name, b.x64 ? 18 : 2 });
                insert(db, L"INSERT INTO `AppSearch` (`Property`,`Signature_`) VALUES (?,?)", { t.prop, sg });
            }
        }

    // ---- custom actions, action text, sequences
    for (const CaRow& c : b.cas)
        insert(db, L"INSERT INTO `CustomAction` (`Action`,`Type`,`Source`,`Target`) VALUES (?,?,?,?)", { c.name, c.type, c.source, c.target });
    for (auto& a : b.actionText)
        insert(db, L"INSERT INTO `ActionText` (`Action`,`Description`,`Template`) VALUES (?,?,?)", { a[0], a[1], a[2] });

    if (b.mode == 2)
    {
        std::wstring mc = kMachineCond, uc = std::wstring(L"NOT ") + kMachineCond;
        int n = 0;
        for (const std::wstring& id : b.autoUsed)
        {
            std::wstring userVal = id == L"MSISAUTOPF" ? L"[LocalAppDataFolder]Programs\\" : L"[AppDataFolder]";
            std::wstring machVal = id == L"MSISAUTOPF" ? std::wstring(b.x64 ? L"[ProgramFiles64Folder]" : L"[ProgramFilesFolder]") : L"[CommonAppDataFolder]";
            std::wstring a1 = L"MsisSet" + id + L"User", a2 = L"MsisSet" + id + L"Machine";
            insert(db, L"INSERT INTO `CustomAction` (`Action`,`Type`,`Source`,`Target`) VALUES (?,?,?,?)", { a1, 51, id, userVal });
            insert(db, L"INSERT INTO `CustomAction` (`Action`,`Type`,`Source`,`Target`) VALUES (?,?,?,?)", { a2, 51, id, machVal });
            b.execSeq.push_back({ a1, uc, 700 + n * 2 }); b.execSeq.push_back({ a2, mc, 701 + n * 2 });
            b.uiSeq.push_back({ a1, uc, 700 + n * 2 }); b.uiSeq.push_back({ a2, mc, 701 + n * 2 });
            n++;
        }
    }
    struct S { const wchar_t* action; int seq; const wchar_t* cond; };
    static const S exec_[] = {
        { L"FindRelatedProducts", 25, L"" }, { L"LaunchConditions", 100, L"" }, { L"CostInitialize", 800, L"" }, { L"FileCost", 900, L"" },
        { L"CostFinalize", 1000, L"" }, { L"MigrateFeatureStates", 1200, L"" }, { L"InstallValidate", 1400, L"" },
        { L"RemoveExistingProducts", 1410, L"" }, { L"InstallInitialize", 1500, L"" }, { L"ProcessComponents", 1600, L"" },
        { L"UnpublishFeatures", 1800, L"" }, { L"RemoveRegistryValues", 2600, L"" }, { L"RemoveShortcuts", 3200, L"" },
        { L"RemoveFiles", 3500, L"" }, { L"RemoveFolders", 3600, L"" }, { L"CreateFolders", 3700, L"" }, { L"InstallFiles", 4000, L"" },
        { L"CreateShortcuts", 4500, L"" }, { L"WriteRegistryValues", 5000, L"" }, { L"RegisterUser", 6000, L"" },
        { L"RegisterProduct", 6100, L"" }, { L"PublishFeatures", 6300, L"" }, { L"PublishProduct", 6400, L"" },
        { L"InstallFinalize", 6600, L"" },
    };
    auto seq = [&](const wchar_t* table, const std::wstring& action, const std::wstring& cond, int number) {
        std::wstring sql = std::wstring(L"INSERT INTO `") + table + L"` (`Action`,`Condition`,`Sequence`) VALUES (?,?,?)";
        insert(db, sql.c_str(), { action, cond, number });
    };
    for (const S& s : exec_) seq(L"InstallExecuteSequence", s.action, s.cond, s.seq);
    if (needSearch) seq(L"InstallExecuteSequence", L"AppSearch", L"REMOVE~=\"ALL\"", 50);
    for (const SeqRow2& s : b.execSeq) seq(L"InstallExecuteSequence", s.action, s.cond, s.seq);
    for (const SeqRow2& s : b.uiSeq) seq(L"InstallUISequence", s.action, s.cond, s.seq);
    seq(L"InstallUISequence", L"FindRelatedProducts", L"", 25);
    seq(L"InstallUISequence", L"LaunchConditions", L"", 100);
    seq(L"InstallUISequence", L"CostInitialize", L"", 800);
    seq(L"InstallUISequence", L"FileCost", L"", 900);
    seq(L"InstallUISequence", L"CostFinalize", L"", 1000);
    seq(L"InstallUISequence", L"ExecuteAction", L"", 1300);

    // ---- summary information
    MSIHANDLE summary = 0;
    msiCheck(MsiGetSummaryInformationW(db, nullptr, 20, &summary), L"MsiGetSummaryInformation");
    auto text = [&](UINT pid, const std::wstring& v) { msiCheck(MsiSummaryInfoSetPropertyW(summary, pid, VT_LPSTR, 0, nullptr, v.c_str()), L"MsiSummaryInfoSetProperty"); };
    auto num = [&](UINT pid, int v) { msiCheck(MsiSummaryInfoSetPropertyW(summary, pid, VT_I4, v, nullptr, nullptr), L"MsiSummaryInfoSetProperty"); };
    num(PID_CODEPAGE, 1252);
    text(PID_TITLE, L"Installation Database");
    text(PID_SUBJECT, name + L" " + setupValue(m, L"appversion"));
    text(PID_AUTHOR, publisher);
    text(PID_KEYWORDS, L"Installer, MSI");
    text(PID_COMMENTS, L"Generated by msisc");
    text(PID_TEMPLATE, std::wstring(b.x64 ? L"x64" : L"Intel") + L";1033");
    text(PID_REVNUMBER, newGuid());
    text(PID_APPNAME, L"msisc");
    num(PID_PAGECOUNT, 500);                       // minimum Windows Installer version 5.0
    num(PID_WORDCOUNT, 2 | (b.mode == 1 ? 0 : 8));     // compressed; 8 = no elevation needed (per-user)
    msiCheck(MsiSummaryInfoPersist(summary), L"MsiSummaryInfoPersist");
    MsiCloseHandle(summary);
    msiCheck(MsiDatabaseCommit(db), L"MsiDatabaseCommit");
    MsiCloseHandle(db);
}

// -------------------------------------------------------------------- verification
static bool tableHasRow(MSIHANDLE db, const wchar_t* sql)
{
    MSIHANDLE view = 0;
    if (MsiDatabaseOpenViewW(db, sql, &view) != ERROR_SUCCESS) return false;
    if (MsiViewExecute(view, 0) != ERROR_SUCCESS) { MsiCloseHandle(view); return false; }
    MSIHANDLE row = 0;
    UINT rc = MsiViewFetch(view, &row);
    if (rc == ERROR_SUCCESS) MsiCloseHandle(row);
    MsiViewClose(view); MsiCloseHandle(view);
    return rc == ERROR_SUCCESS;
}

static int verifyMsi(const fs::path& path)
{
    MSIHANDLE db = 0;
    msiCheck(MsiOpenDatabaseW(path.c_str(), MSIDBOPEN_READONLY, &db), L"MsiOpenDatabase");
    bool ok = true;
    auto need = [&](const wchar_t* sql, const char* what) {
        if (!tableHasRow(db, sql)) { std::cerr << "msisc: missing " << what << "\n"; ok = false; }
    };
    need(L"SELECT `Property` FROM `Property` WHERE `Property` = 'ProductCode'", "ProductCode property");
    need(L"SELECT `MsiEmbeddedUI` FROM `MsiEmbeddedUI` WHERE `MsiEmbeddedUI` = 'MsisUI'", "MsiEmbeddedUI row (wizard DLL)");
    need(L"SELECT `Name` FROM `Binary` WHERE `Name` = 'MsisDll'", "MsisDll binary (custom action DLL)");
    need(L"SELECT `Component` FROM `Component` WHERE `Component` = 'MsisMarker'", "MsisMarker component");
    need(L"SELECT `DiskId` FROM `Media` WHERE `DiskId` = 1", "Media row");
    bool hasFiles = tableHasRow(db, L"SELECT `File` FROM `File`");
    if (hasFiles) need(L"SELECT `Name` FROM `_Streams` WHERE `Name` = 'files.cab'", "embedded cabinet (_Streams/files.cab)");
    MsiCloseHandle(db);
    if (!ok) throw MsisError("MSI verification failed");
    std::cout << "msisc: MSI verification passed\n";
    return 0;
}

static void readEmbeddedUiToFile(MSIHANDLE db, const fs::path& path)
{
    MSIHANDLE view = 0;
    const wchar_t* sql = L"SELECT `Data` FROM `MsiEmbeddedUI` WHERE `MsiEmbeddedUI` = 'MsisUI'";
    msiCheck(MsiDatabaseOpenViewW(db, sql, &view), sql);
    msiCheck(MsiViewExecute(view, 0), sql);
    MSIHANDLE row = 0;
    if (MsiViewFetch(view, &row) != ERROR_SUCCESS) throw MsisError("MsiEmbeddedUI row not found");
    std::vector<unsigned char> data = readStream(row, 1);
    MsiCloseHandle(row); MsiViewClose(view); MsiCloseHandle(view);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write((const char*)data.data(), (std::streamsize)data.size());
}

static void verifySignedArtifacts(const fs::path& msi, bool allowEmbeddedCheck)
{
    std::cout << "msisc: verifying MSI signature...\n";
    LONG status = verifyAuthenticode(msi);
    if (status != 0) throw MsisError("MSI signature verification failed: WinVerifyTrust returned " + std::to_string(status));
    std::cout << "msisc: MSI signature verification passed\n";
    if (!allowEmbeddedCheck) return;

    MSIHANDLE db = 0;
    msiCheck(MsiOpenDatabaseW(msi.c_str(), MSIDBOPEN_READONLY, &db), L"MsiOpenDatabase");
    bool embeddedSigned = tableHasRow(db, L"SELECT `Value` FROM `Property` WHERE `Property`='MsisEmbeddedSigned' AND `Value`='1'");
    if (!embeddedSigned) { MsiCloseHandle(db); std::cout << "msisc: embedded UI signature check skipped (not signed)\n"; return; }
    fs::path tmp = fs::temp_directory_path() / (L"MsisVerify-" + stripBraces(newGuid()) + L".dll");
    try { readEmbeddedUiToFile(db, tmp); } catch (...) { MsiCloseHandle(db); throw; }
    MsiCloseHandle(db);
    std::cout << "msisc: verifying embedded UI DLL signature...\n";
    status = verifyAuthenticode(tmp);
    std::error_code ec; fs::remove(tmp, ec);
    if (status != 0) throw MsisError("embedded UI signature verification failed: WinVerifyTrust returned " + std::to_string(status));
    std::cout << "msisc: embedded UI signature verification passed\n";
}

// -------------------------------------------------------------------- build
static std::wstring optionValue(int argc, wchar_t** argv, const std::wstring& key, const std::wstring& fallback = L"")
{
    for (int i = 0; i < argc; i++)
    {
        std::wstring arg = argv[i];
        if (arg.rfind(L"--" + key + L"=", 0) == 0) return arg.substr(key.size() + 3);
        if (arg == L"--" + key && i + 1 < argc) return argv[i + 1];
    }
    return fallback;
}

static bool hasLongOption(int argc, wchar_t** argv, const std::wstring& key)
{
    for (int i = 0; i < argc; i++) if (argv[i] == L"--" + key) return true;
    return false;
}

static SignOptions parseSignOptions(int argc, wchar_t** argv)
{
    SignOptions options;
    options.pfx = optionValue(argc, argv, L"sign-pfx");
    options.thumbprint = optionValue(argc, argv, L"sign-thumbprint");
    options.passwordEnv = optionValue(argc, argv, L"sign-password-env");
    options.passwordStdin = hasLongOption(argc, argv, L"sign-password-stdin");
    options.timestampUrl = optionValue(argc, argv, L"sign-timestamp-url");
    options.timestampKind = lower(optionValue(argc, argv, L"sign-timestamp-kind", L"rfc3161"));
    options.hash = lower(optionValue(argc, argv, L"sign-hash", L"sha256"));
    options.noSignEmbeddedExe = hasLongOption(argc, argv, L"no-sign-embedded-exe") || hasLongOption(argc, argv, L"no-sign-embedded");
    options.noVerifySignature = hasLongOption(argc, argv, L"no-verify-signature");
    if (!options.pfx.empty() && !options.thumbprint.empty()) throw MsisError("--sign-pfx and --sign-thumbprint are mutually exclusive");
    bool signing = !options.pfx.empty() || !options.thumbprint.empty();
    if ((!options.passwordEnv.empty() || options.passwordStdin) && options.pfx.empty()) throw MsisError("password options are only valid with --sign-pfx");
    if (!options.timestampUrl.empty() && !signing) throw MsisError("--sign-timestamp-url requires --sign-pfx or --sign-thumbprint");
    if (options.timestampKind != L"rfc3161" && options.timestampKind != L"authenticode") throw MsisError("--sign-timestamp-kind must be rfc3161 or authenticode");
    if (options.hash != L"sha256") throw MsisError("only --sign-hash sha256 is supported");
    return options;
}

static std::wstring modulePath()
{
    wchar_t buffer[32768];
    DWORD length = GetModuleFileNameW(nullptr, buffer, 32768);
    return std::wstring(buffer, length);
}

static int doBuild(const fs::path& scriptPath, const std::wstring& outOverride, bool silent, const SignOptions& sign, const std::wstring& uiDllOption)
{
    CoInitialize(nullptr);
    fs::path script = fs::absolute(scriptPath);
    fs::path scriptDir = script.parent_path();
    Model model = parseScript(script);
    checkSetupKeys(model);
    validate(model);
    validateMessages(model);
    validateTasks(model);
    std::wstring upgradeCode = ensureUpgradeCode(script, model);
    std::wstring productCode = newGuid();
    bool admin = lower(setupValue(model, L"privilegesrequired", L"lowest")) == L"admin";
    bool dual = !admin && lower(setupValue(model, L"privilegesrequiredoverridesallowed")).find(L"dialog") != std::wstring::npos;
    std::wstring arch = lower(setupValue(model, L"architecture", L"x64"));
    if (arch != L"x64" && arch != L"x86") throw MsisError("Architecture must be 'x64' or 'x86', not '" + narrow(arch) + "'", model.setupLines.count(L"architecture") ? model.setupLines.at(L"architecture") : 0);
    bool x64 = arch == L"x64";
    std::wstring defaultDirRaw = setupValue(model, L"defaultdirname");

    fs::path uiDll = uiDllOption.empty() ? fs::path(modulePath()).parent_path() / (x64 ? L"msisui.dll" : L"msisui32.dll") : fs::path(uiDllOption);
    if (!fs::exists(uiDll))
        throw MsisError("wizard DLL not found: " + narrow(uiDll.wstring()) + " (build ui\\build.bat, or pass --ui-dll <path>)");

    std::vector<PayloadItem> payload = collectPayload(model, scriptDir);

    fs::path buildDir = fs::temp_directory_path() / L"MsisBuild" / stripBraces(productCode);
    if (fs::exists(buildDir)) fs::remove_all(buildDir);
    fs::create_directories(buildDir);

    Build b; b.m = &model; b.scriptDir = scriptDir; b.x64 = x64; b.admin = admin; b.mode = admin ? 1 : (dual ? 2 : 0);
    b.pageRows = resolvePages(model, scriptDir, dual, yes(setupValue(model, L"disabledirpage", L"no")));
    b.finishRows = collectFinish(model);
    b.upgradeCode = upgradeCode; b.productCode = productCode; b.appName = setupValue(model, L"appname");
    b.group = setupValue(model, L"defaultgroupname", b.appName);

    fs::path appIcon;
    std::wstring iconRaw = setupValue(model, L"appicon");
    if (!iconRaw.empty())
    {
        appIcon = scriptDir / iconRaw;
        if (!fs::exists(appIcon)) throw MsisError("AppIcon not found: " + narrow(appIcon.wstring()));
    }
    std::vector<TaskInfo> tasks; std::wstring arpIcon;
    assemble(b, payload, defaultDirRaw, tasks, appIcon, arpIcon);
    addRunActions(b, tasks, admin);

    bool signing = !sign.pfx.empty() || !sign.thumbprint.empty();
    bool signEmbedded = signing && !sign.noSignEmbeddedExe;
    std::unique_ptr<SigningCert> cert;
    if (signing)
    {
        std::wstring password = readSigningPassword(sign);
        cert = loadSigningCert(sign, password);
        std::fill(password.begin(), password.end(), L'\0');
    }
    fs::path dllCopy = buildDir / L"msisui.dll";
    copyFileForce(uiDll, dllCopy);
    if (signEmbedded) { std::cout << "msisc: signing wizard DLL...\n"; signFileWithCert(dllCopy, *cert, sign); }

    fs::path outputDir = outOverride.empty() ? (scriptDir / setupValue(model, L"outputdir", L".")) : fs::path(outOverride);
    fs::create_directories(outputDir);
    std::wstring baseName = setupValue(model, L"outputbasefilename");
    fs::path msiPath = outputDir / (baseName + L".msi");
    fs::path unsignedMsi = buildDir / (baseName + L".unsigned.msi");

    fs::path cabFile = buildDir / L"files.cab";
    if (!b.files.empty())
    {
        std::cout << "msisc: compressing " << b.files.size() << " file(s)...\n";
        buildCabinet(b.files, cabFile, setupValue(model, L"compression", L"lzma"));
    }
    fs::path licenseFile;
    std::wstring license = readLicenseText(scriptDir, model);
    if (!license.empty())
    {
        licenseFile = buildDir / L"license.txt";
        std::ofstream lo(licenseFile, std::ios::binary | std::ios::trunc);
        std::string u = utf8(license); lo.write(u.data(), (std::streamsize)u.size());
    }

    std::cout << "msisc: writing MSI...\n";
    writeMsi(unsignedMsi, b, tasks, defaultDirRaw, cabFile, dllCopy, licenseFile, appIcon, arpIcon, silent, signEmbedded,
             setupValue(model, L"compression", L"lzma"));
    {   // MsisEmbeddedSigned marker (used by --verify-signature)
        MSIHANDLE db = 0;
        msiCheck(MsiOpenDatabaseW(unsignedMsi.c_str(), MSIDBOPEN_TRANSACT, &db), L"MsiOpenDatabase");
        insert(db, L"INSERT INTO `Property` (`Property`,`Value`) VALUES (?,?)", { L"MsisEmbeddedSigned", signEmbedded ? L"1" : L"0" });
        msiCheck(MsiDatabaseCommit(db), L"MsiDatabaseCommit");
        MsiCloseHandle(db);
    }

    fs::path publishMsi = unsignedMsi;
    if (signing)
    {
        fs::path signedMsi = buildDir / (baseName + L".signed.msi");
        copyFileForce(unsignedMsi, signedMsi);
        std::cout << "msisc: signing MSI...\n";
        signFileWithCert(signedMsi, *cert, sign);
        if (!sign.noVerifySignature) verifySignedArtifacts(signedMsi, true);
        publishMsi = signedMsi;
    }
    publishFile(publishMsi, msiPath);
    std::error_code ec; fs::remove_all(buildDir, ec);
    std::cout << "msisc: created " << narrow(msiPath.wstring()) << "\n";
    return 0;
}

static void usage()
{
    std::cout << "msisc - MSIS compiler (native MSI + embedded wizard UI)\n"
              << "  msisc build <script.msis> [--out <dir>] [--silent] [--ui-dll <msisui.dll>]\n"
              << "      [--sign-pfx <file.pfx> | --sign-thumbprint <sha1>]\n"
              << "      [--sign-password-env <VAR> | --sign-password-stdin]\n"
              << "      [--sign-timestamp-url <url>] [--sign-timestamp-kind rfc3161|authenticode]\n"
              << "      [--sign-hash sha256] [--no-sign-embedded] [--no-verify-signature]\n"
              << "  msisc --verify <file.msi> [--check-signature] [--no-verify-embedded]\n"
              << "  msisc --verify-signature <file.msi> [--no-verify-embedded]\n"
              << "  msisc --version\n";
}

int wmain(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    try
    {
        if (argc < 2) { usage(); return 0; }
        std::wstring first = argv[1];
        if (first == L"--version") { std::cout << "msisc 0.2.0\n"; return 0; }
        if (first == L"build")
        {
            if (argc < 3) throw MsisError("usage: msisc build <script.msis> [--out <dir>] [--silent] [signing options]");
            return doBuild(argv[2], optionValue(argc, argv, L"out"), hasLongOption(argc, argv, L"silent"), parseSignOptions(argc, argv),
                           optionValue(argc, argv, L"ui-dll"));
        }
        if (first == L"--verify")
        {
            if (argc < 3) throw MsisError("usage: msisc --verify <file.msi> [--check-signature]");
            CoInitialize(nullptr);
            int rc = verifyMsi(argv[2]);
            if (hasLongOption(argc, argv, L"check-signature")) verifySignedArtifacts(argv[2], !hasLongOption(argc, argv, L"no-verify-embedded"));
            return rc;
        }
        if (first == L"--verify-signature")
        {
            if (argc < 3) throw MsisError("usage: msisc --verify-signature <file.msi> [--no-verify-embedded]");
            CoInitialize(nullptr);
            verifySignedArtifacts(argv[2], !hasLongOption(argc, argv, L"no-verify-embedded"));
            return 0;
        }
        usage();
        return 0;
    }
    catch (const MsisError& e) { printError(e); return e.line > 0 ? EXIT_SCRIPT : EXIT_MSI; }
    catch (const std::exception& e) { std::cerr << "msisc: error: " << e.what() << "\n"; return EXIT_MSI; }
}
