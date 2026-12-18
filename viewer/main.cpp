#include "app.h"
#include <psapi.h>
#include <commctrl.h>

HINSTANCE g_hInst = nullptr;
HFONT g_uiFont = nullptr;
HFONT g_treeFont = nullptr, g_catalogFont = nullptr;
static bool g_uiFontFromLang = false;  // g_uiFont has the face of font.default (the localization file)

static int CALLBACK FontFound(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    *(bool*)lp = true;
    return 0;
}

// A font name from the INI or the localization file, without the spaces around it.
static std::wstring FaceName(const std::wstring& v) {
    size_t b = v.find_first_not_of(L" \t"), e = v.find_last_not_of(L" \t");
    return b == std::wstring::npos ? std::wstring() : v.substr(b, e - b + 1);
}

static bool FontInstalled(const std::wstring& face) {
    if (face.empty() || face.size() >= LF_FACESIZE) return false;
    LOGFONTW q = {};
    q.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(q.lfFaceName, face.c_str());
    bool found = false;
    HDC dc = GetDC(nullptr);
    EnumFontFamiliesExW(dc, &q, FontFound, (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

// Font for [Font] <name> / <size>: the base font (Windows' message font, or font.default of the localization
// file) with that face (if installed) and size (points).
static HFONT MakeFont(const LOGFONTW& base, const std::wstring& faceIn, double pt) {
    const std::wstring face = FaceName(faceIn);
    if (face.empty() && pt <= 0) return g_uiFont;
    LOGFONTW lf = base;
    if (FontInstalled(face)) {
        wcscpy_s(lf.lfFaceName, face.c_str());
        lf.lfCharSet = DEFAULT_CHARSET;
    }
    if (pt > 0) {
        lf.lfHeight = -(int)(pt * DpiScale(9600) / 7200.0 + 0.5);  // points -> pixels at the screen DPI
        lf.lfWidth = 0;
    }
    HFONT f = CreateFontIndirectW(&lf);
    return f ? f : g_uiFont;
}

bool CatalogFontCustom() { return g_catalogFont && (g_catalogFont != g_uiFont || g_uiFontFromLang); }
HICON g_appIcon = nullptr;
HICON g_appIconSm = nullptr;  // small (title bar / taskbar) size, drawn separately in app.ico
static int g_windowCount = 0;
static std::wstring g_startDir;  // current folder chosen at start-up

static std::wstring DocumentsDir() {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p))) r = p;
    if (p) CoTaskMemFree(p);
    return r;
}

// Folder the file dialogs start in: the last catalog's folder, else the start-up folder.
static std::wstring DialogDir() {
    if (IsDirectory(g_settings.lastDir)) return g_settings.lastDir;
    if (IsDirectory(g_startDir)) return g_startDir;
    return DocumentsDir();
}

static std::vector<HWND> g_appWindows;  // in the order they were created (the window list shows them so)
void AppWindowCreated(HWND h) {
    g_windowCount++;
    g_appWindows.push_back(h);
}
void AppWindowDestroyed(HWND h) {
    g_appWindows.erase(std::remove(g_appWindows.begin(), g_appWindows.end(), h), g_appWindows.end());
    if (--g_windowCount <= 0) PostQuitMessage(0);
}
const std::vector<HWND>& AppWindowsInOrder() { return g_appWindows; }

void ErrorBox(HWND owner, const std::wstring& msg) {
    MessageBoxW(owner, msg.c_str(), APP_NAME, MB_OK | MB_ICONWARNING);
}

// ---------------------------------------------------------------------------
// Dialogs
// ---------------------------------------------------------------------------
static bool ShowOpenFileDialog(HWND owner, std::vector<std::wstring>& out) {
    CP<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    std::wstring pat = OpenDialogPattern();
    COMDLG_FILTERSPEC fs[2] = {{T("dlg.filter_supported").c_str(), pat.c_str()}, {T("dlg.filter_all").c_str(), L"*.*"}};
    d->SetFileTypes(2, fs);
    DWORD opt = 0;
    d->GetOptions(&opt);
    d->SetOptions(opt | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    std::wstring start = DialogDir();  // the folder of the last catalog (or My Documents)
    if (!start.empty()) {
        CP<IShellItem> f;
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&f)))) d->SetFolder(f);
    }
    if (FAILED(d->Show(owner))) return false;
    CP<IShellItemArray> arr;
    if (FAILED(d->GetResults(&arr))) return false;
    DWORD n = 0;
    arr->GetCount(&n);
    for (DWORD i = 0; i < n; i++) {
        CP<IShellItem> it;
        if (FAILED(arr->GetItemAt(i, &it))) continue;
        PWSTR s = nullptr;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &s))) {
            out.push_back(s);
            CoTaskMemFree(s);
        }
    }
    return !out.empty();
}

