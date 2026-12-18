// spihost32.exe - 32-bit Susie plug-in host for spiviewer64
//
// Loads 32-bit Susie plug-ins (*.spi) and serves decode / archive requests
// from the 64-bit viewer over anonymous pipes (stdin / stdout).
// The process is started and, if a plug-in crashes, restarted by the viewer.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <list>
#include <algorithm>
#include "../common/protocol.h"

using namespace proto;

// ---------------------------------------------------------------------------
// Susie plug-in API (all __stdcall)
// ---------------------------------------------------------------------------
typedef int(WINAPI* PFN_GetPluginInfo)(int infono, LPSTR buf, int buflen);
typedef int(WINAPI* PFN_IsSupported)(LPCSTR filename, DWORD dw);
typedef int(WINAPI* PFN_GetPicture)(LPCSTR buf, LONG len, UINT flag, HANDLE* pHBInfo, HANDLE* pHBm,
                                    void* progress, LONG lData);
typedef int(WINAPI* PFN_GetArchiveInfo)(LPCSTR buf, LONG len, UINT flag, HLOCAL* lphInf);
typedef int(WINAPI* PFN_GetFile)(LPCSTR src, LONG len, LPSTR dest, UINT flag, void* progress, LONG lData);

#pragma pack(push, 1)
struct SpiFileInfo {
    BYTE method[8];
    DWORD position;
    DWORD compsize;
    DWORD filesize;
    LONG timestamp;  // susie_time_t (32-bit)
    char path[200];
    char filename[200];
    DWORD crc;
};
#pragma pack(pop)
static_assert(sizeof(SpiFileInfo) == 428, "Susie fileInfo must be 428 bytes");

static int WINAPI ProgressCb(int, int, LONG) { return 0; }  // 0 = continue

struct Plugin {
    std::wstring file;
    HMODULE mod = nullptr;
    uint32_t type = PT_IMAGE;
    std::string desc;  // UTF-8
    std::vector<std::pair<std::string, std::string>> filters;
    PFN_GetPluginInfo GetPluginInfo = nullptr;
    PFN_IsSupported IsSupported = nullptr;
    PFN_GetPicture GetPicture = nullptr;
    PFN_GetArchiveInfo GetArchiveInfo = nullptr;
    PFN_GetFile GetFile = nullptr;
};

struct ArcCache {
    std::wstring path;
    std::string apath;  // ANSI path given to the plug-in
    FILETIME mtime;
    uint64_t size;
    size_t plugin;
    std::vector<SpiFileInfo> entries;
};

