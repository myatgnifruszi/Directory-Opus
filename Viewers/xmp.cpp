#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <objbase.h>
#include <propidl.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <math.h>

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#include "viewer plugins.h"
}

#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

static HINSTANCE g_module;

struct Lock {
    CRITICAL_SECTION& cs;
    explicit Lock(CRITICAL_SECTION& s) : cs(s) { EnterCriticalSection(&cs); }
    ~Lock() { LeaveCriticalSection(&cs); }
};
struct GlobalMutex {
    CRITICAL_SECTION cs;
    GlobalMutex() { InitializeCriticalSection(&cs); }
};

static bool IsZip(const wchar_t* p) { return lstrcmpiW(PathFindExtensionW(p), L".zip") == 0; }

static HANDLE OpenShared(const wchar_t* path, DWORD flags)
{
    return CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, flags, nullptr);
}

template <class T>
static void Bind(HMODULE dll, T& fn, const char* name)
{
    fn = dll ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)))
             : nullptr;
}

// ================================================================ Metadata (exiftool.exe)
// XMP-EXIFTOOL-PATCH

struct ExifTag { std::string group, name, value; };
typedef std::vector<ExifTag> ExifTags;

static std::wstring CodecPath(const wchar_t* file)
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring path = module;
    path.erase(path.find_last_of(L"\\/") + 1);
    return path + L"codec\\" + file;
}

// One "exiftool -stay_open True -@ -" process. Callers serialize access.
class ExifToolBridge {
    HANDLE process = nullptr, job = nullptr;
    HANDLE in = nullptr, out = nullptr, err = nullptr; // parent ends
    bool answered = false;

    static void Close(HANDLE& h)
    {
        if (h) CloseHandle(h);
        h = nullptr;
    }

    bool Running() const
    {
        return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    }

    static bool Drain(HANDLE pipe, std::string& into)
    {
        DWORD ready = 0, got = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &ready, nullptr)) return false;
        if (!ready) return true;
        char chunk[4096];
        if (!ReadFile(pipe, chunk, std::min<DWORD>(ready, sizeof(chunk)), &got, nullptr))
            return false;
        into.append(chunk, got);
        return true;
    }

    bool Spawn(HANDLE childIn, HANDLE childOut, HANDLE childErr)
    {
        // ExifTool does not exit when stdin closes, so tie its lifetime to a job.
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                             &limits, sizeof(limits)))
            return false;

        // Only these three handles are inherited.
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<BYTE> buffer(bytes);
        const auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return false;
        HANDLE inherit[3] = { childIn, childOut, childErr };
        PROCESS_INFORMATION pi = {};
        BOOL created = FALSE;
        if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      inherit, sizeof(inherit), nullptr, nullptr)) {
            STARTUPINFOEXW si = {};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = childIn;
            si.StartupInfo.hStdOutput = childOut;
            si.StartupInfo.hStdError = childErr;
            si.lpAttributeList = list;
            const std::wstring exe = Path();
            std::wstring command = L"\"" + exe + L"\" -stay_open True -@ -";
            created = CreateProcessW(exe.c_str(), &command[0], nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                         EXTENDED_STARTUPINFO_PRESENT,
                                     nullptr, nullptr, &si.StartupInfo, &pi);
        }
        DeleteProcThreadAttributeList(list);
        if (!created) return false;
        process = pi.hProcess;
        const bool ok = AssignProcessToJobObject(job, process) &&
                        ResumeThread(pi.hThread) != (DWORD)-1;
        if (!ok) TerminateProcess(process, 1);
        CloseHandle(pi.hThread);
        return ok;
    }

public:
    ExifToolBridge() = default;
    ExifToolBridge(const ExifToolBridge&) = delete;
    ExifToolBridge& operator=(const ExifToolBridge&) = delete;
    ~ExifToolBridge() { Stop(); }

    static std::wstring Path() { return CodecPath(L"exiftool.exe"); }
    static bool Installed()
    {
        return GetFileAttributesW(Path().c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    bool Answered() const { return answered; }

    void Stop()
    {
        if (job) TerminateJobObject(job, 0);
        if (process) WaitForSingleObject(process, 2000);
        Close(in);
        Close(out);
        Close(err);
        Close(process);
        Close(job);
    }

    // Starts the process if it was never started or has exited.
    bool Ensure()
    {
        if (Running()) return true;
        Stop();
        answered = false;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        HANDLE childIn = nullptr, childOut = nullptr, childErr = nullptr;
        const bool ok =
            CreatePipe(&childIn, &in, &sa, 65536) &&
            CreatePipe(&out, &childOut, &sa, 65536) &&
            CreatePipe(&err, &childErr, &sa, 65536) &&
            SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0) &&
            SetHandleInformation(out, HANDLE_FLAG_INHERIT, 0) &&
            SetHandleInformation(err, HANDLE_FLAG_INHERIT, 0) &&
            Spawn(childIn, childOut, childErr);
        Close(childIn);
        Close(childOut);
        Close(childErr);
        if (!ok) Stop();
        return ok;
    }

    // Sends one command and collects stdout up to the {ready} line.
    bool Execute(const std::string& args, std::string& reply)
    {
        reply.clear();
        const std::string command = args + "-execute\n";
        DWORD put = 0;
        if (!WriteFile(in, command.data(), (DWORD)command.size(), &put, nullptr) ||
            put != command.size()) {
            Stop();
            return false;
        }
        std::string errors;
        size_t line = 0;
        const ULONGLONG deadline = GetTickCount64() + 15000;
        for (;;) {
            const size_t before = reply.size() + errors.size();
            const bool open = Drain(out, reply);
            Drain(err, errors); // a full stderr pipe would stall ExifTool
            for (size_t nl; (nl = reply.find('\n', line)) != std::string::npos;
                 line = nl + 1) {
                size_t n = nl - line;
                if (n && reply[nl - 1] == '\r') --n;
                if (reply.compare(line, n, "{ready}") != 0) continue;
                reply.erase(line);
                Drain(err, errors);
                if (!errors.empty()) OutputDebugStringA(errors.c_str());
                answered = true;
                return true;
            }
            if (!open || reply.size() > 16u * 1024 * 1024 || GetTickCount64() > deadline)
                break;
            if (reply.size() + errors.size() == before) {
                if (!Running()) break;
                Sleep(1);
            }
            if (errors.size() > 65536) errors.clear();
        }
        Stop();
        return false;
    }
};

static std::string XmpUnescape(const std::string& s) // reverses -ec
{
    const auto hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0'
             : c >= 'a' && c <= 'f' ? c - 'a' + 10
             : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            out += s[i];
            continue;
        }
        const char c = s[++i];
        if (c == 'n') out += '\n';
        else if (c == 'r') out += '\r';
        else if (c == 't') out += '\t';
        else if (c == 'x' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
            out += (char)(hex(s[i + 1]) * 16 + hex(s[i + 2]));
            i += 2;
        } else out += c;
    }
    return out;
}

// Lines look like "[XMP:XMP-dc]   Title        : value".
static ExifTags ParseReply(const std::string& reply)
{
    ExifTags tags;
    for (size_t p = 0; p < reply.size();) {
        size_t end = reply.find('\n', p);
        if (end == std::string::npos) end = reply.size();
        std::string line = reply.substr(p, end - p);
        p = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t close = line.find(']');
        if (line.empty() || line[0] != '[' || close == std::string::npos) continue;
        const size_t a = line.find_first_not_of(' ', close + 1);
        if (a == std::string::npos) continue;
        const size_t b = line.find_first_of(" :", a);
        if (b == std::string::npos) continue;
        size_t colon = line.find(':', b);
        if (colon == std::string::npos) continue;
        if (++colon < line.size() && line[colon] == ' ') ++colon;
        const ExifTag tag = { line.substr(1, close - 1), line.substr(a, b - a),
                              XmpUnescape(line.substr(colon)) };
        // Overlapping requests can print the same tag twice.
        const bool seen = std::any_of(tags.begin(), tags.end(), [&](const ExifTag& t) {
            return t.group == tag.group && t.name == tag.name && t.value == tag.value;
        });
        if (!seen) tags.push_back(tag);
    }
    return tags;
}

// ---- Field selection

struct XmpField { std::wstring label, value; };
typedef std::shared_ptr<const std::vector<XmpField>> XmpList;

static std::wstring XmpWide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static void XmpReplace(std::string& s, const char* from, const char* to)
{
    const size_t a = strlen(from), b = strlen(to);
    for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + b))
        s.replace(p, a, to);
}

