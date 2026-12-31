#ifdef BUILD_CODEC
// ================================================================ codec\exiv2.dll
// C interface to Exiv2. Compiled only with -DBUILD_CODEC.
#include <exiv2/exiv2.hpp>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>

#define CODEC_API extern "C" __declspec(dllexport)

CODEC_API int xb_init()
{
    try {
        Exiv2::LogMsg::setLevel(Exiv2::LogMsg::mute);
        return Exiv2::XmpParser::initialize() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// Returns the XMP packet (release with xb_free), or null. XMP only.
CODEC_API char* xb_xmp(const unsigned char* data, size_t size)
{
    try {
        auto image = Exiv2::ImageFactory::open(data, size);
        image->readMetadata();
        std::string packet;
        try {
            Exiv2::XmpData real; // without the properties Exiv2 makes up for media
            for (const auto& d : image->xmpData()) {
                try {
                    const std::string group = d.groupName();
                    if (group == "video" || group == "audio") continue;
                    Exiv2::XmpProperties::ns(group); // throws if unregistered
                    real.add(d);
                } catch (...) { // skip this property only
                }
            }
            if (real.empty() || Exiv2::XmpParser::encode(packet, real) != 0)
                packet.clear();
        } catch (...) {
            packet.clear();
        }
        // The const overload returns the stored packet without re-encoding.
        if (packet.empty()) packet = std::as_const(*image).xmpPacket();
        return packet.empty() ? nullptr : _strdup(packet.c_str());
    } catch (...) {
        return nullptr;
    }
}

CODEC_API void xb_free(char* text) { free(text); }

CODEC_API int xb_orientation(const unsigned char* data, size_t size)
{
    try {
        auto image = Exiv2::ImageFactory::open(data, size);
        image->readMetadata();
        Exiv2::ExifData& exif = image->exifData();
        const auto it = exif.findKey(Exiv2::ExifKey("Exif.Image.Orientation"));
        if (it != exif.end() && it->count()) return atoi(it->toString().c_str());
    } catch (...) {
    }
    return 1;
}

#else // ========================================================== xmp.dll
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
#include <stdlib.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>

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

static std::wstring Wide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}

static bool HasExtension(const wchar_t* path, const wchar_t* const* list, size_t count)
{
    const wchar_t* ext = PathFindExtensionW(path);
    for (size_t i = 0; i < count; ++i)
        if (SameName(ext, list[i])) return true;
    return false;
}

static bool IsVideo(const wchar_t* path)
{
    static const wchar_t* const known[] = { L".mp4", L".mov", L".mkv", L".avi", L".wmv" };
    return HasExtension(path, known, sizeof(known) / sizeof(known[0]));
}

static bool IsSupportedImage(const wchar_t* path)
{
    static const wchar_t* const known[] = {
        L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".bmp", L".dib", L".gif",
        L".tif", L".tiff", L".webp", L".jxl", L".avif" };
    return IsVideo(path) || HasExtension(path, known, sizeof(known) / sizeof(known[0]));
}

// ================================================================ Codecs (codec\ subfolder)

struct XML_ParserStruct;
typedef XML_ParserStruct* XML_Parser;
typedef void (__cdecl* XmlStartFn)(void*, const char*, const char**);
typedef void (__cdecl* XmlEndFn)(void*, const char*);
typedef void (__cdecl* XmlTextFn)(void*, const char*, int);

struct Codecs {
    XML_Parser (__cdecl* create)(const char*, char) = nullptr;
    void (__cdecl* setUser)(XML_Parser, void*) = nullptr;
    void (__cdecl* setElements)(XML_Parser, XmlStartFn, XmlEndFn) = nullptr;
    void (__cdecl* setText)(XML_Parser, XmlTextFn) = nullptr;
    int (__cdecl* parse)(XML_Parser, const char*, int, int) = nullptr;
    void (__cdecl* destroy)(XML_Parser) = nullptr;
    char* (__cdecl* exivXmp)(const unsigned char*, size_t) = nullptr;
    void (__cdecl* exivFree)(char*) = nullptr;
    int (__cdecl* exivOrientation)(const unsigned char*, size_t) = nullptr;
    bool xml = false, exif = false;
    DWORD xmlError = 0, exifError = 0;

    template <class T> static bool Bind(HMODULE m, const char* name, T& fn)
    {
        fn = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
        return fn != nullptr;
    }

    Codecs()
    {
        std::vector<wchar_t> buffer(32768);
        const DWORD n = GetModuleFileNameW(g_module, buffer.data(), (DWORD)buffer.size());
        if (!n || n >= buffer.size()) return;
        std::wstring dir(buffer.data(), n);
        dir.erase(dir.find_last_of(L"\\/") + 1);
        dir += L"codec\\";

        // expat first, so that exiv2.dll binds to this copy.
        const HMODULE expat = LoadLibraryExW((dir + L"libexpat.dll").c_str(), nullptr,
                                             LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!expat) {
            xmlError = GetLastError();
        } else {
            xml = Bind(expat, "XML_ParserCreateNS", create) &&
                  Bind(expat, "XML_SetUserData", setUser) &&
                  Bind(expat, "XML_SetElementHandler", setElements) &&
                  Bind(expat, "XML_SetCharacterDataHandler", setText) &&
                  Bind(expat, "XML_Parse", parse) &&
                  Bind(expat, "XML_ParserFree", destroy);
            if (!xml) xmlError = GetLastError();
        }

        const HMODULE exiv = LoadLibraryExW((dir + L"exiv2.dll").c_str(), nullptr,
                                            LOAD_WITH_ALTERED_SEARCH_PATH);
        int (__cdecl* init)() = nullptr;
        if (!exiv)
            exifError = GetLastError();
        else if (!(Bind(exiv, "xb_init", init) && Bind(exiv, "xb_xmp", exivXmp) &&
                   Bind(exiv, "xb_free", exivFree) &&
                   Bind(exiv, "xb_orientation", exivOrientation)))
            exifError = GetLastError();
        else
            exif = init() != 0;
    }
};

static const Codecs& Codec()
{
    static const Codecs codecs;
    return codecs;
}

static std::wstring CodecProblem(const wchar_t* dll, DWORD error)
{
    std::wstring text = std::wstring(L"codec\\") + dll;
    if (error) text += L": Windows error " + std::to_wstring(error);
    else text += L": initialization failed";
    return text;
}

// The XMP toolkit inside Exiv2 is not thread safe.
static SRWLOCK g_exivLock = SRWLOCK_INIT;
struct ExivLock {
    ExivLock() { AcquireSRWLockExclusive(&g_exivLock); }
    ~ExivLock() { ReleaseSRWLockExclusive(&g_exivLock); }
    ExivLock(const ExivLock&) = delete;
    ExivLock& operator=(const ExivLock&) = delete;
};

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

static const char* const kNsRdf = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";
static const char* const kNsXml = "http://www.w3.org/XML/1998/namespace";
static const char* const kNsXmp = "http://ns.adobe.com/xap/1.0/";
static const char* const kNsDc = "http://purl.org/dc/elements/1.1/";
static const char* const kNsCore = "http://iptc.org/std/Iptc4xmpCore/1.0/xmlns/";
static const char* const kNsExt = "http://iptc.org/std/Iptc4xmpExt/2008-02-29/";

struct XmlAttr {
    std::string ns, name, value;
};
struct XmlNode {
    std::string ns, name, text;
    std::vector<XmlAttr> attrs;
    std::vector<XmlNode> kids;
};
struct XmlBuilder {
    XmlNode root;
    std::vector<XmlNode*> stack;
    size_t count = 0;
    bool failed = false;
};
struct XmpTag {
    std::string ns, name;
    std::wstring value;
};
typedef std::vector<XmpTag> XmpTags;

static void SplitName(const char* full, std::string& ns, std::string& name)
{
    const char* bar = strrchr(full, '|');
    if (bar) ns.assign(full, bar);
    name = bar ? bar + 1 : full;
}

// Exceptions must not pass through expat's C frames.
static void __cdecl OnStart(void* user, const char* name, const char** attrs)
{
    XmlBuilder& b = *static_cast<XmlBuilder*>(user);
    if (b.failed) return;
    try {
        if (b.stack.size() > 64 || ++b.count > 20000) {
            b.failed = true;
            return;
        }
        b.stack.back()->kids.emplace_back();
        XmlNode& node = b.stack.back()->kids.back();
        SplitName(name, node.ns, node.name);
        for (; attrs[0]; attrs += 2) {
            XmlAttr a;
            SplitName(attrs[0], a.ns, a.name);
            a.value = attrs[1];
            node.attrs.push_back(std::move(a));
        }
        b.stack.push_back(&node);
    } catch (...) {
        b.failed = true;
    }
}

static void __cdecl OnEnd(void* user, const char*)
{
    XmlBuilder& b = *static_cast<XmlBuilder*>(user);
    if (!b.failed && b.stack.size() > 1) b.stack.pop_back();
}

static void __cdecl OnText(void* user, const char* text, int length)
{
    XmlBuilder& b = *static_cast<XmlBuilder*>(user);
    if (b.failed) return;
    try {
        b.stack.back()->text.append(text, (size_t)length);
    } catch (...) {
        b.failed = true;
    }
}

// List items are joined with ", ", as ExifTool printed them.
static void AddTag(XmpTags& tags, const std::string& ns, const std::string& name,
                   const std::string& raw)
{
    std::wstring value = Wide(raw);
    value.erase(std::remove(value.begin(), value.end(), L'\r'), value.end());
    value = Trim(value);
    if (value.empty()) return;
    IsoDate(value);
    for (XmpTag& t : tags)
        if (t.ns == ns && t.name == name) {
            t.value += L", " + value;
            return;
        }
    tags.push_back({ ns, name, value });
}

// ExifTool's flattened names for the structures that hold wanted tags.
static bool StructName(const std::string& ns, const std::string& name,
                       const std::string& field, std::string& out)
{
    if (ns == kNsCore && name == "CreatorContactInfo") {
        static const char* const map[][2] = {
            { "CiAdrExtadr", "CreatorAddress" }, { "CiAdrCity", "CreatorCity" },
            { "CiAdrRegion", "CreatorRegion" }, { "CiAdrPcode", "CreatorPostalCode" },
            { "CiAdrCtry", "CreatorCountry" }, { "CiEmailWork", "CreatorWorkEmail" },
            { "CiTelWork", "CreatorWorkTelephone" }, { "CiUrlWork", "CreatorWorkURL" } };
        for (const auto& m : map)
            if (field == m[0]) {
                out = m[1];
                return true;
            }
    }
    if (ns == kNsExt && name == "Creator" && field == "Identifier") {
        out = "CreatorIdentifier";
        return true;
    }
    return false;
}

static bool IsRdf(const XmlNode& n, const char* name)
{
    return n.ns == kNsRdf && n.name == name;
}

static void Flatten(const XmlNode& n, const std::string& ns, const std::string& name,
                    XmpTags& tags)
{
    for (const XmlAttr& a : n.attrs)
        if (a.ns == kNsRdf && a.name == "resource") {
            AddTag(tags, ns, name, a.value);
            return;
        }
    const XmlNode* body = &n;
    for (const XmlNode& kid : n.kids) {
        if (IsRdf(kid, "Alt")) { // x-default, else the first entry
            const XmlNode* pick = nullptr;
            for (const XmlNode& li : kid.kids) {
                if (!pick) pick = &li;
                for (const XmlAttr& a : li.attrs)
                    if (a.ns == kNsXml && a.name == "lang" && a.value == "x-default")
                        pick = &li;
            }
            if (pick) Flatten(*pick, ns, name, tags);
            return;
        }
        if (IsRdf(kid, "Bag") || IsRdf(kid, "Seq")) {
            for (const XmlNode& li : kid.kids) Flatten(li, ns, name, tags);
            return;
        }
        if (IsRdf(kid, "Description")) body = &kid;
    }
    for (const XmlNode& kid : body->kids)
        if (IsRdf(kid, "value")) {
            Flatten(kid, ns, name, tags);
            return;
        }
    for (const XmlAttr& a : body->attrs)
        if (a.ns == kNsRdf && a.name == "value") {
            AddTag(tags, ns, name, a.value);
            return;
        }

    bool structure = false;
    std::string flat;
    for (const XmlAttr& a : body->attrs) {
        if (a.ns.empty() || a.ns == kNsRdf || a.ns == kNsXml) continue;
        structure = true;
        if (StructName(ns, name, a.name, flat)) AddTag(tags, ns, flat, a.value);
    }
    for (const XmlNode& kid : body->kids) {
        structure = true;
        if (StructName(ns, name, kid.name, flat)) Flatten(kid, ns, flat, tags);
    }
    if (!structure) AddTag(tags, ns, name, n.text);
}

static void Collect(const XmlNode& n, XmpTags& tags)
{
    if (!IsRdf(n, "RDF")) {
        for (const XmlNode& kid : n.kids) Collect(kid, tags);
        return;
    }
    for (const XmlNode& d : n.kids) {
        for (const XmlAttr& a : d.attrs)
            if (!a.ns.empty() && a.ns != kNsRdf && a.ns != kNsXml)
                AddTag(tags, a.ns, a.name, a.value);
        for (const XmlNode& p : d.kids) Flatten(p, p.ns, p.name, tags);
    }
}

static FieldsPtr SelectFields(const XmpTags& tags)
{
    static const struct { const char* ns; const char* name; } wanted[] = {
        { kNsXmp, "Advisory" }, { kNsDc, "Creator" }, { kNsExt, "CreatorIdentifier" },
        { kNsCore, "CreatorAddress" }, { kNsCore, "CreatorCity" },
        { kNsCore, "CreatorRegion" }, { kNsCore, "CreatorPostalCode" },
        { kNsCore, "CreatorCountry" }, { kNsCore, "CreatorWorkEmail" },
        { kNsCore, "CreatorWorkTelephone" }, { kNsCore, "CreatorWorkURL" },
        { kNsDc, "Date" }, { kNsDc, "Description" }, { kNsDc, "Identifier" },
        { kNsDc, "Language" }, { kNsDc, "Source" }, { kNsDc, "Subject" },
        { kNsDc, "Title" }, { kNsDc, "Type" } };

    std::vector<bool> used(tags.size());
    auto fields = std::make_shared<Fields>();
    for (const auto& want : wanted) {
        size_t found = tags.size();
        for (size_t i = 0; i < tags.size(); ++i) // exact namespace wins
            if (tags[i].ns == want.ns && lstrcmpiA(tags[i].name.c_str(), want.name) == 0)
                found = i;
        for (size_t i = 0; found == tags.size() && i < tags.size(); ++i)
            if (lstrcmpiA(tags[i].name.c_str(), want.name) == 0)
                found = i;
        if (found < tags.size() && !used[found]) {
            used[found] = true;
            fields->push_back({ Wide(tags[found].name), tags[found].value });
        }
    }
    return fields;
}

// Returns nullptr if the packet cannot be parsed.
static FieldsPtr ParsePacket(const char* text, size_t size)
{
    const Codecs& c = Codec();
    static const char doctype[] = "<!DOCTYPE";
    if (!c.xml || !size || size > (16u << 20) ||
        std::search(text, text + size, doctype, doctype + 9) != text + size)
        return nullptr;
    XmlBuilder builder;
    builder.stack.push_back(&builder.root);
    std::unique_ptr<XML_ParserStruct, void (__cdecl*)(XML_Parser)>
        parser(c.create(nullptr, '|'), c.destroy);
    if (!parser) return nullptr;
    c.setUser(parser.get(), &builder);
    c.setElements(parser.get(), OnStart, OnEnd);
    c.setText(parser.get(), OnText);
    if (!c.parse(parser.get(), text, (int)size, 1) || builder.failed) return nullptr;
    XmpTags tags;
    Collect(builder.root, tags);
    return SelectFields(tags);
}

static FieldsPtr ScanForXmp(const std::vector<BYTE>& data, bool gif)
{
    const char* const begin = reinterpret_cast<const char*>(data.data());
    const char* const end = begin + data.size();
    auto find = [end](const char* from, const char* what) {
        return std::search(from, end, what, what + strlen(what));
    };
    const char* from = gif ? find(begin, "XMP DataXMP") : begin;
    static const struct { const char* open; const char* close; bool pi; } kinds[] = {
        { "<?xpacket begin=", "<?xpacket end=", true },
        { "<x:xmpmeta", "</x:xmpmeta>", false } };
    FieldsPtr blank; // a valid packet without any displayed field
    for (const auto& k : kinds) {
        for (const char* a = find(from, k.open); a != end; a = find(a + 1, k.open)) {
            const char* b = find(a, k.close);
            if (b == end) break;
            if (k.pi) {
                b = find(b + strlen(k.close), "?>");
                if (b == end) break;
                b += 2;
            } else {
                b += strlen(k.close);
            }
            FieldsPtr fields = ParsePacket(a, (size_t)(b - a));
            if (!fields) continue;
            if (!fields->empty()) return fields;
            blank = fields;
        }
    }
    return blank;
}

static FieldsPtr ExtractFields(const std::vector<BYTE>& data, bool gif)
{
    const Codecs& c = Codec();
    FieldsPtr fields;
    if (!gif && c.exif) {
        char* found = nullptr;
        {
            const ExivLock lock;
            found = c.exivXmp(data.data(), data.size());
        }
        if (found) {
            std::unique_ptr<char, void (__cdecl*)(char*)> packet(found, c.exivFree);
            fields = ParsePacket(found, strlen(found));
        }
    }
    if (!fields || fields->empty()) {
        FieldsPtr scanned = ScanForXmp(data, gif);
        if (scanned && (!fields || !scanned->empty())) fields = scanned;
    }
    auto out = std::make_shared<Fields>();
    if (fields) *out = *fields;
    if (out->empty())
        out->push_back({ L"XMP", fields ? L"packet found, but no displayed fields"
                                        : L"no readable packet found" });
    if (!c.exif)
        out->push_back({ L"Codec", CodecProblem(L"exiv2.dll", c.exifError) +
                                   L" (raw packet scan only)" });
    return out;
}

// ================================================================ XMP worker and cache

enum XmpResult { kXmpOk, kXmpFailed, kXmpNoCodec };
typedef std::shared_ptr<const std::vector<BYTE>> DataPtr;

// One worker for all viewer windows. Never destroyed: the DLL is pinned.
class XmpService {
    struct Job {
        HWND window;
        DataPtr data;
        std::wstring key;
        uint32_t token;
        bool gif;
    };

    CRITICAL_SECTION cs;
    CONDITION_VARIABLE wake;
    std::deque<Job> queue;
    std::map<std::wstring, FieldsPtr> cache;
    HANDLE thread = nullptr;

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
                cached = cache.count(job.key) != 0;
            }
            XmpResult result = cached ? kXmpOk : kXmpFailed;
            FieldsPtr fields;
            try {
                if (!cached) {
                    if (!Codec().xml) {
                        result = kXmpNoCodec;
                    } else {
                        fields = ExtractFields(*job.data, job.gif);
                        result = kXmpOk;
                    }
                }
            } catch (...) {
                result = kXmpFailed;
            }
            Lock lock(cs);
            if (fields) {
                if (cache.size() >= kCacheEntries) cache.clear();
                cache[job.key] = fields;
            }
            PostMessageW(job.window, kXmpReady, job.token, result);
        }
    }

    void Drop(HWND window)
    {
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const Job& j) {
            return j.window == window;
        }), queue.end());
    }

