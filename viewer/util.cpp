#include "app.h"

Settings g_settings;

// ---------------------------------------------------------------------------
// Image
// ---------------------------------------------------------------------------
static std::atomic<uint64_t> g_imageBytes{0};
static thread_local bool t_limitHit = false;
static thread_local bool t_allocDib = false;

uint64_t ImageMemoryUsed() { return g_imageBytes.load(); }
uint64_t ImageMemoryLimit() { return (uint64_t)g_settings.memLimitMB << 20; }
static thread_local bool t_tempFail = false;
void ClearMemoryLimitHit() { t_limitHit = false; t_tempFail = false; }
bool MemoryLimitHit() { return t_limitHit; }
void MarkTemporaryFailure() { t_tempFail = true; }
void ClearTemporaryFailureFlag() { t_tempFail = false; }
bool TemporaryFailure() { return t_limitHit || t_tempFail; }
void SetAllocateDib(bool on) { t_allocDib = on; }

static bool Reserve(uint64_t bytes) {
    const uint64_t lim = ImageMemoryLimit();
    uint64_t cur = g_imageBytes.load();
    for (;;) {
        if (lim && cur + bytes > lim) {
            t_limitHit = true;
            return false;
        }
        if (g_imageBytes.compare_exchange_weak(cur, cur + bytes)) return true;
    }
}

bool ReserveImageMemory(uint64_t bytes) { return Reserve(bytes); }
void ReleaseImageMemory(uint64_t bytes) { g_imageBytes -= bytes; }

Image::~Image() {
    if (dib) DeleteObject(dib);
    else delete[] px;
    g_imageBytes -= accounted;
}

ImagePtr Image::Create(int w, int h) {
    if (w <= 0 || h <= 0 || !ImageSizeOk((uint64_t)w, (uint64_t)h)) return nullptr;
    if (t_allocDib) return CreateDib(w, h);
    const uint64_t bytes = (uint64_t)w * (uint64_t)h * 4;
    if (!Reserve(bytes)) return nullptr;
    uint32_t* p = new (std::nothrow) uint32_t[(size_t)w * (size_t)h];
    if (!p) {
        g_imageBytes -= bytes;
        return nullptr;
    }
    auto img = std::make_shared<Image>();
    img->w = w;
    img->h = h;
    img->px = p;
    img->accounted = bytes;
    return img;
}

ImagePtr Image::CreateDib(int w, int h) {
    if (w <= 0 || h <= 0 || !ImageSizeOk((uint64_t)w, (uint64_t)h)) return nullptr;
    const uint64_t bytes = (uint64_t)w * (uint64_t)h * 4;
    if (!Reserve(bytes)) return nullptr;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hb = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hb || !bits) {
        if (hb) DeleteObject(hb);
        g_imageBytes -= bytes;
        return nullptr;
    }
    auto img = std::make_shared<Image>();
    img->w = w;
    img->h = h;
    img->px = (uint32_t*)bits;
    img->dib = hb;
    img->accounted = bytes;
    return img;
}

namespace {
std::mutex g_postedLock;
std::set<void*> g_posted;
}  // namespace

LPARAM RegisterPosted(void* p) {
    if (p) {
        std::lock_guard<std::mutex> lk(g_postedLock);
        g_posted.insert(p);
    }
    return (LPARAM)p;
}

void* TakePosted(LPARAM lp) {
    void* p = (void*)lp;
    if (!p) return nullptr;
    std::lock_guard<std::mutex> lk(g_postedLock);
    return g_posted.erase(p) ? p : nullptr;
}

// ---------------------------------------------------------------------------
// Strings / paths
// ---------------------------------------------------------------------------
std::wstring U8ToW(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string WToU8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring ToLower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}

std::wstring ExtOf(const std::wstring& name) {
    size_t slash = name.find_last_of(L"\\/");
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return std::wstring();
    if (slash != std::wstring::npos && dot < slash) return std::wstring();
    return ToLower(name.substr(dot + 1));
}

void SetWindowTextIfChanged(HWND h, const std::wstring& text) {
    const int n = GetWindowTextLengthW(h);
    if (n == (int)text.size()) {
        std::wstring cur((size_t)n + 1, L'\0');
        cur.resize((size_t)std::max(0, GetWindowTextW(h, &cur[0], n + 1)));
        if (cur == text) return;
    }
    SetWindowTextW(h, text.c_str());
}

std::wstring FileNameOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

// "\\?\C:\x" -> "C:\x", "\\?\UNC\server\share" -> "\\server\share" (long-path prefix)
std::wstring StripLongPrefix(const std::wstring& p) {
    if (p.compare(0, 8, L"\\\\?\\UNC\\") == 0) return L"\\\\" + p.substr(8);
    if (p.compare(0, 4, L"\\\\?\\") == 0 && p.size() >= 6 && p[5] == L':') return p.substr(4);
    return p;
}