static std::string XmpClean(std::string v)
{
    XmpReplace(v, "<br>", "\n");
    XmpReplace(v, "\r\n", "\n");
    XmpReplace(v, "\r", "\n");
    const size_t a = v.find_first_not_of(" \t\n");
    if (a == std::string::npos) return std::string();
    v = v.substr(a, v.find_last_not_of(" \t\n") - a + 1);
    // "YYYY:MM:DD " -> "YYYY-MM-DDT"
    bool date = v.size() > 10 && v[4] == ':' && v[7] == ':' && v[10] == ' ';
    for (int i : { 0, 1, 2, 3, 5, 6, 8, 9 }) date = date && v[i] >= '0' && v[i] <= '9';
    if (date) {
        v[4] = v[7] = '-';
        v[10] = 'T';
    }
    return v;
}

// One line of the .txt file: "[Group:]TagName [= Label]".
struct XmpRequest {
    std::string group;       // empty: any group
    std::string name, label; // label: optional override
    bool valid = false, wild = false;
};

static std::string XmpTrim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return std::string();
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

static std::vector<std::string> XmpSplit(const std::string& s, char by)
{
    std::vector<std::string> parts;
    for (size_t p = 0;;) {
        const size_t end = s.find(by, p);
        parts.push_back(s.substr(p, end - p));
        if (end == std::string::npos) return parts;
        p = end + 1;
    }
}

// Rejects anything that could turn a tag argument into a write or an option.
static bool XmpSafe(const std::string& s, const char* extra)
{
    for (const char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || strchr(extra, c)))
            return false;
    return true;
}

static XmpRequest XmpParseRequest(const std::string& line)
{
    XmpRequest r;
    const size_t eq = line.find('=');
    const std::string key = XmpTrim(line.substr(0, eq));
    if (eq != std::string::npos) r.label = XmpTrim(line.substr(eq + 1));
    const size_t colon = key.rfind(':');
    if (colon != std::string::npos) r.group = key.substr(0, colon);
    r.name = key.substr(colon == std::string::npos ? 0 : colon + 1);
    r.valid = !r.name.empty() && key[0] != '-' &&
              XmpSafe(r.group, ":*") && XmpSafe(r.name, "*?#");
    r.wild = r.valid && (r.name.find_first_of("*?") != std::string::npos ||
                         lstrcmpiA(r.name.c_str(), "All") == 0);
    return r;
}

static std::string XmpArguments(const std::vector<XmpRequest>& requests, bool showMissing)
{
    std::string args = "-charset\nfilename=utf8\n-charset\nutf8\n"
                       "-G0:1\n-s\n-a\n-ec\n-sep\n, \n";
    // A group prefix on every tag means none can be read as an option.
    for (const XmpRequest& r : requests)
        if (r.valid)
            args += "-" + (r.group.empty() ? std::string("All") : r.group) + ":" +
                    r.name + "\n";
    if (showMissing) args += "-XMP:All\n"; // tells whether the file has any XMP
    return args;
}

static bool XmpMatches(const XmpRequest& r, const ExifTag& tag)
{
    const std::vector<std::string> have = XmpSplit(tag.group, ':');
    for (std::string want : XmpSplit(r.group, ':')) {
        want.erase(0, want.find_first_not_of("0123456789")); // "1IPTC" -> "IPTC"
        if (want.empty() || want == "*" || lstrcmpiA(want.c_str(), "All") == 0) continue;
        if (std::none_of(have.begin(), have.end(), [&](const std::string& h) {
                return lstrcmpiA(h.c_str(), want.c_str()) == 0;
            }))
            return false;
    }
    const std::string bare = r.name.substr(0, r.name.find('#'));
    return lstrcmpiA(bare.c_str(), "All") == 0 ||
           PathMatchSpecA(tag.name.c_str(), bare.c_str());
}

// "GPSLatitude" -> "GPS Latitude", "creatorAddress" -> "Creator Address"
static std::wstring XmpTitle(const std::string& s)
{
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i], prev = i ? s[i - 1] : '\0';
        const char next = i + 1 < s.size() ? s[i + 1] : '\0';
        const char after = i + 2 < s.size() ? s[i + 2] : '\0';
        const bool plural = next == 's' && !lower(after); // "URLs", "IDs"
        if ((upper(c) && (lower(prev) || (digit(prev) && lower(next)))) ||
            (upper(c) && upper(prev) && lower(next) && !plural) ||
            (digit(c) && lower(prev)))
            out += ' ';
        out += c == '_' ? ' ' : c;
    }
    std::wstring w = XmpWide(out);
    if (!w.empty()) CharUpperBuffW(&w[0], 1);
    return w;
}

static XmpList XmpSelect(const ExifTags& raw, const std::vector<XmpRequest>& requests,
                         bool showMissing)
{
    std::vector<std::vector<size_t>> hits(requests.size());
    std::vector<char> used(raw.size(), 0);
    const auto score = [&](size_t i) { // filled first, then XMP
        return (XmpClean(raw[i].value).empty() ? 0 : 2) +
               (raw[i].group.compare(0, 3, "XMP") == 0 ? 1 : 0);
    };
    for (int pass = 0; pass < 2; ++pass) { // named tags claim before wildcards
        for (size_t w = 0; w < requests.size(); ++w) {
            const XmpRequest& r = requests[w];
            if (!r.valid || r.wild != (pass == 1)) continue;
            size_t best = raw.size();
            for (size_t i = 0; i < raw.size(); ++i) {
                if (used[i] || !XmpMatches(r, raw[i])) continue;
                if (r.wild) {
                    hits[w].push_back(i);
                    used[i] = 1;
                } else if (best == raw.size() || score(i) > score(best)) {
                    best = i;
                }
            }
            if (best != raw.size()) {
                hits[w].push_back(best);
                used[best] = 1;
            }
        }
    }
    auto fields = std::make_shared<std::vector<XmpField>>();
    for (size_t w = 0; w < requests.size(); ++w) {
        const XmpRequest& r = requests[w];
        for (size_t i : hits[w])
            fields->push_back({ !r.wild && !r.label.empty() ? XmpWide(r.label)
                                                            : XmpTitle(raw[i].name),
                                XmpWide(XmpClean(raw[i].value)) });
        if (!showMissing || raw.empty() || r.wild || !hits[w].empty()) continue;
        bool covered = false; // already shown by an overlapping line
        for (size_t i = 0; r.valid && i < raw.size() && !covered; ++i)
            covered = used[i] && XmpMatches(r, raw[i]);
        if (!covered)
            fields->push_back({ r.label.empty() ? XmpTitle(r.name) : XmpWide(r.label),
                                std::wstring() });
    }
    return fields;
}

// ---- Configuration and cache

// XMP-LAYOUT-PATCH
// XMP-V2-PATCH
struct XmpLayout { // 96-DPI units, fractional so physical pixels round-trip exactly
    bool hasPos, hasSize, hasDivider;
    double x, y; // relative to the top-left of the target area
    double w, h, divider; // h is the maximum height budget
};
struct XmpGeometry { int x, y, w, h, divider; }; // physical pixels, screen x/y
enum { kZoneNone, kZoneLeft, kZoneRight, kZoneDivider, kZoneValue };
static const int kMinWidth = 120, kMinColumn = 24; // 96-DPI units
static const int kEdgeGrip = 6;

static int XmpPx(double units, UINT dpi) { return (int)lround(units * dpi / 96.0); }

// Locale-independent "a" or "a,b" with optional decimals.
static bool XmpParseUnits(const char* p, double* out, int count)
{
    const auto skip = [&p] { while (*p == ' ' || *p == '\t') ++p; };
    for (int i = 0; i < count; ++i) {
        skip();
        if (i) {
            if (*p++ != ',') return false;
            skip();
        }
        const bool minus = *p == '-';
        if (*p == '-' || *p == '+') ++p;
        double v = 0, place = 1;
        bool digits = false;
        for (; *p >= '0' && *p <= '9'; ++p, digits = true) v = v * 10 + (*p - '0');
        if (*p == '.')
            for (++p; *p >= '0' && *p <= '9'; ++p, digits = true)
                v += (*p - '0') * (place /= 10);
        if (!digits || v > 1000000) return false;
        out[i] = minus ? -v : v;
    }
    skip();
    return *p == '\0';
}

static std::string XmpFormatUnits(double v)
{
    const long n = lround(v * 100), a = n < 0 ? -n : n;
    char s[32];
    if (a % 100)
        snprintf(s, sizeof(s), "%s%ld.%02ld", n < 0 ? "-" : "", a / 100, a % 100);
    else
        snprintf(s, sizeof(s), "%s%ld", n < 0 ? "-" : "", a / 100);
    return s;
}

struct XmpLayoutStore {
    GlobalMutex mutex;
    XmpLayout layout = {};
    std::wstring file; // the .txt chosen by XmpReload
};
static XmpLayoutStore& GetLayoutStore()
{
    static XmpLayoutStore s;
    return s;
}
static XmpLayout CurrentLayout()
{
    XmpLayoutStore& s = GetLayoutStore();
    Lock lock(s.mutex.cs);
    return s.layout;
}