static std::vector<Plugin> g_plugins;
static std::list<ArcCache> g_arcs;  // MRU
static HANDLE g_in = nullptr, g_out = nullptr;

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------
static std::wstring U8ToW(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string WToU8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring AnsiToW(const char* s, size_t len) {
    if (len == 0) return std::wstring();
    int n = MultiByteToWideChar(CP_ACP, 0, s, (int)len, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, (int)len, &w[0], n);
    return w;
}
static std::string AnsiToU8(const char* s) { return WToU8(AnsiToW(s, strlen(s))); }

// Convert to the ANSI code page; returns false if any character could not be represented.
static bool WToAnsiExact(const std::wstring& w, std::string& out) {
    out.clear();
    if (w.empty()) return true;
    const bool utf8 = GetACP() == CP_UTF8;
    BOOL used = FALSE;
    DWORD flags = utf8 ? 0 : WC_NO_BEST_FIT_CHARS;
    int n = WideCharToMultiByte(CP_ACP, flags, w.data(), (int)w.size(), nullptr, 0, nullptr, utf8 ? nullptr : &used);
    if (n <= 0) return false;
    out.resize(n);
    used = FALSE;
    WideCharToMultiByte(CP_ACP, flags, w.data(), (int)w.size(), &out[0], n, nullptr, utf8 ? nullptr : &used);
    return !used;
}
static std::string WToAnsiLossy(const std::wstring& w) {
    std::string s;
    if (w.empty()) return s;
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    s.resize(n);
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
// Plug-ins only take ANSI paths. Fall back to the 8.3 short name for paths
// containing characters outside the ANSI code page.
static bool ToAnsiPath(const std::wstring& w, std::string& out) {
    if (WToAnsiExact(w, out) && out.size() < MAX_PATH) return true;
    std::vector<wchar_t> sb(32768);
    DWORD r = GetShortPathNameW(w.c_str(), sb.data(), (DWORD)sb.size());
    if (r > 0 && r < sb.size()) {
        if (WToAnsiExact(std::wstring(sb.data(), r), out) && out.size() < MAX_PATH) return true;
    }
    return false;
}
static std::wstring FileNameOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------
static void SendResp(uint32_t status, const void* data, uint64_t len) {
    Header h{status, 0, len};
    if (!WriteAll(g_out, &h, sizeof h)) ExitProcess(2);
    if (len && !WriteAll(g_out, data, len)) ExitProcess(2);
}
static void SendError(uint32_t status, const std::wstring& msg) {
    std::string s = WToU8(msg);
    SendResp(status, s.data(), s.size());
}

// ---------------------------------------------------------------------------
// Plug-in loading
// ---------------------------------------------------------------------------
static FARPROC GetProc(HMODULE m, const char* name, int argBytes) {
    FARPROC p = GetProcAddress(m, name);
    if (p) return p;
    char dec[96];
    wsprintfA(dec, "_%s@%d", name, argBytes);
    return GetProcAddress(m, dec);
}

static void UnloadPlugins() {
    g_arcs.clear();
    for (auto& p : g_plugins)
        if (p.mod) FreeLibrary(p.mod);
    g_plugins.clear();
}

static void LoadPlugins(const std::wstring& dirIn) {
    UnloadPlugins();
    std::wstring dir = dirIn;
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty()) return;
    SetDllDirectoryW(dir.c_str());
    SetCurrentDirectoryW(dir.c_str());

    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.spi").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(files.begin(), files.end(),
              [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });

    for (const auto& f : files) {
        std::wstring full = dir + L"\\" + f;
        HMODULE m = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) continue;
        Plugin p;
        p.file = f;
        p.mod = m;
        p.GetPluginInfo = (PFN_GetPluginInfo)GetProc(m, "GetPluginInfo", 12);
        p.IsSupported = (PFN_IsSupported)GetProc(m, "IsSupported", 8);
        if (!p.GetPluginInfo || !p.IsSupported) { FreeLibrary(m); continue; }

        char buf[1024] = {0};
        if (p.GetPluginInfo(0, buf, sizeof(buf) - 1) <= 0) { FreeLibrary(m); continue; }
        std::string ver(buf);
        bool ok = false;
        if (ver.size() >= 4 && ver.compare(2, 2, "IN") == 0) {
            p.type = PT_IMAGE;
            p.GetPicture = (PFN_GetPicture)GetProc(m, "GetPicture", 28);
            ok = p.GetPicture != nullptr;
        } else if (ver.size() >= 4 && ver.compare(2, 2, "AM") == 0) {
            p.type = PT_ARCHIVE;
            p.GetArchiveInfo = (PFN_GetArchiveInfo)GetProc(m, "GetArchiveInfo", 16);
            p.GetFile = (PFN_GetFile)GetProc(m, "GetFile", 24);
            ok = p.GetArchiveInfo && p.GetFile;
        }
        if (!ok) { FreeLibrary(m); continue; }

        memset(buf, 0, sizeof buf);
        if (p.GetPluginInfo(1, buf, sizeof(buf) - 1) > 0) p.desc = AnsiToU8(buf);
        for (int i = 2; i < 512; i += 2) {
            char e[1024] = {0}, d[1024] = {0};
            if (p.GetPluginInfo(i, e, sizeof(e) - 1) <= 0) break;
            p.GetPluginInfo(i + 1, d, sizeof(d) - 1);
            p.filters.emplace_back(AnsiToU8(e), AnsiToU8(d));
        }
        g_plugins.push_back(std::move(p));
    }
}

static void HandleLoadPlugins(Reader& r) {
    std::wstring dir = U8ToW(r.str());
    if (!r.ok) { SendError(ST_BADREQ, L"bad request"); return; }
    LoadPlugins(dir);
    Writer w;
    w.u32((uint32_t)g_plugins.size());
    for (const auto& p : g_plugins) {
        w.u32(p.type);
        w.str(WToU8(p.file));
        w.str(p.desc);
        w.u32((uint32_t)p.filters.size());
        for (const auto& f : p.filters) {
            w.str(f.first);
            w.str(f.second);
        }
    }
    SendResp(ST_OK, w.b.data(), w.b.size());
}

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------
static const size_t kHeadSize = 2048;
static const size_t kPad = 4096;  // zero padding after buffers handed to plug-ins