std::wstring StripSlash(const std::wstring& p) {
    std::wstring t = p;
    while (t.size() > 3 && (t.back() == L'\\' || t.back() == L'/')) t.pop_back();
    return t;
}

std::wstring ParentOf(const std::wstring& p) {
    std::wstring t = StripSlash(p);
    if (t.size() <= 3 && t.size() >= 2 && t[1] == L':') return std::wstring();  // drive root
    size_t s = t.find_last_of(L"\\/");
    if (s == std::wstring::npos) return std::wstring();
    std::wstring r = t.substr(0, s);
    if (r.size() == 2 && r[1] == L':') r += L'\\';
    if (r.empty() || r == L"\\") return std::wstring();
    return r;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    wchar_t c = dir.back();
    if (c == L'\\' || c == L'/') return dir + name;
    return dir + L"\\" + name;
}

bool IsDirectory(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ExeDir() {
    std::vector<wchar_t> b(32768);
    DWORD n = GetModuleFileNameW(nullptr, b.data(), (DWORD)b.size());
    return ParentOf(std::wstring(b.data(), n));
}

int DpiScale(int v) {
    static int dpi = 0;
    if (!dpi) {
        HDC dc = GetDC(nullptr);
        dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
        if (dpi <= 0) dpi = 96;
    }
    return MulDiv(v, dpi, 96);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
static bool CanWrite(const std::wstring& file) {
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

static bool DirHasSpi(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*.spi").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return true;
}

// Rewrites the INI as UTF-16LE with BOM. The existing file is overwritten in place (OPEN_ALWAYS +
// SetEndOfFile): CREATE_ALWAYS would fail on a file the user made hidden.
static void WriteUnicodeIni(const std::wstring& path, const std::wstring& w) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, "\xFF\xFE", 2, &put, nullptr);
    if (!w.empty()) WriteFile(f, w.data(), (DWORD)(w.size() * sizeof(wchar_t)), &put, nullptr);
    SetEndOfFile(f);
    CloseHandle(f);
}

// Makes the INI a UTF-16LE file (with BOM) so that paths with any characters are kept intact.
// The INI is meant to be edited by hand, and editors often save it as UTF-8 (Windows Notepad's
// default) or ANSI: such a file is converted once (UTF-8 with or without BOM, UTF-16BE, else ANSI).
static void EnsureUnicodeIni(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::string data;
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        // an INI that cannot be read whole (16 MB or more, a read error) is left as it is: rewriting it
        // from what was read would lose the user's settings
        bool whole = GetFileSizeEx(f, &sz) && sz.QuadPart >= 0 && sz.QuadPart < (16 << 20);
        if (whole && sz.QuadPart > 0) {
            data.resize((size_t)sz.QuadPart);
            DWORD got = 0;
            whole = ReadFile(f, &data[0], (DWORD)data.size(), &got, nullptr) && got == data.size();
        }
        CloseHandle(f);
        if (!whole) return;
    }
    if (data.size() >= 2 && (uint8_t)data[0] == 0xFF && (uint8_t)data[1] == 0xFE) return;  // already UTF-16LE
    std::wstring w;
    if (data.size() >= 2 && (uint8_t)data[0] == 0xFE && (uint8_t)data[1] == 0xFF) {  // UTF-16BE
        for (size_t i = 2; i + 1 < data.size(); i += 2)
            w += (wchar_t)(((uint8_t)data[i] << 8) | (uint8_t)data[i + 1]);
    } else if (!data.empty()) {
        size_t skip = 0;
        UINT cp = CP_ACP;
        if (data.size() >= 3 && (uint8_t)data[0] == 0xEF && (uint8_t)data[1] == 0xBB && (uint8_t)data[2] == 0xBF) {
            skip = 3;
            cp = CP_UTF8;
        } else if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.data(), (int)data.size(), nullptr, 0) > 0) {
            cp = CP_UTF8;  // valid UTF-8 (Shift_JIS text with kana / kanji practically never is)
        }
        int len = (int)(data.size() - skip);
        int n = len ? MultiByteToWideChar(cp, 0, data.data() + skip, len, nullptr, 0) : 0;
        if (n > 0) {
            w.resize(n);
            MultiByteToWideChar(cp, 0, data.data() + skip, len, &w[0], n);
        }
    }
    WriteUnicodeIni(path, w);
}

// An explanation from the localization file as INI comment lines ("; " before each line).
static std::wstring IniComment(const std::wstring& text) {
    std::wstring r;
    size_t i = 0;
    while (i <= text.size()) {
        size_t e = text.find(L'\n', i);
        if (e == std::wstring::npos) e = text.size();
        std::wstring line = text.substr(i, e - i);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        r += L"; " + line + L"\r\n";
        i = e + 1;
    }
    return r;
}

static void AppendIniText(const std::wstring& path, const std::wstring& text) {
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, text.data(), (DWORD)(text.size() * sizeof(wchar_t)), &put, nullptr);
    CloseHandle(f);
}