static bool ShowFolderDialog(HWND owner, const wchar_t* title, const std::wstring& initial, std::wstring& out) {
    CP<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    DWORD opt = 0;
    d->GetOptions(&opt);
    d->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(title);
    if (!initial.empty() && IsDirectory(initial)) {
        CP<IShellItem> f;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&f)))) d->SetFolder(f);
    }
    if (FAILED(d->Show(owner))) return false;
    CP<IShellItem> it;
    if (FAILED(d->GetResult(&it))) return false;
    PWSTR s = nullptr;
    if (FAILED(it->GetDisplayName(SIGDN_FILESYSPATH, &s))) return false;
    out = s;
    CoTaskMemFree(s);
    return true;
}

// ---------------------------------------------------------------------------
// Opening paths
// ---------------------------------------------------------------------------
bool OpenPath(const std::wstring& pathIn, HWND owner) {
    std::wstring path = StripSlash(StripLongPrefix(pathIn));
    std::wstring err;
    if (IsDirectory(path)) {
        CollectionPtr c = BuildFolderCollection(path, &err);
        if (!c) { ErrorBox(owner, err); return false; }
        return OpenCatalogWindow(c, 0) != nullptr;
    }
    if (!FileExists(path)) {
        ErrorBox(owner, TF("err.file_not_found", {path}));
        return false;
    }
    std::wstring ext = ExtOf(path);
    if (ext == L"spz") {
        // A thumbnail cache: open the catalog it belongs to.
        if (_wcsicmp(FileNameOf(path).c_str(), L"_thumbnail.spz") == 0) return OpenPath(ParentOf(path), owner);
        std::wstring target = path.substr(0, path.size() - 4);
        if (!FileExists(target)) {
            ErrorBox(owner, TF("err.spz_no_archive", {target}));
            return false;
        }
        return OpenPath(target, owner);
    }
    if (IsArchiveExt(ext) || (!IsImageExt(ext) && g_spi.Plugins().size() > 0)) {
        CollectionPtr c = BuildArchiveCollection(path, &err);
        if (c) return OpenCatalogWindow(c, 0) != nullptr;
        if (IsArchiveExt(ext)) { ErrorBox(owner, err); return false; }
    }
    // An image: navigate within its folder.
    CollectionPtr c = BuildFolderCollection(ParentOf(path), nullptr);
    int index = -1;
    if (c) {
        for (size_t i = 0; i < c->items.size(); i++)
            if (_wcsicmp(c->items[i].path.c_str(), path.c_str()) == 0) { index = (int)i; break; }
    }
    if (index < 0) {
        c = std::make_shared<Collection>();
        c->source = ParentOf(path);
        Item it;
        it.kind = ItemKind::Image;
        it.path = path;
        it.name = FileNameOf(path);
        c->items.push_back(it);
        index = 0;
    }
    return OpenImageWindow(c, index) != nullptr;
}

void HandleDropFiles(HWND hwnd, HDROP drop, bool firstIntoCatalog) {
    std::vector<std::wstring> paths;
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < n; i++) {
        UINT len = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring s(len + 1, L'\0');
        DragQueryFileW(drop, i, &s[0], len + 1);
        s.resize(len);
        paths.push_back(s);
    }
    DragFinish(drop);
    for (size_t i = 0; i < paths.size(); i++) {
        if (i == 0 && firstIntoCatalog && IsCatalogWindow(hwnd) &&
            (IsDirectory(paths[i]) || IsArchiveExt(ExtOf(paths[i])))) {
            if (CatalogLoadPath(hwnd, paths[i])) continue;
        }
        OpenPath(paths[i], hwnd);
    }
}