public:
    XmpService()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&wake);
    }

    FieldsPtr Find(const std::wstring& key)
    {
        Lock lock(cs);
        auto it = cache.find(key);
        return it == cache.end() ? nullptr : it->second;
    }

    // Replaces anything this window still had waiting, so jobs never pile up.
    bool Request(HWND window, DataPtr data, const std::wstring& key, uint32_t token,
                 bool gif)
    {
        Lock lock(cs);
        if (!thread) thread = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        if (!thread) return false;
        Drop(window);
        queue.push_back({ window, std::move(data), key, token, gif });
        WakeConditionVariable(&wake);
        return true;
    }

    void Cancel(HWND window)
    {
        Lock lock(cs);
        Drop(window);
    }
};

static XmpService& Xmp()
{
    static XmpService* service = new XmpService;
    return *service;
}

// ================================================================ Images (GDI+ and Media Foundation)

struct Image {
    int width = 0, height = 0;
    std::vector<BYTE> pixels; // top-down BGRA, opaque
};

// Declared here because not every MinGW header set has them.
static const GUID kMfOriginName =
    { 0xfc358288, 0x3cb6, 0x460c, { 0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a } };
static const GUID kMfVideoProcessing =
    { 0xfb394f3d, 0xccf1, 0x42ee, { 0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d } };