static bool XmpReadText(const wchar_t* path, std::string& text)
{
    const HANDLE f = OpenShared(path, FILE_ATTRIBUTE_NORMAL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER n = {};
    DWORD got = 0;
    bool ok = GetFileSizeEx(f, &n) && n.QuadPart >= 0 && n.QuadPart <= 1024 * 1024;
    if (ok) {
        text.assign((size_t)n.QuadPart, '\0');
        if (!text.empty())
            ok = ReadFile(f, &text[0], (DWORD)text.size(), &got, nullptr) &&
                 got == text.size();
    }
    CloseHandle(f);
    return ok;
}

static bool XmpWriteHandle(HANDLE f, const std::string& text)
{
    DWORD put = 0;
    return WriteFile(f, text.data(), (DWORD)text.size(), &put, nullptr) &&
           put == text.size();
}

static bool XmpWriteText(const std::wstring& path, const std::string& text)
{
    // Preferred: write a temporary file, then swap it in.
    const std::wstring temp = path + L".tmp";
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const bool written = XmpWriteHandle(f, text);
        CloseHandle(f);
        if (written && ReplaceFileW(path.c_str(), temp.c_str(), nullptr,
                                    REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
            return true;
        DeleteFileW(temp.c_str());
    }
    // Fallback: overwrite in place (needs write access to the file only).
    f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = XmpWriteHandle(f, text) && SetEndOfFile(f);
    CloseHandle(f);
    return ok;
}

// Rewrites only the @Pos, @Size and @Divider lines; all other bytes are kept.
static void SaveXmpLayout(const XmpLayout& layout)
{
    XmpLayoutStore& s = GetLayoutStore();
    Lock lock(s.mutex.cs);
    s.layout = layout; // kept for this session even if the file is read-only
    if (s.file.empty()) return;

    std::string text;
    if (!XmpReadText(s.file.c_str(), text)) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) return; // never clobber
        text.clear(); // new file: only @Pos, @Size, @Divider
    }
    if (text.compare(0, 2, "\xFF\xFE") == 0 || text.compare(0, 2, "\xFE\xFF") == 0)
        return; // UTF-16 is not supported

    static const char* const keys[3] = { "@Pos=", "@Size=", "@Divider=" };
    const std::string values[3] = {
        "@Pos=" + XmpFormatUnits(layout.x) + "," + XmpFormatUnits(layout.y),
        "@Size=" + XmpFormatUnits(layout.w) + "," + XmpFormatUnits(layout.h),
        "@Divider=" + XmpFormatUnits(layout.divider)
    };

    const char* eol = text.find("\r\n") != std::string::npos ||
                      text.find('\n') == std::string::npos ? "\r\n" : "\n";
    const size_t bom = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    std::string out = text.substr(0, bom);
    bool done[3] = {};
    for (size_t p = bom; p < text.size();) {
        const size_t nl = text.find('\n', p);
        const size_t next = nl == std::string::npos ? text.size() : nl + 1;
        size_t stop = nl == std::string::npos ? text.size() : nl;
        if (stop > p && text[stop - 1] == '\r') --stop;
        const std::string line = text.substr(p, stop - p);
        const size_t a = line.find_first_not_of(" \t");
        int which = -1;
        for (int k = 0; k < 3 && a != std::string::npos; ++k)
            if (StrCmpNIA(line.c_str() + a, keys[k], (int)strlen(keys[k])) == 0)
                which = k;
        if (which < 0) {
            out.append(text, p, next - p);
        } else if (!done[which]) { // later duplicates are dropped
            out += values[which];
            out.append(text, stop, next - stop);
            done[which] = true;
        }
        p = next;
    }
    for (int k = 0; k < 3; ++k) {
        if (done[k]) continue;
        if (out.size() > bom && out.back() != '\n') out += eol;
        out += values[k];
        out += eol;
    }
    if (out != text && !XmpWriteText(s.file, out))
        OutputDebugStringW(L"[xmp] could not save the layout\n");
}

struct XmpStore {
    GlobalMutex mutex;
    std::vector<std::string> wanted;
    bool showMissing = false;     // "@ShowMissing" in xmp.txt
    unsigned long long stamp = 0; // of the file named by XmpLayoutStore::file
    std::unordered_map<std::wstring, XmpList> cache;
};

static unsigned long long XmpStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    const unsigned long long time =
        ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) |
        a.ftLastWriteTime.dwLowDateTime;
    const unsigned long long size =
        ((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    return time ^ (size * 0x9E3779B97F4A7C15ULL);
}

static void XmpReload(XmpStore& store)
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring folder = module;
    const size_t cut = folder.find_last_of(L"\\/") + 1;
    std::wstring name = folder.substr(cut); // e.g. metadata.dll -> metadata.txt
    folder.erase(cut);
    name = name.substr(0, name.rfind(L'.')) + L".txt";

    std::wstring file = folder + name;
    unsigned long long stamp = XmpStamp(file);
    if (!stamp) {
        const std::wstring codec = folder + L"codec\\" + name;
        const unsigned long long other = XmpStamp(codec);
        if (other) {
            file = codec;
            stamp = other;
        }
    }
    XmpLayoutStore& shared = GetLayoutStore();
    Lock layoutLock(shared.mutex.cs); // no save can slip in while reading
    if (file == shared.file && stamp == store.stamp) return;

    std::string text; // stays empty if missing or unreadable
    if (stamp && !XmpReadText(file.c_str(), text)) text.clear();
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    XmpLayout layout = {};

    store.wanted.clear();
    store.showMissing = false;
    for (size_t p = 0; p < text.size();) {
        size_t end = text.find('\n', p);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(p, end - p);
        p = end + 1;
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos || line[a] == '#' || line[a] == ';') continue;
        line = line.substr(a, line.find_last_not_of(" \t\r") - a + 1);
        if (line[0] == '@') { // directives are never tag names
            double v[2] = {};
            if (lstrcmpiA(line.c_str(), "@ShowMissing") == 0) {
                store.showMissing = true;
            } else if (StrCmpNIA(line.c_str(), "@Pos=", 5) == 0) {
                if (XmpParseUnits(line.c_str() + 5, v, 2)) {
                    layout.x = v[0];
                    layout.y = v[1];
                    layout.hasPos = true;
                }
            } else if (StrCmpNIA(line.c_str(), "@Size=", 6) == 0) {
                if (XmpParseUnits(line.c_str() + 6, v, 2) && v[0] > 0 && v[1] > 0) {
                    layout.w = v[0];
                    layout.h = v[1];
                    layout.hasSize = true;
                }
            } else if (StrCmpNIA(line.c_str(), "@Divider=", 9) == 0) {
                if (XmpParseUnits(line.c_str() + 9, v, 1) && v[0] > 0) {
                    layout.divider = v[0];
                    layout.hasDivider = true;
                }
            }
            continue;
        }

        store.wanted.push_back(line);
    }
    shared.layout = layout;
    shared.file = file;
    store.stamp = stamp;
    store.cache.clear();
}

// ================================================================ ZIP entries (7z.dll)

