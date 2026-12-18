// Thumbnail cache files (*.spz)
//   folder catalog : <folder>\_thumbnail.spz
//   archive catalog: <archive file>.spz   (next to the archive)
//
// Format (little endian):
//   "SPZ1" u32 version(1) u32 thumbSize u32 bgColor u32 count
//   count * { u32 keyLen, key (UTF-8), u64 fileSize, u64 fileTime, u32 flags, u32 dataLen, data (JPEG) }
//   flags bit0 = thumbnail could not be created (do not retry until the file changes)
//   flags bits 8..11 = bookmark (しおり) (0 = none, 2..13 = its color: see app.h).
//   An entry may carry only a bookmark (dataLen 0, bit0 clear): the image has a bookmark but no
//   thumbnail yet.
#include "app.h"

static const uint32_t kVersion = 1;

std::wstring ThumbCachePath(const Collection& c) {
    if (c.source.empty()) return std::wstring();
    if (c.isArchive) return c.source + L".spz";
    return JoinPath(c.source, L"_thumbnail.spz");
}

std::wstring ThumbKey(const Item& it) { return it.name; }

// ---------------------------------------------------------------------------
// Where .spz files may not be written
//   - the root of the drive Windows is installed on (C:\ itself)
//   - these folders at the root of that drive (and everything inside)
//   - any hidden folder (and everything inside), e.g. AppData
//   - the Recycle Bin folder of every drive (and everything inside)
// ---------------------------------------------------------------------------
static std::wstring FullPathOf(const std::wstring& p) {
    DWORD n = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (n == 0) return p;
    std::wstring r(n, L'\0');
    DWORD m = GetFullPathNameW(p.c_str(), n, &r[0], nullptr);
    if (m == 0 || m >= n) return p;
    r.resize(m);
    for (auto& c : r)
        if (c == L'/') c = L'\\';
    return StripSlash(r);
}

static bool IsUnder(const std::wstring& dir, const std::wstring& top) {  // dir == top or inside it
    if (dir.size() < top.size() || _wcsnicmp(dir.c_str(), top.c_str(), top.size()) != 0) return false;
    return dir.size() == top.size() || dir[top.size()] == L'\\';
}

bool ThumbCacheAllowedInDir(const std::wstring& dirIn) {
    if (dirIn.empty()) return false;
    const std::wstring dir = FullPathOf(StripLongPrefix(dirIn));

    // 1) system folders of the Windows drive
    wchar_t win[MAX_PATH] = {0};
    UINT wl = GetSystemWindowsDirectoryW(win, MAX_PATH);
    if (wl == 0 || wl >= MAX_PATH) wl = GetWindowsDirectoryW(win, MAX_PATH);
    std::wstring winDir = (wl > 0 && wl < MAX_PATH) ? StripSlash(win) : std::wstring(L"C:\\Windows");
    std::wstring drive = winDir.size() >= 2 && winDir[1] == L':' ? winDir.substr(0, 2) : std::wstring(L"C:");
    static const wchar_t* kBlocked[] = {L"Windows", L"Temp", L"Program Files", L"Program Files (x86)", L"ProgramData",
                                        L"AMD", L"Intel", L"NVIDIA", L"Logs", L"PerfLogs", L"uninstall"};
    // the root of that drive itself (C:\ — its sub folders other than the ones below are allowed)
    if (_wcsicmp(dir.c_str(), drive.c_str()) == 0 || _wcsicmp(dir.c_str(), (drive + L"\\").c_str()) == 0) return false;
    for (const wchar_t* b : kBlocked)
        if (IsUnder(dir, drive + L"\\" + b)) return false;
    if (IsUnder(dir, winDir)) return false;  // Windows installed under another name

    // 2) hidden folders: the folder itself or any folder above it (drive / share roots excluded,
    //    they often carry the hidden + system attributes)
    std::wstring root;
    if (dir.size() >= 2 && dir[1] == L':') {
        root = dir.substr(0, 2);
    } else if (dir.compare(0, 2, L"\\\\") == 0) {  // \\server\share
        size_t a = dir.find(L'\\', 2);
        size_t b = a == std::wstring::npos ? std::wstring::npos : dir.find(L'\\', a + 1);
        root = b == std::wstring::npos ? dir : dir.substr(0, b);
    }
    // 3) the Recycle Bin of every drive: <drive>\$Recycle.Bin (Vista or later), \RECYCLER (NTFS, XP),
    //    \RECYCLED (FAT) — whatever its attributes, and everything inside
    if (!root.empty() && dir.size() > root.size() + 1 && dir[root.size()] == L'\\') {
        size_t e = dir.find(L'\\', root.size() + 1);
        std::wstring first = dir.substr(root.size() + 1, e == std::wstring::npos ? std::wstring::npos : e - root.size() - 1);
        for (const wchar_t* rb : {L"$Recycle.Bin", L"RECYCLER", L"RECYCLED"})
            if (_wcsicmp(first.c_str(), rb) == 0) return false;
    }
    for (std::wstring p = dir; p.size() > root.size() + 1;) {
        DWORD a = GetFileAttributesW(p.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && (a & FILE_ATTRIBUTE_HIDDEN)) return false;
        size_t s = p.find_last_of(L'\\');
        if (s == std::wstring::npos || s < root.size()) break;
        p.resize(s);
    }
    return true;
}