// ---------------------------------------------------------------------------
// Commands shared by all windows
// ---------------------------------------------------------------------------
void AppendSettingsItems(HMENU m) {
    AppendMenuW(m, MF_STRING, IDM_PLUGINLIST, T("menu.pluginlist").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SMOOTH, T("menu.smooth").c_str());
    AppendMenuW(m, MF_STRING, IDM_GIFSMOOTH, T("menu.gifsmooth").c_str());
    AppendMenuW(m, MF_STRING, IDM_AUTOFIT, T("menu.autofit").c_str());
    AppendMenuW(m, MF_STRING, IDM_SMALLAT100, T("menu.smallat100").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_PREFETCH, T("menu.prefetch").c_str());
    AppendMenuW(m, MF_STRING, IDM_GIFANIM, T("menu.gifanim").c_str());
    AppendMenuW(m, MF_STRING, IDM_KEEPROTATION, T("menu.keeprotation").c_str());
    AppendMenuW(m, MF_STRING, IDM_REVERSEKEYS, T("menu.reversekeys").c_str());
    AppendMenuW(m, MF_STRING, IDM_CLOSEBUTTON, T("menu.closebutton").c_str());
    HMENU wheel = CreatePopupMenu();
    // access keys: M = Move (drag), Z = Zoom (2x), P = Previous image up, N = Next image up
    AppendMenuW(wheel, MF_STRING, IDM_WHEEL_ZOOM, T("menu.wheel.zoom").c_str());
    AppendMenuW(wheel, MF_STRING, IDM_WHEEL_ZOOM_MAG, T("menu.wheel.zoommag").c_str());
    AppendMenuW(wheel, MF_STRING, IDM_WHEEL_PAGE, T("menu.wheel.page").c_str());
    AppendMenuW(wheel, MF_STRING, IDM_WHEEL_PAGE_REV, T("menu.wheel.pagerev").c_str());
    AppendMenuW(m, MF_POPUP, (UINT_PTR)wheel, T("menu.wheel").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_CATALOGTABS, T("menu.catalogtabs").c_str());
    AppendMenuW(m, MF_STRING, IDM_RESTORECATALOGS, T("menu.restorecatalogs").c_str());
    AppendMenuW(m, MF_STRING, IDM_WINDOWLIST, T("menu.windowlist").c_str());
    AppendMenuW(m, MF_STRING, IDM_WINDOWLIST_TOPMOST, T("menu.windowlisttopmost").c_str());
    if (kThemeInMenu) {  // normally set by hand in the INI ([Display] Theme)
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        HMENU theme = CreatePopupMenu();
        AppendMenuW(theme, MF_STRING, IDM_THEME_LIGHT, T("menu.theme.light").c_str());
        AppendMenuW(theme, MF_STRING, IDM_THEME_DARK, T("menu.theme.dark").c_str());
        AppendMenuW(theme, MF_STRING, IDM_THEME_SYSTEM, T("menu.theme.system").c_str());
        AppendMenuW(m, MF_POPUP, (UINT_PTR)theme, T("menu.theme").c_str());
    }
}

void AppendSortItems(HMENU m) {
    AppendMenuW(m, MF_STRING, IDM_SORT_NAME, T("menu.sort.name").c_str());
    AppendMenuW(m, MF_STRING, IDM_SORT_TIME, T("menu.sort.time").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SORT_ASC, T("menu.sort.asc").c_str());
    AppendMenuW(m, MF_STRING, IDM_SORT_DESC, T("menu.sort.desc").c_str());
}

