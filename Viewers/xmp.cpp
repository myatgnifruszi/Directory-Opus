#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <propidl.h>
#include <initguid.h>   // defines the WIC GUIDs in this translation unit
#include <wincodec.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "viewer plugins.h"
}

#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

// ================================================================ Settings

static const int kBoxPct = 30;          // overlay width, percent of the screen
static const int kMinBoxW = 240;
static const int kLabelPct = 23;        // label column, percent of the box
static const int kGap = 8;
static const unsigned kShade = 0xAA;    // backdrop alpha
static const size_t kCacheEntries = 500;
static const DWORD kQueryMs = 15000;    // a hung ExifTool is killed after this
static const DWORD kReleaseMs = 3000;   // wait before a delete forces the file free
static const int kSnapDivisor = 100;
static const unsigned long long kMaxFileBytes = 1ULL << 30;
static const long long kMaxPixels = 1LL << 28;

static HINSTANCE g_module;
static const wchar_t kClass[] = L"XmpViewer";
static const UINT kStep = WM_APP + 1;       // wParam = generation, lParam = direction
static const UINT kXmpReady = WM_APP + 2;   // wParam = token, lParam = XmpResult
static const UINT_PTR kZoomSettleTimer = 1;
static const UINT_PTR kRevealTimer = 0x444F5850; // set on the Opus frame
static const UINT kRevealMs = 50;
static const DWORD kDwmNoTransitions = 3;
static const DWORD kDwmCloak = 13;

// {7E3B1A94-2C6D-4F58-B0A7-91D4E6C2853F}
static const GUID kPluginGuid =
    { 0x7e3b1a94, 0x2c6d, 0x4f58, { 0xb0, 0xa7, 0x91, 0xd4, 0xe6, 0xc2, 0x85, 0x3f } };

// ================================================================ Utilities

static uint32_t NextToken()
{
    static std::atomic<uint32_t> next{ 0 };
    return ++next & 0x7FFFFFFF;
}

static int Width(const RECT& r) { return r.right - r.left; }
static int Height(const RECT& r) { return r.bottom - r.top; }
static bool SameName(const wchar_t* a, const wchar_t* b) { return lstrcmpiW(a, b) == 0; }

struct Lock {
    CRITICAL_SECTION& cs;
    explicit Lock(CRITICAL_SECTION& s) : cs(s) { EnterCriticalSection(&cs); }
    ~Lock() { LeaveCriticalSection(&cs); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

struct ComRelease {
    void operator()(IUnknown* p) const { p->Release(); }
};
template <class T> using ComPtr = std::unique_ptr<T, ComRelease>;

static std::string Utf8(const std::wstring& s)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
                                      nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n,
                               nullptr, nullptr);
    return out;
}

static std::wstring Wide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}

static bool IsSupportedImage(const wchar_t* path)
{
    static const wchar_t* const known[] = {
        L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".bmp", L".dib", L".gif",
        L".tif", L".tiff", L".webp", L".heic", L".heif", L".avif", L".jxl",
        L".jxr", L".wdp", L".hdp" };
    const wchar_t* ext = PathFindExtensionW(path);
    for (const wchar_t* e : known)
        if (SameName(ext, e)) return true;
    return false;
}

// ================================================================ XMP parsing

struct Field {
    std::wstring label, value;
};
typedef std::vector<Field> Fields;
typedef std::shared_ptr<const Fields> FieldsPtr;

static std::wstring Trim(const std::wstring& s)
{
    const size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    return s.substr(a, s.find_last_not_of(L" \t\r\n") - a + 1);
}

// "YYYY:MM:DD " at the start becomes "YYYY-MM-DDT".
static void IsoDate(std::wstring& s)
{
    if (s.size() < 11 || s[4] != L':' || s[7] != L':' || s[10] != L' ') return;
    for (int i : { 0, 1, 2, 3, 5, 6, 8, 9 })
        if (s[i] < L'0' || s[i] > L'9') return;
    s[4] = s[7] = L'-';
    s[10] = L'T';
}

static FieldsPtr ParseXmp(const std::string& raw)
{
    static const wchar_t* const wanted[] = {
        L"xmp:Advisory", L"dc:Creator", L"iptcExt:CreatorIdentifier",
        L"iptcCore:CreatorAddress", L"iptcCore:CreatorCity", L"iptcCore:CreatorRegion",
        L"iptcCore:CreatorPostalCode", L"iptcCore:CreatorCountry",
        L"iptcCore:CreatorWorkEmail", L"iptcCore:CreatorWorkTelephone",
        L"iptcCore:CreatorWorkURL", L"dc:Date", L"dc:Description", L"dc:Identifier",
        L"dc:Language", L"dc:Source", L"dc:Subject", L"dc:Title", L"dc:Type" };

    struct Tag {
        std::wstring group, name, value;
        bool used;
    };
    std::vector<Tag> tags;
    const std::wstring text = Wide(raw);
    for (size_t start = 0; start < text.size();) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        const std::wstring line = text.substr(start, end - start);
        start = end + 1;

        if (line.compare(0, 5, L"[XMP-") != 0) continue;
        const size_t close = line.find(L']');
        if (close == std::wstring::npos) continue;
        const size_t name = line.find_first_not_of(L" \t", close + 1);
        if (name == std::wstring::npos) continue;
        const size_t colon = line.find(L':', name);
        if (colon == std::wstring::npos) continue;

        std::wstring value = line.substr(colon + 1);
        for (size_t p = 0; (p = value.find(L"<br>", p)) != std::wstring::npos; ++p)
            value.replace(p, 4, L"\n");
        value = Trim(value);
        IsoDate(value);
        tags.push_back({ line.substr(5, close - 5),
                         Trim(line.substr(name, colon - name)), value, false });
    }

    auto fields = std::make_shared<Fields>();
    for (const wchar_t* want : wanted) {
        const std::wstring key = want;
        const size_t colon = key.find(L':');
        const std::wstring group = key.substr(0, colon), name = key.substr(colon + 1);
        Tag* found = nullptr;
        for (Tag& t : tags) // exact namespace: the last one wins
            if (SameName(t.group.c_str(), group.c_str()) &&
                SameName(t.name.c_str(), name.c_str()))
                found = &t;
        if (!found) {
            for (Tag& t : tags) { // any namespace: the first one wins
                if (SameName(t.name.c_str(), name.c_str())) {
                    found = &t;
                    break;
                }
            }
        }
        if (found && !found->used) {
            found->used = true;
            fields->push_back({ found->name, found->value });
        }
    }
    return fields;
}

// ================================================================ ExifTool process

static std::wstring FindExifTool()
{
    std::vector<wchar_t> buffer(32768);
    GetModuleFileNameW(g_module, buffer.data(), (DWORD)buffer.size());
    std::wstring local = buffer.data();
    local.erase(local.find_last_of(L"\\/") + 1);
    local += L"exiftool.exe";
    if (PathFileExistsW(local.c_str())) return local;

    std::vector<wchar_t> env(32768);
    const DWORD n = GetEnvironmentVariableW(L"PATH", env.data(), (DWORD)env.size());
    if (!n || n >= env.size()) return L"";
    const DWORD got = SearchPathW(env.data(), L"exiftool.exe", nullptr,
                                  (DWORD)buffer.size(), buffer.data(), nullptr);
    return got && got < buffer.size() ? std::wstring(buffer.data()) : L"";
}

// Used by the worker thread only. The job object also covers the perl.exe that
// exiftool.exe starts, and kills both if Opus exits.
class ExifTool {
    HANDLE process = nullptr, job = nullptr, in = nullptr, out = nullptr;
    unsigned sequence = 0;

    static void Close(HANDLE& h)
    {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    }

public:
    void Stop()
    {
        if (job) TerminateJobObject(job, 0);
        if (process) {
            TerminateProcess(process, 0); // in case the job assignment failed
            WaitForSingleObject(process, 2000);
        }
        Close(process);
        Close(job);
        Close(in);
        Close(out);
    }