static bool ReadHead(const std::wstring& path, std::vector<char>& head) {
    head.assign(kHeadSize + kPad, 0);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD rd = 0;
    ReadFile(f, head.data(), (DWORD)kHeadSize, &rd, nullptr);
    CloseHandle(f);
    return true;
}

static bool ReadWhole(const std::wstring& path, std::vector<char>& data, size_t& len) {
    len = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 0x40000000LL) { CloseHandle(f); return false; }
    try {
        data.assign((size_t)sz.QuadPart + kPad, 0);
    } catch (...) {
        CloseHandle(f);
        return false;
    }
    size_t total = 0;
    while (total < (size_t)sz.QuadPart) {
        DWORD rd = 0;
        if (!ReadFile(f, data.data() + total, (DWORD)((size_t)sz.QuadPart - total), &rd, nullptr) || rd == 0) break;
        total += rd;
    }
    CloseHandle(f);
    len = total;
    return total == (size_t)sz.QuadPart;
}

// ---------------------------------------------------------------------------
// Image decoding
// ---------------------------------------------------------------------------
static void FreeHandles(HANDLE& hi, HANDLE& hb) {
    if (hi) { LocalFree(hi); hi = nullptr; }
    if (hb) { LocalFree(hb); hb = nullptr; }
}

// Bytes readable at p (in its committed memory region, up to `cap`): a block a plug-in returned whose size
// LocalSize does not tell (not from LocalAlloc) is never read past its memory.
static size_t ReadableBytes(const void* p, size_t cap) {
    size_t total = 0;
    const uint8_t* q = (const uint8_t*)p;
    while (total < cap) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(q + total, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            break;
        const size_t inRegion = (size_t)((const uint8_t*)mi.BaseAddress + mi.RegionSize - (q + total));
        total += inRegion;
    }
    return std::min(total, cap);
}

// Size of a block a plug-in allocated (LocalSize; for anything else, what is readable there).
static size_t BlockSize(HANDLE h, const void* p, size_t cap) {
    const size_t n = LocalSize(h);
    return n ? std::min(n, ReadableBytes(p, cap)) : ReadableBytes(p, cap);
}

// Bytes a DIB needs for its pixels (uncompressed formats), 0 when the header cannot be checked.
static uint64_t DibBitsBytes(const BITMAPINFOHEADER& h, LONG w, LONG lines) {
    if ((h.biCompression == BI_RLE8 && h.biBitCount == 8) || (h.biCompression == BI_RLE4 && h.biBitCount == 4))
        return h.biSizeImage;  // run-length coded: the size the header gives
    if (h.biCompression != BI_RGB && h.biCompression != BI_BITFIELDS) return 0;
    const uint64_t stride = (((uint64_t)w * h.biBitCount + 31) / 32) * 4;
    return stride * (uint64_t)lines;
}