// On / off settings of the menus: [設定] / [表示] item -> its value; broadcast: the windows are told at once.
struct MenuToggle {
    int id;
    bool Settings::*value;
    bool broadcast;
};
static const MenuToggle kMenuToggles[] = {
    {IDM_SMOOTH, &Settings::smoothZoomIn, true},       {IDM_GIFSMOOTH, &Settings::gifSmoothZoomIn, true},
    {IDM_AUTOFIT, &Settings::autoFit, true},           {IDM_SMALLAT100, &Settings::smallAt100, true},
    {IDM_PREFETCH, &Settings::prefetch, true},         {IDM_GIFANIM, &Settings::gifAnimation, true},
    {IDM_KEEPROTATION, &Settings::keepRotation, false}, {IDM_REVERSEKEYS, &Settings::reverseKeys, false},
    {IDM_CLOSEBUTTON, &Settings::closeButton, true},
    {IDM_WINDOWLIST, &Settings::showWindowList, false},       {IDM_WINDOWLIST_TOPMOST, &Settings::windowListTopmost, false},
    {IDM_CATALOGTABS, &Settings::catalogTabs, true},
    {IDM_RESTORECATALOGS, &Settings::restoreCatalogs, false}, {IDM_SHOWTREE, &Settings::showTree, true},
    {IDM_STATUSBAR, &Settings::showStatusBar, true},
};