static const GUID kMfRotation =
    { 0xc380465d, 0x2271, 0x428c, { 0x9b, 0x83, 0xec, 0xea, 0x3b, 0x4a, 0x85, 0xc1 } };
static const GUID kMfAperture =
    { 0xd7388766, 0x18fe, 0x48c6, { 0xa1, 0x77, 0xee, 0x89, 0x48, 0x67, 0xc8, 0xc4 } };
static const GUID kMfStride =
    { 0x644b4e48, 0x1e02, 0x4516, { 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6 } };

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

static int ExifOrientation(const std::vector<BYTE>& data)
{
    if (!Codec().exif) return 1;
    const ExivLock lock;
    return Codec().exivOrientation(data.data(), data.size());
}

// Applies an EXIF orientation (2 to 8).
static void Orient(Image& img, int o)
{
    if (o < 2 || o > 8) return;
    const int w = img.width, h = img.height;
    const int nw = o >= 5 ? h : w, nh = o >= 5 ? w : h;
    std::vector<BYTE> out(img.pixels.size());
    for (int y = 0; y < nh; ++y) {
        for (int x = 0; x < nw; ++x) {
            int sx = x, sy = y;
            switch (o) {
            case 2: sx = w - 1 - x; break;
            case 3: sx = w - 1 - x; sy = h - 1 - y; break;
            case 4: sy = h - 1 - y; break;
            case 5: sx = y; sy = x; break;
            case 6: sx = y; sy = h - 1 - x; break;
            case 7: sx = w - 1 - y; sy = h - 1 - x; break;
            case 8: sx = w - 1 - y; sy = x; break;
            }
            memcpy(&out[((size_t)y * nw + x) * 4],
                   &img.pixels[((size_t)sy * w + sx) * 4], 4);
        }
    }
    img.pixels.swap(out);
    img.width = nw;
    img.height = nh;
}