bool ThumbCacheAllowed(const Collection& c) {
    std::wstring path = ThumbCachePath(c);
    return !path.empty() && ThumbCacheAllowedInDir(ParentOf(path));
}


bool LoadThumbCache(const std::wstring& path, ThumbCacheFile& out) {
    out = ThumbCacheFile();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    std::vector<uint8_t> buf;
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart >= 20 && sz.QuadPart <= (1ll << 30);  // (1 GiB: about 50 000 thumbnails)
    if (ok) {
        try {
            buf.resize((size_t)sz.QuadPart);
        } catch (...) {  // out of memory: no cache (the thumbnails are made again)
            CloseHandle(f);
            return false;
        }
        size_t total = 0;
        while (total < buf.size()) {
            DWORD got = 0;
            if (!ReadFile(f, buf.data() + total, (DWORD)std::min<size_t>(buf.size() - total, 64u << 20), &got, nullptr) || !got)
                break;
            total += got;
        }
        ok = total == buf.size();
    }
    CloseHandle(f);
    if (!ok) return false;

    size_t i = 0;
    auto need = [&](size_t k) { return buf.size() - i >= k; };
    auto u32 = [&]() { uint32_t v; memcpy(&v, &buf[i], 4); i += 4; return v; };
    auto u64 = [&]() { uint64_t v; memcpy(&v, &buf[i], 8); i += 8; return v; };
    if (memcmp(buf.data(), "SPZ1", 4) != 0) return false;
    i = 4;
    if (u32() != kVersion) return false;
    out.thumb = u32();
    out.bg = u32();
    uint32_t n = u32();
    // (each entry takes at least 28 bytes: a broken count does not reserve more than the file can hold)
    out.entries.reserve(std::min<size_t>(n, (buf.size() - i) / 28));
    for (uint32_t k = 0; k < n; k++) {
        ThumbCacheEntry e;
        if (!need(4)) return false;
        uint32_t kl = u32();
        if (kl > 65536 || !need(kl + 8 + 8 + 4 + 4)) return false;
        e.key = U8ToW(std::string((const char*)&buf[i], kl));
        i += kl;
        e.size = u64();
        e.time = u64();
        e.flags = u32();
        uint32_t dl = u32();
        if (!need(dl)) return false;
        try {
            e.data.assign(buf.begin() + i, buf.begin() + i + dl);
            out.entries.push_back(std::move(e));
        } catch (...) {
            out = ThumbCacheFile();
            return false;
        }
        i += dl;
    }
    return true;
}

void (*g_spzChanged)() = nullptr;
static void SpzChanged() {
    if (g_spzChanged) g_spzChanged();
}

// A file's attributes made normal (hidden / read-only would stop CreateFile or DeleteFile) - but not
// through a symbolic link or junction someone put there: that would change the file it points to.
static void MakeNormal(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_REPARSE_POINT) && !(a & FILE_ATTRIBUTE_DIRECTORY))
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
}

bool RemoveThumbCache(const std::wstring& path) {
    if (g_settings.spzNoWrite) return false;                    // [Cache] NoWrite=1: never deleted either
    if (!ThumbCacheAllowedInDir(ParentOf(path))) return false;  // system / hidden folder
    if (!FileExists(path)) return true;
    MakeNormal(path);  // _thumbnail.spz is hidden (a link is deleted itself, not what it points to)
    const bool ok = DeleteFileW(path.c_str()) != FALSE;
    SpzChanged();
    return ok;
}