    bool Start()
    {
        if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) return true;
        Stop();
        const std::wstring exe = FindExifTool();
        if (exe.empty()) return false;

        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        HANDLE childIn = nullptr, childOut = nullptr;
        if (!CreatePipe(&childIn, &in, &sa, 65536)) return false;
        if (!CreatePipe(&out, &childOut, &sa, 65536)) {
            Close(childIn);
            Stop();
            return false;
        }
        SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);

        // Only these three handles are inherited, none of the other handles in Opus.
        HANDLE inherit[] = { childIn, childOut, nul };
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<BYTE> storage(bytes);
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = childIn;
        si.StartupInfo.hStdOutput = childOut;
        si.StartupInfo.hStdError = nul;
        si.lpAttributeList =
            reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());

        PROCESS_INFORMATION pi = {};
        BOOL ok = FALSE;
        if (nul != INVALID_HANDLE_VALUE &&
            InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) {
            if (UpdateProcThreadAttribute(si.lpAttributeList, 0,
                    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit),
                    nullptr, nullptr)) {
                std::wstring command = L"\"" + exe + L"\" -stay_open True -@ -";
                ok = CreateProcessW(exe.c_str(), &command[0], nullptr, nullptr, TRUE,
                                    CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                    EXTENDED_STARTUPINFO_PRESENT,
                                    nullptr, nullptr, &si.StartupInfo, &pi);
            }
            DeleteProcThreadAttributeList(si.lpAttributeList);
        }
        Close(childIn);
        Close(childOut);
        Close(nul);
        if (!ok) {
            Stop();
            return false;
        }

        job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                    &limits, sizeof(limits));
            AssignProcessToJobObject(job, pi.hProcess);
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        process = pi.hProcess;
        return true;
    }

    bool Query(const std::wstring& path, const std::atomic<bool>& abort,
               std::string& result)
    {
        const std::string number = std::to_string(++sequence);
        const std::string args =
            "-G1\n-s\n-XMP:all\n-api\nFilter=s/\\r?\\n/<br>/g\n"
            "-charset\nfilename=UTF8\n" + Utf8(path) + "\n-execute" + number + "\n";
        const std::string marker = "{ready" + number + "}";

        DWORD done = 0;
        if (!WriteFile(in, args.data(), (DWORD)args.size(), &done, nullptr) ||
            done != args.size())
            return false;

        result.clear();
        char buffer[16384];
        const ULONGLONG deadline = GetTickCount64() + kQueryMs;
        while (!abort && GetTickCount64() < deadline && result.size() < (4u << 20)) {
            DWORD available = 0;
            if (!PeekNamedPipe(out, nullptr, 0, nullptr, &available, nullptr))
                return false;
            if (!available) {
                if (WaitForSingleObject(process, 2) == WAIT_OBJECT_0) return false;
                continue;
            }
            DWORD got = 0;
            if (!ReadFile(out, buffer,
                          std::min<DWORD>(available, sizeof(buffer)), &got, nullptr) || !got)
                return false;
            const size_t from = result.size() > 32 ? result.size() - 32 : 0;
            result.append(buffer, got);
            const size_t end = result.find(marker, from);
            if (end != std::string::npos) {
                result.resize(end);
                return true;
            }
        }
        return false;
    }
};

// ================================================================ XMP worker and cache

enum XmpResult { kXmpOk, kXmpFailed, kXmpNoTool };

// One worker and one ExifTool for all viewer windows. Never destroyed: the DLL is
// pinned, and the job object ends the child processes with Opus.
class XmpService {
    struct Job {
        HWND window;
        std::wstring path, key;
        uint32_t token;
    };

    CRITICAL_SECTION cs;
    CONDITION_VARIABLE wake, finished;
    std::deque<Job> queue;
    std::map<std::wstring, FieldsPtr> cache;
    HWND busyWindow = nullptr;
    std::wstring busyPath;
    std::atomic<bool> abort{ false };
    HANDLE thread = nullptr;
    ExifTool tool;

    static DWORD WINAPI Run(void* self)
    {
        static_cast<XmpService*>(self)->Work();
        return 0;
    }

    void Work()
    {
        for (;;) {
            Job job;
            bool cached;
            {
                Lock lock(cs);
                while (queue.empty())
                    SleepConditionVariableCS(&wake, &cs, INFINITE);
                job = std::move(queue.front());
                queue.pop_front();
                busyWindow = job.window;
                busyPath = job.path;
                abort = false;
                cached = cache.count(job.key) != 0;
            }
            XmpResult result = cached ? kXmpOk : kXmpFailed;
            FieldsPtr fields;
            try {
                std::string raw;
                for (int attempt = 0; !cached && attempt < 2 && !abort; ++attempt) {
                    if (!tool.Start()) {
                        result = kXmpNoTool;
                        break;
                    }
                    if (tool.Query(job.path, abort, raw)) {
                        fields = ParseXmp(raw);
                        result = kXmpOk;
                        break;
                    }
                    tool.Stop();
                }
            } catch (...) {
                tool.Stop();
                result = kXmpFailed;
            }
            Lock lock(cs);
            if (fields) {
                if (cache.size() >= kCacheEntries) cache.clear();
                cache[job.key] = fields;
            }
            busyWindow = nullptr;
            busyPath.clear();
            WakeAllConditionVariable(&finished);
            PostMessageW(job.window, kXmpReady, job.token, result);
        }
    }

    void Drop(HWND window, const std::wstring& path)
    {
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const Job& j) {
            return j.window == window ||
                   (!path.empty() && SameName(j.path.c_str(), path.c_str()));
        }), queue.end());
    }

public:
    XmpService()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&wake);
        InitializeConditionVariable(&finished);
    }

    FieldsPtr Find(const std::wstring& key)
    {
        Lock lock(cs);
        auto it = cache.find(key);
        return it == cache.end() ? nullptr : it->second;
    }

    // Replaces anything this window still had waiting, so jobs never pile up.
    bool Request(HWND window, const std::wstring& path, const std::wstring& key,
                 uint32_t token)
    {
        Lock lock(cs);
        if (!thread) thread = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        if (!thread) return false;
        Drop(window, L"");
        queue.push_back({ window, path, key, token });
        WakeConditionVariable(&wake);
        return true;
    }

    void Cancel(HWND window)
    {
        Lock lock(cs);
        Drop(window, L"");
    }

    // Returns once ExifTool no longer has the file open.
    void Release(HWND window, const std::wstring& path)
    {
        Lock lock(cs);
        Drop(window, path);
        const ULONGLONG until = GetTickCount64() + kReleaseMs;
        while (busyWindow && (busyWindow == window ||
                              SameName(busyPath.c_str(), path.c_str()))) {
            const ULONGLONG now = GetTickCount64();
            if (now >= until) abort = true;
            SleepConditionVariableCS(&finished, &cs,
                                     now >= until ? 50 : (DWORD)(until - now));
        }
    }
};

static XmpService& Xmp()
{
    static XmpService* service = new XmpService;
    return *service;
}

// ================================================================ Images (WIC)

struct Image {
    int width = 0, height = 0;
    std::vector<BYTE> pixels; // top-down BGRA, opaque
};

// The whole file is read and closed at once, so no handle outlives this call.
static bool ReadWholeFile(const wchar_t* path, std::vector<BYTE>& data)
{
    const HANDLE file = CreateFileW(path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
              (unsigned long long)size.QuadPart <= kMaxFileBytes;
    if (ok) {
        try {
            data.resize((size_t)size.QuadPart);
        } catch (...) {
            ok = false;
        }
    }
    for (size_t at = 0; ok && at < data.size();) {
        DWORD got = 0;
        ok = ReadFile(file, data.data() + at,
                      (DWORD)std::min<size_t>(data.size() - at, 64u << 20),
                      &got, nullptr) && got;
        at += got;
    }
    CloseHandle(file);
    return ok;
}

static WICBitmapTransformOptions Orientation(IWICBitmapFrameDecode* frame)
{
    int value = 1;
    IWICMetadataQueryReader* raw = nullptr;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&raw))) {
        ComPtr<IWICMetadataQueryReader> reader(raw);
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &pv)) &&
            pv.vt == VT_UI2)
            value = pv.uiVal;
        PropVariantClear(&pv);
    }
    int t = WICBitmapTransformRotate0;
    switch (value) {
    case 2: t = WICBitmapTransformFlipHorizontal; break;
    case 3: t = WICBitmapTransformRotate180; break;
    case 4: t = WICBitmapTransformFlipVertical; break;
    case 5: t = WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal; break;
    case 6: t = WICBitmapTransformRotate90; break;
    case 7: t = WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal; break;
    case 8: t = WICBitmapTransformRotate270; break;
    }
    return static_cast<WICBitmapTransformOptions>(t);
}