// Converts the plug-in's DIB to 32bpp top-down BGRA and sends it. Returns false (nothing sent) on failure.
// The header and the pixels come from the plug-in: they are checked against the memory readable there
// first, so that a broken plug-in result cannot make GDI read beyond it.
static bool SendDib(HANDLE hInfo, HANDLE hBm) {
    BITMAPINFO* bi = (BITMAPINFO*)LocalLock(hInfo);
    void* bits = LocalLock(hBm);
    bool sent = false;
    // (what is readable there, not LocalSize: some plug-ins allocate the last row a little short, which
    // GDI has always read through without harm; only reading beyond committed memory is refused)
    const size_t infoSize = bi ? ReadableBytes(bi, 1u << 20) : 0;
    const size_t bitsSize = bits ? ReadableBytes(bits, (size_t)1 << 31) : 0;
    if (bi && bits && infoSize >= sizeof(BITMAPINFOHEADER) && bi->bmiHeader.biSize >= sizeof(BITMAPINFOHEADER) &&
        bi->bmiHeader.biSize <= infoSize) {
        LONG w = bi->bmiHeader.biWidth;
        LONG hh = bi->bmiHeader.biHeight;
        LONG h = hh < 0 ? -hh : hh;
        const BITMAPINFOHEADER& bh = bi->bmiHeader;
        // color table (1 / 4 / 8 bits: up to 2^bits entries) and BI_BITFIELDS masks after the header
        uint64_t colors = bh.biClrUsed ? bh.biClrUsed : (bh.biBitCount <= 8 ? (1ull << bh.biBitCount) : 0);
        if (bh.biBitCount > 8 && bh.biClrUsed == 0) colors = 0;
        const uint64_t tableEnd = (uint64_t)bh.biSize + colors * 4 + (bh.biCompression == BI_BITFIELDS && bh.biSize == 40 ? 12 : 0);
        const uint64_t need = (w > 0 && h > 0) ? DibBitsBytes(bh, w, h) : 0;
        const bool known = bh.biBitCount == 1 || bh.biBitCount == 4 || bh.biBitCount == 8 || bh.biBitCount == 16 ||
                           bh.biBitCount == 24 || bh.biBitCount == 32;
        if (known && need && need <= bitsSize && tableEnd <= infoSize && w > 0 && h > 0 && (uint64_t)w * (uint64_t)h <= (1ull << 28)) {
            BITMAPINFO tbi = {};
            tbi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            tbi.bmiHeader.biWidth = w;
            tbi.bmiHeader.biHeight = -h;
            tbi.bmiHeader.biPlanes = 1;
            tbi.bmiHeader.biBitCount = 32;
            tbi.bmiHeader.biCompression = BI_RGB;
            void* tb = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP hbm = CreateDIBSection(dc, &tbi, DIB_RGB_COLORS, &tb, nullptr, 0);
            if (hbm && tb) {
                int lines = SetDIBits(dc, hbm, 0, (UINT)h, bits, bi, DIB_RGB_COLORS);
                GdiFlush();
                if (lines > 0) {
                    uint32_t* px = (uint32_t*)tb;
                    size_t n = (size_t)w * (size_t)h;
                    for (size_t i = 0; i < n; i++) px[i] |= 0xFF000000u;
                    Header hd{ST_OK, 0, 8 + (uint64_t)n * 4};
                    uint32_t wh[2] = {(uint32_t)w, (uint32_t)h};
                    if (!WriteAll(g_out, &hd, sizeof hd) || !WriteAll(g_out, wh, 8) || !WriteAll(g_out, tb, (uint64_t)n * 4))
                        ExitProcess(2);
                    sent = true;
                }
            }
            if (hbm) DeleteObject(hbm);
            DeleteDC(dc);
        }
    }
    if (bi) LocalUnlock(hInfo);
    if (bits) LocalUnlock(hBm);
    return sent;
}

static void HandleDecodeFile(Reader& r) {
    std::wstring path = U8ToW(r.str());
    if (!r.ok) { SendError(ST_BADREQ, L"bad request"); return; }
    std::vector<char> head;
    if (!ReadHead(path, head)) { SendError(ST_FAILED, L"host.cant_open"); return; }
    std::string apath;
    bool hasA = ToAnsiPath(path, apath);
    std::string nameA = hasA ? apath : WToAnsiLossy(FileNameOf(path));

    std::vector<char> whole;
    size_t wholeLen = 0;
    bool wholeTried = false;
    bool anySupported = false;
    for (auto& p : g_plugins) {
        if (p.type != PT_IMAGE) continue;
        if (!p.IsSupported(nameA.c_str(), (DWORD)(uintptr_t)head.data())) continue;
        anySupported = true;
        HANDLE hi = nullptr, hb = nullptr;
        int ret = -1;
        if (hasA) ret = p.GetPicture(apath.c_str(), 0, 0, &hi, &hb, (void*)ProgressCb, 0);
        if (ret != 0 || !hi || !hb) {
            FreeHandles(hi, hb);
            if (!wholeTried) { wholeTried = true; ReadWhole(path, whole, wholeLen); }
            if (wholeLen > 0) ret = p.GetPicture(whole.data(), (LONG)wholeLen, 1, &hi, &hb, (void*)ProgressCb, 0);
        }
        if (ret == 0 && hi && hb) {
            bool ok = SendDib(hi, hb);
            FreeHandles(hi, hb);
            if (ok) return;
        } else {
            FreeHandles(hi, hb);
        }
    }
    SendError(anySupported ? ST_FAILED : ST_UNSUPPORTED,
              anySupported ? L"host.plugin_failed" : L"host.no_image_plugin");
}