// Initial memory limit: keep everything in RAM (no paging to disk) while leaving room for
// Windows and other programs: min(50% of RAM, 80% of the RAM free right now, RAM - 4 GB),
// at least 1 GB, rounded down to 256 MB.
static uint32_t AutoMemoryLimitMB() {
    MEMORYSTATUSEX ms = {sizeof ms};
    if (!GlobalMemoryStatusEx(&ms)) return 2048;
    uint64_t total = ms.ullTotalPhys >> 20, avail = ms.ullAvailPhys >> 20;
    uint64_t v = std::min(total / 2, avail * 8 / 10);
    if (total > 4096) v = std::min(v, total - 4096);
    v = std::max<uint64_t>(v, 1024);
    v = v / 256 * 256;
    return (uint32_t)std::min<uint64_t>(v, 0xFFFFFFFFu);
}

// Trimmed value of an INI key ("" when missing). `unquote`: a value in double quotes loses them
// ("C:\path with spaces").
static std::wstring ReadIni(const wchar_t* file, const wchar_t* sec, const wchar_t* key, bool unquote = false) {
    std::vector<wchar_t> buf(32768);
    GetPrivateProfileStringW(sec, key, L"", buf.data(), (DWORD)buf.size(), file);
    std::wstring v = buf.data();
    while (!v.empty() && iswspace(v.back())) v.pop_back();
    size_t b = 0;
    while (b < v.size() && iswspace(v[b])) b++;
    v.erase(0, b);
    if (unquote && v.size() >= 2 && v.front() == L'"' && v.back() == L'"') v = v.substr(1, v.size() - 2);
    return v;
}

// The first word of a value ("Show ; comment" -> "Show").
static std::wstring FirstWord(const std::wstring& v) { return v.substr(0, v.find_first_of(L" \t;")); }

static const wchar_t* const kColorNames[ICON_COLOR_COUNT] = {L"Purple", L"Blue", L"Teal",     L"Green", L"Amber", L"Red",
                                                             L"Kraft",  L"Graphite", L"Navy", L"Pink",  L"White", L"Gray"};

// Icon color by name (case does not matter; "Grey" = Gray); anything else: `def`.
static int ParseColor(const std::wstring& v, int def) {
    const std::wstring w = FirstWord(v);
    for (int i = 0; i < ICON_COLOR_COUNT; i++)
        if (_wcsicmp(w.c_str(), kColorNames[i]) == 0) return i;
    if (_wcsicmp(w.c_str(), L"Grey") == 0) return (int)ICON_COLOR_GRAY;
    return def;
}

