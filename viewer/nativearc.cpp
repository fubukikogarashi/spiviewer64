// Built-in ZIP / RAR / LZH reading (no Susie plug-in needed; LZH: see lzh.cpp)
//   ZIP (.zip, .cbz): miniz          (MIT license)
//   RAR (.rar, .cbr): UnRAR library  (freeware UnRAR license, see thirdparty/unrar/license.txt)
//
// UnRAR source code may be used in any software to handle RAR archives without limitations
// free of charge, but cannot be used to develop RAR (WinRAR) compatible archiver and to
// re-create RAR compression algorithm, which is proprietary. Distribution of modified UnRAR
// source code in separate form or as a part of other software is permitted, provided that
// full text of this paragraph, starting from "UnRAR source code" words, is included in
// license, or in documentation if license is not available, and in source code comments of
// resulting package.
#include "app.h"
#include <list>
#include <map>
#include "miniz.h"
#include "dll.hpp"

namespace {

const uint64_t kMaxEntry = 1024ull * 1024 * 1024;  // 1 GiB per extracted file
const size_t kMaxEntries = 1000000;                 // entries listed of one archive
// Deflate packs at most about 1032:1. An entry claiming a much larger original size is broken: that
// size is not allocated (a few bytes could otherwise make us reserve 1 GiB per thumbnail).
const uint64_t kMaxZipRatio = 1100;

bool FileStamp(const std::wstring& path, uint64_t& size, uint64_t& mtime) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    mtime = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    return true;
}

uint32_t FileTimeToUnix(uint64_t ft) {
    const uint64_t epoch = 116444736000000000ull;
    if (ft <= epoch) return 0;
    uint64_t s = (ft - epoch) / 10000000ull;
    return s > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)s;
}

// ZIP names: UTF-8 when flagged (or when the bytes are valid UTF-8), otherwise the OEM code
// page (CP932 on Japanese Windows).
std::wstring ZipName(const char* s, bool utf8Flag) {
    int len = (int)strlen(s);
    if (len == 0) return std::wstring();
    bool ascii = true;
    for (int i = 0; i < len; i++)
        if ((unsigned char)s[i] >= 0x80) { ascii = false; break; }
    UINT cp = GetOEMCP();
    if (utf8Flag || ascii || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, nullptr, 0) > 0) cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, 0, s, len, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s, len, &w[0], n);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    return w;
}