static bool Decode(IWICImagingFactory* wic, const wchar_t* path, Image& img)
{
    std::vector<BYTE> data;
    if (!ReadWholeFile(path, data)) return false;

    // Declared after 'data', so every WIC object is released before the bytes.
    IWICStream* rawStream = nullptr;
    if (FAILED(wic->CreateStream(&rawStream))) return false;
    ComPtr<IWICStream> stream(rawStream);
    if (FAILED(stream->InitializeFromMemory(data.data(), (DWORD)data.size())))
        return false;

    IWICBitmapDecoder* rawDecoder = nullptr;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr,
                                            WICDecodeMetadataCacheOnDemand,
                                            &rawDecoder)))
        return false;
    ComPtr<IWICBitmapDecoder> decoder(rawDecoder);

    IWICBitmapFrameDecode* rawFrame = nullptr;
    if (FAILED(decoder->GetFrame(0, &rawFrame))) return false;
    ComPtr<IWICBitmapFrameDecode> frame(rawFrame);

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h || (long long)w > kMaxPixels / h)
        return false;

    IWICFormatConverter* rawConverter = nullptr;
    if (FAILED(wic->CreateFormatConverter(&rawConverter))) return false;
    ComPtr<IWICFormatConverter> converter(rawConverter);
    if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
        return false;

    IWICBitmapSource* source = converter.get();
    ComPtr<IWICBitmap> cache;
    ComPtr<IWICBitmapFlipRotator> rotator;
    const WICBitmapTransformOptions turn = Orientation(frame.get());
    if (turn != WICBitmapTransformRotate0) {
        // Decode once first: a rotator over a JPEG decoder is very slow.
        IWICBitmap* rawCache = nullptr;
        if (FAILED(wic->CreateBitmapFromSource(source, WICBitmapCacheOnLoad, &rawCache)))
            return false;
        cache.reset(rawCache);
        IWICBitmapFlipRotator* rawRotator = nullptr;
        if (FAILED(wic->CreateBitmapFlipRotator(&rawRotator))) return false;
        rotator.reset(rawRotator);
        if (FAILED(rotator->Initialize(cache.get(), turn))) return false;
        source = rotator.get();
        if (FAILED(source->GetSize(&w, &h))) return false;
    }

    img.pixels.resize((size_t)w * h * 4);
    if (FAILED(source->CopyPixels(nullptr, w * 4, (UINT)img.pixels.size(),
                                  img.pixels.data())))
        return false;
    img.width = (int)w;
    img.height = (int)h;

    // Premultiplied transparency over white.
    for (size_t i = 0; i < img.pixels.size(); i += 4) {
        BYTE* p = &img.pixels[i];
        const unsigned keep = 255 - p[3];
        if (!keep) continue;
        for (int k = 0; k < 3; ++k) p[k] = (BYTE)std::min(255u, p[k] + keep);
        p[3] = 255;
    }
    return true;
}

// ================================================================ Scaling math

static SIZE FitSize(SIZE img, SIZE box)
{
    if (img.cx <= 0 || img.cy <= 0) return {};
    SIZE size = img;
    if (img.cx > box.cx || img.cy > box.cy) {
        const long long iw = img.cx, ih = img.cy, bw = box.cx, bh = box.cy;
        if (iw * bh >= ih * bw)
            size = { (LONG)bw, std::max(1L, (LONG)((ih * bw + iw / 2) / iw)) };
        else
            size = { std::max(1L, (LONG)((iw * bh + ih / 2) / ih)), (LONG)bh };
    }
    if ((size.cx == box.cx || size.cy == box.cy) &&
        box.cx - size.cx <= box.cx / kSnapDivisor &&
        box.cy - size.cy <= box.cy / kSnapDivisor)
        return box;
    return size;
}

static SIZE ZoomSize(SIZE source, const RECT& area)
{
    const double scale = std::max((double)Width(area) / source.cx,
                                  (double)Height(area) / source.cy);
    return { std::max(1L, (LONG)(source.cx * scale + 0.5)),
             std::max(1L, (LONG)(source.cy * scale + 0.5)) };
}

// ================================================================ Direct2D

struct D2dSizeU { UINT32 width, height; };
struct D2dRectU { UINT32 left, top, right, bottom; };
struct D2dRectF { float left, top, right, bottom; };
struct D2dPoint2F { float x, y; };
struct D2dColorF { float r, g, b, a; };
struct D2dMatrix { float m11, m12, m21, m22, dx, dy; };
struct D2dPixelFormat { UINT32 format, alphaMode; };
struct D2dTargetProps {
    UINT32 type;
    D2dPixelFormat pixelFormat;
    float dpiX, dpiY;
    UINT32 usage, minLevel;
};
struct D2dHwndProps {
    HWND hwnd;
    D2dSizeU pixelSize;
    UINT32 presentOptions;
};
struct D2dBitmapProps {
    D2dPixelFormat pixelFormat;
    float dpiX, dpiY;
};

enum D2dSlot {
    kComQueryInterface = 0, kComRelease = 2, kFactoryCreateHwndTarget = 14,
    kTargetCreateBitmap = 4, kTargetDrawBitmap = 26, kTargetSetTransform = 30,
    kTargetSetAntialiasMode = 32, kTargetPushClip = 45, kTargetPopClip = 46,
    kTargetClear = 47, kTargetBeginDraw = 48, kTargetEndDraw = 49,
    kTargetGetMaxBitmapSize = 55, kTargetResize = 58,
    kBitmapCopyFromMemory = 10, kCtxDrawImage = 83
};

static const UINT32 kDxgiBgra = 87;
static const UINT32 kD2dPremultiplied = 1, kD2dIgnoreAlpha = 3;
static const UINT32 kD2dNearest = 0, kD2dLinear = 1;
static const UINT32 kD2dHighQualityCubic = 5;
static const UINT32 kD2dSourceOver = 0;
static const UINT32 kD2dAliased = 1;
static const UINT32 kD2dPresentImmediately = 2;
static const HRESULT kD2dRecreateTarget = (HRESULT)0x8899000CL;
static const int kTileGutter = 64;

template <class R, class... A>
static R ComCall(void* object, int slot, A... args)
{
    typedef R (__stdcall* Fn)(void*, A...);
    void** table = *static_cast<void***>(object);
    return reinterpret_cast<Fn>(table[slot])(object, args...);
}

struct D2dRelease {
    void operator()(void* object) const { ComCall<ULONG>(object, kComRelease); }
};
typedef std::unique_ptr<void, D2dRelease> D2dPtr;

template <class T>
static T SystemProc(const wchar_t* dll, const char* name)
{
    const HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)))
             : nullptr;
}

static D2dPtr CreateD2dFactory()
{
    typedef HRESULT (WINAPI* CreateFn)(int, REFIID, const void*, void**);
    static const CreateFn create =
        SystemProc<CreateFn>(L"d2d1.dll", "D2D1CreateFactory");
    static const GUID iid = // ID2D1Factory
        { 0x06152247, 0x6f50, 0x465a, { 0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07 } };
    void* factory = nullptr;
    if (!create || FAILED(create(0, iid, nullptr, &factory))) factory = nullptr;
    return D2dPtr(factory);
}