void UpdateMenuChecks(HMENU m) {
    for (const MenuToggle& t : kMenuToggles)
        CheckMenuItem(m, t.id, MF_BYCOMMAND | (g_settings.*t.value ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_PREVIEWONLY,
                  MF_BYCOMMAND | (!g_settings.showOtherFiles && !g_settings.showBrokenFiles ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(m, IDM_THEME_SYSTEM, IDM_THEME_DARK, IDM_THEME_SYSTEM + g_settings.themeMode, MF_BYCOMMAND);
    CheckMenuRadioItem(m, IDM_SORT_NAME, IDM_SORT_TIME, g_settings.sortKey == SORT_TIME ? IDM_SORT_TIME : IDM_SORT_NAME,
                       MF_BYCOMMAND);
    CheckMenuRadioItem(m, IDM_SORT_ASC, IDM_SORT_DESC, g_settings.sortDesc ? IDM_SORT_DESC : IDM_SORT_ASC, MF_BYCOMMAND);
    CheckMenuRadioItem(m, IDM_WHEEL_ZOOM, IDM_WHEEL_PAGE_REV, IDM_WHEEL_ZOOM + g_settings.wheelMode, MF_BYCOMMAND);
    // (only meaningful while enlarged images are interpolated at all)
    EnableMenuItem(m, IDM_GIFSMOOTH, MF_BYCOMMAND | (g_settings.smoothZoomIn ? MF_ENABLED : MF_GRAYED));
    // (only meaningful while images are fitted automatically: without it small images stay at 100 % anyway)
    EnableMenuItem(m, IDM_SMALLAT100, MF_BYCOMMAND | (g_settings.autoFit ? MF_ENABLED : MF_GRAYED));
    CheckMenuItem(m, IDM_THUMB_XS, MF_BYCOMMAND | (g_settings.thumbSizeIni == kDefaultThumbSize ? MF_CHECKED : MF_UNCHECKED));
    const int sizes[4] = {112, 160, 224, 320};
    for (int i = 0; i < 4; i++)
        CheckMenuItem(m, IDM_THUMB_S + i,
                      MF_BYCOMMAND | (g_settings.thumbSizeIni == sizes[i] ? MF_CHECKED : MF_UNCHECKED));
}

static BOOL CALLBACK BroadcastProc(HWND h, LPARAM lp) {
    if (IsCatalogWindow(h) || IsImageWindow(h) || IsWindowListWindow(h)) PostMessageW(h, (UINT)lp, 0, 0);
    return TRUE;
}

void BroadcastSettingsChanged() { EnumThreadWindows(GetCurrentThreadId(), BroadcastProc, WM_APP_SETTINGS); }

static void ShowPluginList(HWND owner) {
    auto list = g_spi.Plugins();
    std::wstring s = TF("plugins.dir", {g_settings.pluginDir});
    if (g_settings.pluginDirIni.empty()) s += L"\n" + T("plugins.dir_blank");
    else if (g_settings.pluginDirMissing) s += L"\n" + TF("plugins.dir_missing", {g_settings.pluginDirIni});
    s += L"\n" + T("plugins.how_to_change") + L"\n\n";
    if (list.empty()) s += T("plugins.none");
    for (const auto& p : list) {
        s += TF(p.type == 1 ? "plugins.archive" : "plugins.image", {p.file});
        if (!p.desc.empty()) s += L" - " + p.desc;
        s += L"\n";
    }
    s += L"\n" + T("plugins.wic");
    MessageBoxW(owner, s.c_str(), (std::wstring(APP_NAME L" - ") + T("plugins.title")).c_str(), MB_OK | MB_ICONINFORMATION);
}

static std::wstring MB(uint64_t bytes) { return TF("unit.mb", {FormatNumber((bytes + (1 << 19)) >> 20)}); }  // "1,234 MB"

// Memory in use right now: spiviewer64 itself (+ the plug-in host while it runs), and the decoded
// image data counted against [Memory] LimitMB.
std::vector<std::wstring> MemoryUsageLines() {
    PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    uint64_t host = g_spi.HostMemoryBytes();  // 0 while spihost32.exe is not running
    std::vector<std::wstring> v;
    v.push_back(TF("mem.used", {MB(pmc.WorkingSetSize + host)}));
    v.push_back(TF("mem.detail", {MB(pmc.WorkingSetSize), MB(host)}));
    v.push_back(g_settings.memLimitMB ? TF("mem.images", {MB(ImageMemoryUsed()), MB((uint64_t)g_settings.memLimitMB << 20)})
                                      : TF("mem.images_nolimit", {MB(ImageMemoryUsed())}));
    return v;
}

static BOOL CALLBACK CountProc(HWND h, LPARAM lp) {
    int* n = (int*)lp;
    if (IsCatalogWindow(h)) n[0]++;
    else if (IsImageWindow(h)) n[1]++;
    return TRUE;
}

std::wstring WindowCountText() {
    int n[2] = {0, 0};
    EnumThreadWindows(GetCurrentThreadId(), CountProc, (LPARAM)n);
    return TF("windows.count", {FormatNumber((uint64_t)(n[0] + n[1])), TN("windows.catalogs", (uint64_t)n[0]), TN("windows.images", (uint64_t)n[1])});
}

// Opens an Explorer window on the item's folder with the item selected.
void ShowInExplorer(const std::wstring& path, HWND owner) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) {
        HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
        if (SUCCEEDED(hr)) return;
    }
    std::wstring args = L"/select,\"" + path + L"\"";  // fallback
    if ((INT_PTR)ShellExecuteW(owner, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL) <= 32)
        ErrorBox(owner, TF("err.explorer", {path}));
}

// The name, version, copyright and license of [バージョン情報] are held by the program itself (not in the
// localization files): Japanese with a Japanese file (plural.rule=ja, also the built-in one), else English.
static std::wstring AboutText() {
    const bool ja = T("plural.rule") == L"ja";
    return std::wstring(APP_NAME L" " APP_VERSION) + (ja ? L" (64ビット版)" : L" (64-bit)") +
           (ja ? L"\nCopyright (c) 2026 Fubuki Kogarashi（木枯吹雪） / MIT License\n"
               : L"\nCopyright (c) 2026 Fubuki Kogarashi / MIT License\n") +
           APP_URL L"\n\n" +
           (ja ? L"Susie プラグイン (32ビット .spi) は中継プログラム spihost32.exe 経由で使用します。"
               : L"Susie plug-ins (32-bit .spi) run through the helper program spihost32.exe.");
}

static void ShowAbout(HWND owner) {
    const std::vector<std::wstring> mem = MemoryUsageLines();
    std::wstring s = AboutText() + L"\n\n" + mem[0] + L"\n" + mem[1] + L"\n" + mem[2] +
                     L"\n\n" + TF("about.ini", {g_settings.iniPath}) + L"\n" +
                     (LangFile().empty() ? T("about.lang_builtin") : TF("about.lang", {LangFile()}));
    MessageBoxW(owner, s.c_str(), APP_NAME, MB_OK | MB_ICONINFORMATION);
}

static BOOL CALLBACK CloseAllProc(HWND h, LPARAM) {
    if (IsCatalogWindow(h) || IsImageWindow(h)) PostMessageW(h, WM_CLOSE, 0, 0);
    return TRUE;
}

bool HandleCommonCommand(HWND hwnd, int id) {
    for (const MenuToggle& t : kMenuToggles) {
        if (t.id != id) continue;
        g_settings.*t.value = !(g_settings.*t.value);
        g_settings.Save();
        if (t.broadcast) BroadcastSettingsChanged();
        WindowListUpdate();  // ([現在のウインドウ一覧を表示する] / [... 常に最前面に表示する])
        return true;
    }
    switch (id) {
        case IDM_OPEN: {
            std::vector<std::wstring> files;
            if (ShowOpenFileDialog(hwnd, files))
                for (const auto& f : files) OpenPath(f, hwnd);
            return true;
        }
        case IDM_OPENFOLDER: {
            std::wstring dir;
            if (ShowFolderDialog(hwnd, T("dlg.open_folder").c_str(), DialogDir(), dir)) OpenPath(dir, hwnd);
            return true;
        }
        case IDM_NEWCATALOG:
            OpenCatalogWindow(nullptr, 0);
            return true;
        case IDM_EXIT:
            SaveCatalogSession(true);  // all catalogs as they are now (before they close one by one)
            EnumThreadWindows(GetCurrentThreadId(), CloseAllProc, 0);
            return true;
        case IDM_THUMB_XS:
        case IDM_THUMB_S:
        case IDM_THUMB_M:
        case IDM_THUMB_L:
        case IDM_THUMB_XL: {
            if (!kThumbSizeInMenu) return true;  // set by hand in the INI ([Display] ThumbSize)
            const int sizes[4] = {112, 160, 224, 320};
            g_settings.thumbSizeIni = id == IDM_THUMB_XS ? kDefaultThumbSize : sizes[id - IDM_THUMB_S];
            g_settings.thumbSize = DpiScale(g_settings.thumbSizeIni);
            g_settings.Save();
            BroadcastSettingsChanged();
            return true;
        }
        case IDM_PLUGINLIST:
            ShowPluginList(hwnd);
            return true;
        case IDM_PREVIEWONLY: {  // on: OtherFiles = BrokenFiles = Hide; off: both Show
            bool on = !g_settings.showOtherFiles && !g_settings.showBrokenFiles;
            g_settings.showOtherFiles = g_settings.showBrokenFiles = on;
            g_settings.Save();
            BroadcastSettingsChanged();
            return true;
        }
        case IDM_WHEEL_ZOOM:
        case IDM_WHEEL_PAGE:
        case IDM_WHEEL_ZOOM_MAG:
        case IDM_WHEEL_PAGE_REV:
            g_settings.wheelMode = id - IDM_WHEEL_ZOOM;
            g_settings.Save();
            BroadcastSettingsChanged();
            return true;
        case IDM_ABOUT:
            ShowAbout(hwnd);
            return true;
        case IDM_THEME_SYSTEM:
        case IDM_THEME_LIGHT:
        case IDM_THEME_DARK:
            if (!kThemeInMenu) return true;  // set by hand in the INI ([Display] Theme)
            g_settings.themeMode = id - IDM_THEME_SYSTEM;
            g_settings.Save();
            ThemeRefresh();
            BroadcastSettingsChanged();
            return true;
        case IDM_SORT_NAME:
        case IDM_SORT_TIME:
        case IDM_SORT_ASC:
        case IDM_SORT_DESC:
            if (id == IDM_SORT_NAME) g_settings.sortKey = SORT_NAME;
            if (id == IDM_SORT_TIME) g_settings.sortKey = SORT_TIME;
            if (id == IDM_SORT_ASC) g_settings.sortDesc = false;
            if (id == IDM_SORT_DESC) g_settings.sortDesc = true;
            g_settings.Save();
            BroadcastSettingsChanged();
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Single instance: a second start hands its files to the running spiviewer64 and exits.
// The running one has a message-only window of class kIpcClass; files arrive as WM_COPYDATA
// (paths separated by NUL characters).
// ---------------------------------------------------------------------------
static const wchar_t* kIpcClass = L"spiviewer64.Ipc";
static const ULONG_PTR kIpcOpen = 0x53563634;  // "SV64"
static const UINT WM_APP_IPCOPEN = WM_APP + 60;
static HANDLE g_instanceMutex = nullptr;

static std::vector<std::wstring> CommandLinePaths() {
    std::vector<std::wstring> out;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; i++) {
        if (argv[i][0] == L'-' || argv[i][0] == L'/') {
            if (argv[i][1] != L'\0' && argv[i][2] == L'\0') continue;  // ignore Susie-style switches such as -s
        }
        // Relative paths are resolved against the folder spiviewer64 was started in, before the
        // current folder is changed (the windows keep the paths for later use).
        std::wstring p = argv[i];
        DWORD n = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
        if (n > 0) {
            std::wstring full(n, L'\0');
            DWORD m = GetFullPathNameW(p.c_str(), n, &full[0], nullptr);
            if (m > 0 && m < n) p = full.substr(0, m);
        }
        out.push_back(p);
    }
    if (argv) LocalFree(argv);
    return out;
}

// Another spiviewer64 is running: give it the files (or just bring it to the front). Returns false
// when it could not be reached (this one then starts normally).
static bool HandToRunningInstance(const std::vector<std::wstring>& paths) {
    HWND ipc = nullptr;
    for (int i = 0; i < 40 && !ipc; i++) {  // it may still be starting
        ipc = FindWindowExW(HWND_MESSAGE, nullptr, kIpcClass, nullptr);
        if (!ipc) Sleep(50);
    }
    if (!ipc) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(ipc, &pid);
    AllowSetForegroundWindow(pid);  // so that it may bring its window to the front
    std::wstring buf;
    for (const auto& p : paths) buf += p + L'\0';
    buf += L'\0';
    COPYDATASTRUCT cds = {kIpcOpen, (DWORD)(buf.size() * sizeof(wchar_t)), (PVOID)buf.data()};
    DWORD_PTR r = 0;
    return SendMessageTimeoutW(ipc, WM_COPYDATA, 0, (LPARAM)&cds, SMTO_ABORTIFHUNG, 5000, &r) && r == 1;
}

static void OpenFromAnotherStart(const std::vector<std::wstring>& paths) {
    for (const auto& p : paths) OpenPath(p, nullptr);
    if (!paths.empty()) return;
    // started without files: the catalog used last to the front, or a new catalog of the start folder
    if (!ActivateLastCatalog())
        OpenCatalogWindow(g_startDir.empty() ? nullptr : BuildFolderCollection(g_startDir, nullptr), 0);
}

static LRESULT CALLBACK IpcProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COPYDATA) {
        auto* cds = (COPYDATASTRUCT*)lp;
        if (!cds || cds->dwData != kIpcOpen) return 0;
        // copy and answer at once; the windows are opened after the sender has been released
        auto* paths = new std::vector<std::wstring>;
        const wchar_t* p = (const wchar_t*)cds->lpData;
        size_t n = cds->cbData / sizeof(wchar_t);
        size_t i = 0;
        while (p && i < n && p[i]) {
            size_t b = i;
            while (i < n && p[i]) i++;
            paths->push_back(std::wstring(p + b, p + i));
            i++;
        }
        if (!PostMessageW(hwnd, WM_APP_IPCOPEN, 0, RegisterPosted(paths)))  // (queue full: not opened)
            delete (std::vector<std::wstring>*)TakePosted((LPARAM)paths);
        return 1;
    }
    if (msg == WM_APP_IPCOPEN) {
        std::unique_ptr<std::vector<std::wstring>> paths((std::vector<std::wstring>*)TakePosted(lp));
        if (paths) OpenFromAnotherStart(*paths);  // (a pointer this process did not post: ignored)
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CreateIpcWindow() {
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = IpcProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kIpcClass;
    RegisterClassExW(&wc);
    CreateWindowExW(0, kIpcClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hInst, nullptr);
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    g_hInst = hInst;
    // DLLs are never looked for in the current folder (spiviewer64 is often started in a folder of
    // downloaded files: a DLL planted there must not be loaded by Windows' components on demand).
    SetDllDirectoryW(L"");
    const std::vector<std::wstring> startPaths = CommandLinePaths();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    NONCLIENTMETRICSW ncm = {sizeof ncm};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_appIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    if (!g_appIcon) g_appIcon = LoadIcon(nullptr, IDI_APPLICATION);
    g_appIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                    GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (!g_appIconSm) g_appIconSm = g_appIcon;

    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_TREEVIEW_CLASSES};
    InitCommonControlsEx(&icc);
    g_settings.Load();
    // The font of everything spiviewer64 draws itself (catalog, folder tree, image window messages):
    // [Font] in the INI first, else font.default of the localization file (e.g. Microsoft YaHei UI for
    // Chinese, so that Han characters get their Chinese forms), else Windows' message font. The face of
    // font.default is used only when installed; the size stays Windows' one.
    LOGFONTW uiLf = ncm.lfMessageFont;
    const std::wstring langFace = FaceName(T("font.default"));
    if (FontInstalled(langFace)) {
        wcscpy_s(uiLf.lfFaceName, langFace.c_str());
        uiLf.lfCharSet = DEFAULT_CHARSET;
        g_uiFontFromLang = true;
    }
    g_uiFont = CreateFontIndirectW(&uiLf);
    if (!g_uiFont) {
        g_uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
        g_uiFontFromLang = false;
    }
    // One spiviewer64 per Windows session ([Startup] SingleInstance=1, the default): a second start
    // passes its files to the running one. With 0 every start runs on its own.
    if (g_settings.singleInstance) {
        g_instanceMutex = CreateMutexW(nullptr, FALSE, L"Local\\spiviewer64.SingleInstance");
        if (g_instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HandToRunningInstance(startPaths)) ExitProcess(0);
        }
        CreateIpcWindow();  // later starts hand their files to this one (handled once the message loop runs)
    }
    // [Session] belongs to the spiviewer64 started first: with SingleInstance=0 a later one neither
    // reopens those catalogs again nor overwrites the record.
    HANDLE running = CreateMutexW(nullptr, FALSE, L"Local\\spiviewer64.Running");  // (kept until the process exits)
    const bool sessionOwner = !(running && GetLastError() == ERROR_ALREADY_EXISTS);
    SetSessionOwner(sessionOwner);
    g_treeFont = MakeFont(uiLf, g_settings.treeFont, g_settings.treeFontSize);
    g_catalogFont = MakeFont(uiLf, g_settings.catalogFont, g_settings.catalogFontSize);
    ThemeInit();
    InitWicExtensions();
    std::wstring startErr;
    if (PluginDirHasSpi(g_settings.pluginDir)) g_spi.Start(g_settings.pluginDir, &startErr);

    RegisterCatalogClass();
    RegisterImageClass();

    for (const std::wstring& p : startPaths) OpenPath(p, nullptr);
    // Started without files: [設定] → [起動時に前回のカタログを復元する] reopens the catalogs open
    // at the last exit; when none of them can be opened, only My Documents opens.
    // Otherwise the catalog of the last folder opens (missing / cannot be read: My Documents, no message).
    // That folder is the current folder.
    const bool needCatalog = g_windowCount == 0;
    const bool tryRestore = needCatalog && startPaths.empty() && g_settings.restoreCatalogs && sessionOwner;
    const bool restored = tryRestore && RestoreCatalogSession();
    std::vector<std::wstring> dirs;
    if (!tryRestore || restored) dirs.push_back(g_settings.lastDir);
    dirs.push_back(DocumentsDir());
    std::wstring startDir;
    CollectionPtr startColl;
    for (const std::wstring& dir : dirs) {
        if (dir.empty() || !IsDirectory(dir) || !SetCurrentDirectoryW(dir.c_str())) continue;
        if (needCatalog && !restored && !(startColl = BuildFolderCollection(dir, nullptr))) continue;  // cannot be read
        startDir = dir;
        break;
    }
    g_startDir = startDir;
    if (needCatalog && g_windowCount == 0) OpenCatalogWindow(startColl, 0);  // empty catalog if neither opens
    WindowListUpdate();  // [現在のウインドウ一覧を表示する]
    if (!startErr.empty()) ErrorBox(nullptr, TF("err.plugin_start", {startErr}));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // spihost32 is terminated through the job object when we exit. Exit immediately so that
    // background threads (possibly blocked in a plug-in) cannot delay shutdown.
    ExitProcess(0);
}