// ---------------------------------------------------------------------------
// ZIP
// ---------------------------------------------------------------------------
struct ZipArc {
    std::wstring path;
    uint64_t size = 0, mtime = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    mz_zip_archive zip;
    bool ok = false;
    uint64_t lastUse = 0;  // GetTickCount64 of the last request (see ArcJanitor)
    std::mutex m;
    ZipArc() { mz_zip_zero_struct(&zip); }
    ~ZipArc() {
        if (ok) mz_zip_reader_end(&zip);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

size_t ZipRead(void* opaque, mz_uint64 ofs, void* buf, size_t n) {
    HANDLE h = (HANDLE)opaque;
    size_t total = 0;
    while (total < n) {
        OVERLAPPED ov = {};
        uint64_t o = ofs + total;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD want = (DWORD)std::min<size_t>(n - total, 64u << 20), got = 0;
        if (!ReadFile(h, (char*)buf + total, want, &got, &ov) || got == 0) break;
        total += got;
    }
    return total;
}

std::mutex g_zipMutex;
std::list<std::shared_ptr<ZipArc>> g_zips;  // MRU

void StartArcJanitor();
struct ZipTouch {  // marks the end of a request (the ZIP is locked)
    ZipArc* z;
    ~ZipTouch() { z->lastUse = GetTickCount64(); }
};

std::shared_ptr<ZipArc> OpenZip(const std::wstring& path, std::wstring* err) {
    StartArcJanitor();
    uint64_t size = 0, mtime = 0;
    if (!FileStamp(path, size, mtime)) {
        if (err) *err = T("err.cant_open");
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(g_zipMutex);
    for (auto it = g_zips.begin(); it != g_zips.end(); ++it) {
        if (_wcsicmp((*it)->path.c_str(), path.c_str()) == 0) {
            if ((*it)->size == size && (*it)->mtime == mtime) {
                auto z = *it;
                g_zips.erase(it);
                g_zips.push_front(z);
                return z;
            }
            g_zips.erase(it);
            break;
        }
    }
    auto z = std::make_shared<ZipArc>();
    z->path = path;
    z->size = size;
    z->mtime = mtime;
    z->file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (z->file == INVALID_HANDLE_VALUE) {
        if (err) *err = T("err.cant_open");
        return nullptr;
    }
    z->zip.m_pRead = ZipRead;
    z->zip.m_pIO_opaque = z->file;
    if (!mz_zip_reader_init(&z->zip, size, 0)) {
        if (err) *err = T("err.zip_bad");
        return nullptr;
    }
    z->ok = true;
    g_zips.push_front(z);
    while (g_zips.size() > 4) g_zips.pop_back();
    return z;
}

bool ZipList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err) {
    auto z = OpenZip(path, err);
    if (!z) return false;
    std::lock_guard<std::mutex> lk(z->m);
    ZipTouch touch{z.get()};
    mz_uint n = mz_zip_reader_get_num_files(&z->zip);
    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z->zip, i, &st) || st.m_is_directory) continue;
        ArcEntry e;
        e.pos = i;
        e.size = (uint32_t)std::min<mz_uint64>(st.m_uncomp_size, 0xFFFFFFFFu);
        e.time = st.m_time > 0 ? (uint32_t)st.m_time : 0;
        e.name = ZipName(st.m_filename, (st.m_bit_flag & 0x800) != 0);
        if (!e.name.empty()) out.push_back(std::move(e));
        if (out.size() >= kMaxEntries) break;
    }
    return true;
}