static D2dPtr CreateD2dBitmap(void* target, int w, int h, UINT32 alphaMode)
{
    const D2dSizeU size = { (UINT32)w, (UINT32)h };
    const D2dBitmapProps props = { { kDxgiBgra, alphaMode }, 96.0f, 96.0f };
    void* bitmap = nullptr;
    if (FAILED(ComCall<HRESULT>(target, kTargetCreateBitmap, size, (const void*)nullptr,
                                (UINT32)0, &props, &bitmap)))
        bitmap = nullptr;
    return D2dPtr(bitmap);
}

// An image on the GPU, split into tiles if larger than the bitmap limit.
struct D2dImage {
    struct Tile {
        D2dPtr bitmap;
        D2dRectU area, core;
    };
    std::vector<Tile> tiles;
    int width = 0, height = 0;

    void Reset()
    {
        tiles.clear();
        width = height = 0;
    }

    // Does nothing if already uploaded. Call Reset when the picture changes.
    bool Upload(void* target, int limit, const Image& img)
    {
        if (!tiles.empty()) return true;
        if (img.width <= 0 || img.height <= 0 || limit <= 0) return false;
        const int gx = img.width > limit ? std::min(kTileGutter, limit / 4) : 0;
        const int gy = img.height > limit ? std::min(kTileGutter, limit / 4) : 0;
        const int stepX = limit - 2 * gx, stepY = limit - 2 * gy;
        for (int y = 0; y < img.height; y += stepY) {
            for (int x = 0; x < img.width; x += stepX) {
                const int right = std::min(img.width, x + stepX);
                const int bottom = std::min(img.height, y + stepY);
                const int x0 = std::max(0, x - gx), y0 = std::max(0, y - gy);
                const int w = std::min(img.width, right + gx) - x0;
                const int h = std::min(img.height, bottom + gy) - y0;
                D2dPtr bitmap = CreateD2dBitmap(target, w, h, kD2dIgnoreAlpha);
                const void* from = &img.pixels[((size_t)y0 * img.width + x0) * 4];
                if (!bitmap || FAILED(ComCall<HRESULT>(bitmap.get(), kBitmapCopyFromMemory,
                        (const D2dRectU*)nullptr, from, (UINT32)(img.width * 4)))) {
                    Reset();
                    return false;
                }
                tiles.push_back({ std::move(bitmap),
                    { (UINT32)x0, (UINT32)y0, (UINT32)(x0 + w), (UINT32)(y0 + h) },
                    { (UINT32)x, (UINT32)y, (UINT32)right, (UINT32)bottom } });
            }
        }
        width = img.width;
        height = img.height;
        return true;
    }

    // 'fast' selects bilinear sampling for a moving image.
    void Draw(void* target, void* context, const RECT& dst, SIZE screen, bool fast) const
    {
        const float left = (float)dst.left, top = (float)dst.top;
        const float sx = (float)Width(dst) / width, sy = (float)Height(dst) / height;
        const UINT32 mode = fast ? kD2dLinear : kD2dHighQualityCubic;
        const float padX = fast ? 1.0f : ceilf(2.0f * std::max(1.0f, 1.0f / sx)) + 2.0f;
        const float padY = fast ? 1.0f : ceilf(2.0f * std::max(1.0f, 1.0f / sy)) + 2.0f;
        const D2dMatrix identity = { 1, 0, 0, 1, 0, 0 };
        const bool tiled = tiles.size() > 1;
        for (const Tile& t : tiles) {
            const D2dRectF clip = { left + t.core.left * sx, top + t.core.top * sy,
                                    left + t.core.right * sx, top + t.core.bottom * sy };
            if (clip.right <= 0 || clip.bottom <= 0 ||
                clip.left >= (float)screen.cx || clip.top >= (float)screen.cy)
                continue;

            const float x = left + t.area.left * sx, y = top + t.area.top * sy;
            const float tw = (float)(t.area.right - t.area.left);
            const float th = (float)(t.area.bottom - t.area.top);
            D2dRectF src = { 0, 0, tw, th };
            if (context) { // only the visible source pixels
                src = { std::max(0.0f, floorf(-x / sx) - padX),
                        std::max(0.0f, floorf(-y / sy) - padY),
                        std::min(tw, ceilf((screen.cx - x) / sx) + padX),
                        std::min(th, ceilf((screen.cy - y) / sy) + padY) };
                if (src.left >= src.right || src.top >= src.bottom) continue;
            }
            if (tiled) {
                ComCall<void>(target, kTargetSetTransform, &identity);
                ComCall<void>(target, kTargetPushClip, &clip, kD2dAliased);
            }
            if (context) {
                const D2dPoint2F offset = { src.left, src.top };
                const D2dMatrix place = { sx, 0, 0, sy, x, y };
                ComCall<void>(target, kTargetSetTransform, &place);
                ComCall<void>(context, kCtxDrawImage, t.bitmap.get(),
                              &offset, &src, mode, kD2dSourceOver);
            } else {
                const D2dRectF to = { x, y, x + tw * sx, y + th * sy };
                ComCall<void>(target, kTargetSetTransform, &identity);
                ComCall<void>(target, kTargetDrawBitmap, t.bitmap.get(), &to, 1.0f,
                              kD2dLinear, (const D2dRectF*)nullptr);
            }
            if (tiled) ComCall<void>(target, kTargetPopClip);
        }
        ComCall<void>(target, kTargetSetTransform, &identity);
    }
};

struct D2dSurface {
    HWND window = nullptr;
    D2dPtr target, context, ui;
    SIZE size = {}, uiSize = {};
    int limit = 4096;
    D2dImage frame;

    void DropUi()
    {
        ui.reset();
        uiSize = {};
    }

    void Reset()
    {
        frame.Reset();
        DropUi();
        context.reset();
        target.reset();
        window = nullptr;
        size = {};
    }

    bool Prepare(void* factory, HWND hwnd, bool& changed)
    {
        changed = false;
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        if (IsRectEmpty(&rc)) return false;
        const D2dSizeU wanted = { (UINT32)rc.right, (UINT32)rc.bottom };

        if (target && window != hwnd) Reset();
        if (target) {
            if (size.cx == rc.right && size.cy == rc.bottom) return true;
            if (SUCCEEDED(ComCall<HRESULT>(target.get(), kTargetResize, &wanted))) {
                size = { rc.right, rc.bottom };
                changed = true;
                return true;
            }
            Reset();
        }

        const D2dTargetProps props =
            { 0, { kDxgiBgra, kD2dPremultiplied }, 96.0f, 96.0f, 0, 0 };
        const D2dHwndProps hwndProps = { hwnd, wanted, kD2dPresentImmediately };
        void* created = nullptr;
        if (FAILED(ComCall<HRESULT>(factory, kFactoryCreateHwndTarget,
                                    &props, &hwndProps, &created)) || !created)
            return false;
        target.reset(created);
        static const GUID contextIid = // ID2D1DeviceContext
            { 0xe8f7fe7a, 0x191c, 0x466d,
              { 0xad, 0x95, 0x97, 0x56, 0x78, 0xbd, 0xa9, 0x98 } };
        void* queried = nullptr;
        if (SUCCEEDED(ComCall<HRESULT>(created, kComQueryInterface,
                                       &contextIid, &queried)))
            context.reset(queried);
        window = hwnd;
        const UINT32 most = ComCall<UINT32>(target.get(), kTargetGetMaxBitmapSize);
        limit = most ? (int)most : 4096;
        size = { rc.right, rc.bottom };
        changed = true;
        return true;
    }

    void Begin()
    {
        const D2dMatrix identity = { 1, 0, 0, 1, 0, 0 };
        const D2dColorF black = { 0, 0, 0, 1 };
        ComCall<void>(target.get(), kTargetBeginDraw);
        ComCall<void>(target.get(), kTargetSetAntialiasMode, kD2dAliased);
        ComCall<void>(target.get(), kTargetSetTransform, &identity);
        ComCall<void>(target.get(), kTargetClear, &black);
    }