static bool DecodeStill(const std::vector<BYTE>& data, Image& img)
{
    static const GUID factoryClsid = // CLSID_WICImagingFactory1
        { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
    IWICImagingFactory* rawFactory = nullptr;
    if (FAILED(CoCreateInstance(factoryClsid, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&rawFactory))))
        return false;
    ComPtr<IWICImagingFactory> factory(rawFactory);

    IWICStream* rawStream = nullptr;
    if (FAILED(factory->CreateStream(&rawStream))) return false;
    ComPtr<IWICStream> stream(rawStream);
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data.data()),
                                            (DWORD)data.size())))
        return false;

    IWICBitmapDecoder* rawDecoder = nullptr;
    if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr,
            WICDecodeMetadataCacheOnDemand, &rawDecoder)))
        return false;
    ComPtr<IWICBitmapDecoder> decoder(rawDecoder);
    IWICBitmapFrameDecode* rawFrame = nullptr;
    if (FAILED(decoder->GetFrame(0, &rawFrame))) return false;
    ComPtr<IWICBitmapFrameDecode> frame(rawFrame);

    IWICFormatConverter* rawConverter = nullptr;
    if (FAILED(factory->CreateFormatConverter(&rawConverter))) return false;
    ComPtr<IWICFormatConverter> converter(rawConverter);
    if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    UINT w = 0, h = 0;
    if (FAILED(converter->GetSize(&w, &h))) return false;
    if (!w || !h || (long long)w > kMaxPixels / h) return false;
    img.pixels.resize((size_t)w * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, (UINT)img.pixels.size(),
                                     img.pixels.data())))
        return false;
    img.width = (int)w;
    img.height = (int)h;

    // Transparency over white.
    for (size_t i = 0; i < img.pixels.size(); i += 4) {
        BYTE* p = &img.pixels[i];
        const unsigned a = p[3];
        if (a == 255) continue;
        for (int k = 0; k < 3; ++k)
            p[k] = (BYTE)((p[k] * a + 255 * (255 - a) + 127) / 255);
        p[3] = 255;
    }
    return true;
}