void Settings::Load() {
    const std::wstring dir = ExeDir();
    iniPath = JoinPath(dir, L"spiviewer64.ini");
    if (!CanWrite(iniPath)) {
        PWSTR app = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &app))) {
            std::wstring d = JoinPath(app, L"spiviewer64");
            CreateDirectoryW(d.c_str(), nullptr);
            iniPath = JoinPath(d, L"spiviewer64.ini");
            CoTaskMemFree(app);
        }
    }
    EnsureUnicodeIni(iniPath);
    const wchar_t* f = iniPath.c_str();
    // An INI without any section (none yet, or emptied) is written with every hand-edited section, its
    // explanations and initial values. An existing INI is only read: a value that is missing, empty or
    // out of range simply means its initial value (nothing is added to the file).
    bool newIni;
    {
        wchar_t names[8] = {};
        newIni = GetPrivateProfileSectionNamesW(names, 8, f) == 0;
    }
    auto read = [&](const wchar_t* sec, const wchar_t* key, bool unquote = false) { return ReadIni(f, sec, key, unquote); };
    auto readInt = [&](const wchar_t* sec, const wchar_t* key, int def) { return (int)GetPrivateProfileIntW(sec, key, def, f); };
    auto readBool = [&](const wchar_t* sec, const wchar_t* key, bool def) { return readInt(sec, key, def ? 1 : 0) != 0; };

    // [Language] Dir and File: read first, so that everything shown (and the explanations written below)
    // uses the file. Dir: empty / missing = lang, relative = from the exe folder ("." = the exe folder);
    // File: empty / missing = ja_jp.txt, relative = from Dir. A file that is not there: built-in Japanese.
    langDirIni = read(L"Language", L"Dir", true);
    if (langDirIni.empty()) langDirIni = kDefaultLangDir;
    langFileIni = read(L"Language", L"File", true);
    if (langFileIni.empty()) langFileIni = kDefaultLangFile;
    {
        const std::wstring ld = PathIsRelativeW(langDirIni.c_str()) ? JoinPath(dir, langDirIni) : langDirIni;
        const std::wstring lf = PathIsRelativeW(langFileIni.c_str()) ? JoinPath(ld, langFileIni) : langFileIni;
        wchar_t full[MAX_PATH * 4];
        const DWORD n = GetFullPathNameW(lf.c_str(), MAX_PATH * 4, full, nullptr);  // "lang\..\x.txt", ".\x.txt"
        LangInit(n && n < MAX_PATH * 4 ? std::wstring(full, n) : lf);
    }

    // Values set from the menus (written by Save())
    smoothZoomIn = readBool(L"View", L"SmoothZoomIn", true);
    gifSmoothZoomIn = readBool(L"View", L"GifSmoothZoomIn", false);
    gifAnimation = readBool(L"View", L"GifAnimation", true);
    keepRotation = readBool(L"View", L"KeepRotation", true);
    reverseKeys = readBool(L"View", L"ReverseKeys", false);
    closeButton = readBool(L"View", L"CloseButton", true);
    showWindowList = readBool(L"View", L"WindowList", false);
    windowListTopmost = readBool(L"View", L"WindowListTopmost", true);
    {
        const std::wstring x = read(L"View", L"WindowListX"), y = read(L"View", L"WindowListY");
        windowListPos = !x.empty() && !y.empty();
        windowListX = windowListPos ? (int)wcstol(x.c_str(), nullptr, 10) : 0;
        windowListY = windowListPos ? (int)wcstol(y.c_str(), nullptr, 10) : 0;
        windowListW = std::max(0, std::min(readInt(L"View", L"WindowListWidth", 0), 10000));
        windowListH = std::max(0, std::min(readInt(L"View", L"WindowListHeight", 0), 10000));
    }
    autoFit = readBool(L"View", L"AutoFit", true);
    smallAt100 = readBool(L"View", L"SmallAt100", true);
    prefetch = readBool(L"View", L"Prefetch", true);
    catalogTabs = readBool(L"View", L"CatalogTabs", true);
    wheelMode = readInt(L"View", L"WheelMode", WHEEL_ZOOM_MAG);  // up = enlarge, down = reduce, held = 2x
    if (wheelMode < 0 || wheelMode >= WHEEL_MODE_COUNT) wheelMode = WHEEL_ZOOM_MAG;
    restoreCatalogs = readBool(L"Catalog", L"RestoreCatalogs", false);
    sortKey = readInt(L"Catalog", L"SortKey", SORT_NAME) == SORT_TIME ? SORT_TIME : SORT_NAME;
    sortDesc = readBool(L"Catalog", L"SortDesc", false);
    catalogW = readInt(L"Catalog", L"WindowWidth", 0);
    catalogH = readInt(L"Catalog", L"WindowHeight", 0);
    catalogMax = readBool(L"Catalog", L"WindowMaximized", false);
    {
        const std::wstring x = read(L"Catalog", L"WindowX"), y = read(L"Catalog", L"WindowY");
        catalogPos = !x.empty() && !y.empty();
        catalogX = catalogPos ? (int)wcstol(x.c_str(), nullptr, 10) : 0;  // may be negative (monitor left of the main one)
        catalogY = catalogPos ? (int)wcstol(y.c_str(), nullptr, 10) : 0;
    }
    showTree = readBool(L"Catalog", L"ShowTree", true);
    showStatusBar = readBool(L"Catalog", L"StatusBar", true);
    treeWidth = std::max(DpiScale(80), std::min(readInt(L"Catalog", L"TreeWidth", DpiScale(220)), 2000));
    lastDir = read(L"Catalog", L"LastDir");

    // Hand-edited values
    // [Display]
    {
        const int ts = (int)wcstol(read(L"Display", L"ThumbSize").c_str(), nullptr, 10);  // "80px" still reads as 80
        thumbSizeIni = ts <= 0 ? kDefaultThumbSize : std::max(kThumbSizeMin, std::min(ts, kThumbSizeMax));
        thumbSize = DpiScale(thumbSizeIni);
        const int cb = (int)wcstol(read(L"Display", L"CloseButtonSize").c_str(), nullptr, 10);
        closeButtonSize = cb <= 0 ? kDefaultCloseButtonSize : std::max(kCloseButtonSizeMin, std::min(cb, kCloseButtonSizeMax));
        const std::wstring th = read(L"Display", L"Theme");
        const int thv = (int)wcstol(th.c_str(), nullptr, 10);
        themeMode = (th.empty() || !iswdigit(th[0]) || thv < THEME_SYSTEM || thv > THEME_DARK) ? THEME_DARK : thv;
        folderColor = ParseColor(read(L"Display", L"FolderColor"), ICON_COLOR_BLUE);
        archiveColor = ParseColor(read(L"Display", L"ArchiveColor"), ICON_COLOR_KRAFT);
        spzColor = ParseColor(read(L"Display", L"SpzColor"), ICON_COLOR_TEAL);
        bookmarkColor = ParseColor(read(L"Display", L"BookmarkColor"), ICON_COLOR_PURPLE);
        auto show = [](const std::wstring& v) {  // Hide (default) / Show (also 0 / 1)
            const std::wstring w = FirstWord(v);
            return _wcsicmp(w.c_str(), L"Show") == 0 || w == L"1";
        };
        showOtherFiles = show(read(L"Display", L"OtherFiles"));
        showBrokenFiles = show(read(L"Display", L"BrokenFiles"));
        const std::wstring sa = FirstWord(read(L"Display", L"StatusBarAlign"));  // Left / Center / Right (default)
        statusAlign = _wcsicmp(sa.c_str(), L"Left") == 0 ? 0 : _wcsicmp(sa.c_str(), L"Center") == 0 ? 1 : 2;
    }
    // [Watch]
    {
        const std::wstring ar = read(L"Watch", L"AutoRefresh");
        autoRefresh = ar.empty() || wcstol(ar.c_str(), nullptr, 10) != 0;
        const int v = (int)wcstol(read(L"Watch", L"DelayMs").c_str(), nullptr, 10);
        refreshDelayMs = v <= 0 ? 1000 : std::max(200, std::min(v, 10000));
    }
    // [Font] (empty = the font of the language file / of Windows)
    {
        auto size = [](const std::wstring& v) {
            const double d = wcstod(v.c_str(), nullptr);
            return (d >= 6 && d <= 72) ? d : 0.0;  // out of range: the default size
        };
        treeFont = read(L"Font", L"TreeFont");
        catalogFont = read(L"Font", L"CatalogFont");
        treeFontSize = size(read(L"Font", L"TreeFontSize"));
        catalogFontSize = size(read(L"Font", L"CatalogFontSize"));
    }
    // [Cache] NoWrite=1: never write a thumbnail cache (.spz) into the folders shown
    spzNoWrite = wcstol(read(L"Cache", L"NoWrite").c_str(), nullptr, 10) != 0;
    // [Startup] SingleInstance=1 (default): a later start hands its files to the running one
    {
        const std::wstring si = read(L"Startup", L"SingleInstance");
        singleInstance = si.empty() || wcstol(si.c_str(), nullptr, 10) != 0;
    }
    // [Memory] LimitMB (empty: chosen from the memory of this PC)
    {
        const std::wstring lm = read(L"Memory", L"LimitMB");
        memLimitMB = lm.empty() ? AutoMemoryLimitMB() : (uint32_t)wcstoul(lm.c_str(), nullptr, 10);
        if (memLimitMB != 0 && memLimitMB < 256) memLimitMB = 256;  // e.g. "8" meant as 8 GB: keep it usable
    }
    // [Plugin] Dir: empty -> the folder of spiviewer64.exe. A relative path is taken from the exe folder;
    // a folder that does not exist (e.g. the INI was copied from another PC) falls back to the exe folder.
    pluginDirIni = read(L"Plugin", L"Dir", true);
    pluginDir = dir;
    pluginDirMissing = false;
    if (!pluginDirIni.empty()) {
        const std::wstring p = PathIsRelativeW(pluginDirIni.c_str()) ? JoinPath(dir, pluginDirIni) : pluginDirIni;
        if (IsDirectory(p)) pluginDir = StripSlash(p);
        else pluginDirMissing = true;
    }

    if (newIni) {
        std::wstring colors;
        for (int i = 0; i < ICON_COLOR_COUNT; i++) colors += (i ? L" / " : L"") + std::wstring(kColorNames[i]);
        MEMORYSTATUSEX ms = {sizeof ms};
        GlobalMemoryStatusEx(&ms);
        std::wstring t;
        t += L"\r\n[Language]\r\n" + IniComment(T("ini.langdir")) + L"Dir=" + kDefaultLangDir + L"\r\n" +
             IniComment(T("ini.language")) + L"File=" + kDefaultLangFile + L"\r\n";
        t += L"\r\n[Display]\r\n";
        t += IniComment(TF("ini.thumbsize", {std::to_wstring(kThumbSizeMin), std::to_wstring(kThumbSizeMax),
                                             std::to_wstring(kDefaultThumbSize)})) +
             L"ThumbSize=" + std::to_wstring(kDefaultThumbSize) + L"\r\n";
        t += IniComment(TF("ini.closebuttonsize", {std::to_wstring(kCloseButtonSizeMin), std::to_wstring(kCloseButtonSizeMax),
                                                   std::to_wstring(kDefaultCloseButtonSize)})) +
             L"CloseButtonSize=" + std::to_wstring(kDefaultCloseButtonSize) + L"\r\n";
        t += IniComment(T("ini.theme")) + L"Theme=2\r\n";
        t += IniComment(TF("ini.foldercolor", {colors})) + L"FolderColor=Blue\r\n";
        t += IniComment(TF("ini.archivecolor", {colors})) + L"ArchiveColor=Kraft\r\n";
        t += IniComment(TF("ini.spzcolor", {colors})) + L"SpzColor=Teal\r\n";
        t += IniComment(TF("ini.bookmarkcolor", {colors})) + L"BookmarkColor=Purple\r\n";
        t += IniComment(T("ini.otherfiles")) + L"OtherFiles=Hide\r\n";
        t += IniComment(T("ini.brokenfiles")) + L"BrokenFiles=Hide\r\n";
        t += IniComment(T("ini.statusalign")) + L"StatusBarAlign=Right\r\n";
        t += L"\r\n[Watch]\r\n" + IniComment(T("ini.autorefresh")) + L"AutoRefresh=1\r\n" + IniComment(T("ini.delayms")) +
             L"DelayMs=1000\r\n";
        t += L"\r\n[Font]\r\n" + IniComment(T("ini.font")) + L"TreeFont=\r\nTreeFontSize=\r\nCatalogFont=\r\nCatalogFontSize=\r\n";
        t += L"\r\n[Cache]\r\n" + IniComment(T("ini.nowrite")) + L"NoWrite=0\r\n";
        t += L"\r\n[Startup]\r\n" + IniComment(T("ini.singleinstance")) + L"SingleInstance=1\r\n";
        t += L"\r\n[Memory]\r\n" + IniComment(TF("ini.memory", {std::to_wstring(ms.ullTotalPhys >> 20)})) + L"LimitMB=" +
             std::to_wstring(memLimitMB) + L"\r\n";
        t += L"\r\n[Plugin]\r\n" + IniComment(T("ini.plugin")) + L"Dir=\r\n";
        AppendIniText(iniPath, t);
    }
}