static const GUID kIidUnknown = { 0, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
#define SEVENZIP_IID(name, group, id) \
    static const GUID name = { 0x23170f69, 0x40c1, 0x278a, { 0, 0, 0, group, 0, id, 0, 0 } }

SEVENZIP_IID(IID_SeqInStream, 3, 0x01);
SEVENZIP_IID(IID_SeqOutStream, 3, 0x02);
SEVENZIP_IID(IID_InStream_, 3, 0x03);
SEVENZIP_IID(IID_Progress_, 0, 0x05);
SEVENZIP_IID(IID_InArchive_, 6, 0x60);
SEVENZIP_IID(IID_ExtractCallback_, 6, 0x20);

// Method order is the 7-Zip ABI.
struct ISeqInStream : IUnknown {
    STDMETHOD(Read)(void* data, UINT32 size, UINT32* processed) = 0;
};
struct IInStream_ : ISeqInStream {
    STDMETHOD(Seek)(INT64 offset, UINT32 origin, UINT64* position) = 0;
};
struct ISeqOutStream : IUnknown {
    STDMETHOD(Write)(const void* data, UINT32 size, UINT32* processed) = 0;
};
struct IProgress_ : IUnknown {
    STDMETHOD(SetTotal)(UINT64 total) = 0;
    STDMETHOD(SetCompleted)(const UINT64* done) = 0;
};
struct IExtractCallback_ : IProgress_ {
    STDMETHOD(GetStream)(UINT32 index, ISeqOutStream** out, INT32 mode) = 0;
    STDMETHOD(PrepareOperation)(INT32 mode) = 0;
    STDMETHOD(SetOperationResult)(INT32 result) = 0;
};
struct IInArchive_ : IUnknown {
    STDMETHOD(Open)(IInStream_* stream, const UINT64* maxCheck, IUnknown* callback) = 0;
    STDMETHOD(Close)() = 0;
    STDMETHOD(GetNumberOfItems)(UINT32* count) = 0;
    STDMETHOD(GetProperty)(UINT32 index, PROPID id, PROPVARIANT* value) = 0;
    STDMETHOD(Extract)(const UINT32* indices, UINT32 count, INT32 test,
                       IExtractCallback_* callback) = 0;
};

template <class I>
struct ComObject : I {
    LONG refs = 1;
    virtual ~ComObject() {}
    virtual bool Supports(REFIID iid) = 0;
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == kIidUnknown || Supports(iid)) {
            *out = static_cast<I*>(this);
            this->AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
};

struct FileStream : ComObject<IInStream_> {
    HANDLE file;
    explicit FileStream(HANDLE f) : file(f) {}
    ~FileStream() override { CloseHandle(file); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_InStream_ || iid == IID_SeqInStream;
    }
    STDMETHODIMP Read(void* data, UINT32 size, UINT32* processed) override
    {
        DWORD got = 0;
        const BOOL ok = ReadFile(file, data, size, &got, nullptr);
        if (processed) *processed = got;
        return ok ? S_OK : E_FAIL;
    }
    STDMETHODIMP Seek(INT64 offset, UINT32 origin, UINT64* position) override
    {
        LARGE_INTEGER to, at = {};
        to.QuadPart = offset;
        if (origin > 2 || !SetFilePointerEx(file, to, &at, origin)) return E_FAIL;
        if (position) *position = (UINT64)at.QuadPart;
        return S_OK;
    }
};

struct MemoryStream : ComObject<ISeqOutStream> {
    std::vector<BYTE> data;
    size_t limit = 0;
    bool Supports(REFIID iid) override { return iid == IID_SeqOutStream; }
    STDMETHODIMP Write(const void* src, UINT32 size, UINT32* processed) override
    {
        const size_t take = std::min<size_t>(size, limit - data.size());
        const BYTE* p = static_cast<const BYTE*>(src);
        try { data.insert(data.end(), p, p + take); }
        catch (...) { return E_OUTOFMEMORY; }
        if (processed) *processed = (UINT32)take;
        return take == size ? S_OK : E_ABORT; // stop once the limit is reached
    }
};

struct EntryExtractor : ComObject<IExtractCallback_> {
    UINT32 target;
    MemoryStream* out;
    EntryExtractor(UINT32 index, size_t limit) : target(index), out(new MemoryStream)
    {
        out->limit = limit;
    }
    ~EntryExtractor() override { out->Release(); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override { return S_OK; }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32) override { return S_OK; }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (mode == 0 && index == target) {
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
};

typedef HRESULT(WINAPI* CreateObjectFn)(const GUID*, const GUID*, void**);

static CreateObjectFn GetSevenZip()
{
    static const CreateObjectFn create = [] {
        wchar_t module[32768] = {};
        GetModuleFileNameW(g_module, module, 32768);
        std::wstring path = module;
        path.erase(path.find_last_of(L"\\/") + 1);
        path += L"codec\\7z.dll";
        CreateObjectFn fn;
        Bind(LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH),
             fn, "CreateObject");
        return fn;
    }();
    return create;
}

struct ZipPage { UINT32 index; std::wstring name; };

struct ZipArchive {
    IInArchive_* handler = nullptr;
    bool open = false;

    explicit ZipArchive(const wchar_t* path)
    {
        const CreateObjectFn create = GetSevenZip();
        const GUID zip = { 0x23170f69, 0x40c1, 0x278a,
                           { 0x10, 0, 0, 0x01, 0x10, 0x01, 0, 0 } };
        if (!create ||
            create(&zip, &IID_InArchive_, reinterpret_cast<void**>(&handler)) != S_OK)
            return;
        const HANDLE file = OpenShared(path, FILE_ATTRIBUTE_NORMAL);
        if (file == INVALID_HANDLE_VALUE) return;
        FileStream* stream = new FileStream(file);
        const UINT64 maxCheck = 1 << 23;
        open = handler->Open(stream, &maxCheck, nullptr) == S_OK;
        stream->Release();
    }
    ~ZipArchive()
    {
        if (handler) {
            handler->Close();
            handler->Release();
        }
    }
    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    // Every file outside __MACOSX, in natural order; viewer.cpp must count the same way.
    std::vector<ZipPage> Pages() const
    {
        typedef void (WINAPI* FreeFn)(BSTR);
        static const FreeFn release = [] {
            FreeFn fn;
            Bind(LoadLibraryExW(L"oleaut32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
                 fn, "SysFreeString");
            return fn;
        }();
        std::vector<ZipPage> pages;
        UINT32 count = 0;
        if (!open || handler->GetNumberOfItems(&count) != S_OK) return pages;
        for (UINT32 i = 0; i < count; ++i) {
            PROPVARIANT name = {}, isDir = {};
            handler->GetProperty(i, 3 /* path */, &name);
            handler->GetProperty(i, 6 /* folder */, &isDir);
            const bool folder = isDir.vt == VT_BOOL && isDir.boolVal != VARIANT_FALSE;
            if (name.vt == VT_BSTR && name.bstrVal) {
                if (!folder && !wcsstr(name.bstrVal, L"__MACOSX"))
                    pages.push_back({ i, name.bstrVal });
                if (release) release(name.bstrVal);
            }
        }
        std::sort(pages.begin(), pages.end(), [](const ZipPage& a, const ZipPage& b) {
            return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });
        return pages;
    }

    // The start of one entry (all of it, unless it is very large).
    std::vector<BYTE> Read(const ZipPage& page) const
    {
        const size_t limit = 64u * 1024u * 1024u;
        EntryExtractor* callback = new EntryExtractor(page.index, limit);
        handler->Extract(&page.index, 1, 0, callback); // "aborted" at the limit is fine
        std::vector<BYTE> data = std::move(callback->out->data);
        callback->Release();
        return data;
    }
};

// viewer.dll's current ZIP page, read from its window data; -1 if unavailable.
// 104 is the offset of Viewer::page in viewer.cpp (MinGW x64).
static long long XmpShownEntry(HWND viewer)
{
    const BYTE* data =
        reinterpret_cast<const BYTE*>(GetWindowLongPtrW(viewer, GWLP_USERDATA));
    struct Head { void* session; BYTE other[96]; size_t page; } head = {};
    static_assert(sizeof(Head) == 112, "Viewer layout");
    SIZE_T got = 0;
    if (!data || !ReadProcessMemory(GetCurrentProcess(), data, &head, sizeof(head), &got) ||
        got != sizeof(head) || !head.session || head.page > 0x7FFFFFFF)
        return -1;
    return (long long)head.page;
}

// ================================================================ Lookup

static XmpList XmpNotice(const wchar_t* text)
{
    return std::make_shared<std::vector<XmpField>>(
        std::vector<XmpField>{ { L"XMP", text } });
}

static std::string XmpUtf8(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                      nullptr, 0, nullptr, nullptr);
    std::string s((size_t)std::max(0, n), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n,
                            nullptr, nullptr);
    return s;
}

// A ZIP entry written to %TEMP%, deleted when this goes out of scope.
struct XmpTempFile {
    std::wstring path; // empty on failure

    XmpTempFile(const std::vector<BYTE>& data, const std::wstring& entry)
    {
        wchar_t folder[MAX_PATH + 1] = {};
        const DWORD n = GetTempPathW(MAX_PATH + 1, folder);
        if (!n || n > MAX_PATH) return;
        std::wstring ext = PathFindExtensionW(entry.c_str());
        if (ext.size() > 16 || ext.find_first_not_of(
                L".abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") !=
                std::wstring::npos)
            ext.clear();
        static LONG serial = 0;
        const std::wstring name = folder + std::wstring(L"xmp_") +
            std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(GetTickCount64()) + L"_" +
            std::to_wstring(InterlockedIncrement(&serial)) + ext;
        const HANDLE f = CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                     FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        DWORD put = 0;
        const bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) &&
                        put == data.size();
        CloseHandle(f);
        if (ok) path = name;
        else DeleteFileW(name.c_str());
    }
    ~XmpTempFile() { if (!path.empty()) DeleteFileW(path.c_str()); }
    XmpTempFile(const XmpTempFile&) = delete;
    XmpTempFile& operator=(const XmpTempFile&) = delete;
};