    bool End()
    {
        const HRESULT result = ComCall<HRESULT>(target.get(), kTargetEndDraw,
                                                (UINT64*)nullptr, (UINT64*)nullptr);
        if (SUCCEEDED(result)) return true;
        const HWND hwnd = window;
        Reset();
        if (result == kD2dRecreateTarget) InvalidateRect(hwnd, nullptr, FALSE);
        return false;
    }

    void UploadUi(const BYTE* bits, SIZE full)
    {
        if (!target) return;
        if (!ui || uiSize.cx != full.cx || uiSize.cy != full.cy) {
            DropUi();
            ui = CreateD2dBitmap(target.get(), full.cx, full.cy, kD2dPremultiplied);
            if (!ui) return;
            uiSize = full;
        }
        if (FAILED(ComCall<HRESULT>(ui.get(), kBitmapCopyFromMemory,
                                    (const D2dRectU*)nullptr, (const void*)bits,
                                    (UINT32)(full.cx * 4))))
            DropUi();
    }

    void DrawUi() // 1:1 at the top left corner
    {
        const D2dRectF to = { 0, 0, (float)uiSize.cx, (float)uiSize.cy };
        ComCall<void>(target.get(), kTargetDrawBitmap, ui.get(), &to, 1.0f,
                      kD2dNearest, (const D2dRectF*)nullptr);
    }
};

// ================================================================ Viewer state

struct Viewer {
    bool com = false;
    ComPtr<IWICImagingFactory> wic;
    D2dPtr factory;
    D2dSurface main;
    bool rendering = false;

    Image shown; // empty when nothing is loaded
    SIZE size = {}, told = {};
    std::wstring path, key;

    FieldsPtr fields; // kept until the next file's metadata arrives
    uint32_t xmpToken = 0;
    std::vector<BYTE> overlay; // premultiplied BGRA
    SIZE overlaySize = {};
    bool uiDirty = true;

    uint32_t generation = NextToken();
    bool pending = false, flushing = false;
    int asked = 0, wheel = 0;
    DWORD stepDone = 0;
    HHOOK keys = nullptr, closing = nullptr;

    HWND root = nullptr; // the Opus frame while it covers the screen
    LONG_PTR style = 0, exStyle = 0;
    WINDOWPLACEMENT placement = {};
    bool fitting = false;

    RECT view = {};
    bool zooming = false, zoomSettled = false, unclipped = false;
    int panX = 0, panY = 0;
};

static Viewer* ViewerData(HWND hwnd)
{
    return hwnd ? reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))
                : nullptr;
}

static void Repaint(HWND hwnd) { InvalidateRect(hwnd, nullptr, FALSE); }

// ================================================================ Window framing

static RECT MonitorRect(HWND hwnd)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

static SIZE ScreenSize(HWND hwnd)
{
    const RECT m = MonitorRect(hwnd);
    return { Width(m), Height(m) };
}

static HWND ViewerFrame(HWND hwnd)
{
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    wchar_t cls[64] = {};
    GetClassNameW(root, cls, 64);
    return SameName(cls, L"dopus.viewpicframe") ? root : nullptr;
}

static void DwmSet(HWND window, DWORD attribute, BOOL value)
{
    typedef HRESULT (WINAPI* SetFn)(HWND, DWORD, LPCVOID, DWORD);
    static const SetFn set =
        SystemProc<SetFn>(L"dwmapi.dll", "DwmSetWindowAttribute");
    if (set) set(window, attribute, &value, sizeof(value));
}

static void CALLBACK RevealFrame(HWND frame, UINT, UINT_PTR id, DWORD)
{
    KillTimer(frame, id);
    DwmSet(frame, kDwmCloak, FALSE);
    if (!FindWindowExW(frame, nullptr, kClass, nullptr))
        DwmSet(frame, kDwmNoTransitions, FALSE);
}

static void CloakFrame(HWND frame)
{
    DwmSet(frame, kDwmCloak, TRUE);
    SetTimer(frame, kRevealTimer, kRevealMs, RevealFrame);
}

static LRESULT CALLBACK CloseHook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(lp);
        const bool hiding = m->message == WM_WINDOWPOSCHANGING &&
            (reinterpret_cast<const WINDOWPOS*>(m->lParam)->flags & SWP_HIDEWINDOW);
        if ((hiding || m->message == WM_CLOSE || m->message == WM_DESTROY) &&
            ViewerFrame(m->hwnd) == m->hwnd)
            CloakFrame(m->hwnd);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static void Cover(HWND window, HWND order, RECT target, UINT flags)
{
    AdjustWindowRectEx(&target, (DWORD)GetWindowLongPtrW(window, GWL_STYLE), FALSE,
                       (DWORD)GetWindowLongPtrW(window, GWL_EXSTYLE));
    RECT now = {};
    GetWindowRect(window, &now);
    MapWindowPoints(nullptr, GetAncestor(window, GA_PARENT),
                    reinterpret_cast<POINT*>(&now), 2);
    const bool onTop = order == HWND_TOPMOST
        ? (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
          GetForegroundWindow() == window
        : !GetWindow(window, GW_HWNDPREV);
    if (!(flags & SWP_FRAMECHANGED) && onTop && EqualRect(&now, &target)) return;
    SetWindowPos(window, order, target.left, target.top, Width(target), Height(target),
                 flags | SWP_NOACTIVATE);
}

static void FillScreen(HWND hwnd, Viewer* v)
{
    const HWND root = ViewerFrame(hwnd);
    if (!root || IsIconic(root) || v->fitting) return;
    v->fitting = true;

    const LONG_PTR style = GetWindowLongPtrW(root, GWL_STYLE);
    if (!v->root) {
        DwmSet(root, kDwmNoTransitions, TRUE);
        v->root = root;
        v->style = style;
        v->exStyle = GetWindowLongPtrW(root, GWL_EXSTYLE);
        v->placement.length = sizeof(v->placement);
        GetWindowPlacement(root, &v->placement);
    }
    const LONG_PTR bare = style & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE);
    if (bare != style) SetWindowLongPtrW(root, GWL_STYLE, bare);
    Cover(root, HWND_TOPMOST, MonitorRect(root), bare != style ? SWP_FRAMECHANGED : 0);

    std::vector<HWND> chain;
    for (HWND w = hwnd; w && w != root; w = GetAncestor(w, GA_PARENT)) chain.push_back(w);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        RECT client = {};
        GetClientRect(GetAncestor(*it, GA_PARENT), &client);
        Cover(*it, HWND_TOP, client, 0);
    }
    v->fitting = false;
}

static bool Refit(HWND hwnd, Viewer* v)
{
    if (v->fitting || !ViewerFrame(hwnd)) return false;
    RECT now = {};
    GetWindowRect(hwnd, &now);
    const RECT monitor = MonitorRect(hwnd);
    if (EqualRect(&now, &monitor)) return false;
    FillScreen(hwnd, v);
    return true;
}