bool ZipGet(const std::wstring& path, uint32_t index, std::vector<uint8_t>& out, std::wstring* err) {
    auto z = OpenZip(path, err);
    if (!z) return false;
    std::lock_guard<std::mutex> lk(z->m);
    ZipTouch touch{z.get()};
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(&z->zip, index, &st)) {
        if (err) *err = T("err.arc_no_entry");
        return false;
    }
    if (st.m_is_encrypted) {
        if (err) *err = T("err.zip_password");
        return false;
    }
    if (st.m_uncomp_size > kMaxEntry) {
        if (err) *err = T("err.too_large");
        return false;
    }
    if (st.m_uncomp_size > st.m_comp_size * kMaxZipRatio + (64u << 10)) {
        if (err) *err = T("err.zip_extract");
        return false;
    }
    try {
        out.resize((size_t)st.m_uncomp_size);
    } catch (...) {
        if (err) *err = T("err.no_memory");
        return false;
    }
    if (st.m_uncomp_size == 0) return true;
    if (!mz_zip_reader_extract_to_mem(&z->zip, index, out.data(), out.size(), 0)) {
        if (err) *err = T("err.zip_extract");
        out.clear();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// RAR
// ---------------------------------------------------------------------------
std::atomic<uint64_t> g_aheadTotal{0};  // read-ahead data of all RAR sessions together (max 64 MB)

struct RarSession {
    std::wstring path;
    uint64_t size = 0, mtime = 0;
    HANDLE h = nullptr;
    uint32_t next = 0;  // index of the next header to be read
    std::vector<uint8_t>* sink = nullptr;
    bool overflow = false;
    bool solid = false;
    uint64_t lastUse = 0;  // GetTickCount64 of the last request (idle sessions close the file, see RarJanitor)
    // Solid archives: entries passed on the way to a later one are decompressed anyway, so the
    // most recent ones are kept. Thumbnail workers ask for neighbouring entries in a slightly
    // different order, and would otherwise restart the decompression from the beginning.
    std::map<uint32_t, std::vector<uint8_t>> ahead;
    size_t aheadBytes = 0;
    std::mutex m;
    ~RarSession() {
        Close();
        g_aheadTotal -= aheadBytes;
    }
    void Close() {
        if (h) RARCloseArchive(h);
        h = nullptr;
        next = 0;
    }
    void Keep(uint32_t index, std::vector<uint8_t>&& data) {
        const uint64_t kMaxBytes = 64u << 20;  // for all sessions together
        const size_t kMaxKept = 16;
        if (data.size() > kMaxBytes) return;
        aheadBytes += data.size();
        g_aheadTotal += data.size();
        ahead[index] = std::move(data);
        while (!ahead.empty() && (g_aheadTotal > kMaxBytes || ahead.size() > kMaxKept)) {
            size_t n = ahead.begin()->second.size();  // drop the oldest (lowest index) of this session
            aheadBytes -= n;
            g_aheadTotal -= n;
            ahead.erase(ahead.begin());
        }
    }
    void Take(std::map<uint32_t, std::vector<uint8_t>>::iterator it, std::vector<uint8_t>& out) {
        out = std::move(it->second);
        aheadBytes -= out.size();
        g_aheadTotal -= out.size();
        ahead.erase(it);
    }
};

int CALLBACK RarCallback(UINT msg, LPARAM user, LPARAM p1, LPARAM p2) {
    RarSession* s = (RarSession*)user;
    switch (msg) {
        case UCM_CHANGEVOLUMEW:
        case UCM_CHANGEVOLUME:
            return p2 == RAR_VOL_NOTIFY ? 1 : -1;  // next volume missing: stop
        case UCM_PROCESSDATA:
            if (s && s->sink) {
                if (s->sink->size() + (size_t)p2 > kMaxEntry) {
                    s->overflow = true;
                    return -1;
                }
                const uint8_t* a = (const uint8_t*)p1;
                try {
                    s->sink->insert(s->sink->end(), a, a + (size_t)p2);
                } catch (...) {  // out of memory: the extraction stops (reported as a failure)
                    s->overflow = true;
                    return -1;
                }
            }
            return 1;
        case UCM_NEEDPASSWORD:
        case UCM_NEEDPASSWORDW:
            return -1;  // password protected: not supported
        case UCM_LARGEDICT:
            return 0;   // refuse dictionaries larger than the default limit
    }
    return 0;
}

HANDLE RarOpen(const std::wstring& path, unsigned mode, RarSession* s, std::wstring* err, bool* solid = nullptr) {
    RAROpenArchiveDataEx od = {};
    std::wstring p = path;
    od.ArcNameW = &p[0];
    od.OpenMode = mode;
    od.Callback = RarCallback;
    od.UserData = (LPARAM)s;
    HANDLE h = RAROpenArchiveEx(&od);
    if (!h || od.OpenResult != 0) {
        if (h) RARCloseArchive(h);
        if (err) *err = od.OpenResult == ERAR_MISSING_PASSWORD || od.OpenResult == ERAR_BAD_PASSWORD
                            ? T("err.rar_password")
                            : T("err.rar_bad");
        return nullptr;
    }
    if (solid) *solid = (od.Flags & ROADF_SOLID) != 0;
    return h;
}

bool RarList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err) {
    HANDLE h = RarOpen(path, RAR_OM_LIST, nullptr, err);
    if (!h) return false;
    RARHeaderDataEx hd;
    uint32_t idx = 0;
    int r;
    while ((r = RARReadHeaderEx(h, &(hd = RARHeaderDataEx()))) == 0) {
        if (!(hd.Flags & RHDF_DIRECTORY)) {
            ArcEntry e;
            e.pos = idx;
            uint64_t us = ((uint64_t)hd.UnpSizeHigh << 32) | hd.UnpSize;
            e.size = (uint32_t)std::min<uint64_t>(us, 0xFFFFFFFFu);
            uint64_t ft = ((uint64_t)hd.MtimeHigh << 32) | hd.MtimeLow;
            if (ft == 0) {  // fall back to the DOS time
                FILETIME lft, uft;
                if (DosDateTimeToFileTime(HIWORD(hd.FileTime), LOWORD(hd.FileTime), &lft) &&
                    LocalFileTimeToFileTime(&lft, &uft))
                    ft = ((uint64_t)uft.dwHighDateTime << 32) | uft.dwLowDateTime;
            }
            e.time = FileTimeToUnix(ft);
            e.name = hd.FileNameW;
            for (auto& c : e.name)
                if (c == L'/') c = L'\\';
            if (!e.name.empty()) out.push_back(std::move(e));
            if (out.size() >= kMaxEntries) break;
        }
        idx++;
        if (RARProcessFileW(h, RAR_SKIP, nullptr, nullptr) != 0) break;
    }
    RARCloseArchive(h);
    if (r != ERAR_END_ARCHIVE && r != 0 && out.empty()) {
        if (err) *err = T("err.rar_list");
        return false;
    }
    return true;
}