// XMP-INSTANT-PATCH
// Used by the worker thread only. Never destroyed; the job object kills the child.
static ExifToolBridge& SharedExifTool()
{
    static ExifToolBridge* tool = new ExifToolBridge;
    return *tool;
}
static volatile LONG g_xmpQueued = 0; // unstarted requests; cancels prefetch

// 'entry' is the ZIP page on screen; ignored for other files.
static XmpList LookupXmp(const std::wstring& path, long long entry, bool prefetch)
{
    static XmpStore& store = *new XmpStore;
    static std::wstring& listed = *new std::wstring; // the ZIP that 'pages' belongs to
    static std::vector<ZipPage>& pages = *new std::vector<ZipPage>;
    ExifToolBridge& tool = SharedExifTool();
    Lock lock(store.mutex.cs);
    XmpReload(store);
    const bool zip = IsZip(path.c_str());
    if (store.wanted.empty() || (zip && entry < 0)) return nullptr;
    if (!ExifToolBridge::Installed())
        return XmpNotice(L"codec\\exiftool.exe did not load");
    if (zip && !GetSevenZip()) return XmpNotice(L"codec\\7z.dll did not load");

    const std::wstring file = path + L"|" + std::to_wstring(XmpStamp(path));
    const std::wstring id = file + L"|" + std::to_wstring(zip ? entry : 0);
    const auto found = store.cache.find(id);
    if (found != store.cache.end()) return found->second;

    std::wstring target = path;
    std::unique_ptr<XmpTempFile> temp;
    if (zip) {
        const ZipArchive archive(path.c_str());
        if (!archive.open) return nullptr;
        if (file != listed) {
            pages = archive.Pages();
            listed = file;
        }
        if ((size_t)entry >= pages.size()) return nullptr;
        const std::vector<BYTE> data = archive.Read(pages[(size_t)entry]);
        if (data.empty()) return nullptr;
        temp.reset(new XmpTempFile(data, pages[(size_t)entry].name));
        if (temp->path.empty()) return XmpNotice(L"could not write to %TEMP%");
        target = temp->path;
    }

    std::vector<XmpRequest> requests;
    for (const std::string& line : store.wanted)
        requests.push_back(XmpParseRequest(line));
    if (prefetch && InterlockedCompareExchange(&g_xmpQueued, 0, 0)) return nullptr;
    if (!tool.Ensure()) return XmpNotice(L"codec\\exiftool.exe did not load");
    std::string reply;
    if (!tool.Execute(XmpArguments(requests, store.showMissing) + XmpUtf8(target) + "\n",
                      reply)) // not cached, so a later visit retries
        return XmpNotice(tool.Answered() ? L"codec\\exiftool.exe stopped responding"
                                         : L"codec\\exiftool.exe did not load");
    ExifTags raw = ParseReply(reply);
    if (zip) // file-system facts about the temporary copy are meaningless
        raw.erase(std::remove_if(raw.begin(), raw.end(), [](const ExifTag& t) {
                      return t.group.find("System") != std::string::npos;
                  }), raw.end());
    const XmpList list = XmpSelect(raw, requests, store.showMissing);
    if (store.cache.size() >= 500) store.cache.clear();
    store.cache.emplace(id, list);
    return list;
}

// ================================================================ Overlay window

static const wchar_t kViewerClass[] = L"Viewer"; // the class viewer.dll registers
static const wchar_t kOverlayClass[] = L"XmpOverlay";
static const wchar_t kProp[] = L"XmpOverlayState";
static const UINT kRefresh = WM_APP + 1;

// ---- Background lookup

struct XmpJob {
    HWND viewer, window;
    std::wstring path;
    long long entry;
    uint64_t generation;
};
struct XmpResult {
    HWND viewer;
    uint64_t generation;
    XmpList list;
};

class XmpWorker {
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE wake, idle;
    std::vector<XmpJob> queue;   // at most one unstarted job per viewer
    std::vector<XmpResult> done; // at most one unclaimed result per viewer
    std::wstring reading;        // non-ZIP file being read right now
    uint64_t serial = 0;
    LONG started = 0;

    template <class T>
    static void Erase(std::vector<T>& items, HWND viewer)
    {
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [viewer](const T& i) { return i.viewer == viewer; }),
                    items.end());
    }

    static DWORD WINAPI Entry(void* self)
    {
        static_cast<XmpWorker*>(self)->Run();
        return 0;
    }

    // Starts Perl and ExifTool before the first file is opened.
    static void Warm()
    {
        GetSevenZip();
        if (!ExifToolBridge::Installed()) return;
        ExifToolBridge& tool = SharedExifTool();
        std::string reply;
        if (tool.Ensure()) tool.Execute("-ver\n", reply);
    }

    void Run()
    {
        try { Warm(); } catch (...) {}
        XmpJob next = {};
        bool haveNext = false;
        for (;;) {
            XmpJob job = {};
            bool prefetch = false;
            {
                Lock lock(cs);
                while (queue.empty() && !haveNext)
                    SleepConditionVariableCS(&wake, &cs, INFINITE);
                if (!queue.empty()) { // real requests always come first
                    job = queue.front();
                    queue.erase(queue.begin());
                } else {
                    job = next;
                    prefetch = true;
                }
                haveNext = false;
                InterlockedExchange(&g_xmpQueued, (LONG)queue.size());
                if (!IsZip(job.path.c_str())) reading = job.path;
            }

            XmpList list;
            try { list = LookupXmp(job.path, job.entry, prefetch); } catch (...) {}

            {
                Lock lock(cs);
                reading.clear();
                if (!prefetch) {
                    Erase(done, job.viewer);
                    done.push_back({ job.viewer, job.generation, list });
                }
            }
            WakeAllConditionVariable(&idle);
            if (prefetch) continue;
            PostMessageW(job.window, kRefresh, 0, 0);
            if (job.entry >= 0 && IsZip(job.path.c_str())) {
                next = job;
                ++next.entry;
                haveNext = true;
            }
        }
    }

public:
    XmpWorker()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&wake);
        InitializeConditionVariable(&idle);
    }

    void Start()
    {
        if (InterlockedExchange(&started, 1)) return;
        const HANDLE thread = CreateThread(nullptr, 0, Entry, this, 0, nullptr);
        if (thread) CloseHandle(thread);
        else InterlockedExchange(&started, 0);
    }

    // Replaces this viewer's unstarted job, so fast scrolling builds no backlog.
    uint64_t Submit(HWND viewer, HWND window, const std::wstring& path, long long entry)
    {
        Start();
        uint64_t generation;
        {
            Lock lock(cs);
            generation = ++serial; // unique across all viewers
            Erase(queue, viewer);
            queue.push_back({ viewer, window, path, entry, generation });
            InterlockedExchange(&g_xmpQueued, (LONG)queue.size());
        }
        WakeConditionVariable(&wake);
        return generation;
    }

    // True if the result for this exact generation has arrived.
    bool Take(HWND viewer, uint64_t generation, XmpList& list)
    {
        Lock lock(cs);
        for (size_t i = 0; i < done.size(); ++i) {
            if (done[i].viewer != viewer) continue;
            const bool current = done[i].generation == generation;
            if (current) list = done[i].list;
            done.erase(done.begin() + i);
            return current;
        }
        return false;
    }

    void Forget(HWND viewer)
    {
        Lock lock(cs);
        Erase(queue, viewer);
        Erase(done, viewer);
        InterlockedExchange(&g_xmpQueued, (LONG)queue.size());
    }

    // Before a delete or rename: drop queued reads and wait for an active one.
    void ReleaseFile(const std::wstring& path)
    {
        Lock lock(cs);
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const XmpJob& j) {
                        return lstrcmpiW(j.path.c_str(), path.c_str()) == 0;
                    }), queue.end());
        InterlockedExchange(&g_xmpQueued, (LONG)queue.size());
        const ULONGLONG deadline = GetTickCount64() + 2000;
        while (lstrcmpiW(reading.c_str(), path.c_str()) == 0) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;
            SleepConditionVariableCS(&idle, &cs, (DWORD)(deadline - now));
        }
    }
};

static XmpWorker& GetWorker()
{
    static XmpWorker* worker = new XmpWorker; // lives as long as the pinned DLL
    return *worker;
}

struct Overlay {
    HWND viewer = nullptr, window = nullptr;
    std::wstring path;
    XmpList list;
    long long entry = -1; // ZIP page on screen
    bool dirty = false, awaitPage = false, holdHide = false; // awaitPage: ZIP page not known yet
    uint64_t generation = 0;               // the only result this overlay accepts
    ULONGLONG loadedAt = 0;
    XmpGeometry drawn = {}; // geometry last rendered; h is the height limit
    UINT dpi = 96;          // DPI last rendered
    int drag = kZoneNone;
    XmpGeometry start = {}, live = {}; // physical pixels while dragging
    int anchorX = 0;                   // cursor x of the button press
    struct Row { int top, bottom; std::wstring value; };
    std::vector<Row> rows; // non-empty values of the frame on screen
};