bool SaveThumbCache(const std::wstring& path, const ThumbCacheFile& in) {
    if (g_settings.spzNoWrite) return false;                    // [Cache] NoWrite=1: never written
    if (!ThumbCacheAllowedInDir(ParentOf(path))) return false;  // system / hidden folder
    // Saves are serialized: two catalog contents of the same folder (e.g. before and after a
    // refresh) may save at the same moment and would otherwise collide on the temporary file.
    static std::mutex saveLock;
    std::lock_guard<std::mutex> lk(saveLock);
    // Written to a temporary file, then the old cache is replaced atomically.
    // The folder cache (_thumbnail.spz) is hidden; an archive's cache stays visible so that it
    // can be clicked to open the archive's catalog.
    const bool hide = _wcsicmp(FileNameOf(path).c_str(), L"_thumbnail.spz") == 0;
    std::wstring tmp = path + L".tmp";
    MakeNormal(tmp);  // a stale hidden / read-only .tmp would make DeleteFile fail
    DeleteFileW(tmp.c_str());
    // CREATE_NEW: never through a link that someone put in its place (CREATE_ALWAYS would follow it
    // and overwrite the file it points to); such a name that cannot be deleted simply stops the save.
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           (hide ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;  // read-only folder, etc.
    // Streamed through a 1 MB buffer (the whole file is never built in memory).
    bool ok = true;
    std::vector<uint8_t> b;
    b.reserve(1 << 20);
    auto flush = [&]() {
        size_t total = 0;
        while (ok && total < b.size()) {
            DWORD put = 0;
            if (!WriteFile(f, b.data() + total, (DWORD)(b.size() - total), &put, nullptr) || !put) ok = false;
            total += put;
        }
        b.clear();
    };
    auto put = [&](const void* p, size_t n) {
        const uint8_t* q = (const uint8_t*)p;
        while (ok && n) {
            size_t k = std::min(n, (size_t)(1 << 20) - b.size());
            b.insert(b.end(), q, q + k);
            q += k;
            n -= k;
            if (b.size() >= (1u << 20)) flush();
        }
    };
    auto u32 = [&](uint32_t v) { put(&v, 4); };
    auto u64 = [&](uint64_t v) { put(&v, 8); };
    put("SPZ1", 4);
    u32(kVersion);
    u32(in.thumb);
    u32(in.bg);
    u32((uint32_t)in.entries.size());
    for (const auto& e : in.entries) {
        std::string k = WToU8(e.key);
        const std::vector<uint8_t>& d = e.Bytes();
        u32((uint32_t)k.size());
        put(k.data(), k.size());
        u64(e.size);
        u64(e.time);
        u32(e.flags);
        u32((uint32_t)d.size());
        if (!d.empty()) put(d.data(), d.size());
    }
    flush();
    CloseHandle(f);
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    if (!ok) DeleteFileW(tmp.c_str());
    if (ok) SpzChanged();
    return ok;
}

// ---------------------------------------------------------------------------
// Bookmarks (しおり)
// ---------------------------------------------------------------------------
bool MarksReadable(const Collection& c) {
    bool any = false;
    for (const Item& it : c.items) any = any || Markable(it);
    return c.listed && any && ThumbCacheAllowed(c);
}

bool MarksWritable(const Collection& c) { return !g_settings.spzNoWrite && MarksReadable(c); }

MarkSetPtr AcquireMarks(const std::wstring& spzPath, const ThumbCacheFile* loaded) {
    if (spzPath.empty()) return nullptr;
    static std::mutex regLock;
    static std::map<std::wstring, std::weak_ptr<MarkSet>> reg;  // only while some window uses it
    std::lock_guard<std::mutex> lk(regLock);
    const std::wstring k = ToLower(spzPath);
    if (MarkSetPtr p = reg[k].lock()) return p;
    for (auto it = reg.begin(); it != reg.end();) it = it->second.expired() ? reg.erase(it) : std::next(it);
    MarkSetPtr p = std::make_shared<MarkSet>();
    ThumbCacheFile own;
    const ThumbCacheFile* f = loaded;
    if (!f && LoadThumbCache(spzPath, own)) f = &own;
    if (f)
        for (const ThumbCacheEntry& e : f->entries)
            if (uint32_t m = MarkOfFlags(e.flags)) p->marks[e.key] = m;
    reg[k] = p;
    return p;
}

bool SaveMarksToFile(const std::wstring& spzPath, const Collection& c, MarkSet& ms, uint32_t thumb, uint32_t bg) {
    if (spzPath.empty() || !MarksWritable(c)) return false;
    ThumbCacheFile f;
    if (!LoadThumbCache(spzPath, f)) {
        f = ThumbCacheFile();
        f.thumb = thumb;
        f.bg = bg;
    }
    std::map<std::wstring, uint32_t> marks;
    {
        std::lock_guard<std::mutex> lk(ms.m);
        marks = ms.marks;
    }
    std::vector<ThumbCacheEntry> out;
    out.reserve(f.entries.size() + marks.size());
    for (ThumbCacheEntry& e : f.entries) {
        auto m = marks.find(e.key);
        e.flags = (e.flags & ~(uint32_t)kMarkMask) | (m != marks.end() ? (m->second << kMarkShift) & kMarkMask : 0);
        if (m != marks.end()) marks.erase(m);
        if (e.flags == 0 && e.data.empty()) continue;  // an entry that only carried a bookmark
        out.push_back(std::move(e));
    }
    for (const auto& m : marks) {  // bookmarked images without an entry yet
        for (const Item& it : c.items) {
            if (!Markable(it) || ThumbKey(it) != m.first) continue;
            ThumbCacheEntry e;
            e.key = m.first;
            e.size = it.size;
            e.time = it.time;
            e.flags = (m.second << kMarkShift) & kMarkMask;
            out.push_back(std::move(e));
            break;
        }
    }
    f.entries.swap(out);
    // nothing left (it only kept bookmarks): the file goes, as before the first bookmark
    if (f.entries.empty()) return RemoveThumbCache(spzPath);
    return SaveThumbCache(spzPath, f);
}