std::mutex g_rarMutex;
std::list<std::shared_ptr<RarSession>> g_rars;  // MRU

// Sessions keep the archive open at the last position, so extracting entries in order
// (thumbnails, page turning) does not restart a solid archive from the beginning each time.
// Archives left idle are let go, so that they can be deleted, renamed or moved in Explorer (or the
// drive ejected) while spiviewer64 still runs, and their memory is released:
//  - a ZIP: closed and its directory freed after a few idle seconds (opened again when needed);
//  - a RAR: its file is closed after a few idle seconds (the read-ahead data of a solid archive stays,
//    the next request opens the file again), and the session with its read-ahead data is dropped
//    after a minute.
const uint64_t kArcIdleMs = 5000, kRarDropMs = 60000;

void ArcJanitor() {
    for (;;) {
        Sleep(1000);
        const uint64_t now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(g_zipMutex);
            for (auto it = g_zips.begin(); it != g_zips.end();) {
                std::unique_lock<std::mutex> l((*it)->m, std::try_to_lock);  // (one in use is left alone)
                // use_count 1: no request holds it (a request takes it from the list under g_zipMutex)
                if (l.owns_lock() && it->use_count() == 1 && now - (*it)->lastUse >= kArcIdleMs) {
                    l.unlock();
                    it = g_zips.erase(it);  // ~ZipArc closes the file
                } else {
                    ++it;
                }
            }
        }
        std::vector<std::shared_ptr<RarSession>> list;
        {
            std::lock_guard<std::mutex> lk(g_rarMutex);
            list.assign(g_rars.begin(), g_rars.end());
        }
        std::vector<RarSession*> drop;
        for (auto& s : list) {
            std::unique_lock<std::mutex> l(s->m, std::try_to_lock);
            if (!l.owns_lock()) continue;
            if (s->h && now - s->lastUse >= kArcIdleMs) s->Close();
            if (!s->h && now - s->lastUse >= kRarDropMs) drop.push_back(s.get());
        }
        if (!drop.empty()) {
            std::lock_guard<std::mutex> lk(g_rarMutex);
            g_rars.remove_if([&](const std::shared_ptr<RarSession>& s) {
                return std::find(drop.begin(), drop.end(), s.get()) != drop.end() && s.use_count() <= 2;  // list + ours
            });
        }
        list.clear();  // a dropped session is freed here (or by the request still holding it)
    }
}

void StartArcJanitor() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(ArcJanitor).detach(); });
}

std::shared_ptr<RarSession> GetRarSession(const std::wstring& path) {
    StartArcJanitor();
    uint64_t size = 0, mtime = 0;
    FileStamp(path, size, mtime);
    std::lock_guard<std::mutex> lk(g_rarMutex);
    for (auto it = g_rars.begin(); it != g_rars.end(); ++it) {
        if (_wcsicmp((*it)->path.c_str(), path.c_str()) == 0) {
            auto s = *it;
            g_rars.erase(it);
            if (s->size == size && s->mtime == mtime) {
                g_rars.push_front(s);
                return s;
            }
            break;
        }
    }
    auto s = std::make_shared<RarSession>();
    s->path = path;
    s->size = size;
    s->mtime = mtime;
    g_rars.push_front(s);
    while (g_rars.size() > 4) g_rars.pop_back();
    return s;
}