// ---- DPI support, bound at run time

struct XmpDpiApi {
    typedef UINT (WINAPI* ForWindowFn)(HWND);
    typedef BOOL (WINAPI* ParamsFn)(UINT, UINT, PVOID, UINT, UINT);
    typedef HANDLE (WINAPI* SetContextFn)(HANDLE);
    typedef HRESULT (WINAPI* ForMonitorFn)(HMONITOR, int, UINT*, UINT*);
    ForWindowFn forWindow;
    ParamsFn params;
    SetContextFn setContext;
    ForMonitorFn forMonitor;

    XmpDpiApi()
    {
        const HMODULE user = GetModuleHandleW(L"user32.dll");
        Bind(user, forWindow, "GetDpiForWindow");
        Bind(user, params, "SystemParametersInfoForDpi");
        Bind(user, setContext, "SetThreadDpiAwarenessContext");
        Bind(LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
             forMonitor, "GetDpiForMonitor");
    }
};
static const XmpDpiApi& GetDpiApi()
{
    static XmpDpiApi api;
    return api;
}

// Makes cursor, monitor and window coordinates physical pixels on this thread.
struct XmpDpiScope {
    HANDLE previous = nullptr;
    XmpDpiScope()
    {
        const auto set = GetDpiApi().setContext;
        if (!set) return;
        previous = set(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4))); // PMv2
        if (!previous)
            previous = set(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-3))); // PM
    }
    ~XmpDpiScope() { if (previous) GetDpiApi().setContext(previous); }
    XmpDpiScope(const XmpDpiScope&) = delete;
    XmpDpiScope& operator=(const XmpDpiScope&) = delete;
};

static UINT XmpSystemDpi()
{
    const HDC dc = GetDC(nullptr);
    const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 0;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? (UINT)dpi : 96;
}

// DPI of the monitor the overlay is confined to.
static UINT XmpDpi(HWND viewer)
{
    const XmpDpiApi& api = GetDpiApi();
    UINT x = 0, y = 0;
    if (api.forMonitor &&
        SUCCEEDED(api.forMonitor(MonitorFromWindow(viewer, MONITOR_DEFAULTTONEAREST),
                                 0 /* effective */, &x, &y)) && x)
        return x;
    if (api.forWindow) {
        const UINT dpi = api.forWindow(viewer);
        if (dpi) return dpi;
    }
    return XmpSystemDpi();
}

// ---- Geometry

static int XmpClamp(int v, int lo, int hi) { return std::max(lo, std::min(v, hi)); }

static bool HasClass(HWND hwnd, const wchar_t* wanted)
{
    wchar_t name[64] = {};
    return GetClassNameW(hwnd, name, 64) && lstrcmpiW(name, wanted) == 0;
}

static RECT XmpMonitorRect(HWND viewer)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(viewer, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

// The whole monitor for the standalone viewer, else the viewer pane.
static RECT TargetArea(HWND viewer)
{
    RECT area = XmpMonitorRect(viewer);
    if (!HasClass(GetAncestor(viewer, GA_ROOT), L"dopus.viewpicframe"))
        GetWindowRect(viewer, &area);
    return area;
}

// Applies DPI scaling, defaults and monitor bounds to a saved layout.
// The bottom edge is clamped later, once the fitted height is known.
static XmpGeometry ResolveGeometry(HWND viewer, const XmpLayout& l)
{
    const RECT m = XmpMonitorRect(viewer);
    const RECT area = TargetArea(viewer);
    const UINT dpi = XmpDpi(viewer);
    const int monW = std::max<int>(1, m.right - m.left);
    const int monH = std::max<int>(1, m.bottom - m.top);
    const int minW = std::min(XmpPx(kMinWidth, dpi), monW);
    const int minCol = std::min(XmpPx(kMinColumn, dpi), minW / 2);

    XmpGeometry g = {};
    g.w = XmpClamp(l.hasSize ? XmpPx(l.w, dpi) : monW / 3, minW, monW);
    g.h = XmpClamp(l.hasSize ? XmpPx(l.h, dpi) : monH / 2, 1, monH);
    g.divider = XmpClamp(l.hasDivider ? XmpPx(l.divider, dpi) : g.w / 2,
                         minCol, g.w - minCol);
    g.x = XmpClamp(area.left + (l.hasPos ? XmpPx(l.x, dpi) : 0), m.left, m.right - g.w);
    g.y = XmpClamp(area.top + (l.hasPos ? XmpPx(l.y, dpi) : 0), m.top, m.bottom - 1);
    return g;
}

// ---- Mouse

static bool PrimaryDown() // GetAsyncKeyState reports physical buttons
{
    const int key = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    return (GetAsyncKeyState(key) & 0x8000) != 0;
}

static POINT CursorPoint()
{
    POINT p = { -1000000, -1000000 }; // hits nothing if the query fails
    GetCursorPos(&p);
    return p;
}

// The copyable row under a client point, or null.
static const Overlay::Row* HitRow(const Overlay& o, int x, int y)
{
    if (x < o.drawn.divider + 2) return nullptr;
    for (const Overlay::Row& row : o.rows)
        if (y >= row.top && y < row.bottom) return &row;
    return nullptr;
}

// Takes a copy, so the text cannot change while the clipboard is in use.
static void CopyText(HWND owner, const std::wstring value)
{
    std::wstring text;
    for (const wchar_t c : value) { // the clipboard convention is CRLF
        if (c == L'\n') text += L'\r';
        text += c;
    }
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return;
    bool placed = false;
    if (void* data = GlobalLock(memory)) {
        memcpy(data, text.c_str(), bytes);
        GlobalUnlock(memory);
        if (OpenClipboard(owner)) {
            placed = EmptyClipboard() &&
                     SetClipboardData(CF_UNICODETEXT, memory);
            CloseClipboard();
        }
    }
    if (!placed) GlobalFree(memory); // otherwise the system owns it
}

// Callers hold an XmpDpiScope, so everything here is in physical pixels.
static int HitZone(const Overlay& o, POINT p)
{
    RECT r = {};
    if (!IsWindowVisible(o.window) || !GetWindowRect(o.window, &r) || !PtInRect(&r, p))
        return kZoneNone;
    const int x = p.x - r.left;
    const int edge = XmpPx(kEdgeGrip, o.dpi);
    if (x < edge) return kZoneLeft;
    if (x >= (r.right - r.left) - edge) return kZoneRight;
    if (x >= o.drawn.divider - 1 && x <= o.drawn.divider + 1) return kZoneDivider;
    if (HitRow(o, x, p.y - r.top)) return kZoneValue;
    return kZoneNone;
}

static void SetSizeCursor() { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); }

static void SetClickThrough(HWND window, bool on)
{
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    const LONG_PTR wanted = on ? style | WS_EX_TRANSPARENT
                               : style & ~(LONG_PTR)WS_EX_TRANSPARENT;
    if (wanted != style) SetWindowLongPtrW(window, GWL_EXSTYLE, wanted);
}

static void BeginDrag(Overlay& o, int zone, int x)
{
    o.anchorX = x;
    o.start = o.live = ResolveGeometry(o.viewer, CurrentLayout());
    o.drag = zone;
    SetClickThrough(o.window, false);
    // Mouse capture is only reliable for the foreground window's thread.
    SetForegroundWindow(GetAncestor(o.viewer, GA_ROOT));
    SetCapture(o.window);
    SetSizeCursor();
}

static void EndDrag(Overlay& o)
{
    if (o.drag == kZoneNone) return;
    o.drag = kZoneNone; // first: ReleaseCapture re-enters through WM_CAPTURECHANGED
    if (GetCapture() == o.window) ReleaseCapture();
    const XmpGeometry g = o.live, s = o.start;
    if (g.x == s.x && g.w == s.w && g.divider == s.divider) return; // unchanged

    // Only overwrite what the drag changed, so temporary clamps are not persisted.
    const RECT area = TargetArea(o.viewer);
    const double unit = 96.0 / o.dpi;
    XmpLayout out = CurrentLayout();
    if (!out.hasPos || g.x != s.x || g.w != s.w) out.x = (g.x - area.left) * unit;
    if (!out.hasPos) out.y = (g.y - area.top) * unit;
    if (!out.hasSize || g.w != s.w) out.w = g.w * unit;
    if (!out.hasSize) out.h = g.h * unit;
    if (!out.hasDivider || g.divider != s.divider) out.divider = g.divider * unit;
    out.hasPos = out.hasSize = out.hasDivider = true;
    SaveXmpLayout(out);
}