static void HandleDecodeMem(Reader& r) {
    std::wstring hint = U8ToW(r.str());
    if (!r.ok) { SendError(ST_BADREQ, L"bad request"); return; }
    size_t len = 0;
    const uint8_t* data = r.rest(len);
    if (len == 0) { SendError(ST_FAILED, L"host.empty_data"); return; }
    std::vector<char> buf;
    try {
        buf.assign(len + kPad, 0);
    } catch (...) {
        SendError(ST_FAILED, L"host.no_memory");
        return;
    }
    memcpy(buf.data(), data, len);
    std::string nameA = WToAnsiLossy(FileNameOf(hint));
    bool anySupported = false;
    for (auto& p : g_plugins) {
        if (p.type != PT_IMAGE) continue;
        if (!p.IsSupported(nameA.c_str(), (DWORD)(uintptr_t)buf.data())) continue;
        anySupported = true;
        HANDLE hi = nullptr, hb = nullptr;
        int ret = p.GetPicture(buf.data(), (LONG)len, 1, &hi, &hb, (void*)ProgressCb, 0);
        if (ret == 0 && hi && hb) {
            bool ok = SendDib(hi, hb);
            FreeHandles(hi, hb);
            if (ok) return;
        } else {
            FreeHandles(hi, hb);
        }
    }
    SendError(anySupported ? ST_FAILED : ST_UNSUPPORTED,
              anySupported ? L"host.plugin_failed" : L"host.no_image_plugin");
}

// ---------------------------------------------------------------------------
// Archives
// ---------------------------------------------------------------------------
static ArcCache* OpenArchive(const std::wstring& path, std::wstring& err) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) { err = L"host.cant_open"; return nullptr; }
    uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    for (auto it = g_arcs.begin(); it != g_arcs.end(); ++it) {
        if (_wcsicmp(it->path.c_str(), path.c_str()) == 0) {
            if (CompareFileTime(&it->mtime, &fa.ftLastWriteTime) == 0 && it->size == size) {
                g_arcs.splice(g_arcs.begin(), g_arcs, it);
                return &g_arcs.front();
            }
            g_arcs.erase(it);
            break;
        }
    }
    std::string apath;
    if (!ToAnsiPath(path, apath)) {
        err = L"host.bad_path";
        return nullptr;
    }
    std::vector<char> head;
    if (!ReadHead(path, head)) { err = L"host.cant_open"; return nullptr; }
    bool anySupported = false;
    for (size_t i = 0; i < g_plugins.size(); i++) {
        Plugin& p = g_plugins[i];
        if (p.type != PT_ARCHIVE) continue;
        if (!p.IsSupported(apath.c_str(), (DWORD)(uintptr_t)head.data())) continue;
        anySupported = true;
        HLOCAL hinf = nullptr;
        int ret = p.GetArchiveInfo(apath.c_str(), 0, 0, &hinf);
        if (!hinf) continue;
        std::vector<SpiFileInfo> entries;
        SpiFileInfo* fi = (SpiFileInfo*)LocalLock(hinf);
        if (fi) {
            // (never beyond the block: LocalSize, or the readable memory when the plug-in used another allocator)
            size_t cap = std::min<size_t>(BlockSize(hinf, fi, sizeof(SpiFileInfo) * 1000000) / sizeof(SpiFileInfo), 1000000);
            for (size_t k = 0; k < cap && fi[k].method[0] != 0; k++) entries.push_back(fi[k]);
            LocalUnlock(hinf);
        }
        LocalFree(hinf);
        if (ret != 0 && entries.empty()) continue;
        ArcCache c;
        c.path = path;
        c.apath = apath;
        c.mtime = fa.ftLastWriteTime;
        c.size = size;
        c.plugin = i;
        c.entries.swap(entries);
        g_arcs.push_front(std::move(c));
        while (g_arcs.size() > 8) g_arcs.pop_back();
        return &g_arcs.front();
    }
    err = anySupported ? L"host.arc_failed" : L"host.no_arc_plugin";
    return nullptr;
}