bool PluginDirHasSpi(const std::wstring& d) { return DirHasSpi(d); }

void Settings::Save() const {
    const wchar_t* f = iniPath.c_str();
    // [Plugin] Dir is edited by hand (never written here, so a blank value keeps meaning "exe folder")
    // [Display] ThumbSize / Theme are edited by hand; written only while they are in the menus.
    if (kThumbSizeInMenu) WritePrivateProfileStringW(L"Display", L"ThumbSize", std::to_wstring(thumbSizeIni).c_str(), f);
    WritePrivateProfileStringW(L"Catalog", L"LastDir", lastDir.c_str(), f);
    WritePrivateProfileStringW(L"View", L"SmoothZoomIn", smoothZoomIn ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"GifSmoothZoomIn", gifSmoothZoomIn ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"GifAnimation", gifAnimation ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"KeepRotation", keepRotation ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"ReverseKeys", reverseKeys ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"CloseButton", closeButton ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"WindowList", showWindowList ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"WindowListTopmost", windowListTopmost ? L"1" : L"0", f);
    if (windowListPos) {
        WritePrivateProfileStringW(L"View", L"WindowListX", std::to_wstring(windowListX).c_str(), f);
        WritePrivateProfileStringW(L"View", L"WindowListY", std::to_wstring(windowListY).c_str(), f);
        WritePrivateProfileStringW(L"View", L"WindowListWidth", std::to_wstring(windowListW).c_str(), f);
        WritePrivateProfileStringW(L"View", L"WindowListHeight", std::to_wstring(windowListH).c_str(), f);
    }
    WritePrivateProfileStringW(L"View", L"AutoFit", autoFit ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"SmallAt100", smallAt100 ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"Prefetch", prefetch ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"CatalogTabs", catalogTabs ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"View", L"WheelMode", std::to_wstring(wheelMode).c_str(), f);
    WritePrivateProfileStringW(L"Catalog", L"SortKey", sortKey == SORT_TIME ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"Catalog", L"SortDesc", sortDesc ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"Catalog", L"WindowWidth", std::to_wstring(catalogW).c_str(), f);
    WritePrivateProfileStringW(L"Catalog", L"WindowHeight", std::to_wstring(catalogH).c_str(), f);
    WritePrivateProfileStringW(L"Catalog", L"WindowMaximized", catalogMax ? L"1" : L"0", f);
    if (catalogPos) {
        WritePrivateProfileStringW(L"Catalog", L"WindowX", std::to_wstring(catalogX).c_str(), f);
        WritePrivateProfileStringW(L"Catalog", L"WindowY", std::to_wstring(catalogY).c_str(), f);
    }
    WritePrivateProfileStringW(L"Catalog", L"ShowTree", showTree ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"Catalog", L"RestoreCatalogs", restoreCatalogs ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"Catalog", L"StatusBar", showStatusBar ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"Catalog", L"TreeWidth", std::to_wstring(treeWidth).c_str(), f);
    if (kThemeInMenu) WritePrivateProfileStringW(L"Display", L"Theme", std::to_wstring(themeMode).c_str(), f);
    // [Display] OtherFiles / BrokenFiles: also set from the menu ([表示] → プレビュー可能な画像のみ表示)
    WritePrivateProfileStringW(L"Display", L"OtherFiles", showOtherFiles ? L"Show" : L"Hide", f);
    WritePrivateProfileStringW(L"Display", L"BrokenFiles", showBrokenFiles ? L"Show" : L"Hide", f);
}