static void RestoreFrame(Viewer* v)
{
    if (!v->root || !IsWindow(v->root)) return;
    CloakFrame(v->root);
    SetWindowRgn(v->root, nullptr, FALSE);
    const LONG_PTR mask = WS_CAPTION | WS_THICKFRAME;
    const LONG_PTR style = GetWindowLongPtrW(v->root, GWL_STYLE);
    SetWindowLongPtrW(v->root, GWL_STYLE, (style & ~mask) | (v->style & mask));
    if (!IsWindowVisible(v->root)) v->placement.showCmd = SW_HIDE;
    SetWindowPlacement(v->root, &v->placement);
    SetWindowPos(v->root, (v->exStyle & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    v->root = nullptr;
}

// The visible window is the picture plus the overlay box, or everything while zooming.
static void ClipFrame(HWND hwnd, const Viewer* v)
{
    const bool docked = !ViewerFrame(hwnd);
    const HWND target = docked ? hwnd : v->root;
    if (!target || IsRectEmpty(&v->view)) return;

    RECT area = v->view;
    if (v->zooming) GetClientRect(hwnd, &area);
    HRGN region = CreateRectRgnIndirect(&area);
    if (!region) return;
    if (!v->zooming && v->overlaySize.cx) {
        HRGN box = CreateRectRgn(0, 0, v->overlaySize.cx, v->overlaySize.cy);
        if (box) {
            CombineRgn(region, region, box, RGN_OR);
            DeleteObject(box);
        }
    }
    if (!docked) {
        POINT origin = {};
        ClientToScreen(hwnd, &origin);
        RECT window = {};
        GetWindowRect(target, &window);
        OffsetRgn(region, origin.x - window.left, origin.y - window.top);
    }
    HRGN current = CreateRectRgn(0, 0, 0, 0);
    const bool same = current && GetWindowRgn(target, current) != ERROR &&
                      EqualRgn(current, region);
    if (current) DeleteObject(current);
    if (same || !SetWindowRgn(target, region, TRUE))
        DeleteObject(region); // on success Windows owns it
}

// ================================================================ Overlay

struct UiText {
    HDC dc;
    int saved;
    HFONT font = nullptr;

    explicit UiText(HDC target) : dc(target), saved(SaveDC(target))
    {
        NONCLIENTMETRICSW metrics = {};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            metrics.lfMessageFont.lfQuality = ANTIALIASED_QUALITY;
            font = CreateFontIndirectW(&metrics.lfMessageFont);
        }
        SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
    }
    ~UiText()
    {
        RestoreDC(dc, saved);
        if (font) DeleteObject(font);
    }
    UiText(const UiText&) = delete;
    UiText& operator=(const UiText&) = delete;
};

// Draws the overlay into v->overlay. The GPU copy is made by the next paint.
static void UpdateOverlay(HWND hwnd, Viewer* v)
{
    v->overlay.clear();
    v->overlaySize = {};
    v->uiDirty = true;
    if (!v->fields || v->fields->empty() || IsRectEmpty(&v->view)) return;
    RECT client = {};
    GetClientRect(hwnd, &client);
    if (IsRectEmpty(&client)) return;

    const int width = std::min<int>(
        std::max<int>(kMinBoxW, ScreenSize(hwnd).cx * kBoxPct / 100), client.right);
    const int column = width * kLabelPct / 100;
    const UINT wrap = DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX;
    const Fields& fields = *v->fields;
    std::vector<int> rows, full;

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return;
    HBITMAP dib = nullptr;
    {
        const UiText ui(dc);
        auto measure = [&](const wchar_t* text, int w) {
            RECT r = { 0, 0, w, 0 };
            DrawTextW(dc, text, -1, &r, wrap | DT_CALCRECT);
            return (int)r.bottom;
        };
        const int line = std::max(1, measure(L"Ag", width));
        long long total = 0;
        for (const Field& f : fields) {
            const int h = std::max(line, measure(f.value.c_str(), width - column));
            rows.push_back(h);
            total += h;
        }
        full = rows;
        while (total > client.bottom) { // shorten the tallest value by one line
            int best = -1, height = 2 * line;
            for (int i = 0; i < (int)rows.size(); ++i)
                if (rows[i] >= height) {
                    best = i;
                    height = rows[i];
                }
            if (best < 0) break;
            rows[best] -= line;
            total -= line;
        }
        const int height = (int)std::min<long long>(total, client.bottom);

        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = width;
        bi.bmiHeader.biHeight = -height;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        if (width > 0 && height > 0)
            dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dib && bits) {
            const HGDIOBJ old = SelectObject(dc, dib);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            int y = 0;
            for (size_t i = 0; i < fields.size(); ++i) {
                RECT label = { 0, y, column - kGap, y + line };
                DrawTextW(dc, fields[i].label.c_str(), -1, &label,
                          DT_SINGLELINE | DT_RIGHT | DT_NOPREFIX | DT_END_ELLIPSIS);
                RECT value = { column, y, width, y + rows[i] };
                DrawTextW(dc, fields[i].value.c_str(), -1, &value,
                          wrap | (rows[i] < full[i] ? DT_END_ELLIPSIS : 0));
                y += rows[i];
            }
            GdiFlush();

            // White-on-black text becomes premultiplied text over a #AA000000 box.
            const BYTE* from = static_cast<const BYTE*>(bits);
            v->overlay.resize((size_t)width * height * 4);
            for (size_t i = 0; i < v->overlay.size(); i += 4) {
                const unsigned level =
                    std::max({ from[i], from[i + 1], from[i + 2] });
                BYTE* to = &v->overlay[i];
                to[0] = to[1] = to[2] = (BYTE)level;
                to[3] = (BYTE)(kShade + (level * (255 - kShade) + 127) / 255);
            }
            v->overlaySize = { width, height };
            SelectObject(dc, old);
        }
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
}

// ================================================================ Painting and zoom

static void Render(HWND hwnd, Viewer* v)
{
    if (!v->factory || v->rendering || v->shown.pixels.empty()) return;
    v->rendering = true;
    bool changed = false;
    D2dSurface& s = v->main;
    if (s.Prepare(v->factory.get(), hwnd, changed)) {
        if (changed) v->uiDirty = true;
        const bool zooming = v->zooming;
        s.Begin();
        if (!IsRectEmpty(&v->view) && s.frame.Upload(s.target.get(), s.limit, v->shown)) {
            RECT dst = v->view;
            if (zooming) {
                RECT client = {};
                GetClientRect(hwnd, &client);
                const SIZE z = ZoomSize(v->size, client);
                dst = { v->panX, v->panY, v->panX + z.cx, v->panY + z.cy };
            }
            s.frame.Draw(s.target.get(), s.context.get(), dst, s.size,
                         zooming && !v->zoomSettled);
        }
        if (!zooming && !v->overlay.empty()) { // hidden while zooming
            if (v->uiDirty) {
                s.UploadUi(v->overlay.data(), v->overlaySize);
                v->uiDirty = false;
            }
            if (s.ui) s.DrawUi();
        }
        if (!s.End()) {
            v->uiDirty = true;
        } else if (!v->zooming && v->unclipped) {
            v->unclipped = false;
            ClipFrame(hwnd, v);
        }
    }
    v->rendering = false;
}

static POINT ClientCursor(HWND hwnd)
{
    POINT p = {};
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    return p;
}

static void UnsettleZoom(HWND hwnd, Viewer* v)
{
    v->zoomSettled = false;
    if (!SetTimer(hwnd, kZoomSettleTimer, 0, nullptr)) v->zoomSettled = true;
}

static void UpdateZoom(HWND hwnd, Viewer* v, POINT cursor, bool force = false)
{
    if (!v->zooming || v->shown.pixels.empty()) return;
    RECT screen = {};
    GetClientRect(hwnd, &screen);
    if (IsRectEmpty(&screen)) return;

    const SIZE s = ZoomSize(v->size, screen);
    auto pan = [](int position, int span, int size) {
        const double t = std::clamp((double)position / std::max(1, span - 1), 0.0, 1.0);
        return -(int)(t * std::max(0, size - span) + 0.5);
    };
    const int px = pan(cursor.x, Width(screen), s.cx);
    const int py = pan(cursor.y, Height(screen), s.cy);
    const bool moved = px != v->panX || py != v->panY;
    if (force || moved) {
        if (moved) UnsettleZoom(hwnd, v);
        v->panX = px;
        v->panY = py;
        Repaint(hwnd);
    }
}

static void EndZoom(HWND hwnd, Viewer* v)
{
    v->zooming = false; // first: ReleaseCapture sends WM_CAPTURECHANGED
    v->zoomSettled = false;
    KillTimer(hwnd, kZoomSettleTimer);
    v->panX = v->panY = 0;
    if (GetCapture() == hwnd) ReleaseCapture();
    Repaint(hwnd);
}

static bool OnMedia(HWND hwnd, const Viewer* v, POINT click)
{
    POINT cursor = {};
    if (!PtInRect(&v->view, click) || !GetCursorPos(&cursor) ||
        WindowFromPoint(cursor) != hwnd)
        return false;
    ScreenToClient(hwnd, &cursor);
    return PtInRect(&v->view, cursor) != FALSE;
}

static void BeginZoom(HWND hwnd, Viewer* v, POINT click)
{
    if (v->zooming || v->shown.pixels.empty() || !OnMedia(hwnd, v, click)) return;
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    if (GetForegroundWindow() != root) SetForegroundWindow(root);

    v->zooming = true;
    v->unclipped = true;
    SetCapture(hwnd);
    UnsettleZoom(hwnd, v);
    UpdateZoom(hwnd, v, ClientCursor(hwnd), true);
    ClipFrame(hwnd, v);
    UpdateWindow(hwnd);
}

// ================================================================ Loading

static void LockView(HWND hwnd, Viewer* v)
{
    SetRectEmpty(&v->view);
    RECT area = {};
    GetClientRect(hwnd, &area);
    if (!v->shown.pixels.empty() && !IsRectEmpty(&area)) {
        const SIZE box = { Width(area), Height(area) };
        const SIZE s = FitSize(v->size, box);
        const LONG x = (box.cx - s.cx) / 2;
        const LONG y = (box.cy - s.cy) / 2;
        v->view = { x, y, x + s.cx, y + s.cy };
    }
}

static void Relayout(HWND hwnd, Viewer* v)
{
    LockView(hwnd, v);
    UpdateOverlay(hwnd, v);
    ClipFrame(hwnd, v);
    UpdateZoom(hwnd, v, ClientCursor(hwnd));
    Repaint(hwnd);
}

static SIZE ReportSize(HWND hwnd, SIZE image)
{
    if (!image.cx) return image;
    const SIZE screen = ScreenSize(hwnd);
    if (ViewerFrame(hwnd)) return screen;
    return FitSize(image, screen);
}

static void NotifySize(HWND hwnd, Viewer* v)
{
    if (v->size.cx == v->told.cx && v->size.cy == v->told.cy) return;
    v->told = v->size;
    DVPNMSIZECHANGE nm = {};
    nm.hdr.hwndFrom = hwnd;
    nm.hdr.idFrom = static_cast<UINT_PTR>(GetDlgCtrlID(hwnd));
    nm.hdr.code = static_cast<UINT>(DVPN_SIZECHANGE);
    nm.szSize = ReportSize(hwnd, v->size);
    SendMessageW(GetParent(hwnd), WM_NOTIFY, nm.hdr.idFrom, reinterpret_cast<LPARAM>(&nm));
    if (ViewerData(hwnd) == v && Refit(hwnd, v)) Relayout(hwnd, v);
}

static std::wstring CacheKey(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    unsigned long long written = 0;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        written = ((unsigned long long)data.ftLastWriteTime.dwHighDateTime << 32) |
                  data.ftLastWriteTime.dwLowDateTime;
    return path + L"|" + std::to_wstring(written);
}

// Releases the picture. The metadata stays for the next file, and nothing repaints.
static void Clear(HWND hwnd, Viewer* v)
{
    if (v->zooming) EndZoom(hwnd, v);
    Xmp().Cancel(hwnd);
    v->xmpToken = 0;
    v->generation = NextToken();
    v->pending = false;
    v->asked = v->wheel = 0;
    std::vector<BYTE>().swap(v->shown.pixels);
    v->shown.width = v->shown.height = 0;
    v->size = {};
    v->path.clear();
    v->key.clear();
    SetRectEmpty(&v->view);
    v->main.frame.Reset();
}

static BOOL Load(HWND hwnd, Viewer* v, const wchar_t* path)
{
    if (!v->factory || !v->wic) return FALSE;
    Clear(hwnd, v);
    if (!path) return FALSE;
    try {
        if (!Decode(v->wic.get(), path, v->shown)) {
            Clear(hwnd, v);
            return FALSE;
        }
        v->size = { v->shown.width, v->shown.height };
        v->path = path;
        v->key = CacheKey(v->path);

        if (FieldsPtr cached = Xmp().Find(v->key)) {
            v->fields = cached;
        } else {
            v->xmpToken = NextToken();
            if (!Xmp().Request(hwnd, v->path, v->key, v->xmpToken)) v->fields.reset();
        }
        FillScreen(hwnd, v);
        Relayout(hwnd, v);
        UpdateWindow(hwnd);
        NotifySize(hwnd, v);
    } catch (...) {
        Clear(hwnd, v);
        return FALSE;
    }
    return TRUE;
}

// ================================================================ Navigation

static bool StaleInput(const Viewer* v, DWORD time)
{
    return v->pending || (LONG)(time - v->stepDone) < 0;
}

static void StepFile(HWND hwnd, Viewer* v, int direction)
{
    if (v->shown.pixels.empty() || v->pending) return;
    v->pending = PostMessageW(hwnd, kStep, v->generation, direction) != FALSE;
}

static int NavigationDirection(WPARAM key)
{
    switch (key) {
    case VK_LEFT: case VK_UP: case VK_PRIOR: case VK_BACK: return -1;
    case VK_RIGHT: case VK_DOWN: case VK_NEXT: return 1;
    }
    return 0;
}

static bool HandleKey(HWND hwnd, Viewer* v, WPARAM key, LPARAM flags, DWORD time)
{
    if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return false;
    if (key == VK_ESCAPE) {
        if (!v->zooming) return false;
        EndZoom(hwnd, v);
        return true;
    }
    const int dir = NavigationDirection(key);
    if (!dir) return false;
    const bool repeat = (flags & (1L << 30)) != 0;
    if (StaleInput(v, time) || (repeat && GetAsyncKeyState((int)key) >= 0)) return true;
    if (v->shown.pixels.empty()) return false;
    if (!(repeat && v->asked == dir)) StepFile(hwnd, v, dir);
    return true;
}

static bool HandleWheel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (v->shown.pixels.empty()) return false;
    if (StaleInput(v, (DWORD)GetMessageTime())) {
        v->wheel = 0;
        return true;
    }
    v->wheel += GET_WHEEL_DELTA_WPARAM(wp);
    const int notches = v->wheel / WHEEL_DELTA;
    v->wheel %= WHEEL_DELTA;
    if (notches) StepFile(hwnd, v, notches > 0 ? -1 : 1);
    return true;
}