// ---- Drawing

static bool Render(Overlay& o, const XmpGeometry& g, const RECT& mon, UINT dpi)
{
    const int width = g.w;
    const int label = g.divider - 1, valueX = g.divider + 2;
    if (width <= valueX || label <= 0 || g.h <= 0) return false;

    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof(ncm);
    const XmpDpiApi& api = GetDpiApi();
    if (!api.params ||
        !api.params(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi)) {
        if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            return false;
        // These metrics are already at system DPI, so scale relative to that.
        ncm.lfMessageFont.lfHeight =
            MulDiv(ncm.lfMessageFont.lfHeight, (int)dpi, (int)XmpSystemDpi());
    }
    ncm.lfMessageFont.lfQuality = ANTIALIASED_QUALITY; // gray coverage, no color fringes
    HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ oldFont = SelectObject(dc, font);
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    const int line = std::max<int>(1, tm.tmHeight);
    const UINT wrap = DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL;
    const int monH = std::max<int>(1, mon.bottom - mon.top);
    const int maxHeight = std::min(monH, std::max(g.h, line + 2));

    const std::vector<XmpField>& fields = *o.list;
    std::vector<int> lines;
    std::vector<char> cut(fields.size(), 0);
    long long total = 0;
    for (const XmpField& f : fields) {
        RECT r = { 0, 0, width - valueX, 0 };
        DrawTextW(dc, f.value.c_str(), -1, &r, wrap | DT_CALCRECT);
        lines.push_back(std::max<int>(1, (r.bottom + line - 1) / line));
        total += (long long)lines.back() * line;
    }
    while (total > maxHeight - 2) {
        const auto tallest = std::max_element(lines.begin(), lines.end());
        if (tallest == lines.end() || *tallest <= 1) break;
        --*tallest;
        cut[tallest - lines.begin()] = 1;
        total -= line;
    }

    // Lay out whole lines first: 1 px above the first row, 1 px below the last.
    size_t count = 0;
    int bottom = 1;
    for (; count < fields.size(); ++count) {
        const int room = (maxHeight - 1 - bottom) / line;
        if (room <= 0) break;
        if (lines[count] > room) {
            lines[count] = room;
            cut[count] = 1;
        }
        bottom += lines[count] * line;
    }
    const int finalHeight = bottom + 1;
    const int top = XmpClamp(g.y, mon.top, mon.bottom - finalHeight);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -finalHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    std::vector<Overlay::Row> rows;
    bool ok = false;
    if (bitmap) {
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        int y = 1;
        for (size_t i = 0; i < count; ++i) {
            const int h = lines[i] * line;
            RECT left = { 0, y, label, y + line };
            RECT right = { valueX, y, width, y + h };
            DrawTextW(dc, fields[i].label.c_str(), -1, &left,
                      DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            DrawTextW(dc, fields[i].value.c_str(), -1, &right,
                      wrap | (cut[i] ? DT_END_ELLIPSIS : 0));
            if (!fields[i].value.empty())
                rows.push_back({ y, y + h, fields[i].value });
            y += h;
        }
        GdiFlush();
        // White text on black gives coverage c. Put it over a 0xAA black backdrop.
        BYTE* p = static_cast<BYTE*>(bits);
        for (size_t i = 0; i < (size_t)width * finalHeight; ++i, p += 4) {
            const unsigned c = p[1];
            p[0] = p[1] = p[2] = (BYTE)c;
            p[3] = (BYTE)(c + 0xAA * (255 - c) / 255);
        }
        POINT to = { g.x, top }, from = { 0, 0 };
        SIZE size = { width, finalHeight };
        BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        ok = UpdateLayeredWindow(o.window, nullptr, &to, &size, dc, &from, 0,
                                 &blend, ULW_ALPHA) != FALSE;
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    if (ok) {
        o.rows.swap(rows);
        o.drawn = g;
        o.dpi = dpi;
    }
    return ok;
}

static void XmpSubmit(Overlay& o)
{
    o.awaitPage = false;
    o.generation = GetWorker().Submit(o.viewer, o.window, o.path, o.entry);
}

static bool XmpPageMoved(const Overlay& o)
{
    if (!IsZip(o.path.c_str())) return false;
    const long long entry = XmpShownEntry(o.viewer);
    return entry >= 0 && entry != o.entry;
}

static void Refresh(Overlay& o)
{
    const XmpDpiScope aware;
    if (IsZip(o.path.c_str())) { // follow page changes
        const long long entry = XmpShownEntry(o.viewer);
        // After 1 s without a page, look up anyway so old data does not linger.
        const bool gaveUp = o.awaitPage && GetTickCount64() - o.loadedAt > 1000;
        if ((entry >= 0 && (o.awaitPage || entry != o.entry)) || gaveUp) {
            o.entry = entry;
            XmpSubmit(o);
        }
    }
    XmpList fresh;
    if (GetWorker().Take(o.viewer, o.generation, fresh)) {
        o.list = fresh;
        o.dirty = true;
        wchar_t text[64];
        wsprintfW(text, L"[xmp] fields: %u\n",
                  o.list ? (unsigned)o.list->size() : 0u);
        OutputDebugStringW(text);
    }
    const HWND root = GetAncestor(o.viewer, GA_ROOT);
    // o.list changes only when a lookup completes, so the old frame stays until then.
    if (o.holdHide || !o.list || o.list->empty() || !IsWindowVisible(o.viewer) || IsIconic(root)) {
        EndDrag(o);
        ShowWindow(o.window, SW_HIDE);
        return;
    }
    const RECT mon = XmpMonitorRect(o.viewer);
    const UINT dpi = XmpDpi(o.viewer);
    const XmpGeometry g =
        o.drag ? o.live : ResolveGeometry(o.viewer, CurrentLayout());
    if (o.dirty || dpi != o.dpi || g.w != o.drawn.w || g.h != o.drawn.h ||
        g.divider != o.drawn.divider) {
        if (!Render(o, g, mon, dpi)) {
            o.dirty = true; // keep the previous frame and retry
            return;
        }
        o.dirty = false;
    } else { // a move needs no repaint
        RECT r = {};
        GetWindowRect(o.window, &r);
        const int y = XmpClamp(g.y, mon.top, mon.bottom - (r.bottom - r.top));
        if (g.x != r.left || y != r.top)
            SetWindowPos(o.window, nullptr, g.x, y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const bool top = (GetWindowLongPtrW(root, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const bool mine = (GetWindowLongPtrW(o.window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (top != mine)
        SetWindowPos(o.window, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!IsWindowVisible(o.window)) ShowWindow(o.window, SW_SHOWNOACTIVATE);
}

// Always computed from the drag's start, so repeated or merged events are harmless.
static void DragUpdate(Overlay& o)
{
    const XmpDpiScope aware;
    POINT p = {};
    if (!o.drag || !GetCursorPos(&p)) return;
    const int dx = p.x - o.anchorX;
    const RECT m = XmpMonitorRect(o.viewer);
    XmpGeometry g = o.start; // already inside the monitor
    const int minW = std::min(XmpPx(kMinWidth, o.dpi), g.w);
    const int minCol = std::min(XmpPx(kMinColumn, o.dpi), minW / 2);
    if (o.drag == kZoneLeft) { // the right edge stays put
        const int right = g.x + g.w;
        g.x = XmpClamp(g.x + dx, m.left, right - minW);
        g.w = right - g.x;
    } else if (o.drag == kZoneRight) {
        g.w = XmpClamp(g.w + dx, minW, m.right - g.x);
    } else {
        g.divider += dx;
    }
    g.divider = XmpClamp(g.divider, minCol, g.w - minCol);
    o.live = g;
    Refresh(o); // repaints at once
}

// The window is click-through except while the cursor is on an interactive zone.
// HTTRANSPARENT alone cannot pass clicks to other threads or processes.
static void PollMouse(Overlay& o)
{
    const XmpDpiScope aware;
    if (o.drag) { // WM_MOUSEMOVE drives the drag; this only ends an orphaned one
        if (!PrimaryDown()) {
            DragUpdate(o);
            EndDrag(o);
        }
        return;
    }
    if (PrimaryDown()) return; // do not interfere with a press or drag elsewhere
    SetClickThrough(o.window, HitZone(o, CursorPoint()) == kZoneNone);
}

static LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    const XmpDpiScope aware; // physical pixels for every message below
    Overlay* o = reinterpret_cast<Overlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCHITTEST) {
        const POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
        return o && (o->drag || HitZone(*o, p)) ? HTCLIENT : HTTRANSPARENT;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (o) {
        try {
            switch (msg) {
            case WM_TIMER:
                if (wp == 2) {
                    PollMouse(*o);
                    if (XmpPageMoved(*o)) Refresh(*o);
                } else {
                    Refresh(*o);
                }
                return 0;
            case kRefresh:
                Refresh(*o);
                return 0;
            case 0x02E0: // WM_DPICHANGED
                o->dirty = true;
                PostMessageW(hwnd, kRefresh, 0, 0);
                return 0;
            case WM_SETCURSOR: {
                const int zone = o->drag ? o->drag : HitZone(*o, CursorPoint());
                if (!zone) break;
                // The class has no cursor, so the arrow must be set explicitly.
                if (zone == kZoneValue) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                else SetSizeCursor();
                return TRUE;
            }
            case WM_LBUTTONDOWN: {
                // Use the press position, not where the cursor has moved to since.
                POINT at = { (short)LOWORD(lp), (short)HIWORD(lp) };
                ClientToScreen(hwnd, &at);
                const int zone = HitZone(*o, at);
                if (zone && zone != kZoneValue) {
                    BeginDrag(*o, zone, at.x);
                    DragUpdate(*o);
                }
                return 0;
            }
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP: {
                const POINT at = { (short)LOWORD(lp), (short)HIWORD(lp) };
                POINT screen = at;
                ClientToScreen(hwnd, &screen);
                if (o->drag || HitZone(*o, screen) != kZoneValue) break;
                if (msg == WM_RBUTTONUP)
                    if (const Overlay::Row* row = HitRow(*o, at.x, at.y))
                        CopyText(hwnd, row->value);
                return 0;
            }
            case WM_CONTEXTMENU:
                if (HitZone(*o, CursorPoint()) != kZoneValue) break;
                return 0;
            case WM_MOUSEWHEEL: // keep wheel scrolling working over values
            case WM_MOUSEHWHEEL:
                PostMessageW(o->viewer, msg, wp, lp);
                return 0;
            case WM_MOUSEMOVE:
                if (o->drag) {
                    SetSizeCursor(); // no WM_SETCURSOR while captured
                    DragUpdate(*o);
                }
                return 0;
            case WM_LBUTTONUP:
                DragUpdate(*o);
                EndDrag(*o);
                return 0;
            case WM_CAPTURECHANGED:
                EndDrag(*o);
                return 0;
            }
        } catch (...) { o->list.reset(); }
    }
    if (o && msg == WM_NCDESTROY) o->window = nullptr;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Creates the overlay, or recreates it if the viewer moved to another frame.
static void EnsureWindow(Overlay& o)
{
    const XmpDpiScope aware; // a window keeps the awareness it was created with
    const HWND root = GetAncestor(o.viewer, GA_ROOT);
    if (o.window && GetWindow(o.window, GW_OWNER) == root) return;
    if (o.window) DestroyWindow(o.window);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = g_module;
    wc.lpszClassName = kOverlayClass;
    RegisterClassW(&wc);
    o.window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kOverlayClass, L"", WS_POPUP, 0, 0, 0, 0, root, nullptr, g_module, nullptr);
    if (!o.window) return;
    SetWindowLongPtrW(o.window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&o));
    SetTimer(o.window, 1, 100, nullptr); // follows moves, hiding and Z order
    SetTimer(o.window, 2, 30, nullptr);  // hover detection and drag tracking
    o.drag = kZoneNone;
    o.dirty = true;
}

// ================================================================ Watching viewer.dll

static void OnViewerMessage(HWND hwnd, UINT msg, LPARAM lp)
{
    switch (msg) {
    case DVPLUGINMSG_LOADW:
    case DVPLUGINMSG_CLEAR:
    case DVPLUGINMSG_CLEARFORDELETE:
    case WM_DESTROY:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        break;
    default:
        return;
    }
    if (!HasClass(hwnd, kViewerClass)) return;
    Overlay* o = static_cast<Overlay*>(GetPropW(hwnd, kProp));

    if (msg == DVPLUGINMSG_LOADW) {
        const wchar_t* path = reinterpret_cast<const wchar_t*>(lp);
        if (!path) return;
        if (!o) {
            o = new Overlay;
            o->viewer = hwnd;
            SetPropW(hwnd, kProp, o);
        }
        o->path = path;
        o->entry = -1;
        o->generation = 0; // results for earlier files no longer apply
        o->awaitPage = IsZip(path);
        o->loadedAt = GetTickCount64();
        EnsureWindow(*o);
        if (o->window) {
            // Plain files are read while the picture loads. ZIPs need the page first.
            if (!o->awaitPage) XmpSubmit(*o);
            PostMessageW(o->window, kRefresh, 0, 0);
        }
        return;
    }
    if (!o) return;
    if (msg == WM_DESTROY) {
        GetWorker().Forget(hwnd);
        RemovePropW(hwnd, kProp);
        if (o->window) {
            SetWindowLongPtrW(o->window, GWLP_USERDATA, 0);
            DestroyWindow(o->window);
        }
        delete o;
        return;
    }
    if (msg == WM_LBUTTONDOWN) {
        if (!o->drag && !o->holdHide && o->window && IsWindowVisible(o->window)) {
            o->holdHide = true;
            ShowWindow(o->window, SW_HIDE);
        }
        return;
    }
    if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) {
        if (!o->holdHide) return;
        o->holdHide = false;
        if (o->window) Refresh(*o);
        return;
    }
    if (msg == DVPLUGINMSG_CLEAR || msg == DVPLUGINMSG_CLEARFORDELETE) {
        o->awaitPage = false; // the frame on screen is deliberately kept
        if (msg == DVPLUGINMSG_CLEARFORDELETE) {
            o->generation = 0;
            GetWorker().ReleaseFile(o->path);
        }
    }
    if (o->window) PostMessageW(o->window, kRefresh, 0, 0);
}

static LRESULT CALLBACK SentHook(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(lp);
        try { OnViewerMessage(m->hwnd, m->message, m->lParam); } catch (...) {}
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static LRESULT CALLBACK PostedHook(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && wp == PM_REMOVE) {
        const MSG* m = reinterpret_cast<const MSG*>(lp);
        try { OnViewerMessage(m->hwnd, m->message, m->lParam); } catch (...) {}
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Runs on the thread that is creating the window, before it receives its first file.
static void CALLBACK OnCreate(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child,
                              DWORD, DWORD)
{
    static thread_local bool hooked = false;
    if (hooked || !hwnd || object != OBJID_WINDOW || child != 0 ||
        !HasClass(hwnd, kViewerClass))
        return;
    const DWORD thread = GetCurrentThreadId();
    const HHOOK sent = SetWindowsHookExW(WH_CALLWNDPROC, SentHook, g_module, thread);
    const HHOOK posted = SetWindowsHookExW(WH_GETMESSAGE, PostedHook, g_module, thread);
    hooked = sent && posted;
    OutputDebugStringW(hooked ? L"[xmp] viewer found\n" : L"[xmp] hook failed\n");
}

// The event hook lives as long as this thread does.
static DWORD WINAPI Watch(void*)
{
    const HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, g_module, OnCreate,
        GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
    OutputDebugStringW(hook ? L"[xmp] watching\n" : L"[xmp] watch failed\n");
    GetWorker().Start(); // pre-warms ExifTool
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}

static void StartWatching()
{
    static LONG started = 0;
    if (InterlockedExchange(&started, 1)) return;
    HMODULE pinned = nullptr; // hooks point into this DLL, so it must stay loaded
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&g_module), &pinned);
    const HANDLE thread = CreateThread(nullptr, 0, Watch, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}

// ================================================================ Plugin exports

// {7E3B9A52-1C6D-4F08-B2A4-93D5E8C1A76F}
static const GUID kPluginGuid =
    { 0x7e3b9a52, 0x1c6d, 0x4f08, { 0xb2, 0xa4, 0x93, 0xd5, 0xe8, 0xc1, 0xa7, 0x6f } };

PLUGIN_EXPORT BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW info)
{
    if (!info) return FALSE;
    info->dwFlags = DVPFIF_ExtensionsOnly | DVPFIF_NoThumbnails |
                    DVPFIF_NoFileInformation;
    info->dwVersionHigh = MAKELONG(0, 2);
    info->dwVersionLow = 0;
    static wchar_t extensions[] = L".xmpoverlay-none"; // claims no real files
    info->lpszHandleExts = extensions;
    if (info->lpszName && info->cchNameMax)
        lstrcpynW(info->lpszName, L"XMP Overlay", info->cchNameMax);
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    StartWatching();
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND, LPWSTR, LPVIEWERPLUGINFILEINFOW, HANDLE)
{
    return FALSE;
}

PLUGIN_EXPORT HWND DVP_CreateViewer(HWND, LPRECT, DWORD)
{
    return nullptr;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) g_module = instance;
    return TRUE;
}