// ---------------------------------------------------------------------------
// Collections
// ---------------------------------------------------------------------------
int Collection::ImageCount() const {
    int n = 0;
    for (const auto& it : items)
        if (it.kind == ItemKind::Image) n++;
    return n;
}

int Collection::ImageOrdinal(int index) const {
    int n = 0;
    for (int i = 0; i <= index && i < (int)items.size(); i++)
        if (items[i].kind == ItemKind::Image) n++;
    return n;
}

// Folders always come first; then by the chosen key (ties broken by name).
void SortCollection(Collection& c, int key, bool desc) {
    c.sortKey = key;
    c.sortDesc = desc;
    std::stable_sort(c.items.begin(), c.items.end(), [key, desc](const Item& a, const Item& b) {
        bool fa = a.kind == ItemKind::Folder, fb = b.kind == ItemKind::Folder;
        if (fa != fb) return fa;
        int r = 0;
        if (key == SORT_TIME && a.time != b.time) r = a.time < b.time ? -1 : 1;
        if (r == 0) r = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
        return desc ? r > 0 : r < 0;
    });
}

static uint64_t FtToU64(const FILETIME& ft) { return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; }

CollectionPtr BuildFolderCollection(const std::wstring& dirIn, std::wstring* err) {
    std::wstring dir = StripSlash(dirIn);
    auto c = std::make_shared<Collection>();
    c->source = dir;
    c->listed = true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(JoinPath(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = TF("err.folder_open", {dir});
        return nullptr;
    }
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        const bool isSpz = !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && ExtOf(n) == L"spz";
        if (isSpz && _wcsicmp(n.c_str(), L"_thumbnail.spz") == 0) continue;  // the folder's own cache
        if (!isSpz && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        Item it;
        it.path = JoinPath(dir, n);
        it.name = n;
        it.time = FtToU64(fd.ftLastWriteTime);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            it.kind = ItemKind::Folder;
        } else {
            std::wstring e = ExtOf(n);
            if (IsArchiveExt(e) || e == L"spz") it.kind = ItemKind::Archive;  // .spz opens its archive
            else if (IsImageExt(e)) it.kind = ItemKind::Image;
            else if (g_settings.showOtherFiles) it.kind = ItemKind::Other;  // [Display] OtherFiles=Show (file.ico)
            else continue;
            it.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        }
        c->items.push_back(std::move(it));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    SortCollection(*c, g_settings.sortKey, g_settings.sortDesc);
    return c;
}

CollectionPtr BuildArchiveCollection(const std::wstring& arc, std::wstring* err) {
    std::vector<ArcEntry> entries;
    bool native = false;
    const std::wstring ext = ExtOf(arc);
    // ZIP / RAR / LZH: a Susie plug-in loaded at start-up for the format is used first; the built-in
    // reader when there is none (or when the plug-in cannot read this file).
    std::wstring perr;
    bool viaPlugin = false;
    if (g_spi.IsArchiveExt(ext)) {
        viaPlugin = g_spi.ArchiveList(arc, entries, &perr);
        if (!viaPlugin) entries.clear();
    }
    if (!viaPlugin) {
        if (!IsNativeArchiveExt(ext)) {
            if (err) *err = perr.empty() ? T("host.no_arc_plugin") : perr;
            return nullptr;
        }
        std::wstring nerr;
        native = NativeArchiveList(arc, entries, &nerr, /*pluginTried=*/true);
        if (!native) {
            if (err) *err = nerr;
            return nullptr;
        }
    }
    auto c = std::make_shared<Collection>();
    c->source = arc;
    c->isArchive = true;
    c->listed = true;
    for (const auto& e : entries) {
        const bool image = IsImageExt(ExtOf(e.name));
        if (!image && (!g_settings.showOtherFiles || e.name.empty() || e.name.back() == L'\\' || e.name.back() == L'/'))
            continue;  // other files only with [Display] OtherFiles=Show (never folder entries)
        Item it;
        it.kind = image ? ItemKind::Image : ItemKind::Other;
        it.inArchive = true;
        it.nativeArc = native;
        it.archive = arc;
        it.pos = e.pos;
        it.size = e.size;
        // Susie timestamps are 32-bit Unix time; convert to FILETIME ticks
        it.time = e.time ? ((uint64_t)e.time + 11644473600ull) * 10000000ull : 0;
        it.name = e.name;
        it.path = arc + L"\\" + e.name;
        c->items.push_back(std::move(it));
    }
    SortCollection(*c, g_settings.sortKey, g_settings.sortDesc);
    return c;
}

// Whether every part of r is on a display (inside the work area of some monitor). A window may lie
// across the border of two displays; only the parts that no display shows count. slack: the
// invisible resize borders of Windows 10 / 11 at the left, right and bottom may be outside.
namespace {
struct VisibleSum {
    RECT r;
    long long area;
};
BOOL CALLBACK AddVisible(HMONITOR mon, HDC, LPRECT, LPARAM lp) {
    VisibleSum* v = (VisibleSum*)lp;
    MONITORINFO mi = {sizeof mi};
    RECT x;
    if (GetMonitorInfoW(mon, &mi) && IntersectRect(&x, &v->r, &mi.rcWork))
        v->area += (long long)(x.right - x.left) * (x.bottom - x.top);
    return TRUE;
}
}  // namespace
bool RectOnDisplays(const RECT& r, int slack) {
    VisibleSum v = {r, 0};
    v.r.left += slack;
    v.r.right -= slack;
    v.r.bottom -= slack;
    if (v.r.right <= v.r.left || v.r.bottom <= v.r.top) return false;
    EnumDisplayMonitors(nullptr, nullptr, AddVisible, (LPARAM)&v);  // work areas do not overlap
    return v.area >= (long long)(v.r.right - v.r.left) * (v.r.bottom - v.r.top);
}

// v (pixels at 96 DPI) at the DPI of hwnd: per-monitor aware windows (the image windows) use the DPI
// of their display, everything else the DPI of the main display (DpiScale).
int WindowScale(HWND hwnd, int v) {
    typedef UINT(WINAPI * PFN_GetDpiForWindow)(HWND);
    static auto getDpi = (PFN_GetDpiForWindow)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    UINT dpi = (getDpi && hwnd) ? getDpi(hwnd) : 0;
    return dpi ? MulDiv(v, (int)dpi, 96) : DpiScale(v);
}

// Whether hwnd is on the virtual desktop shown now (Windows 10 / 11 task view: several desktops on
// one display). A window on another virtual desktop is "visible" for IsWindowVisible but not seen;
// bringing it to the front would switch the desktop. Without the virtual desktop manager (older
// Windows, Wine) every window counts as on the current desktop. UI thread only.
bool OnCurrentVirtualDesktop(HWND hwnd) {
    static IVirtualDesktopManager* vdm = nullptr;
    static bool tried = false;
    static DWORD thread = 0;
    if (!hwnd) return false;
    if (!tried) {
        tried = true;
        thread = GetCurrentThreadId();
        if (FAILED(CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_INPROC_SERVER, IID_IVirtualDesktopManager,
                                    (void**)&vdm)))
            vdm = nullptr;
    }
    if (!vdm || GetCurrentThreadId() != thread) return true;
    BOOL on = TRUE;
    if (FAILED(vdm->IsWindowOnCurrentVirtualDesktop(hwnd, &on))) return true;  // e.g. a window not shown yet
    return on != FALSE;
}