static bool ReadFirstFrame(const wchar_t* path, const std::vector<BYTE>& data,
                           Image& img, int& orientation)
{
    typedef HRESULT (WINAPI* WrapFn)(IStream*, IMFByteStream**);
    static const HMODULE platform =
        LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const WrapFn wrap = platform ? reinterpret_cast<WrapFn>(reinterpret_cast<void*>(
        GetProcAddress(platform, "MFCreateMFByteStreamOnStream"))) : nullptr;
    ComPtr<IStream> stream(SHCreateMemStream(data.data(), (UINT)data.size()));
    if (!stream || !wrap) return false;
    IMFByteStream* rawBytes = nullptr;
    if (FAILED(wrap(stream.get(), &rawBytes))) return false;
    ComPtr<IMFByteStream> bytes(rawBytes);
    IMFAttributes* rawName = nullptr;
    if (SUCCEEDED(bytes->QueryInterface(IID_PPV_ARGS(&rawName)))) {
        ComPtr<IMFAttributes> name(rawName);
        name->SetString(kMfOriginName, path); // picks the container
    }

    IMFAttributes* rawOptions = nullptr;
    if (FAILED(MFCreateAttributes(&rawOptions, 1))) return false;
    ComPtr<IMFAttributes> options(rawOptions);
    options->SetUINT32(kMfVideoProcessing, TRUE);
    IMFSourceReader* rawReader = nullptr;
    if (FAILED(MFCreateSourceReaderFromByteStream(bytes.get(), options.get(), &rawReader)))
        return false;
    ComPtr<IMFSourceReader> reader(rawReader);
    const DWORD video = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

    IMFMediaType* rawNative = nullptr;
    if (FAILED(reader->GetNativeMediaType(video, 0, &rawNative))) return false;
    ComPtr<IMFMediaType> native(rawNative);
    UINT32 turn = 0;
    if (FAILED(native->GetUINT32(kMfRotation, &turn))) turn = 0;
    orientation = turn == 90 ? 6 : turn == 180 ? 3 : turn == 270 ? 8 : 1;

    IMFMediaType* rawWanted = nullptr;
    if (FAILED(MFCreateMediaType(&rawWanted))) return false;
    ComPtr<IMFMediaType> wanted(rawWanted);
    wanted->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    wanted->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(reader->SetCurrentMediaType(video, nullptr, wanted.get()))) return false;

    ComPtr<IMFSample> sample;
    for (int i = 0; !sample && i < 100; ++i) {
        DWORD flags = 0;
        IMFSample* raw = nullptr;
        if (FAILED(reader->ReadSample(video, 0, nullptr, &flags, nullptr, &raw)))
            return false;
        sample.reset(raw);
        if (!sample && (flags & (MF_SOURCE_READERF_ERROR |
                                 MF_SOURCE_READERF_ENDOFSTREAM)))
            return false;
    }
    if (!sample) return false;

    IMFMediaType* rawType = nullptr;
    if (FAILED(reader->GetCurrentMediaType(video, &rawType))) return false;
    ComPtr<IMFMediaType> type(rawType);
    UINT64 packed = 0;
    if (FAILED(type->GetUINT64(MF_MT_FRAME_SIZE, &packed))) return false;
    const UINT32 w = (UINT32)(packed >> 32), h = (UINT32)packed;
    if (!w || !h || (long long)w > kMaxPixels / h) return false;
    UINT32 left = 0, top = 0, cw = w, ch = h;
    MFVideoArea area = {};
    if (SUCCEEDED(type->GetBlob(kMfAperture, reinterpret_cast<UINT8*>(&area),
                                sizeof(area), nullptr)) &&
        area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        area.Area.cx > 0 && area.Area.cy > 0 &&
        (UINT32)(area.OffsetX.value + area.Area.cx) <= w &&
        (UINT32)(area.OffsetY.value + area.Area.cy) <= h) {
        left = area.OffsetX.value;
        top = area.OffsetY.value;
        cw = area.Area.cx;
        ch = area.Area.cy;
    }
    img.pixels.resize((size_t)cw * ch * 4);

    IMFMediaBuffer* rawBuffer = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&rawBuffer))) return false;
    ComPtr<IMFMediaBuffer> buffer(rawBuffer);
    BYTE* scan = nullptr;
    LONG pitch = 0;
    ComPtr<IMF2DBuffer> flat;
    IMF2DBuffer* rawFlat = nullptr;
    if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(&rawFlat)))) flat.reset(rawFlat);
    if (flat) {
        if (FAILED(flat->Lock2D(&scan, &pitch))) return false;
    } else {
        DWORD length = 0;
        UINT32 stride = 0;
        if (FAILED(type->GetUINT32(kMfStride, &stride))) stride = w * 4;
        if (FAILED(buffer->Lock(&scan, nullptr, &length))) return false;
        pitch = (LONG)stride;
        const size_t step = (size_t)(pitch < 0 ? -pitch : pitch);
        if (step < (size_t)w * 4 || step * h > length) {
            buffer->Unlock();
            return false;
        }
        if (pitch < 0) scan += step * (h - 1);
    }
    for (UINT32 y = 0; y < ch; ++y) {
        BYTE* to = &img.pixels[(size_t)y * cw * 4];
        memcpy(to, scan + (ptrdiff_t)(y + top) * pitch + (size_t)left * 4, (size_t)cw * 4);
        for (UINT32 x = 0; x < cw; ++x) to[x * 4 + 3] = 255;
    }
    if (flat) flat->Unlock2D();
    else buffer->Unlock();
    img.width = (int)cw;
    img.height = (int)ch;
    return true;
}