static HWND ViewerFor(HWND target)
{
    if (!target) return nullptr;
    wchar_t cls[64] = {};
    GetClassNameW(target, cls, 64);
    if (lstrcmpW(cls, kClass) == 0) return target;
    if (SameName(cls, L"Edit") || StrStrIW(cls, L"RichEdit")) return nullptr;
    const HWND root = GetAncestor(target, GA_ROOT);
    GetClassNameW(root, cls, 64);
    if (!SameName(cls, L"dopus.viewpicframe")) return nullptr;
    return FindWindowExW(root, nullptr, kClass, nullptr);
}

static LRESULT CALLBACK KeyHook(int code, WPARAM wp, LPARAM lp)
{
    MSG* m = reinterpret_cast<MSG*>(lp);
    if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN &&
        (NavigationDirection(m->wParam) || m->wParam == VK_ESCAPE)) {
        const HWND viewer = ViewerFor(m->hwnd);
        Viewer* v = ViewerData(viewer);
        if (v && !v->flushing &&
            HandleKey(viewer, v, m->wParam, m->lParam, m->time))
            m->message = WM_NULL;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Drops the navigation keys that queued up while a file was loading.
static void FinishStep(HWND hwnd, Viewer* v)
{
    v->stepDone = GetTickCount();
    if (v->flushing) return;
    v->flushing = true;
    MSG m;
    while (PeekMessageW(&m, nullptr, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE | PM_QS_INPUT)) {
        if (ViewerData(hwnd) != v) return;
        if (!NavigationDirection(m.wParam) || ViewerFor(m.hwnd) != hwnd ||
            (LONG)(m.time - v->stepDone) > 0 ||
            GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0)
            break;
        if (!PeekMessageW(&m, nullptr, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE | PM_QS_INPUT))
            break;
    }
    if (ViewerData(hwnd) == v) v->flushing = false;
}

// ================================================================ Window procedure

static LRESULT CALLBACK ViewerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Viewer* v = ViewerData(hwnd);
    if (msg == WM_NCCREATE) {
        try {
            v = new Viewer;
        } catch (...) {
            return FALSE;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(v));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!v) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_CREATE: {
        v->com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        IWICImagingFactory* wic = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                       CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                       reinterpret_cast<void**>(&wic))))
            v->wic.reset(wic);
        v->stepDone = GetTickCount();
        v->factory = CreateD2dFactory();
        v->keys = SetWindowsHookExW(WH_GETMESSAGE, KeyHook, nullptr, GetCurrentThreadId());
        v->closing = SetWindowsHookExW(WH_CALLWNDPROC, CloseHook, nullptr,
                                       GetCurrentThreadId());
        return 0;
    }

    case DVPLUGINMSG_LOADW: {
        const BOOL loaded = Load(hwnd, v, reinterpret_cast<const wchar_t*>(lp));
        if (ViewerData(hwnd) == v) FinishStep(hwnd, v);
        return loaded;
    }

    case DVPLUGINMSG_CLEAR:
        Clear(hwnd, v);
        return TRUE;

    case DVPLUGINMSG_CLEARFORDELETE:
        Xmp().Release(hwnd, v->path); // ExifTool must let go of the file
        Clear(hwnd, v);
        v->fields.reset();
        return TRUE;

    case DVPLUGINMSG_GETIMAGEINFOW: {
        VIEWERPLUGINFILEINFOW* info = reinterpret_cast<VIEWERPLUGINFILEINFOW*>(lp);
        if (!info || !v->size.cx) return FALSE;
        info->dwFlags |= DVPFIF_CanReturnViewer;
        info->wMajorType = DVPMajorType_Image;
        info->wMinorType = 0;
        info->szImageSize = v->size;
        info->iNumBits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETPICSIZE:
    case DVPLUGINMSG_GETORIGINALPICSIZE:
    case DVPLUGINMSG_GETEFFECTIVEPICSIZE: {
        if (!v->size.cx) return FALSE;
        if (SIZE* size = reinterpret_cast<SIZE*>(lp))
            *size = msg == DVPLUGINMSG_GETORIGINALPICSIZE ? v->size
                                                          : ReportSize(hwnd, v->size);
        if (int* bits = reinterpret_cast<int*>(wp)) *bits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETCAPABILITIES:
        return VPCAPABILITY_WANTFOCUS | VPCAPABILITY_WANTMOUSEWHEEL |
               VPCAPABILITY_HASACCELERATORS;

    case DVPLUGINMSG_TRANSLATEACCEL: {
        MSG* m = reinterpret_cast<MSG*>(lp);
        if (!m || m->message != WM_KEYDOWN) return FALSE;
        const DWORD time = m->time ? m->time : (DWORD)GetMessageTime();
        return HandleKey(hwnd, v, m->wParam, m->lParam, time);
    }

    case DVPLUGINMSG_MOUSEWHEEL:
        return HandleWheel(hwnd, v, wp) ? TRUE : FALSE;

    case WM_MOUSEWHEEL:
        if (HandleWheel(hwnd, v, wp)) return 0;
        break;

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_KEYDOWN:
        if (HandleKey(hwnd, v, wp, lp, (DWORD)GetMessageTime())) return 0;
        break;

    case kStep: {
        v->pending = false;
        if ((uint32_t)wp != v->generation) return 0;
        const int dir = lp < 0 ? -1 : 1;
        v->asked = dir;
        v->wheel = 0;
        // Opus may load the file or destroy this window during the call.
        const UINT_PTR action = dir < 0 ? DVIEWERACTION_PREV : DVIEWERACTION_NEXT;
        NMHDR nmh = { hwnd, action, static_cast<UINT>(DVPN_BUTTONACTION) };
        SendMessageW(GetParent(hwnd), WM_NOTIFY, nmh.idFrom,
                     reinterpret_cast<LPARAM>(&nmh));
        return 0;
    }

    case kXmpReady:
        if (!v->xmpToken || (uint32_t)wp != v->xmpToken) return 0; // stale
        v->xmpToken = 0;
        try {
            if (lp == kXmpNoTool)
                v->fields = std::make_shared<Fields>(Fields{
                    { L"XMP", L"exiftool.exe not found next to xmp.dll or on PATH" } });
            else
                v->fields = lp == kXmpOk ? Xmp().Find(v->key) : nullptr;
            UpdateOverlay(hwnd, v);
            ClipFrame(hwnd, v);
        } catch (...) {
            v->overlay.clear();
            v->overlaySize = {};
        }
        Repaint(hwnd);
        return 0;

    case DVPLUGINMSG_RESIZE:
    case DVPLUGINMSG_REDRAW:
    case WM_SIZE:
        if (!v->fitting) {
            try {
                Refit(hwnd, v);
                Relayout(hwnd, v);
            } catch (...) {
            }
        }
        return 0;

    case WM_LBUTTONDOWN: {
        const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (!OnMedia(hwnd, v, p)) return 0;
        SetFocus(hwnd);
        BeginZoom(hwnd, v, p);
        return 0;
    }

    case WM_MOUSEMOVE:
        if (v->zooming)
            UpdateZoom(hwnd, v, { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });
        return 0;

    case WM_LBUTTONUP:
        if (v->zooming) {
            EndZoom(hwnd, v);
            UpdateWindow(hwnd);
        }
        return 0;

    case WM_CAPTURECHANGED:
        if (v->zooming) EndZoom(hwnd, v);
        return 0;

    case WM_TIMER:
        if (wp == kZoomSettleTimer) {
            KillTimer(hwnd, kZoomSettleTimer);
            if (v->zooming) {
                v->zoomSettled = true;
                Repaint(hwnd);
            }
        }
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        try {
            Render(hwnd, v);
        } catch (...) {
            v->rendering = false;
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        if (v->keys) UnhookWindowsHookEx(v->keys);
        if (v->closing) UnhookWindowsHookEx(v->closing);
        v->keys = v->closing = nullptr;
        v->fitting = true;
        RestoreFrame(v); // cloaks first, so the teardown is never seen
        Clear(hwnd, v);
        v->main.Reset();
        v->factory.reset();
        v->wic.reset();
        if (v->com) CoUninitialize();
        v->com = false;
        return 0;

    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete v;
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ================================================================ Plugin interface

PLUGIN_EXPORT BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW info)
{
    if (!info) return FALSE;
    info->dwFlags = DVPFIF_ExtensionsOnly | DVPFIF_NoThumbnails |
                    DVPFIF_OverrideInternal | DVPFIF_NoFileInformation;
    info->dwVersionHigh = MAKELONG(0, 1);
    info->dwVersionLow = 0;
    static wchar_t extensions[] =
        L".jpg;.jpeg;.jpe;.jfif;.png;.bmp;.dib;.gif;.tif;.tiff;.webp;"
        L".heic;.heif;.avif;.jxl;.jxr;.wdp;.hdp";
    info->lpszHandleExts = extensions;
    if (info->lpszName && info->cchNameMax)
        lstrcpynW(info->lpszName, L"XMP Viewer", info->cchNameMax);
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND, LPWSTR name, LPVIEWERPLUGINFILEINFOW info,
                                     HANDLE abort)
{
    if (!name || !info) return FALSE;
    if (abort && WaitForSingleObject(abort, 0) == WAIT_OBJECT_0) return FALSE;
    if (!IsSupportedImage(name)) return FALSE;
    info->dwFlags |= DVPFIF_CanReturnViewer;
    info->wMajorType = DVPMajorType_Image;
    info->wMinorType = 0;
    info->szImageSize = {};
    info->iNumBits = 0;
    return TRUE;
}

PLUGIN_EXPORT HWND DVP_CreateViewer(HWND parent, LPRECT rc, DWORD)
{
    // The worker thread and reveal timer outlive the window: keep the DLL loaded.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&g_module), &pinned);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = ViewerProc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);

    return CreateWindowExW(0, kClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                           rc->left, rc->top, Width(*rc), Height(*rc),
                           parent, nullptr, g_module, nullptr);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        UnregisterClassW(kClass, instance);
    }
    return TRUE;
}