void PlaceNewWindow(HWND hwnd, HWND nearWnd) {
    static int cascade = 0;
    RECT wr;
    if (!GetWindowRect(hwnd, &wr)) return;
    int W = wr.right - wr.left, H = wr.bottom - wr.top;
    HMONITOR mon = nullptr;
    int x = 0, y = 0;
    RECT nr;
    // (a minimized nearWnd has no useful position: then the display under the mouse, as without one)
    const bool useNear = nearWnd && IsWindow(nearWnd) && !IsIconic(nearWnd) && GetWindowRect(nearWnd, &nr);
    if (useNear) {
        mon = MonitorFromWindow(nearWnd, MONITOR_DEFAULTTONEAREST);
        x = nr.left + DpiScale(32);
        y = nr.top + DpiScale(32);
    } else {
        POINT pt;
        GetCursorPos(&pt);
        mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi = {sizeof mi};
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    const RECT& wa = mi.rcWork;
    if (!useNear) {
        const int step = cascade++ % 8;
        x = wa.left + DpiScale(40) + step * DpiScale(32);
        y = wa.top + DpiScale(40) + step * DpiScale(32);
    }
    W = std::min<int>(W, wa.right - wa.left);
    H = std::min<int>(H, wa.bottom - wa.top);
    // next to a window that lies across the border of two displays: the new one may do so too,
    // as long as all of it is on the displays (next to a window on one display: on that display)
    RECT r = {x, y, x + W, y + H}, in;
    const bool nearAcross = useNear && !(IntersectRect(&in, &nr, &wa) && EqualRect(&in, &nr));
    if (!(nearAcross && RectOnDisplays(r, DpiScale(8)))) {
        // (nearWnd across two displays: its top left can be on the display left of / above the one
        // it is mostly on)
        if (x < wa.left) x = wa.left;
        if (y < wa.top) y = wa.top;
        // would leave the display: back to its left / top edge, each direction on its own (on a low,
        // wide display like 1920x515 every window is as high as the display; the windows still cascade
        // sideways instead of all opening at the same place)
        if (x + W > wa.right) x = wa.left + DpiScale(40);
        if (y + H > wa.bottom) y = wa.top + DpiScale(40);
        if (x + W > wa.right) x = std::max<int>(wa.left, wa.right - W);
        if (y + H > wa.bottom) y = std::max<int>(wa.top, wa.bottom - H);
    }
    SetWindowPos(hwnd, nullptr, x, y, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
}