static bool Decode(const wchar_t* path, const std::vector<BYTE>& data, Image& img)
{
    int orientation = 1;
    if (IsVideo(path)) {
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
        bool ok = false;
        try {
            ok = ReadFirstFrame(path, data, img, orientation);
        } catch (...) {
        }
        MFShutdown();
        if (!ok) return false;
    } else {
        if (!DecodeStill(data, img)) return false;
        orientation = ExifOrientation(data);
    }
    Orient(img, orientation);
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
    bool showOverlay = true;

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
    if (!v->showOverlay || !v->fields || v->fields->empty() ||
        IsRectEmpty(&v->view))
        return;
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
                v->uiDirty = !s.ui;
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
    if (!v->factory) return FALSE;
    Clear(hwnd, v);
    if (!path) return FALSE;
    try {
        auto data = std::make_shared<std::vector<BYTE>>(); // read once, shared
        if (!ReadWholeFile(path, *data) || !Decode(path, *data, v->shown)) {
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
            const bool gif = SameName(PathFindExtensionW(path), L".gif");
            if (!Xmp().Request(hwnd, data, v->key, v->xmpToken, gif)) v->fields.reset();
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

static void RefreshOverlay(HWND hwnd, Viewer* v)
{
    try {
        UpdateOverlay(hwnd, v);
    } catch (...) {
        v->overlay.clear();
        v->overlaySize = {};
    }
    v->unclipped = true; // clip again after the next successful paint
    ClipFrame(hwnd, v);
    Repaint(hwnd);
    UpdateWindow(hwnd);
}

static bool HandleKey(HWND hwnd, Viewer* v, WPARAM key, LPARAM flags, DWORD time)
{
    if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return false;
    if (key == VK_ESCAPE) {
        if (!v->zooming) return false;
        EndZoom(hwnd, v);
        return true;
    }
    if (key == 'I') {
        if (v->shown.pixels.empty()) return false;
        if (!(flags & (1L << 30))) { // ignore auto-repeat
            v->showOverlay = !v->showOverlay;
            RefreshOverlay(hwnd, v);
        }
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
        (NavigationDirection(m->wParam) || m->wParam == VK_ESCAPE ||
         m->wParam == 'I')) {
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
        Clear(hwnd, v); // the file was closed as soon as it was read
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
            if (lp == kXmpNoCodec) {
                const Codecs& c = Codec();
                auto notes = std::make_shared<Fields>();
                notes->push_back({ L"XMP", CodecProblem(L"libexpat.dll", c.xmlError) });
                if (!c.exif)
                    notes->push_back({ L"Codec",
                                       CodecProblem(L"exiv2.dll", c.exifError) });
                v->fields = notes;
            } else if (lp == kXmpOk) {
                v->fields = Xmp().Find(v->key);
            } else {
                v->fields = std::make_shared<Fields>(Fields{
                    { L"XMP", L"extraction failed" } });
            }
        } catch (...) {
            v->fields.reset();
        }
        RefreshOverlay(hwnd, v);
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
        L".jpg;.jpeg;.jpe;.jfif;.png;.bmp;.dib;.gif;.tif;.tiff;.webp;.jxl;.avif;"
        L".mp4;.mov;.mkv;.avi;.wmv";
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
#endif // BUILD_CODEC