bool RarGet(const std::wstring& path, uint32_t index, std::vector<uint8_t>& out, std::wstring* err) {
    auto s = GetRarSession(path);
    std::lock_guard<std::mutex> lk(s->m);
    struct Touch {
        RarSession* s;
        ~Touch() { s->lastUse = GetTickCount64(); }  // when this request is done (still locked)
    } touch{s.get()};
    auto hit = s->ahead.find(index);
    if (hit != s->ahead.end()) {
        s->Take(hit, out);
        return true;
    }
    if (!s->h || index < s->next) {
        s->Close();
        s->h = RarOpen(path, RAR_OM_EXTRACT, s.get(), err, &s->solid);
        if (!s->h) return false;
    }
    RARHeaderDataEx hd;
    for (;;) {
        hd = RARHeaderDataEx();
        int r = RARReadHeaderEx(s->h, &hd);
        if (r != 0) {
            s->Close();
            if (err) *err = T("err.arc_no_entry");
            return false;
        }
        uint32_t cur = s->next++;
        if (cur != index && s->solid && !(hd.Flags & (RHDF_DIRECTORY | RHDF_ENCRYPTED)) && !s->ahead.count(cur)) {
            // skipping costs the same as extracting here: keep the data for a later request
            std::vector<uint8_t> tmp;
            s->sink = &tmp;
            s->overflow = false;
            int pr = RARProcessFileW(s->h, RAR_TEST, nullptr, nullptr);
            s->sink = nullptr;
            if (pr != 0) {
                s->Close();
                if (err) *err = T("err.rar_read");
                return false;
            }
            s->Keep(cur, std::move(tmp));
            continue;
        }
        if (cur != index) {
            if (RARProcessFileW(s->h, RAR_SKIP, nullptr, nullptr) != 0) {
                s->Close();
                if (err) *err = T("err.rar_read");
                return false;
            }
            continue;
        }
        if (hd.Flags & RHDF_ENCRYPTED) {
            RARProcessFileW(s->h, RAR_SKIP, nullptr, nullptr);
            if (err) *err = T("err.rar_password");
            return false;
        }
        out.clear();
        s->sink = &out;
        s->overflow = false;
        int pr = RARProcessFileW(s->h, RAR_TEST, nullptr, nullptr);  // decompress to the callback only
        s->sink = nullptr;
        if (pr != 0) {
            s->Close();
            out.clear();
            if (err) *err = s->overflow ? T("err.too_large") : T("err.rar_extract");
            return false;
        }
        return true;
    }
}

bool IsZipExt(const std::wstring& e) { return e == L"zip" || e == L"cbz"; }
bool IsLzhExt(const std::wstring& e) { return e == L"lzh" || e == L"lha" || e == L"lzs"; }  // .lzs: LArc
bool IsRarExt(const std::wstring& e) { return e == L"rar" || e == L"cbr"; }

}  // namespace


bool IsNativeArchiveExt(const std::wstring& ext) { return IsZipExt(ext) || IsRarExt(ext) || IsLzhExt(ext); }
bool IsZipOrRarExt(const std::wstring& ext) { return IsZipExt(ext) || IsRarExt(ext); }

bool NativeArchiveList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err, bool pluginTried) {
    out.clear();
    std::wstring e = ExtOf(path);
    if (IsZipExt(e)) return ZipList(path, out, err);
    if (IsRarExt(e)) return RarList(path, out, err);
    if (IsLzhExt(e)) {
        // Old methods (-lh1- etc.) are not built in: leave such archives to a plug-in when one
        // exists and has not been asked yet.
        if (!pluginTried && g_spi.IsArchiveExt(e) && !LzhSupportedOnly(path)) {
            if (err) *err = T("err.builtin_method");
            return false;
        }
        return LzhList(path, out, err);
    }
    return false;
}

bool NativeArchiveGet(const std::wstring& path, uint32_t pos, std::vector<uint8_t>& out, std::wstring* err) {
    std::wstring e = ExtOf(path);
    if (IsZipExt(e)) return ZipGet(path, pos, out, err);
    if (IsRarExt(e)) return RarGet(path, pos, out, err);
    if (IsLzhExt(e)) return LzhGet(path, pos, out, err);
    return false;
}