static std::wstring EntryName(const SpiFileInfo& e) {
    std::wstring dir = AnsiToW(e.path, strnlen(e.path, sizeof e.path));
    std::wstring name = AnsiToW(e.filename, strnlen(e.filename, sizeof e.filename));
    if (dir.empty()) return name;
    wchar_t c = dir.back();
    if (c == L'\\' || c == L'/') return dir + name;
    return dir + L"\\" + name;
}

static void HandleArcList(Reader& r) {
    std::wstring path = U8ToW(r.str());
    if (!r.ok) { SendError(ST_BADREQ, L"bad request"); return; }
    std::wstring err;
    ArcCache* a = OpenArchive(path, err);
    if (!a) { SendError(ST_UNSUPPORTED, err); return; }
    Writer w;
    std::vector<const SpiFileInfo*> files;
    for (const auto& e : a->entries) {
        size_t fl = strnlen(e.filename, sizeof e.filename);
        if (fl == 0) continue;  // directory entry
        files.push_back(&e);
    }
    w.u32((uint32_t)files.size());
    for (const SpiFileInfo* e : files) {
        w.u32(e->position);
        w.u32(e->filesize);
        w.u32((uint32_t)e->timestamp);
        w.str(WToU8(EntryName(*e)));
    }
    SendResp(ST_OK, w.b.data(), w.b.size());
}

static void HandleArcGet(Reader& r) {
    std::wstring path = U8ToW(r.str());
    uint32_t pos = r.u32();
    if (!r.ok) { SendError(ST_BADREQ, L"bad request"); return; }
    std::wstring err;
    ArcCache* a = OpenArchive(path, err);
    if (!a) { SendError(ST_FAILED, err); return; }
    const SpiFileInfo* ent = nullptr;
    for (const auto& e : a->entries)
        if (e.position == pos) { ent = &e; break; }
    if (!ent) { SendError(ST_FAILED, L"host.arc_no_entry"); return; }
    Plugin& p = g_plugins[a->plugin];
    HLOCAL hout = nullptr;
    int ret = p.GetFile(a->apath.c_str(), (LONG)pos, (LPSTR)&hout, 0x0100, (void*)ProgressCb, 0);
    if (ret != 0 || !hout) {
        if (hout) LocalFree(hout);
        SendError(ST_FAILED, L"host.arc_extract_failed");
        return;
    }
    const void* data = LocalLock(hout);
    size_t cap = data ? std::min<size_t>(LocalSize(hout), ReadableBytes(data, kMaxPayload)) : 0;
    size_t n = ent->filesize;
    if (n == 0 || n > cap) n = cap;
    if (data) {
        SendResp(ST_OK, data, n);
        LocalUnlock(hout);
    } else {
        SendError(ST_FAILED, L"host.no_extract_data");
    }
    LocalFree(hout);
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!g_in || !g_out || g_in == INVALID_HANDLE_VALUE || g_out == INVALID_HANDLE_VALUE) return 1;

    // Keep plug-ins (and their C runtimes) away from our protocol pipes.
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr);
    SetStdHandle(STD_INPUT_HANDLE, nul);
    SetStdHandle(STD_OUTPUT_HANDLE, nul);
    SetStdHandle(STD_ERROR_HANDLE, nul);
    CoInitialize(nullptr);

    for (;;) {
        Header h;
        if (!ReadAll(g_in, &h, sizeof h)) break;
        if (h.len > kMaxPayload) break;
        std::vector<uint8_t> payload;
        try {
            payload.resize((size_t)h.len);
        } catch (...) {
            break;
        }
        if (h.len && !ReadAll(g_in, payload.data(), h.len)) break;
        Reader r(payload.data(), payload.size());
        switch (h.code) {
            case CMD_LOAD_PLUGINS: HandleLoadPlugins(r); break;
            case CMD_DECODE_FILE: HandleDecodeFile(r); break;
            case CMD_DECODE_MEM: HandleDecodeMem(r); break;
            case CMD_ARC_LIST: HandleArcList(r); break;
            case CMD_ARC_GET: HandleArcGet(r); break;
            case CMD_PING: SendResp(ST_OK, nullptr, 0); break;
            default: SendError(ST_BADREQ, L"unknown command"); break;
        }
    }
    // Some plug-ins misbehave in DLL_PROCESS_DETACH; skip unloading.
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
