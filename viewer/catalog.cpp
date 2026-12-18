// Catalog (thumbnail list) window
#include "app.h"
#include <map>
#include <commctrl.h>
#include <uxtheme.h>

static const wchar_t* kCatalogClass = L"spiviewer64.Catalog";
static HICON g_icoFolder = nullptr, g_icoArchive = nullptr, g_icoFile = nullptr;
static HWND g_lastCatalog = nullptr;  // catalog window activated last (where new tabs open)
static bool g_firstCatalog = true;    // the next catalog window is the first one (it takes the position of the INI)
static bool g_sessionFinal = false;   // [Session] was written for the exit (windows closing afterwards change nothing)
static const int kWorkers = 3;

struct ThumbSlot {
    // 0 none, 1 working, 2 done, 3 failed (broken / unreadable), 4 cached (enc only, decoded on demand),
    // 5 deferred (memory limit reached or plug-in host unavailable: not a broken file; retried
    //   automatically a few times once memory is free again, and on F5)
    std::atomic<int> state{0};
    ImagePtr img;               // written once before state = 2
    std::vector<uint8_t> enc;   // JPEG for the .spz cache; changed only under CatalogData::encMutex
};

struct CatalogData {
    CollectionPtr coll;
    std::unique_ptr<ThumbSlot[]> slots;
    int n = 0;
    int thumb = 160;
    COLORREF bg = RGB(255, 255, 255);
    bool otherFiles = false, brokenFiles = false;  // [Display] OtherFiles / BrokenFiles when listed
    std::atomic<HWND> hwnd{nullptr};  // window notified by the workers (changes when a tab moves to another window)
    std::atomic<bool> closed{false};
    std::atomic<bool> paused{false};  // its tab is hidden: the workers stop (resumed when it is shown)
    std::atomic<int> visFirst{0}, visLast{-1}, scan{0};
    std::atomic<bool> repaintPending{false};
    // thumbnail cache (.spz)
    bool useCache = false;
    bool cacheBlocked = false;  // a system / hidden folder: no .spz is read or written there
    std::wstring cachePath;
    std::atomic<bool> dirty{false}, noSave{false};
    std::atomic<int> active{0};  // running workers
    bool autoGen = true;  // thumbnails are always created automatically for display
    std::atomic<bool> saveRequested{false};  // user asked to write the .spz (F6); done when workers finish
    std::atomic<bool> autoSave{false};       // a .spz already exists -> keep it updated automatically
    // Broken / unreadable images are removed from the catalog. They are kept here so that the
    // .spz still records them as failed (they are not retried until the file changes).
    std::vector<Item> failedItems;
    std::atomic<int> failures{0};  // thumbnails that failed since this data was created
    std::mutex encMutex;           // ThumbSlot::enc: written by workers, read by SaveCache (another thread)
    std::atomic<int> deferred{0};  // slots in state 5
    int retryRounds = 0;           // UI thread: automatic retries of deferred slots done so far
    // bookmarks (しおり), kept in the .spz: shared with the other windows showing this folder / archive
    MarkSetPtr marks;              // null: none here (no .spz may be read for this folder)
    bool marksWritable = false;    // they may be changed (the .spz may be written)
    bool markFilter = false;       // [表示] → しおりのあるファイルだけ表示: only the bookmarked items are listed
    CollectionPtr fullColl;        // markFilter: the whole contents (shown again when the filter is turned off)
    // status bar: numbers of files and folders, counted once for these contents (not on every paint)
    const Collection* countedColl = nullptr;
    size_t countedSize = 0;
    int nFiles = 0, nFolders = 0;
};
// Decoded thumbnails stay in memory until the catalog is closed (or shows other contents), so that
// they appear at once when the view is scrolled back.

// Watches the folder shown in a catalog: files / folders added, deleted or renamed are reported to
// the window (WM_APP_DIRCHANGED); the window reloads after [Watch] DelayMs without further changes.
// Our own cache files (_thumbnail.spz and the temporary *.spz.tmp) are ignored.
class DirWatcher {
public:
    DirWatcher(const std::wstring& dir, HWND hwnd) : dir_(dir), hwnd_(hwnd) {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_) th_ = std::thread(&DirWatcher::Run, this);
    }
    ~DirWatcher() {
        if (stop_) SetEvent(stop_);
        if (th_.joinable()) th_.join();
        if (stop_) CloseHandle(stop_);
    }
    const std::wstring& Dir() const { return dir_; }

private:
    static bool Ignored(const std::wstring& name) {
        std::wstring f = ToLower(FileNameOf(name));
        if (f == L"_thumbnail.spz") return true;
        return f.size() > 8 && f.compare(f.size() - 8, 8, L".spz.tmp") == 0;
    }
    void Run() {
        HANDLE h = CreateFileW(dir_.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;  // e.g. a share that does not support it: no automatic reload
        OVERLAPPED ov = {};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::vector<DWORD> buf(16384);  // 64 KB, DWORD aligned
        while (ov.hEvent) {
            ResetEvent(ov.hEvent);
            if (!ReadDirectoryChangesW(h, buf.data(), (DWORD)(buf.size() * sizeof(DWORD)), FALSE,
                                       FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, nullptr, &ov, nullptr))
                break;
            HANDLE hs[2] = {ov.hEvent, stop_};
            DWORD n = 0;
            if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &n, TRUE);
                break;
            }
            if (!GetOverlappedResult(h, &ov, &n, FALSE)) break;  // the folder was deleted, etc.
            bool relevant = n == 0;  // 0 = too many changes for the buffer: assume something relevant
            for (BYTE* p = (BYTE*)buf.data(); n && !relevant;) {
                auto* fi = (FILE_NOTIFY_INFORMATION*)p;
                if (!Ignored(std::wstring(fi->FileName, fi->FileNameLength / sizeof(wchar_t)))) relevant = true;
                if (!fi->NextEntryOffset) break;
                p += fi->NextEntryOffset;
            }
            if (relevant) PostMessageW(hwnd_, WM_APP_DIRCHANGED, 0, 0);
        }
        if (ov.hEvent) CloseHandle(ov.hEvent);
        CloseHandle(h);
    }
    std::wstring dir_;
    HWND hwnd_;
    HANDLE stop_ = nullptr;
    std::thread th_;
};

// A catalog tab ([設定] → カタログをタブで表示する): the state of a catalog that is not shown. The
// shown one lives in CatalogWin itself (data / sel / scrollY / watch).
struct CatalogTab {
    std::shared_ptr<CatalogData> data;
    int sel = -1, scrollY = 0;
    std::unique_ptr<DirWatcher> watch;
};

struct CatalogWin {
    HWND hwnd = nullptr;
    std::vector<CatalogTab> tabs;  // empty: a single catalog (no tab strip); else tabs[active] is the shown one
    int active = 0;
    std::vector<RECT> tabRects, tabClose;  // tab strip hit areas (set while painting; empty = not shown)
    int tabFirst = 0;                      // first tab shown when they do not all fit
    RECT tabList = {};                     // "▼" button listing all tabs (only when some are not shown)
    int dragTab = -1;                      // tab pressed with the left button (may be dragged)
    POINT dragStart = {};
    bool dragging = false;
    std::unique_ptr<DirWatcher> watch;  // folder catalogs only ([Watch] AutoRefresh)
    std::shared_ptr<CatalogData> data;
    int scrollY = 0, sel = -1;
    int cols = 1, tileW = 1, tileH = 1, marginX = 0, contentH = 0, fontH = 16, pad = 8;
    bool inLayout = false;
    HWND tree = nullptr;          // folder tree pane (when shown)
    bool splitDrag = false;
    std::wstring pendingNav;      // folder chosen in the tree with the keyboard (opened after a short delay)
    // tooltip: time stamp and size of the selected item while the mouse rests on it (catalog focused)
    HWND tip = nullptr;
    RECT tipRect = {};
    int tipIndex = -1;
    std::wstring tipText;
    // Offset screen - workspace coordinates (GetWindowPlacement) as Windows applies it to this window,
    // learned while the window was normal on display wsMon with work area wsWork (taskbar at the
    // top / left: the restore position of a maximized window is converted with it).
    bool wsKnown = false;
    POINT wsDelta = {};
    HMONITOR wsMon = nullptr;
    RECT wsWork = {};
    // thumbnail cache (.spz) of the contents shown: its size for the status bar (-1: there is none)
    int64_t spzBytes = -1;
};

static const int kTreeNavTimer = 1;
static const int kSkipTimer = 2;   // removes broken images shortly after they are found
static const int kRetryTimer = 3;  // retries thumbnails deferred by the memory limit
static const int kMaxRetryRounds = 5;
static const int kDisplayTimer = 5;  // after the displays changed (a burst of WM_DISPLAYCHANGE is handled once)
static const int kWatchTimer = 4;  // reload after the folder changed ([Watch] DelayMs without further changes)
static int SplitW() { return DpiScale(5); }
// Height of the tab strip at the top (0 without tabs); the tree and thumbnails are below it.
static int TabH(const CatalogWin* w) { return w->tabs.empty() ? 0 : w->fontH + DpiScale(12); }
// Height of the status bar at the bottom ([表示] → ステータスバーを表示; 0 when hidden).
static int StatusH(const CatalogWin* w) { return g_settings.showStatusBar ? w->fontH + DpiScale(8) : 0; }
// Client area of the thumbnails' scrolling view (below the tab strip, above the status bar; its left
// side may hold the tree).
static RECT ViewRect(const CatalogWin* w) {
    RECT rc;
    GetClientRect(w->hwnd, &rc);
    rc.bottom = std::max<LONG>(0, rc.bottom - StatusH(w));
    rc.top = std::min<LONG>(rc.bottom, TabH(w));
    return rc;
}
static int ViewH(const CatalogWin* w) {
    RECT rc = ViewRect(w);
    return std::max<LONG>(0, rc.bottom - rc.top);
}
// Tree width actually used: the saved width, but never so wide that no thumbnail column is left
// (e.g. an INI from a PC with a larger screen, or a narrow window).
static int TreeW(const CatalogWin* w) {
    RECT rc;
    GetClientRect(w->hwnd, &rc);
    int maxW = std::max(DpiScale(80), (int)rc.right - DpiScale(120));
    return std::max(DpiScale(80), std::min(g_settings.treeWidth, maxW));
}
static int ViewLeft(const CatalogWin* w) { return w->tree ? TreeW(w) + SplitW() : 0; }

// Folder currently shown (an archive's folder for archive catalogs).
static std::wstring CurrentDir(const CatalogWin* w);
static void SyncTree(CatalogWin* w) {
    if (!w->tree) return;
    std::wstring d = CurrentDir(w);
    if (!d.empty()) FolderTreeSync(w->tree, d);
}

static int MissingThumbs(const struct CatalogData* d);
static RECT TileRect(CatalogWin* w, int i);
static void InvalidateStatus(CatalogWin* w);

// ---------------------------------------------------------------------------
// Tooltip for the selected item
// ---------------------------------------------------------------------------
static std::wstring FormatSize(uint64_t n) { return TN("unit.bytes", n); }

// The .spz of the contents shown (folder: _thumbnail.spz, archive: <archive>.spz), measured again.
static void UpdateSpzSize(CatalogWin* w) {
    std::wstring path;
    if (w->data) path = !w->data->cachePath.empty() ? w->data->cachePath
                        : w->data->coll->listed     ? ThumbCachePath(*w->data->coll) : std::wstring();
    int64_t bytes = -1;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!path.empty() && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
        !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        bytes = (int64_t)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
    if (bytes == w->spzBytes) return;
    w->spzBytes = bytes;
    InvalidateStatus(w);
}

// A .spz was written / deleted somewhere (any thread): every catalog window checks its own again.
static BOOL CALLBACK SpzChangedProc(HWND h, LPARAM) {
    if (IsCatalogWindow(h)) PostMessageW(h, WM_APP_SPZCHANGED, 0, 0);
    return TRUE;
}
static void OnSpzChanged() { EnumWindows(SpzChangedProc, 0); }

static void CreateTip(CatalogWin* w) {
    w->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                             CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, w->hwnd, nullptr, g_hInst, nullptr);
    if (!w->tip) return;
    TTTOOLINFOW ti = {};
    ti.cbSize = TTTOOLINFOW_V2_SIZE;
    ti.uFlags = TTF_SUBCLASS;  // the tooltip watches the mouse over our window itself
    ti.hwnd = w->hwnd;
    ti.uId = 1;
    ti.lpszText = LPSTR_TEXTCALLBACKW;
    SendMessageW(w->tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(w->tip, TTM_SETMAXTIPWIDTH, 0, DpiScale(600));  // allows the multi-line text
    if (CatalogFontCustom()) SendMessageW(w->tip, WM_SETFONT, (WPARAM)g_catalogFont, FALSE);
    SendMessageW(w->tip, TTM_ACTIVATE, GetFocus() == w->hwnd, 0);
    SetWindowTheme(w->tip, Theme().dark ? L"DarkMode_Explorer" : nullptr, nullptr);
}

static int HitTest(CatalogWin* w, int x, int y);
static int TabHit(CatalogWin* w, int x, int y, bool* onClose);
static const int kTipTab = -100;  // tipIndex for tab i: kTipTab - i (the tab's folder path / archive name)

// Keeps the tool rectangle on the tile under the mouse (called on mouse moves and after every
// paint, since scrolling and layout changes repaint). The tip is hidden when the mouse moves to
// another item.
static void UpdateTip(CatalogWin* w) {
    if (!w->tip) return;
    RECT r = {0, 0, 0, 0};
    POINT pt;
    RECT cl;
    GetCursorPos(&pt);
    ScreenToClient(w->hwnd, &pt);
    GetClientRect(w->hwnd, &cl);
    int idx = (w->data && PtInRect(&cl, pt)) ? HitTest(w, pt.x, pt.y) : -1;
    if (idx >= 0) {
        RECT rc = ViewRect(w), t = TileRect(w, idx);
        IntersectRect(&r, &t, &rc);
    } else if (!w->tabs.empty() && PtInRect(&cl, pt)) {  // over a tab: its full path
        bool onClose = false;
        const int ti = TabHit(w, pt.x, pt.y, &onClose);
        if (ti >= 0 && ti < (int)w->tabRects.size()) {
            idx = kTipTab - ti;
            r = w->tabRects[ti];
        }
    }
    if (idx != w->tipIndex) SendMessageW(w->tip, TTM_POP, 0, 0);
    if (idx != w->tipIndex || !EqualRect(&r, &w->tipRect)) {
        w->tipIndex = idx;
        w->tipRect = r;
        TTTOOLINFOW ti = {};
        ti.cbSize = TTTOOLINFOW_V2_SIZE;
        ti.hwnd = w->hwnd;
        ti.uId = 1;
        ti.rect = r;
        SendMessageW(w->tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
    }
}

static const wchar_t* TipText(CatalogWin* w) {
    w->tipText.clear();
    if (w->tipIndex <= kTipTab) {  // a tab: the full path of its folder; an archive's file name only
        const int ti = kTipTab - w->tipIndex;
        if (ti >= (int)w->tabs.size()) return L"";
        const std::shared_ptr<CatalogData>& d = ti == w->active ? w->data : w->tabs[ti].data;
        if (d && d->coll) w->tipText = d->coll->isArchive ? FileNameOf(d->coll->source) : d->coll->source;
        return w->tipText.c_str();
    }
    if (!w->data || w->tipIndex < 0 || w->tipIndex >= w->data->n) return L"";
    const Item& it = w->data->coll->items[w->tipIndex];
    w->tipText = (it.inArchive ? FileNameOf(it.name) : it.name) + L"\r\n" + FormatFileTime(it.time);
    if (it.kind != ItemKind::Folder) w->tipText += L"\r\n" + FormatSize(it.size);
    return w->tipText.c_str();
}
static CatalogWin* GetWin(HWND h) { return (CatalogWin*)GetWindowLongPtrW(h, GWLP_USERDATA); }

// Learns the workspace offset of a normal (not maximized / minimized / snapped) window: the
// difference between its screen rectangle and its placement rectangle.
static void LearnWorkspaceOffset(HWND hwnd) {
    CatalogWin* cw = GetWin(hwnd);
    WINDOWPLACEMENT wp = {sizeof wp};
    RECT sr;
    MONITORINFO mi = {sizeof mi};
    if (!cw || IsZoomed(hwnd) || IsIconic(hwnd) || !GetWindowPlacement(hwnd, &wp) || !GetWindowRect(hwnd, &sr)) return;
    const RECT& np = wp.rcNormalPosition;
    if (sr.right - sr.left != np.right - np.left || sr.bottom - sr.top != np.bottom - np.top) return;  // snapped
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(mon, &mi)) return;
    cw->wsDelta = POINT{sr.left - np.left, sr.top - np.top};
    cw->wsMon = mon;
    cw->wsWork = mi.rcWork;
    cw->wsKnown = true;
}

// The normal (restored) rectangle of a catalog window in screen coordinates, and whether it is
// maximized (a minimized window: whether it comes back maximized).
static bool NormalScreenRect(HWND hwnd, RECT& r, bool& mx) {
    WINDOWPLACEMENT wp = {sizeof wp};
    if (!GetWindowPlacement(hwnd, &wp)) return false;
    r = wp.rcNormalPosition;  // workspace coordinates (relative to the work area)
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    const bool iconic = wp.showCmd == SW_SHOWMINIMIZED || IsIconic(hwnd);
    mx = iconic ? (wp.flags & WPF_RESTORETOMAXIMIZED) != 0 : IsZoomed(hwnd) != FALSE;
    RECT sr;
    if (!iconic && !mx && GetWindowRect(hwnd, &sr) && sr.right - sr.left == w && sr.bottom - sr.top == h) {
        r = sr;  // a normal window: its screen position as it is (also across the border of two displays)
        LearnWorkspaceOffset(hwnd);
    } else {
        // maximized / snapped / minimized: to screen coordinates. With the offset Windows used for this window
        // while it was normal on the same display (same work area: the taskbar was not moved);
        // otherwise the offset of the work area on that display (taskbar at the top / left).
        CatalogWin* cw = GetWin(hwnd);
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {sizeof mi};
        const bool haveMi = GetMonitorInfoW(mon, &mi) != FALSE;
        if (cw && cw->wsKnown && cw->wsMon == mon && haveMi && EqualRect(&cw->wsWork, &mi.rcWork)) {
            OffsetRect(&r, cw->wsDelta.x, cw->wsDelta.y);
        } else {
            mi = MONITORINFO{sizeof mi};
            if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi))
                OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
        }
    }
    return true;
}

// Remembers the position and size of the catalog window the user last moved / resized / closed.
static void SaveWindowSize(HWND hwnd, bool closing = false) {
    if (!closing && !IsWindowVisible(hwnd)) return;  // a closing window is already hidden
    if (IsIconic(hwnd)) return;
    RECT r;
    bool mx = false;
    if (!NormalScreenRect(hwnd, r, mx)) return;
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w == g_settings.catalogW && h == g_settings.catalogH && mx == g_settings.catalogMax && g_settings.catalogPos &&
        r.left == g_settings.catalogX && r.top == g_settings.catalogY)
        return;
    g_settings.catalogW = w;
    g_settings.catalogH = h;
    g_settings.catalogMax = mx;
    g_settings.catalogX = r.left;
    g_settings.catalogY = r.top;
    g_settings.catalogPos = true;
    g_settings.Save();
}

// Keeps a window on the displays of this PC (the INI may come from a PC with other monitors):
//  - the whole window on the displays (also across the border of two) -> unchanged
//  - otherwise it is put on one display: the one with its top-left corner, else the one showing the
//    largest part of it, else the main display (top left, small margin). It is moved back onto that
//    display (same size); smaller only when it is larger than the display (e.g. a low 1920x515 display)
void FitWindowToDisplays(HWND hwnd) {
    RECT r;
    if (!GetWindowRect(hwnd, &r)) return;
    if (RectOnDisplays(r, DpiScale(8))) return;  // e.g. across two displays of the same height
    const int m = DpiScale(16);
    int x = r.left, y = r.top, w = r.right - r.left, h = r.bottom - r.top;
    MONITORINFO mi = {sizeof mi};
    POINT tl = {x, y};
    HMONITOR mon = MonitorFromPoint(tl, MONITOR_DEFAULTTONULL);
    bool onScreen = mon && GetMonitorInfoW(mon, &mi) && PtInRect(&mi.rcWork, tl);
    if (!onScreen) {
        mi = MONITORINFO{sizeof mi};
        mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);  // largest part (top-left corner above a lower display)
        if (!mon || !GetMonitorInfoW(mon, &mi)) {
            mi = MONITORINFO{sizeof mi};
            if (!GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) return;
            x = mi.rcWork.left + m;
            y = mi.rcWork.top + m;
        }
    }
    const RECT& wa = mi.rcWork;
    // (moving first: shrinking first made a window saved low on a display tiny, e.g. 312x206 on 1920x515)
    const int waW = wa.right - wa.left, waH = wa.bottom - wa.top;
    if (w > waW) w = std::max(1, waW - 2 * m);
    if (h > waH) h = std::max(1, waH - 2 * m);
    if (x + w > wa.right) x = std::max((int)wa.left, (int)wa.right - m - w);
    if (y + h > wa.bottom) y = std::max((int)wa.top, (int)wa.bottom - m - h);
    if (x < wa.left) x = std::max((int)wa.left, std::min((int)wa.left + m, (int)wa.right - w));
    if (y < wa.top) y = std::max((int)wa.top, std::min((int)wa.top + m, (int)wa.bottom - h));
    if (x != r.left || y != r.top || w != r.right - r.left || h != r.bottom - r.top)
        SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// After the displays changed while running (a display disconnected, the arrangement changed):
// a window that no display shows any more is put back on the displays (Windows normally does
// this itself; then the window is visible again and nothing happens here). Windows that are
// still partly visible are left alone: a temporary change of the resolution (e.g. by a game)
// must not shrink or move them for good. Minimized windows are restored to a visible place by
// Windows itself.
// (the frame of a maximized window reaches a few pixels into the display next to it: that does not
// count as being shown there)
bool ShownOnDisplays(HWND hwnd) {
    RECT r;
    if (!GetWindowRect(hwnd, &r)) return true;
    InflateRect(&r, -DpiScale(10), -DpiScale(10));
    return r.right <= r.left || r.bottom <= r.top || MonitorFromRect(&r, MONITOR_DEFAULTTONULL) != nullptr;
}
void KeepOnDisplays(HWND hwnd) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || ShownOnDisplays(hwnd)) return;
    const bool mx = IsZoomed(hwnd) != FALSE;
    if (mx) ShowWindow(hwnd, SW_SHOWNOACTIVATE);  // restore (the normal position is just as lost)
    if (!ShownOnDisplays(hwnd)) FitWindowToDisplays(hwnd);
    // maximized again, on the display it is on now (posted: after the restore has been handled)
    if (mx) PostMessageW(hwnd, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
}

// A catalog window of this spiviewer64 (with [Startup] SingleInstance=0 another spiviewer64 may have
// windows of the same class; their data cannot be used here).
bool IsCatalogWindow(HWND h) {
    wchar_t cls[64];
    DWORD pid = 0;
    return GetClassNameW(h, cls, 64) && wcscmp(cls, kCatalogClass) == 0 && GetWindowThreadProcessId(h, &pid) &&
           pid == GetCurrentProcessId();
}

// ---------------------------------------------------------------------------
// Thumbnail workers
// ---------------------------------------------------------------------------
static bool Claim(CatalogData* d, int i) {
    if (d->coll->items[i].kind != ItemKind::Image) return false;
    int expected = 0;
    return d->slots[i].state.compare_exchange_strong(expected, 1);
}

// Diagnostics: set the environment variable SPIVIEWER64_LOG=<file> to log thumbnail creation.
static void DebugLog(const std::wstring& line) {
    static std::mutex m;
    static std::wstring path = [] {
        wchar_t b[MAX_PATH * 2] = {0};
        DWORD n = GetEnvironmentVariableW(L"SPIVIEWER64_LOG", b, MAX_PATH * 2);
        return (n > 0 && n < MAX_PATH * 2) ? std::wstring(b) : std::wstring();
    }();
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(m);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    std::string u = WToU8(line + L"\r\n");
    DWORD put = 0;
    WriteFile(f, u.data(), (DWORD)u.size(), &put, nullptr);
    CloseHandle(f);
}

// Writes the .spz cache: unchanged entries reuse their stored JPEG bytes, so only
// thumbnails created in this session were encoded. The first save of a folder is made by the
// user (F6); an existing .spz is then kept up to date automatically (autoSave).
// The window is told that a save ended; a failed save the user asked for (F6) is reported with the
// path of the .spz that failed (lp: a new std::wstring; the tab may have changed meanwhile).
static void NotifySaved(CatalogData* d, bool ok, bool manual) {
    if (d->closed) return;
    std::wstring* failed = (!ok && manual) ? new std::wstring(d->cachePath) : nullptr;
    if (!PostMessageW(d->hwnd, WM_APP_SAVED, ok ? 1 : 0, RegisterPosted(failed))) delete (std::wstring*)TakePosted((LPARAM)failed);
}

static void SaveCache(CatalogData* d, bool manual) {
    if (!d->useCache || d->noSave) return;
    if (!d->dirty.exchange(false) && FileExists(d->cachePath)) {  // nothing changed since the last save
        NotifySaved(d, true, manual);
        return;
    }
    ThumbCacheFile f;
    f.thumb = (uint32_t)d->thumb;
    f.bg = (uint32_t)d->bg;
    // The JPEGs are written straight from the slots (no copy); the lock keeps workers from replacing
    // one meanwhile (saves normally run when no worker is active, so nobody waits).
    std::unique_lock<std::mutex> encLock(d->encMutex);
    for (int i = 0; i < d->n; i++) {
        const Item& it = d->coll->items[i];
        if (it.kind != ItemKind::Image) continue;
        int st = d->slots[i].state.load();
        ThumbCacheEntry e;
        if ((st == 2 || st == 4) && !d->slots[i].enc.empty()) e.ref = &d->slots[i].enc;
        else if (st == 3) e.flags = THUMB_FAILED;
        else continue;
        e.key = ThumbKey(it);
        e.size = it.size;
        e.time = it.time;
        f.entries.push_back(std::move(e));
    }
    for (const Item& it : d->failedItems) {  // removed from the catalog, still remembered as failed
        ThumbCacheEntry e;
        e.key = ThumbKey(it);
        e.size = it.size;
        e.time = it.time;
        e.flags = THUMB_FAILED;
        f.entries.push_back(std::move(e));
    }
    if (d->marks) {  // bookmarks: in the flags; a bookmarked image without a thumbnail yet gets an entry of its own
        std::lock_guard<std::mutex> lk(d->marks->m);
        std::map<std::wstring, uint32_t> left = d->marks->marks;
        for (ThumbCacheEntry& e : f.entries) {
            auto m = left.find(e.key);
            if (m == left.end()) continue;
            e.flags |= (m->second << kMarkShift) & kMarkMask;
            left.erase(m);
        }
        for (int i = 0; i < d->n && !left.empty(); i++) {
            const Item& it = d->coll->items[i];
            auto m = Markable(it) ? left.find(ThumbKey(it)) : left.end();
            if (m == left.end()) continue;
            ThumbCacheEntry e;
            e.key = m->first;
            e.size = it.size;
            e.time = it.time;
            e.flags = (m->second << kMarkShift) & kMarkMask;
            f.entries.push_back(std::move(e));
            left.erase(m);
        }
    }
    if (f.entries.empty()) {
        // Nothing to keep: an existing .spz then only held bookmarks and the last one was removed (a
        // folder of archives only, or images without a saved thumbnail yet). It is deleted, so the
        // folder is as before the first bookmark (no automatic saving any more).
        if (FileExists(d->cachePath)) {
            bool ok = RemoveThumbCache(d->cachePath);
            if (ok) d->autoSave = false;
            NotifySaved(d, ok, manual);
        }
        return;
    }
    bool ok = SaveThumbCache(d->cachePath, f);
    if (!ok) d->dirty = true;
    DebugLog(std::wstring(L"cache saved: ") + (ok ? L"ok " : L"FAILED ") + std::to_wstring(f.entries.size()) + L" entries");
    if (ok) d->autoSave = true;  // after the first (manual) save, later changes are saved automatically
    NotifySaved(d, ok, manual);
}

static void ThumbWorker(std::shared_ptr<CatalogData> d);

static void StartWorkers(const std::shared_ptr<CatalogData>& d, int n) {
    for (int i = 0; i < n; i++) {
        d->active++;
        std::thread(ThumbWorker, d).detach();
    }
}

static void ThumbWorker(std::shared_ptr<CatalogData> d) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        if (d->closed || d->paused) break;
        int idx = -1;
        int a = std::max(0, (int)d->visFirst), b = std::min(d->n - 1, (int)d->visLast);
        for (int i = a; i <= b; i++)
            if (Claim(d.get(), i)) { idx = i; break; }
        if (idx < 0) {
            for (int i = d->scan; i < d->n; i++) {
                if (Claim(d.get(), i)) { idx = i; break; }
                d->scan = i + 1;
            }
        }
        if (idx < 0) break;
        std::wstring err;
        ImagePtr t = LoadItemThumb(d->coll->items[idx], d->thumb, d->bg, &err);
        if (!t && TemporaryFailure()) {  // memory limit / plug-in host unavailable: not a broken file
            d->slots[idx].state.store(5);
            d->deferred++;
            if (!d->closed && !d->repaintPending.exchange(true)) PostMessageW(d->hwnd, WM_APP_THUMB, 0, 0);
            continue;
        }
        d->slots[idx].img = t;
        if (t && d->useCache) {  // JPEG for the .spz
            std::vector<uint8_t> enc;
            EncodeThumbJpeg(*t, enc);
            std::lock_guard<std::mutex> lk(d->encMutex);
            d->slots[idx].enc.swap(enc);
        }
        d->slots[idx].state.store(t ? 2 : 3);
        if (!t) d->failures++;
        d->dirty = true;
        DebugLog(L"thumbnail created: " + d->coll->items[idx].name);
        if (!d->closed && !d->repaintPending.exchange(true)) PostMessageW(d->hwnd, WM_APP_THUMB, 0, 0);
    }
    if (--d->active == 0) {
        if (d->saveRequested.exchange(false)) SaveCache(d.get(), true);
        else if (d->autoSave && d->dirty) SaveCache(d.get(), false);  // existing .spz: update it
    }
    CoUninitialize();
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------
static void UpdateVisible(CatalogWin* w) {
    if (!w->data) return;
    int first = (w->scrollY / w->tileH) * w->cols;
    int last = ((w->scrollY + ViewH(w) - 1) / w->tileH + 1) * w->cols - 1;
    w->data->visFirst = first;
    w->data->visLast = last;
}

static void Layout(CatalogWin* w) {
    if (w->inLayout) return;
    w->inLayout = true;
    // Two passes: showing/hiding the scroll bar changes the client width.
    for (int pass = 0; pass < 2; pass++) {
        RECT rc;
        GetClientRect(w->hwnd, &rc);
        int t = w->data ? w->data->thumb : g_settings.thumbSize;
        w->pad = DpiScale(8);
        w->tileW = t + w->pad * 2;
        // a larger catalog font ([Font]): keep room for a few characters of the name per line
        if (CatalogFontCustom()) w->tileW = std::max(w->tileW, w->fontH * 5);
        w->tileH = t + w->pad * 2 + w->fontH * 2 + DpiScale(4);
        int left = ViewLeft(w);
        int width = std::max(0, (int)rc.right - left);
        w->cols = std::max(1, width / w->tileW);
        w->marginX = left + std::max(0, (width - w->cols * w->tileW) / 2);
        int n = w->data ? w->data->n : 0;
        int rows = (n + w->cols - 1) / w->cols;
        w->contentH = rows * w->tileH;
        const int vh = ViewH(w);
        w->scrollY = std::max(0, std::min(w->scrollY, w->contentH - vh));
        SCROLLINFO si = {sizeof si, SIF_ALL};
        si.nMin = 0;
        si.nMax = std::max(0, w->contentH - 1);
        si.nPage = (UINT)std::max(0, vh);
        si.nPos = w->scrollY;
        SetScrollInfo(w->hwnd, SB_VERT, &si, TRUE);
        RECT rc2;
        GetClientRect(w->hwnd, &rc2);
        if (rc2.right == rc.right && rc2.bottom == rc.bottom) break;
    }
    w->inLayout = false;
    if (w->tree) {
        RECT v = ViewRect(w);
        MoveWindow(w->tree, 0, v.top, TreeW(w), std::max<LONG>(0, v.bottom - v.top), TRUE);
    }
    UpdateVisible(w);
}

// Shows / hides the tree according to the setting.
static void EnsureTree(CatalogWin* w) {
    if (g_settings.showTree && !w->tree) {
        w->tree = FolderTreeCreate(w->hwnd);
        SyncTree(w);
    } else if (!g_settings.showTree && w->tree) {
        DestroyWindow(w->tree);
        w->tree = nullptr;
    }
    Layout(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void SetScroll(CatalogWin* w, int y) {
    y = std::max(0, std::min(y, w->contentH - ViewH(w)));
    if (y == w->scrollY) return;
    w->scrollY = y;
    SetScrollPos(w->hwnd, SB_VERT, y, TRUE);
    UpdateVisible(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static RECT TileRect(CatalogWin* w, int i) {
    int r = i / w->cols, c = i % w->cols;
    RECT t;
    t.left = w->marginX + c * w->tileW;
    t.top = r * w->tileH - w->scrollY + TabH(w);
    t.right = t.left + w->tileW;
    t.bottom = t.top + w->tileH;
    return t;
}

// Only a part drawn again: a tile (e.g. the selection moved), the status bar, the thumbnails' view.
static void InvalidateTile(CatalogWin* w, int i) {
    if (!w->data || i < 0 || i >= w->data->n) return;
    RECT t = TileRect(w, i), v = ViewRect(w), r;
    if (IntersectRect(&r, &t, &v)) InvalidateRect(w->hwnd, &r, FALSE);
}
static void InvalidateStatus(CatalogWin* w) {
    const int sh = StatusH(w);
    if (sh <= 0) return;
    RECT rc;
    GetClientRect(w->hwnd, &rc);
    rc.top = std::max<LONG>(0, rc.bottom - sh);
    InvalidateRect(w->hwnd, &rc, FALSE);
}

static void EnsureVisible(CatalogWin* w, int i) {
    if (i < 0) return;
    int top = (i / w->cols) * w->tileH;
    if (top < w->scrollY) SetScroll(w, top);
    else if (top + w->tileH > w->scrollY + ViewH(w)) SetScroll(w, top + w->tileH - ViewH(w));
}

static int HitTest(CatalogWin* w, int x, int y) {
    if (!w->data || x < w->marginX || y < TabH(w) || y >= ViewRect(w).bottom) return -1;  // not on the tab strip / status bar
    int c = (x - w->marginX) / w->tileW;
    if (c >= w->cols) return -1;
    int r = (y - TabH(w) + w->scrollY) / w->tileH;
    int i = r * w->cols + c;
    return (i >= 0 && i < w->data->n) ? i : -1;
}

static void UpdateTitle(CatalogWin* w) {
    std::wstring t;
    if (w->data) {
        t = w->data->coll->source + L" - " APP_NAME;
    } else {
        t = TF("cat.title_empty", {APP_NAME});
    }
    SetWindowTextIfChanged(w->hwnd, t);
}

// Removes images whose thumbnail failed (state 3) from not-yet-started catalog data.
// Returns the new index of item `sel`.
static int DropFailed(CatalogData* d, int sel) {
    if (g_settings.showBrokenFiles) return sel;  // [Display] BrokenFiles=Show: they stay (file_x.ico)
    std::vector<int> keep;
    for (int i = 0; i < d->n; i++)
        if (!(d->coll->items[i].kind == ItemKind::Image && d->slots[i].state.load() == 3)) keep.push_back(i);
    if ((int)keep.size() == d->n) return sel;
    auto c = std::make_shared<Collection>(*d->coll);
    c->items.clear();
    std::unique_ptr<ThumbSlot[]> slots(new ThumbSlot[std::max<size_t>(1, keep.size())]);
    int newSel = 0;
    for (size_t k = 0; k < keep.size(); k++) {
        int i = keep[k];
        if (i <= sel) newSel = (int)k;
        c->items.push_back(d->coll->items[i]);
        slots[k].img = std::move(d->slots[i].img);
        slots[k].enc = std::move(d->slots[i].enc);
        slots[k].state.store(d->slots[i].state.load());
    }
    for (int i = 0; i < d->n; i++)
        if (d->coll->items[i].kind == ItemKind::Image && d->slots[i].state.load() == 3) d->failedItems.push_back(d->coll->items[i]);
    d->coll = c;
    d->n = (int)c->items.size();
    d->slots.swap(slots);
    return newSel;
}

// Watches the folder shown (folder catalogs only, [Watch] AutoRefresh) for added / removed files.
static void UpdateWatch(CatalogWin* w) {
    std::wstring wdir = (w->data && w->data->coll->listed && !w->data->coll->isArchive && g_settings.autoRefresh)
                            ? w->data->coll->source : std::wstring();
    if (!w->watch || w->watch->Dir() != wdir) {
        w->watch.reset();
        if (!wdir.empty()) w->watch.reset(new DirWatcher(wdir, w->hwnd));
        KillTimer(w->hwnd, kWatchTimer);
    }
}

// reuseThumbs: finished thumbnails of the previous contents are kept (matched by path; only for
//              files whose size and time are unchanged)
// keepScroll: keep the scroll position (used when broken images are removed / after a reload)
// listChanged: files were added / removed (automatic reload): the .spz is brought up to date
static void SetCollection(CatalogWin* w, const CollectionPtr& coll, int sel, bool reuseThumbs = false,
                          bool keepScroll = false, bool listChanged = false) {
    const int oldScroll = w->scrollY;
    std::shared_ptr<CatalogData> old = w->data;
    if (w->data) {
        // Same contents shown again (re-sort, broken images removed): the new data takes over the
        // thumbnails and the pending save, so the old one must not write an older .spz afterwards.
        if (reuseThumbs) w->data->noSave = true;
        w->data->closed = true;
        w->data.reset();
    }
    if (coll) {
        auto d = std::make_shared<CatalogData>();
        d->coll = coll;
        d->n = (int)coll->items.size();
        d->slots.reset(new ThumbSlot[std::max(1, d->n)]);
        d->thumb = g_settings.thumbSize;
        d->bg = kCheckerBg;  // transparency on a checkerboard: the same thumbnails in both themes
        d->otherFiles = g_settings.showOtherFiles;
        d->brokenFiles = g_settings.showBrokenFiles;
        d->hwnd = w->hwnd;
        if (reuseThumbs && old && old->thumb == d->thumb) {
            std::map<std::wstring, int> idx;
            for (int i = 0; i < old->n; i++) idx[old->coll->items[i].path] = i;
            for (int i = 0; i < d->n; i++) {
                auto f = idx.find(coll->items[i].path);
                if (f == idx.end()) continue;
                ThumbSlot& o = old->slots[f->second];
                const Item& oi = old->coll->items[f->second];
                if (oi.size != coll->items[i].size || oi.time != coll->items[i].time) continue;  // changed file
                int st = o.state.load();
                if (st == 2 || st == 3 || st == 4) {
                    d->slots[i].img = o.img;
                    d->slots[i].enc = o.enc;
                    d->slots[i].state.store(st);
                }
            }
        }
        // (also a folder of archives only: its .spz then just keeps their bookmarks)
        bool anyMarkable = false;
        for (const Item& it : coll->items) anyMarkable = anyMarkable || Markable(it);
        d->useCache = coll->listed && anyMarkable;
        if (d->useCache && !ThumbCacheAllowed(*coll)) {
            d->useCache = false;  // thumbnails are still shown, just never cached here
            d->cacheBlocked = true;
        }
        if (d->useCache) d->cachePath = ThumbCachePath(*coll);
        if (g_settings.spzNoWrite) d->noSave = true;  // [Cache] NoWrite=1: an existing .spz is only read
        if (d->useCache && !reuseThumbs) {
            // Use cached thumbnails whose file is unchanged (same name, size and time).
            ThumbCacheFile cf;
            bool have = LoadThumbCache(d->cachePath, cf);
            d->marks = AcquireMarks(d->cachePath, have ? &cf : nullptr);  // also when the thumbnails are not used
            size_t used = 0;
            if (have && cf.thumb == (uint32_t)d->thumb && cf.bg == (uint32_t)d->bg) {
                std::map<std::wstring, size_t> byKey;
                for (size_t k = 0; k < cf.entries.size(); k++) byKey[cf.entries[k].key] = k;
                for (int i = 0; i < d->n; i++) {
                    const Item& it = coll->items[i];
                    if (it.kind != ItemKind::Image) continue;
                    auto f = byKey.find(ThumbKey(it));
                    if (f == byKey.end()) continue;
                    ThumbCacheEntry& e = cf.entries[f->second];
                    if (e.size != it.size || e.time != it.time) continue;  // changed -> recreate
                    if (e.flags & THUMB_FAILED) {
                        d->slots[i].state.store(3);
                    } else if (!e.data.empty()) {
                        d->slots[i].enc.swap(e.data);
                        d->slots[i].state.store(4);
                    } else {
                        continue;
                    }
                    used++;
                }
            }
            if (have) {  // entries that only carry the bookmark of a listed image / archive are in use too
                std::set<std::wstring> keys;
                for (int i = 0; i < d->n; i++)
                    if (Markable(coll->items[i])) keys.insert(ThumbKey(coll->items[i]));
                for (const ThumbCacheEntry& e : cf.entries)
                    if (e.data.empty() && !(e.flags & THUMB_FAILED) && MarkOfFlags(e.flags) && keys.count(e.key)) used++;
            }
            // Removed / changed files, or an old-format cache: rewrite even if nothing new is created.
            if (have && used != cf.entries.size()) d->dirty = true;
        }
        if (d->useCache && !d->marks) d->marks = AcquireMarks(d->cachePath);
        d->marksWritable = d->marks && MarksWritable(*coll);
        if (reuseThumbs && old) {
            d->failedItems = old->failedItems;
            if (old->dirty || listChanged) d->dirty = true;  // unsaved thumbnails carried over / files added or removed
            // files known to be broken (removed from the list before) stay removed while unchanged
            std::map<std::wstring, const Item*> failed;
            for (const Item& f : old->failedItems) failed[f.path] = &f;
            for (int i = 0; i < d->n; i++) {
                auto f = failed.find(coll->items[i].path);
                if (f != failed.end() && f->second->size == coll->items[i].size && f->second->time == coll->items[i].time &&
                    coll->items[i].kind == ItemKind::Image)
                    d->slots[i].state.store(3);
            }
            if (!failed.empty()) {  // DropFailed adds them to failedItems again
                std::vector<Item> keep;
                for (const Item& f : d->failedItems) {
                    bool listed = false;
                    for (int i = 0; i < d->n && !listed; i++) listed = coll->items[i].path == f.path;
                    if (!listed) keep.push_back(f);
                }
                d->failedItems.swap(keep);
            }
        }
        // Broken images (known from the .spz or found before) are not shown.
        if (sel >= 0) sel = DropFailed(d.get(), sel);
        else DropFailed(d.get(), 0);
        d->autoGen = true;
        // Only the first save is manual: an existing .spz is updated automatically.
        d->autoSave = d->useCache && (((reuseThumbs && old) && old->autoSave.load()) || FileExists(d->cachePath));
        // A save requested before re-sorting is carried over to the new contents.
        if (reuseThumbs && old && old->saveRequested.exchange(false)) d->saveRequested = true;
        w->data = d;
        w->sel = d->n ? std::max(0, std::min(sel, d->n - 1)) : -1;
    } else {
        w->sel = -1;
    }
    w->scrollY = keepScroll ? oldScroll : 0;
    Layout(w);
    if (!keepScroll) EnsureVisible(w, w->sel);
    UpdateVisible(w);
    UpdateTitle(w);
    SyncTree(w);
    // Remember the folder of the last catalog: it becomes the start-up / current folder next time.
    if (w->data && w->data->coll->listed) {
        std::wstring d = CurrentDir(w);
        if (!d.empty() && d != g_settings.lastDir) {
            g_settings.lastDir = d;
            g_settings.Save();
        }
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
    UpdateWatch(w);
    UpdateSpzSize(w);
    if (w->data && w->data->coll->ImageCount() > 0) StartWorkers(w->data, kWorkers);
}

// Automatic reload of a folder catalog after files were added / deleted / renamed. Nothing happens
// when the listing turns out to be the same (e.g. only a hidden or temporary file changed).
static void AutoReload(CatalogWin* w) {
    if (!w->data || !w->data->coll->listed || w->data->coll->isArchive) return;
    const Collection& cur = *w->data->coll;
    CollectionPtr c = BuildFolderCollection(cur.source, nullptr);
    if (!c) return;  // the folder itself is gone: keep what is shown
    if (c->sortKey != cur.sortKey || c->sortDesc != cur.sortDesc) SortCollection(*c, cur.sortKey, cur.sortDesc);
    // compare, leaving out the broken files that were removed from the list
    std::map<std::wstring, const Item*> failed;
    for (const Item& f : w->data->failedItems) failed[f.path] = &f;
    std::vector<const Item*> now;
    for (const Item& it : c->items) {
        auto f = failed.find(it.path);
        if (f != failed.end() && f->second->size == it.size && f->second->time == it.time) continue;
        now.push_back(&it);
    }
    bool same = now.size() == cur.items.size();
    for (size_t i = 0; same && i < now.size(); i++) {
        const Item& a = *now[i];
        const Item& b = cur.items[i];
        same = a.kind == b.kind && a.size == b.size && a.time == b.time && a.name == b.name;
    }
    if (same) return;
    DebugLog(L"auto reload: " + std::to_wstring(c->items.size()) + L" items");
    std::wstring selPath = (w->sel >= 0 && w->sel < (int)cur.items.size()) ? cur.items[w->sel].path : std::wstring();
    int sel = 0;
    for (size_t i = 0; i < c->items.size(); i++)
        if (c->items[i].path == selPath) { sel = (int)i; break; }
    SetCollection(w, c, sel, true, true, true);
}

static std::wstring CurrentDir(const CatalogWin* w) {
    if (!w->data) return std::wstring();
    const Collection& c = *w->data->coll;
    return c.isArchive ? ParentOf(c.source) : c.source;
}

static int MissingThumbs(const CatalogData* d) {
    int n = 0;
    for (int i = 0; i < d->n; i++)
        if (d->coll->items[i].kind == ItemKind::Image && d->slots[i].state.load() == 0) n++;
    return n;
}

// User command (F6): save the thumbnails to the .spz. If some are still being created,
// the save runs as soon as they are finished.
static void RequestSave(CatalogWin* w) {
    std::shared_ptr<CatalogData> d = w->data;
    if (g_settings.spzNoWrite) {
        ErrorBox(w->hwnd, T("err.spz_nowrite"));
        return;
    }
    if (d && d->cacheBlocked) {
        ErrorBox(w->hwnd, T("err.spz_blocked"));
        return;
    }
    if (!d || !d->useCache || d->coll->ImageCount() == 0) return;  // (archives only: no thumbnails)
    d->saveRequested = true;
    if (d->active == 0) {
        if (MissingThumbs(d.get()) > 0) {
            StartWorkers(d, kWorkers);  // the last worker saves
        } else if (d->saveRequested.exchange(false)) {
            std::thread([d] { SaveCache(d.get(), true); }).detach();
        }
    }
}

// Loads a folder or an archive into this catalog. selectPath: item to select afterwards.
static bool LoadInto(CatalogWin* w, const std::wstring& path, const std::wstring& selectPath) {
    std::wstring err;
    CollectionPtr c;
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    if (IsDirectory(path)) c = BuildFolderCollection(path, &err);
    else c = BuildArchiveCollection(path, &err);
    SetCursor(old);
    if (!c) {
        ErrorBox(w->hwnd, err);
        return false;
    }
    int sel = 0;
    if (!selectPath.empty()) {
        for (size_t i = 0; i < c->items.size(); i++)
            if (_wcsicmp(c->items[i].path.c_str(), selectPath.c_str()) == 0) { sel = (int)i; break; }
    }
    SetCollection(w, c, sel);
    return true;
}

bool CatalogLoadPath(HWND catalog, const std::wstring& path) {
    CatalogWin* w = GetWin(catalog);
    return w && LoadInto(w, path, std::wstring());
}

static void GoUp(CatalogWin* w) {
    if (!w->data) return;
    const std::wstring& src = w->data->coll->source;
    std::wstring parent = ParentOf(src);
    if (parent.empty() || !IsDirectory(parent)) return;
    LoadInto(w, parent, StripSlash(src));
}

// Re-sorts the current contents with the global sort setting, keeping selection and thumbnails.
static CollectionPtr InCatalogOrder(const CollectionPtr& coll, int& sel);
static void ApplySort(CatalogWin* w) {
    if (!w->data) return;
    int sel = w->sel;
    CollectionPtr c = InCatalogOrder(w->data->coll, sel);
    if (c == w->data->coll) return;  // already in that order
    SetCollection(w, c, std::max(0, sel), true);
}

static void RebuildCache(CatalogWin* w) {
    if (!w->data || !w->data->useCache || g_settings.spzNoWrite) return;  // NoWrite: the .spz is not deleted either
    // The bookmarks stay: held here while the file is deleted, taken over by the new contents and
    // written with the new thumbnails.
    MarkSetPtr keepMarks = w->data->marks;
    w->data->noSave = true;  // the old contents must not write the cache back
    // (RemoveThumbCache: the other windows showing this folder update their status bars)
    if (!w->data->cachePath.empty()) RemoveThumbCache(w->data->cachePath);
    else if (w->data->coll->listed) RemoveThumbCache(ThumbCachePath(*w->data->coll));
    std::wstring src = w->data->coll->source;
    std::wstring selPath = (w->sel >= 0) ? w->data->coll->items[w->sel].path : std::wstring();
    if (LoadInto(w, src, selPath)) {
        std::shared_ptr<CatalogData> d = w->data;
        bool anyMark = false;
        if (keepMarks) {
            std::lock_guard<std::mutex> lk(keepMarks->m);
            anyMark = !keepMarks->marks.empty();
        }
        if (d && d->useCache && anyMark) {  // the bookmarks are written at once (the thumbnails follow)
            d->dirty = true;
            std::thread([d] { SaveCache(d.get(), false); }).detach();
        }
        RequestSave(w);
    } else if (w->data) {
        w->data->noSave = false;  // still showing the old contents
    }
}

static void Refresh(CatalogWin* w) {
    if (!w->data) return;
    std::wstring src = w->data->coll->source;
    std::wstring selPath = (w->sel >= 0) ? w->data->coll->items[w->sel].path : std::wstring();
    LoadInto(w, src, selPath);
}

static void OpenSelected(CatalogWin* w, bool newWindow) {
    if (!w->data || w->sel < 0) return;
    const Item& it = w->data->coll->items[w->sel];
    if (it.kind == ItemKind::Image) {
        CatalogData* d = w->data.get();
        if (d->slots[w->sel].state.load() == 3) return;  // broken image shown with BrokenFiles=Show: no action
        std::vector<int> broken;  // known broken images: next / previous skip them without trying
        for (int i = 0; i < d->n; i++)
            if (d->coll->items[i].kind == ItemKind::Image && d->slots[i].state.load() == 3) broken.push_back(i);
        OpenImageWindow(d->coll, w->sel, &broken);
    } else if (it.kind == ItemKind::Other) {
        return;  // listed only (OtherFiles=Show): no action
    } else if (newWindow || it.kind == ItemKind::Archive) {  // archives (and .spz) open in a new window
        OpenPath(it.path, w->hwnd);
    } else {
        std::wstring p = it.path;  // copy: LoadInto replaces the collection
        LoadInto(w, p, std::wstring());
    }
}

static void Select(CatalogWin* w, int i) {
    if (!w->data || w->data->n == 0) return;
    i = std::max(0, std::min(i, w->data->n - 1));
    if (i == w->sel) return;
    InvalidateTile(w, w->sel);  // (scrolled: all of the view is drawn again anyway)
    w->sel = i;
    EnsureVisible(w, i);
    InvalidateTile(w, i);
    InvalidateStatus(w);
}

// ---------------------------------------------------------------------------
// Bookmarks (しおり): M sets / removes the bookmark of the selected image, B / Shift+B selects the
// next / previous bookmarked image, [表示] lists only the bookmarked images or removes them all.
// They are written into the .spz (one is created when there is none yet).
// ---------------------------------------------------------------------------
static BOOL CALLBACK CollectCatalogDataProc(HWND h, LPARAM lp) {
    if (!IsCatalogWindow(h)) return TRUE;
    CatalogWin* w = GetWin(h);
    if (!w) return TRUE;
    auto* out = (std::vector<std::pair<HWND, std::shared_ptr<CatalogData>>>*)lp;
    if (w->data) out->push_back({h, w->data});
    for (auto& t : w->tabs)
        if (t.data) out->push_back({h, t.data});
    return TRUE;
}

// Bookmarks of spzPath changed (in a catalog or an image window): written into the .spz (by a catalog
// showing all of that folder / archive if there is one, else directly into the file) and shown.
void MarksChanged(const std::wstring& spzPath, const Collection& coll, const MarkSetPtr& ms) {
    if (!ms || spzPath.empty()) return;
    std::vector<std::pair<HWND, std::shared_ptr<CatalogData>>> all;
    EnumThreadWindows(GetCurrentThreadId(), CollectCatalogDataProc, (LPARAM)&all);
    std::shared_ptr<CatalogData> saver;
    for (auto& a : all) {
        const std::shared_ptr<CatalogData>& d = a.second;
        if (d->marks == ms) InvalidateRect(a.first, nullptr, FALSE);
        if (!saver && d->marks == ms && d->useCache && !d->noSave && !d->markFilter && !d->closed &&
            _wcsicmp(d->cachePath.c_str(), spzPath.c_str()) == 0)
            saver = d;
    }
    if (saver) {
        saver->dirty = true;
        // the first save of this folder creates the .spz (an error is shown if it cannot be written)
        const bool first = !saver->autoSave.load();
        std::thread([saver, first] { SaveCache(saver.get(), first); }).detach();
        return;
    }
    if (!SaveMarksToFile(spzPath, coll, *ms, (uint32_t)g_settings.thumbSize, (uint32_t)kCheckerBg))
        ErrorBox(nullptr, TF("err.marks_save", {spzPath}));
}

static bool SelMarkable(CatalogWin* w) {
    return w->data && w->data->marks && w->data->marksWritable && w->sel >= 0 && w->sel < w->data->n &&
           Markable(w->data->coll->items[w->sel]);
}

static uint32_t MarkAt(CatalogData* d, int i) {
    if (!d->marks || i < 0 || i >= d->n || !Markable(d->coll->items[i])) return 0;
    return d->marks->Get(ThumbKey(d->coll->items[i]));
}

static void ToggleMark(CatalogWin* w) {
    if (!SelMarkable(w)) {
        MessageBeep(MB_OK);
        return;
    }
    CatalogData* d = w->data.get();
    const std::wstring key = ThumbKey(d->coll->items[w->sel]);
    {
        std::lock_guard<std::mutex> lk(d->marks->m);
        auto f = d->marks->marks.find(key);
        if (f != d->marks->marks.end()) d->marks->marks.erase(f);
        else d->marks->marks[key] = MarkFromColor(g_settings.bookmarkColor);  // [Display] BookmarkColor
    }
    MarksChanged(d->cachePath, *d->coll, d->marks);
}

static void GoMark(CatalogWin* w, int dir) {  // B / Shift+B (from the end it starts again at the other end)
    if (!w->data || !w->data->marks || w->data->n == 0) return;
    CatalogData* d = w->data.get();
    const int n = d->n, from = w->sel < 0 ? (dir > 0 ? -1 : n) : w->sel;
    for (int k = 1; k <= n; k++) {
        int i = ((from + dir * k) % n + n) % n;
        if (MarkAt(d, i)) {
            Select(w, i);
            return;
        }
    }
    MessageBeep(MB_OK);  // no bookmark here
}

// [表示] → しおりのあるファイルだけ表示: a catalog of the bookmarked images / archives (this tab only, until the
// folder / archive is left or reloaded). Its .spz is not rewritten from the shortened list.
static void ToggleMarkFilter(CatalogWin* w) {
    std::shared_ptr<CatalogData> d = w->data;
    if (!d || !d->marks) return;
    const std::wstring selPath = (w->sel >= 0 && w->sel < d->n) ? d->coll->items[w->sel].path : std::wstring();
    if (!d->markFilter) {
        if (d->autoSave && d->dirty && !d->noSave) SaveCache(d.get(), false);  // thumbnails made so far first
        auto c = std::make_shared<Collection>(*d->coll);
        c->items.clear();
        for (int i = 0; i < d->n; i++)
            if (MarkAt(d.get(), i)) c->items.push_back(d->coll->items[i]);
        if (c->items.empty()) {
            ErrorBox(w->hwnd, T("err.no_marks"));
            return;
        }
        int sel = 0;
        for (size_t i = 0; i < c->items.size(); i++)
            if (c->items[i].path == selPath) { sel = (int)i; break; }
        CollectionPtr full = d->coll;
        SetCollection(w, c, sel, true, false, false);
        if (w->data) {
            w->data->markFilter = true;
            w->data->fullColl = full;
            w->data->noSave = true;  // the bookmarks are written into the file directly (MarksChanged)
        }
    } else {
        CollectionPtr full = d->fullColl ? d->fullColl : d->coll;
        int sel = 0;
        for (size_t i = 0; i < full->items.size(); i++)
            if (full->items[i].path == selPath) { sel = (int)i; break; }
        SetCollection(w, full, sel, false, false, false);  // thumbnails from the .spz again
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void ClearMarks(CatalogWin* w) {  // [表示] → しおりを全て外す
    if (!w->data || !w->data->marks || !w->data->marksWritable) return;
    CatalogData* d = w->data.get();
    {
        std::lock_guard<std::mutex> lk(d->marks->m);
        if (d->marks->marks.empty()) return;
    }
    if (MessageBoxW(w->hwnd, T("ask.clear_marks").c_str(), APP_NAME,
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    {
        std::lock_guard<std::mutex> lk(d->marks->m);
        d->marks->marks.clear();
    }
    MarksChanged(d->cachePath, *d->coll, d->marks);
}

static const char* kMarkColorKeys[ICON_COLOR_COUNT] = {
    "color.purple", "color.blue", "color.teal",     "color.green", "color.amber", "color.red",
    "color.kraft",  "color.graphite", "color.navy", "color.pink",  "color.white", "color.gray"};

HMENU CreateMarkColorMenu(uint32_t mark) {
    HMENU m = CreatePopupMenu();
    for (int c = 0; c < ICON_COLOR_COUNT; c++) AppendMenuW(m, MF_STRING, IDM_MARK_COLOR_FIRST + c, T(kMarkColorKeys[c]).c_str());
    UpdateMarkColorMenu(m, mark, true);
    return m;
}

void UpdateMarkColorMenu(HMENU m, uint32_t mark, bool enabled) {
    // the color of the bookmark; without one, the color a new one gets ([Display] BookmarkColor)
    const int cur = mark ? ColorOfMark(mark) : g_settings.bookmarkColor;
    for (int c = 0; c < ICON_COLOR_COUNT; c++) {
        CheckMenuItem(m, IDM_MARK_COLOR_FIRST + c, MF_BYCOMMAND | (c == cur ? MF_CHECKED : MF_UNCHECKED));
        EnableMenuItem(m, IDM_MARK_COLOR_FIRST + c, MF_BYCOMMAND | (enabled ? MF_ENABLED : MF_GRAYED));
    }
}

// [しおりの色] → a color: the selected item gets a bookmark of that color (a new one or a changed one)
static void SetMarkColor(CatalogWin* w, int color) {
    if (!SelMarkable(w) || color < 0 || color >= ICON_COLOR_COUNT) {
        MessageBeep(MB_OK);
        return;
    }
    CatalogData* d = w->data.get();
    {
        std::lock_guard<std::mutex> lk(d->marks->m);
        d->marks->marks[ThumbKey(d->coll->items[w->sel])] = MarkFromColor(color);
    }
    MarksChanged(d->cachePath, *d->coll, d->marks);
}

// The bookmark ribbon at the top right of a thumbnail / an image, in the color of the bookmark
// in the tones of the folder / archive icons (tools/make_icons.py: edge, body, darkest of each color).
// mark: the value kept in the .spz (its color, see ColorOfMark).
void DrawMarkRibbon(HDC dc, int right, int top, int width, uint32_t mark) {
    static const COLORREF kPal[ICON_COLOR_COUNT][3] = {
        {RGB(0x5B, 0x3F, 0x99), RGB(0x8E, 0x6C, 0xC8), RGB(0x4A, 0x33, 0x80)},  // Purple
        {RGB(0x2F, 0x7D, 0xBA), RGB(0x55, 0xA6, 0xDE), RGB(0x24, 0x55, 0x7F)},  // Blue
        {RGB(0x1F, 0x7F, 0x78), RGB(0x34, 0xA7, 0x9D), RGB(0x17, 0x5F, 0x59)},  // Teal
        {RGB(0x3A, 0x7D, 0x2C), RGB(0x5B, 0xA8, 0x47), RGB(0x2C, 0x5F, 0x22)},  // Green
        {RGB(0xB0, 0x70, 0x0F), RGB(0xE0, 0x9A, 0x2B), RGB(0x8A, 0x56, 0x0A)},  // Amber
        {RGB(0x9E, 0x2B, 0x2B), RGB(0xCC, 0x46, 0x46), RGB(0x7A, 0x20, 0x20)},  // Red
        {RGB(0x7A, 0x55, 0x30), RGB(0xB9, 0x8A, 0x57), RGB(0x5E, 0x40, 0x24)},  // Kraft
        {RGB(0x3E, 0x43, 0x49), RGB(0x64, 0x6B, 0x73), RGB(0x2E, 0x32, 0x37)},  // Graphite
        {RGB(0x1E, 0x2E, 0x5C), RGB(0x34, 0x48, 0x8A), RGB(0x15, 0x21, 0x47)},  // Navy
        {RGB(0xA8, 0x36, 0x6E), RGB(0xD6, 0x5A, 0x94), RGB(0x84, 0x29, 0x5A)},  // Pink
        {RGB(0x8A, 0x8A, 0x8A), RGB(0xE2, 0xE2, 0xE2), RGB(0x6E, 0x6E, 0x6E)},  // White
        {RGB(0x6B, 0x70, 0x76), RGB(0x9A, 0x9F, 0xA5), RGB(0x4F, 0x53, 0x58)},  // Gray
    };
    if (!MarkValid(mark)) return;
    const int ci = ColorOfMark(mark);
    const COLORREF* pal = kPal[ci];
    const int h = width * 3 / 2, notch = width / 3;
    POINT pts[5] = {{right - width, top}, {right, top}, {right, top + h}, {right - width / 2, top + h - notch}, {right - width, top + h}};
    // body color with a light edge and a dark rim around it (like the icons): visible on light and
    // dark images and on images of its own color
    const int stroke = std::max(1, width / 9);
    HBRUSH br = CreateSolidBrush(pal[1]);
    HPEN rim = CreatePen(PS_SOLID, stroke * 3, pal[2]);
    HPEN pen = CreatePen(PS_SOLID, stroke, RGB(255, 255, 255));
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, rim);
    Polygon(dc, pts, 5);
    SelectObject(dc, pen);
    Polygon(dc, pts, 5);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(rim);
    DeleteObject(pen);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
static void DrawCentered(HDC dc, const RECT& rc, const std::wstring& s, COLORREF col) {
    RECT r = rc;
    SetTextColor(dc, col);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
    int h = r.bottom - r.top;
    r = rc;
    r.top = rc.top + (rc.bottom - rc.top - h) / 2;
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
}

// ---------------------------------------------------------------------------
// Tabs ([設定] → カタログをタブで表示する: catalogs open as tabs of one window)
// ---------------------------------------------------------------------------
static std::wstring TabLabel(const std::shared_ptr<CatalogData>& d) {
    if (!d) return T("cat.tab_empty");
    const std::wstring& src = d->coll->source;
    std::wstring n = FileNameOf(StripSlash(src));
    return n.empty() ? src : n;  // a drive root keeps its path ("D:\")
}

// Draws the tab strip and records the hit areas (tabRects / tabClose).
static void PaintTabs(CatalogWin* w, HDC dc, const RECT& rc) {
    w->tabRects.clear();
    w->tabClose.clear();
    if (w->tabs.empty()) return;
    const ThemeColors& tc = Theme();
    const int th = TabH(w);
    RECT strip = {0, 0, rc.right, th};
    HBRUSH b = CreateSolidBrush(tc.menuBg);
    FillRect(dc, &strip, b);
    DeleteObject(b);
    const int n = (int)w->tabs.size();
    const int closeW = DpiScale(18), padX = DpiScale(10);
    const int maxW = DpiScale(220), minW = DpiScale(64);
    std::vector<std::wstring> labels(n);
    std::vector<int> widths(n);
    int total = 0;
    for (int i = 0; i < n; i++) {
        labels[i] = TabLabel(i == w->active ? w->data : w->tabs[i].data);
        SIZE sz = {};
        GetTextExtentPoint32W(dc, labels[i].c_str(), (int)labels[i].size(), &sz);
        widths[i] = std::max(minW, std::min(maxW, (int)sz.cx + padX * 2 + closeW));
        total += widths[i];
    }
    // Too wide: narrower tabs; when even tabs of the minimum width do not fit, only some are shown
    // (the shown tab always among them) and a "▼" button at the right lists them all.
    int first = 0, last = n;  // shown: [first, last)
    w->tabList = RECT{};
    if (total > rc.right && total > 0) {
        if ((long long)n * minW <= rc.right) {
            int each = std::max(minW, (int)rc.right / n);
            for (int& x : widths) x = std::min(x, each);
        } else {
            const int listW = DpiScale(28);
            const int avail = std::max<int>(minW, rc.right - listW);
            const int k = std::max(1, avail / minW);
            w->tabFirst = std::max(0, std::min(w->tabFirst, n - k));
            if (w->active < w->tabFirst) w->tabFirst = w->active;
            if (w->active >= w->tabFirst + k) w->tabFirst = w->active - k + 1;
            first = w->tabFirst;
            last = std::min(n, first + k);
            for (int& x : widths) x = avail / k;
            w->tabList = RECT{(LONG)rc.right - listW, DpiScale(3), (LONG)rc.right, th};
        }
    }
    HPEN line = CreatePen(PS_SOLID, 1, tc.frame);
    HGDIOBJ op = SelectObject(dc, line);
    int x = 0;
    for (int i = 0; i < n; i++) {
        if (i < first || i >= last) {  // not shown: no hit area
            w->tabRects.push_back(RECT{});
            w->tabClose.push_back(RECT{});
            continue;
        }
        RECT t = {x, DpiScale(3), x + widths[i], th};
        const bool act = i == w->active;
        HBRUSH tb = CreateSolidBrush(act ? tc.bg : tc.menuBg);
        FillRect(dc, &t, tb);
        DeleteObject(tb);
        if (act) {  // accent line on top of the shown tab
            RECT acc = {t.left, t.top, t.right, t.top + DpiScale(2)};
            HBRUSH ab = CreateSolidBrush(tc.selBorder);
            FillRect(dc, &acc, ab);
            DeleteObject(ab);
        }
        MoveToEx(dc, t.right - 1, t.top + DpiScale(4), nullptr);  // separator
        LineTo(dc, t.right - 1, t.bottom - DpiScale(4));
        RECT tr = {t.left + padX, t.top, t.right - closeW - DpiScale(2), t.bottom};
        SetTextColor(dc, act ? tc.text : tc.subtext);
        DrawTextW(dc, labels[i].c_str(), (int)labels[i].size(), &tr,
                  DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        RECT cr = {t.right - closeW - DpiScale(4), t.top, t.right - DpiScale(4), t.bottom};
        SetTextColor(dc, tc.subtext);
        DrawTextW(dc, L"×", 1, &cr, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
        w->tabRects.push_back(t);
        w->tabClose.push_back(cr);
        x += widths[i];
    }
    if (w->tabList.right > w->tabList.left) {  // list of all tabs (some are not shown)
        RECT lb = w->tabList;
        std::wstring mark = L"▼";
        SetTextColor(dc, tc.text);
        DrawTextW(dc, mark.c_str(), (int)mark.size(), &lb, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
    }
    MoveToEx(dc, 0, th - 1, nullptr);  // bottom edge of the strip
    LineTo(dc, rc.right, th - 1);
    SelectObject(dc, op);
    DeleteObject(line);
}

// Status bar: the selected item (name, time stamp, size) / numbers of files and folders listed.
static void PaintStatus(CatalogWin* w, HDC dc, const RECT& rc) {
    const int sh = StatusH(w);
    if (sh <= 0) return;
    const ThemeColors& tc = Theme();
    RECT bar = {0, rc.bottom - sh, rc.right, rc.bottom};
    HBRUSH b = CreateSolidBrush(tc.menuBg);
    FillRect(dc, &bar, b);
    DeleteObject(b);
    RECT edge = {0, bar.top, rc.right, bar.top + 1};
    HBRUSH eb = CreateSolidBrush(tc.frame);
    FillRect(dc, &edge, eb);
    DeleteObject(eb);
    std::wstring left, right;
    if (w->data) {
        const Collection& c = *w->data->coll;
        CatalogData* d = w->data.get();
        if (d->countedColl != &c || d->countedSize != c.items.size()) {
            d->nFiles = d->nFolders = 0;
            for (const Item& it : c.items) (it.kind == ItemKind::Folder ? d->nFolders : d->nFiles)++;
            d->countedColl = &c;
            d->countedSize = c.items.size();
        }
        const int files = d->nFiles, folders = d->nFolders;
        if (w->sel >= 0 && w->sel < (int)c.items.size()) {
            const Item& it = c.items[w->sel];
            left = (it.inArchive ? FileNameOf(it.name) : it.name) + L"    " + FormatFileTime(it.time);
            if (it.kind != ItemKind::Folder) left += L"    " + FormatSize(it.size);
            if (MarkAt(w->data.get(), w->sel)) left += L"    " + T("status.mark");
        }
        right = TF("status.counts", {TN("status.files", (uint64_t)files), TN("status.folders", (uint64_t)folders)});
        if (w->data->markFilter) right += L"    " + T("status.markfilter");
        if (w->spzBytes >= 0) {  // the thumbnail cache of these contents: its size in KB (rounded up)
            right += L"    " + TF("status.spz", {FormatNumber((uint64_t)(w->spzBytes + 1023) / 1024)});
        }
    }
    std::wstring text = left.empty() ? right : left + L"  /  " + right;
    RECT tr = {DpiScale(8), bar.top + 1, rc.right - DpiScale(8), bar.bottom};
    SetTextColor(dc, tc.menuText);
    const UINT align = g_settings.statusAlign == 0 ? DT_LEFT : g_settings.statusAlign == 1 ? DT_CENTER : DT_RIGHT;
    DrawTextW(dc, text.c_str(), (int)text.size(), &tr, align | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
}

static void StashActive(CatalogWin* w) {
    if (w->data) w->data->paused = true;  // hidden tabs make no thumbnails (many tabs: no work piling up)
    CatalogTab& t = w->tabs[w->active];
    t.data = std::move(w->data);
    t.sel = w->sel;
    t.scrollY = w->scrollY;
    t.watch = std::move(w->watch);
    w->data.reset();
    w->sel = -1;
    w->scrollY = 0;
    KillTimer(w->hwnd, kWatchTimer);
    KillTimer(w->hwnd, kSkipTimer);
    if (w->tip) SendMessageW(w->tip, TTM_POP, 0, 0);
    w->tipIndex = -1;
}

// Shows tab i (its state moves into CatalogWin). The current one must have been stashed.
static void ShowTab(CatalogWin* w, int i) {
    w->active = i;
    CatalogTab& t = w->tabs[i];
    w->data = std::move(t.data);
    w->sel = t.sel;
    w->scrollY = t.scrollY;
    w->watch = std::move(t.watch);
    UpdateWatch(w);  // e.g. a tab moved here from another window
    UpdateSpzSize(w);
    Layout(w);
    UpdateTitle(w);
    SyncTree(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
    if (w->data) {
        w->data->paused = false;
        w->data->repaintPending = false;  // its repaint notes went to the window while it was hidden
        // [表示] → プレビュー可能な画像のみ表示 was changed while the tab was hidden: list it again
        if (w->data->otherFiles != g_settings.showOtherFiles || w->data->brokenFiles != g_settings.showBrokenFiles) {
            Refresh(w);
            return;
        }
        if (w->data->failures > 0 && !g_settings.showBrokenFiles) SetTimer(w->hwnd, kSkipTimer, 400, nullptr);
        if (w->data->deferred > 0 && w->data->retryRounds < kMaxRetryRounds) SetTimer(w->hwnd, kRetryTimer, 3000, nullptr);
        // thumbnails stopped while the tab was hidden: go on
        if (MissingThumbs(w->data.get()) > 0 && w->data->active < kWorkers) StartWorkers(w->data, kWorkers - w->data->active);
        AutoReload(w);  // a folder changed while its tab was hidden
    }
}

static void SwitchTab(CatalogWin* w, int i) {
    if (w->tabs.empty() || i < 0 || i >= (int)w->tabs.size() || i == w->active) return;
    StashActive(w);
    ShowTab(w, i);
}

// Opens a catalog in a new tab of this window (the first call turns the current catalog into tab 0).
static void AddTab(CatalogWin* w, const CollectionPtr& coll, int sel) {
    if (w->tabs.empty()) {
        w->tabs.resize(1);
        w->active = 0;
    }
    StashActive(w);
    w->tabs.emplace_back();
    w->active = (int)w->tabs.size() - 1;
    SetCollection(w, coll, sel);
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void CloseTabData(std::shared_ptr<CatalogData>& d, std::unique_ptr<DirWatcher>& watch) {
    watch.reset();
    if (d) {
        d->closed = true;
        d.reset();
    }
}

// Closes tab i; the window closes with its last tab.
static void CloseTab(CatalogWin* w, int i) {
    if (w->tabs.size() <= 1) {
        DestroyWindow(w->hwnd);
        return;
    }
    if (i < 0 || i >= (int)w->tabs.size()) return;
    if (i == w->active) {
        CloseTabData(w->data, w->watch);
        KillTimer(w->hwnd, kWatchTimer);
        KillTimer(w->hwnd, kSkipTimer);
        w->tabs.erase(w->tabs.begin() + i);
        ShowTab(w, std::min(i, (int)w->tabs.size() - 1));
    } else {
        CloseTabData(w->tabs[i].data, w->tabs[i].watch);
        w->tabs.erase(w->tabs.begin() + i);
        if (i < w->active) w->active--;
    }
    if (w->tabs.size() == 1 && !g_settings.catalogTabs) w->tabs.clear();  // tab mode off: back to a plain window
    Layout(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

// The tab under a client point: index, *onClose = on its "×".
static int TabHit(CatalogWin* w, int x, int y, bool* onClose) {
    *onClose = false;
    if (y >= TabH(w)) return -1;
    POINT p = {x, y};
    for (size_t i = 0; i < w->tabRects.size(); i++) {
        if (PtInRect(&w->tabRects[i], p)) {
            if (i >= w->tabs.size()) return -2;  // areas of the last paint: a tab closed since then
            *onClose = PtInRect(&w->tabClose[i], p) != 0;
            return (int)i;
        }
    }
    return -2;  // the strip, not on a tab
}

// Insertion index for a client x on the tab strip (before the tab whose middle is right of x).
static int TabInsertIndex(CatalogWin* w, int x) {
    int after = -1;  // last tab shown
    for (size_t i = 0; i < w->tabRects.size() && i < w->tabs.size(); i++) {
        if (w->tabRects[i].right <= w->tabRects[i].left) continue;  // not shown (too many tabs)
        if (x < (w->tabRects[i].left + w->tabRects[i].right) / 2) return (int)i;
        after = (int)i;
    }
    return after >= 0 ? after + 1 : (int)w->tabs.size();
}

// Takes tab i out of a window (for moving it to another one). The window closes when it had only
// that tab: *closed is set then (w must not be used afterwards).
static CatalogTab TakeTab(CatalogWin* w, int i, bool* closed) {
    *closed = false;
    if (w->tabs.empty()) {  // a window without tabs: its single catalog
        w->tabs.resize(1);
        w->active = 0;
    }
    if (i == w->active) StashActive(w);
    CatalogTab t = std::move(w->tabs[i]);
    w->tabs.erase(w->tabs.begin() + i);
    t.watch.reset();  // it notifies the old window; the new one starts its own
    if (w->tabs.empty()) {
        *closed = true;
        DestroyWindow(w->hwnd);
        return t;
    }
    if (i == w->active) ShowTab(w, std::min(i, (int)w->tabs.size() - 1));
    else if (i < w->active) w->active--;
    if (w->tabs.size() == 1 && !g_settings.catalogTabs) w->tabs.clear();
    Layout(w);
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
    return t;
}

// Puts a tab into a window at index pos and shows it.
static void InsertTab(CatalogWin* w, CatalogTab&& t, int pos) {
    if (w->tabs.empty()) {
        w->tabs.resize(1);
        w->active = 0;
        if (!w->data) {  // an empty window: its empty catalog is replaced
            w->tabs.clear();
            pos = 0;
        }
    }
    if (!w->tabs.empty()) StashActive(w);
    if (t.data) {
        t.data->hwnd = w->hwnd;  // thumbnail workers notify this window from now on
        t.data->repaintPending = false;
    }
    pos = std::max(0, std::min(pos, (int)w->tabs.size()));
    w->tabs.insert(w->tabs.begin() + pos, std::move(t));
    ShowTab(w, pos);
    if (w->tabs.size() == 1 && !g_settings.catalogTabs) w->tabs.clear();  // tab mode off: a plain window
    Layout(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static HWND CreateCatalogFrame(bool usePos, int x, int y, int cw, int ch);

// End of a tab drag outside its own strip: onto another catalog window (moved there), or onto
// the desktop / another program (a new catalog window at the mouse).
static void DropTab(CatalogWin* w, int i, POINT screen) {
    HWND under = WindowFromPoint(screen);
    HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
    if (root == w->hwnd) return;  // somewhere else in this window: nothing
    if (root && IsCatalogWindow(root)) {
        CatalogWin* to = GetWin(root);
        POINT c = screen;
        ScreenToClient(root, &c);
        int pos = (c.y < TabH(to)) ? TabInsertIndex(to, c.x) : (int)std::max<size_t>(1, to->tabs.size());
        bool closed = false;
        CatalogTab t = TakeTab(w, i, &closed);
        InsertTab(to, std::move(t), pos);
        SetForegroundWindow(root);
        return;
    }
    if (w->tabs.size() <= 1) return;  // a window's only tab: the window stays as it is
    RECT wr;
    GetWindowRect(w->hwnd, &wr);
    // the new window (same size) at the mouse, kept inside the work area of that display
    int cw = wr.right - wr.left, ch = wr.bottom - wr.top;
    int x = screen.x - DpiScale(40), y = screen.y - DpiScale(12);
    MONITORINFO mi = {sizeof mi};
    if (GetMonitorInfoW(MonitorFromPoint(screen, MONITOR_DEFAULTTONEAREST), &mi)) {
        const RECT& wa = mi.rcWork;
        cw = std::min<int>(cw, wa.right - wa.left);
        ch = std::min<int>(ch, wa.bottom - wa.top);
        x = std::max<int>(wa.left, std::min<int>(x, wa.right - cw));
        y = std::max<int>(wa.top, std::min<int>(y, wa.bottom - ch));
    }
    HWND h = CreateCatalogFrame(true, x, y, cw, ch);
    if (!h) return;
    bool closed = false;
    CatalogTab t = TakeTab(w, i, &closed);
    CatalogWin* nw = GetWin(h);
    InsertTab(nw, std::move(t), 0);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
}

// Only the part to be painted (upd) is drawn: tiles outside it are skipped.
static void Paint(CatalogWin* w, HDC hdc, const RECT& upd) {
    RECT rc, pr;
    GetClientRect(w->hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0 || !IntersectRect(&pr, &upd, &rc)) return;
    const int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    HDC dc = CreateCompatibleDC(hdc);
    HBITMAP bb = CreateCompatibleBitmap(hdc, pw, ph);
    HGDIOBJ oldBmp = SelectObject(dc, bb);
    SetViewportOrgEx(dc, -pr.left, -pr.top, nullptr);  // (drawn in client coordinates)
    HGDIOBJ oldFont = SelectObject(dc, g_catalogFont);
    SetBkMode(dc, TRANSPARENT);
    const ThemeColors& tc = Theme();
    HBRUSH bgBrush = CreateSolidBrush(tc.bg);
    FillRect(dc, &pr, bgBrush);
    DeleteObject(bgBrush);

    RECT view = ViewRect(w);
    view.left = ViewLeft(w);
    if (w->tree) {
        RECT sp = {TreeW(w), view.top, TreeW(w) + SplitW(), view.bottom};
        HBRUSH sb = CreateSolidBrush(tc.frame);
        RECT line = {sp.left + SplitW() / 2, view.top, sp.left + SplitW() / 2 + 1, view.bottom};
        FillRect(dc, &line, sb);
        DeleteObject(sb);
    }
    if (!w->data) {
        RECT r = view;
        InflateRect(&r, -DpiScale(24), 0);
        DrawCentered(dc, r,
                     T("cat.drop_hint").c_str(),
                     tc.subtext);
    } else if (w->data->n == 0) {
        DrawCentered(dc, view, T("cat.no_files").c_str(), tc.subtext);
    } else {
        CatalogData* d = w->data.get();
        int first = std::max(0, (w->scrollY / w->tileH) * w->cols);
        int last = std::min(d->n - 1, ((w->scrollY + ViewH(w) - 1) / w->tileH + 1) * w->cols - 1);
        HBRUSH selBrush = CreateSolidBrush(tc.selFill);
        HPEN framePen = CreatePen(PS_SOLID, 1, tc.frame);
        HPEN selPen = CreatePen(PS_SOLID, 1, tc.selBorder);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        for (int i = first; i <= last; i++) {
            RECT t = TileRect(w, i), vis;
            if (!IntersectRect(&vis, &t, &pr)) continue;  // not in the part painted
            RECT inner = t;
            InflateRect(&inner, -DpiScale(3), -DpiScale(3));
            if (i == w->sel) {
                HGDIOBJ op = SelectObject(dc, selPen);
                HGDIOBJ ob = SelectObject(dc, selBrush);
                Rectangle(dc, inner.left, inner.top, inner.right, inner.bottom);
                SelectObject(dc, ob);
                SelectObject(dc, op);
            }
            const int bx = t.left + std::max(w->pad, (w->tileW - d->thumb) / 2);  // centred (tiles may be wider: [Font])
            RECT box = {bx, t.top + w->pad, bx + d->thumb, t.top + w->pad + d->thumb};
            const Item& it = d->coll->items[i];
            if (it.kind == ItemKind::Image) {
                int st = d->slots[i].state.load();
                if (st == 4) {
                    ClearMemoryLimitHit();
                    ImagePtr img = DecodeThumbBytes(d->slots[i].enc);
                    if (img) {
                        d->slots[i].img = img;
                        d->slots[i].state.store(2);
                        st = 2;
                    } else if (MemoryLimitHit()) {
                        // over the memory limit: keep the JPEG and try again on a later paint
                    } else {  // broken cache entry: create it again (enc is replaced by the worker)
                        d->slots[i].state.store(0);
                        st = 0;
                        if (d->active == 0) StartWorkers(w->data, 1);
                    }
                }
                if (st == 2 && d->slots[i].img) {
                    const Image& im = *d->slots[i].img;
                    bi.bmiHeader.biWidth = im.w;
                    bi.bmiHeader.biHeight = -im.h;
                    int x = box.left + (d->thumb - im.w) / 2;
                    int y = box.top + (d->thumb - im.h) / 2;
                    SetDIBitsToDevice(dc, x, y, im.w, im.h, 0, 0, 0, im.h, im.px, &bi, DIB_RGB_COLORS);
                } else if (st == 3 && g_settings.showBrokenFiles && ResourceIcon(IDI_FILE_X, std::min(d->thumb, DpiScale(64)))) {
                    // broken image kept in the list (BrokenFiles=Show): file_x.ico
                    int s = std::min(d->thumb, DpiScale(64));
                    DrawIconEx(dc, box.left + (d->thumb - s) / 2, box.top + (d->thumb - s) / 2, ResourceIcon(IDI_FILE_X, s), s, s,
                               0, nullptr, DI_NORMAL);
                } else {
                    HGDIOBJ op = SelectObject(dc, framePen);
                    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
                    Rectangle(dc, box.left + d->thumb / 6, box.top + d->thumb / 6, box.right - d->thumb / 6,
                              box.bottom - d->thumb / 6);
                    SelectObject(dc, ob);
                    SelectObject(dc, op);
                    if (st == 3) DrawCentered(dc, box, T("cat.load_failed").c_str(), tc.error);
                }

            } else {
                int s = std::min(d->thumb, DpiScale(64));
                HICON ico = it.kind == ItemKind::Folder ? g_icoFolder : it.kind == ItemKind::Other ? g_icoFile : g_icoArchive;
                if (it.kind == ItemKind::Folder) {
                    if (HICON colored = FolderColorIcon(s, false)) ico = colored;  // [Display] FolderColor
                } else if (HICON own = it.kind == ItemKind::Other ? ResourceIcon(IDI_FILE, s)
                                       : ExtOf(it.name) == L"spz"  ? SpzIcon(s)      // [Display] SpzColor
                                                                   : ArchiveIcon(s)) {  // [Display] ArchiveColor
                    ico = own;
                }
                int gx = box.left + (d->thumb - s) / 2, gy = box.top + (d->thumb - s) / 2;
                if (ico) {
                    DrawIconEx(dc, gx, gy, ico, s, s, 0, nullptr, DI_NORMAL);
                } else {
                    // Fallback glyph when the shell icon is unavailable
                    bool folder = it.kind == ItemKind::Folder;
                    bool other = it.kind == ItemKind::Other;
                    HBRUSH br = CreateSolidBrush(folder ? RGB(240, 200, 90) : other ? RGB(140, 140, 140) : RGB(150, 120, 200));
                    HGDIOBJ ob = SelectObject(dc, br);
                    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
                    if (folder) Rectangle(dc, gx, gy + s / 8, gx + s / 2, gy + s / 4 + 1);
                    RoundRect(dc, gx, gy + s / 4, gx + s, gy + s * 7 / 8, s / 8, s / 8);
                    SelectObject(dc, op);
                    SelectObject(dc, ob);
                    DeleteObject(br);
                    if (!folder) {
                        RECT lr = {gx, gy + s / 4, gx + s, gy + s * 7 / 8};
                        SetTextColor(dc, RGB(255, 255, 255));
                        const wchar_t* tag = other ? L"SUE" : L"ZIP";
                        DrawTextW(dc, tag, 3, &lr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    }
                }
            }
            if (uint32_t mk = MarkAt(d, i))  // bookmark (しおり)
                DrawMarkRibbon(dc, inner.right - DpiScale(6), inner.top + DpiScale(2), std::max(DpiScale(12), std::min(DpiScale(24), d->thumb / 6)), mk);
            RECT tr = {t.left + DpiScale(4), box.bottom + DpiScale(2), t.right - DpiScale(4),
                       box.bottom + DpiScale(2) + w->fontH * 2};
            std::wstring label = it.inArchive ? FileNameOf(it.name) : it.name;
            SetTextColor(dc, tc.text);
            DrawTextW(dc, label.c_str(), (int)label.size(), &tr,
                      DT_CENTER | DT_WORDBREAK | DT_EDITCONTROL | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        DeleteObject(selBrush);
        DeleteObject(framePen);
        DeleteObject(selPen);
    }
    PaintTabs(w, dc, rc);  // over the top rows of tiles scrolled under the strip
    PaintStatus(w, dc, rc);
    BitBlt(hdc, pr.left, pr.top, pw, ph, dc, pr.left, pr.top, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(bb);
    DeleteDC(dc);
    UpdateTip(w);
}

// ---------------------------------------------------------------------------
// Menu
// ---------------------------------------------------------------------------
static HMENU BuildMenu() {
    HMENU bar = CreateMenu();
    HMENU file = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, IDM_OPEN, T("menu.open").c_str());
    AppendMenuW(file, MF_STRING, IDM_OPENFOLDER, T("menu.openfolder").c_str());
    AppendMenuW(file, MF_STRING, IDM_NEWCATALOG, T("menu.newcatalog").c_str());
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, IDM_UP, T("menu.up").c_str());
    AppendMenuW(file, MF_STRING, IDM_REFRESH, T("menu.refresh").c_str());
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, IDM_CLOSE, T("menu.close").c_str());
    AppendMenuW(file, MF_STRING, IDM_EXIT, T("menu.exit").c_str());
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, T("menu.file").c_str());

    HMENU view = CreatePopupMenu();
    if (kThumbSizeInMenu) {  // normally set by hand in the INI ([Display] ThumbSize)
        AppendMenuW(view, MF_STRING, IDM_THUMB_XS, T("menu.thumb.xs").c_str());
        AppendMenuW(view, MF_STRING, IDM_THUMB_S, T("menu.thumb.s").c_str());
        AppendMenuW(view, MF_STRING, IDM_THUMB_M, T("menu.thumb.m").c_str());
        AppendMenuW(view, MF_STRING, IDM_THUMB_L, T("menu.thumb.l").c_str());
        AppendMenuW(view, MF_STRING, IDM_THUMB_XL, T("menu.thumb.xl").c_str());
        AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    }
    AppendSortItems(view);
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, IDM_SHOWTREE, T("menu.showtree").c_str());
    AppendMenuW(view, MF_STRING, IDM_STATUSBAR, T("menu.statusbar").c_str());
    AppendMenuW(view, MF_STRING, IDM_PREVIEWONLY, T("menu.previewonly").c_str());
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, IDM_MAKE_THUMBS, T("menu.makethumbs").c_str());
    AppendMenuW(view, MF_STRING, IDM_REBUILD_CACHE, T("menu.rebuildcache").c_str());
    AppendMenuW(view, MF_STRING, IDM_MARK_CLEAR, T("menu.markclear").c_str());
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, IDM_MARK_TOGGLE, T("menu.marktoggle").c_str());
    AppendMenuW(view, MF_POPUP, (UINT_PTR)CreateMarkColorMenu(0), T("menu.markcolor").c_str());
    AppendMenuW(view, MF_STRING, IDM_MARK_NEXT, T("menu.marknext").c_str());
    AppendMenuW(view, MF_STRING, IDM_MARK_PREV, T("menu.markprev").c_str());
    AppendMenuW(view, MF_STRING, IDM_MARK_FILTER, T("menu.markfilter").c_str());
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)view, T("menu.view").c_str());

    HMENU set = CreatePopupMenu();
    AppendSettingsItems(set);
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)set, T("menu.settings").c_str());

    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, IDM_ABOUT, T("menu.about").c_str());
    AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
    // memory use, 3 grayed lines; the text is updated each time the menu opens
    AppendMenuW(help, MF_STRING | MF_GRAYED, IDM_MEMINFO, T("menu.meminfo_blank").c_str());
    AppendMenuW(help, MF_STRING | MF_GRAYED, IDM_MEMINFO2, L"-");
    AppendMenuW(help, MF_STRING | MF_GRAYED, IDM_MEMINFO3, L"-");
    AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(help, MF_STRING | MF_GRAYED, IDM_WINCOUNT, T("menu.wincount_blank").c_str());
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, T("menu.help").c_str());
    return bar;
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
static BOOL CALLBACK CountCatalogProc(HWND h, LPARAM lp) {
    if (IsCatalogWindow(h)) (*(int*)lp)++;
    return TRUE;
}

static LRESULT CALLBACK CatalogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CatalogWin* w = GetWin(hwnd);
    LRESULT themed = 0;
    if (ThemeHandleMessage(hwnd, msg, wp, lp, &themed)) return themed;
    switch (msg) {
        case WM_NCCREATE: {
            auto nw = new CatalogWin();
            nw->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)nw);
            break;
        }
        case WM_CREATE: {
            AppWindowCreated(hwnd);
            DragAcceptFiles(hwnd, TRUE);
            HDC dc = GetDC(hwnd);
            HGDIOBJ of = SelectObject(dc, g_catalogFont);
            TEXTMETRICW tm;
            GetTextMetricsW(dc, &tm);
            w->fontH = tm.tmHeight;
            SelectObject(dc, of);
            ReleaseDC(hwnd, dc);
            if (g_settings.showTree) w->tree = FolderTreeCreate(hwnd);
            CreateTip(w);
            return 0;
        }
        case WM_DISPLAYCHANGE:  // checked a moment later: Windows moves the windows of a removed display itself
            SetTimer(hwnd, kDisplayTimer, 500, nullptr);
            break;
        case WM_SIZE:
            // restored from the taskbar onto a display that is gone (minimized when it was removed)
            if (wp != SIZE_MINIMIZED && IsWindowVisible(hwnd) && !ShownOnDisplays(hwnd))
                SetTimer(hwnd, kDisplayTimer, 100, nullptr);
            if (w && (wp == SIZE_MAXIMIZED || (wp == SIZE_RESTORED && g_settings.catalogMax))) SaveWindowSize(hwnd);
            if (w) {
                Layout(w);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            Paint(w, dc, ps.rcPaint);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_APP_THUMB:
            if (w->data) w->data->repaintPending = false;
            if (w->data && w->data->failures > 0 && !g_settings.showBrokenFiles) SetTimer(hwnd, kSkipTimer, 400, nullptr);
            if (w->data && w->data->deferred > 0 && w->data->retryRounds < kMaxRetryRounds)
                SetTimer(hwnd, kRetryTimer, 3000, nullptr);
            {  // new thumbnails: the view only (not the tabs, the tree's splitter or the status bar)
                RECT v = ViewRect(w);
                v.left = ViewLeft(w);
                InvalidateRect(hwnd, &v, FALSE);
            }
            return 0;
        case WM_APP_SPZCHANGED:
            if (w) UpdateSpzSize(w);
            return 0;
        case WM_APP_DIRCHANGED:  // wait until the changes settle (each change restarts the wait)
            if (w && w->watch) SetTimer(hwnd, kWatchTimer, (UINT)g_settings.refreshDelayMs, nullptr);
            return 0;
        case WM_APP_SAVED: {
            std::unique_ptr<std::wstring> failed((std::wstring*)TakePosted(lp));  // a save the user asked for failed
            if (w) UpdateSpzSize(w);
            if (failed) ErrorBox(hwnd, TF("err.spz_save", {*failed}));
            return 0;
        }
        case WM_APP_SETTINGS:
            {  // the theme only when it changed (not the frame, menu bar and tree again for every setting)
                const bool newTheme = ThemeApplyWindow(hwnd);
                if (newTheme && w->tip) SetWindowTheme(w->tip, Theme().dark ? L"DarkMode_Explorer" : nullptr, nullptr);
                const HWND oldTree = w->tree;
                EnsureTree(w);  // (a new tree gets the theme when it is made)
                if (w->tree && w->tree == oldTree && newTheme) FolderTreeApplyTheme(w->tree);
            }
            Layout(w);  // the status bar may have been shown / hidden
            InvalidateRect(hwnd, nullptr, FALSE);
            // [設定] → カタログをタブで表示する: the strip appears (one tab) / goes with a single tab
            if (g_settings.catalogTabs && w->tabs.empty()) {
                w->tabs.resize(1);
                w->active = 0;
                Layout(w);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (!g_settings.catalogTabs && w->tabs.size() == 1) {
                w->tabs.clear();
                Layout(w);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // [表示] → プレビュー可能な画像のみ表示: list the folder / archive again
            if (w->data && (w->data->otherFiles != g_settings.showOtherFiles || w->data->brokenFiles != g_settings.showBrokenFiles)) {
                Refresh(w);
                return 0;
            }
            // thumbnails use a checkerboard for transparency (not the theme's background): a theme
            // change keeps them; only another thumbnail size rebuilds them
            if (w->data && (w->data->thumb != g_settings.thumbSize || w->data->bg != kCheckerBg)) {
                CollectionPtr c = w->data->coll;
                int sel = w->sel;
                SetCollection(w, c, sel);
            }
            ApplySort(w);
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO si = {sizeof si, SIF_ALL};
            GetScrollInfo(hwnd, SB_VERT, &si);
            int y = w->scrollY;
            switch (LOWORD(wp)) {
                case SB_LINEUP: y -= w->tileH / 3; break;
                case SB_LINEDOWN: y += w->tileH / 3; break;
                case SB_PAGEUP: y -= (int)si.nPage; break;
                case SB_PAGEDOWN: y += (int)si.nPage; break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION: y = si.nTrackPos; break;
                case SB_TOP: y = 0; break;
                case SB_BOTTOM: y = w->contentH; break;
            }
            SetScroll(w, y);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (!w->tabs.empty()) {  // over the tab strip: previous / next tab
                POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &p);
                if (p.y >= 0 && p.y < TabH(w)) {
                    int n = (int)w->tabs.size();
                    if (n > 1) SwitchTab(w, std::max(0, std::min(n - 1, w->active + (delta > 0 ? -1 : 1))));
                    return 0;
                }
            }
            SetScroll(w, w->scrollY - delta * w->tileH / 2 / WHEEL_DELTA);
            return 0;
        }
        case WM_SETCURSOR:
            if (w && w->tree && LOWORD(lp) == HTCLIENT) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (pt.y >= TabH(w) && pt.x >= TreeW(w) && pt.x < TreeW(w) + SplitW()) {
                    SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            break;
        case WM_MOUSEMOVE:
            if (w->dragTab >= 0 && GetCapture() == hwnd) {  // dragging a tab
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                if (!w->dragging && (abs(pt.x - w->dragStart.x) > GetSystemMetrics(SM_CXDRAG) ||
                                     abs(pt.y - w->dragStart.y) > GetSystemMetrics(SM_CYDRAG)))
                    w->dragging = true;
                if (w->dragging) {
                    RECT cl;
                    GetClientRect(hwnd, &cl);
                    bool inStrip = pt.y >= 0 && pt.y < TabH(w) && pt.x >= 0 && pt.x < cl.right;
                    SetCursor(LoadCursor(nullptr, inStrip ? IDC_ARROW : IDC_SIZEALL));
                    if (inStrip) {  // reorder: move the tab to the place under the mouse
                        int to = -1, lastShown = -1;
                        for (size_t k = 0; k < w->tabRects.size() && k < w->tabs.size(); k++) {
                            if (w->tabRects[k].right <= w->tabRects[k].left) continue;  // not shown (too many tabs)
                            lastShown = (int)k;
                            if (pt.x >= w->tabRects[k].left && pt.x < w->tabRects[k].right) to = (int)k;
                        }
                        if (to < 0 && lastShown >= 0 && pt.x >= w->tabRects[lastShown].right &&
                            (w->tabList.right <= w->tabList.left || pt.x < w->tabList.left))
                            to = lastShown;  // right of the last tab shown
                        if (to >= 0 && to != w->dragTab && w->dragTab == w->active) {
                            CatalogTab moving = std::move(w->tabs[w->dragTab]);
                            w->tabs.erase(w->tabs.begin() + w->dragTab);
                            w->tabs.insert(w->tabs.begin() + to, std::move(moving));
                            w->active = w->dragTab = to;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                }
                return 0;
            }
            if (!w->splitDrag) UpdateTip(w);  // the tip follows the item under the mouse
            if (w->splitDrag) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                g_settings.treeWidth = std::max(DpiScale(80), std::min(GET_X_LPARAM(lp), (int)rc.right - DpiScale(120)));
                Layout(w);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (w->dragTab >= 0) {
                int i = w->dragTab;
                bool drop = w->dragging;
                w->dragTab = -1;
                w->dragging = false;
                ReleaseCapture();
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                RECT cl;
                GetClientRect(hwnd, &cl);
                bool inStrip = pt.y >= 0 && pt.y < TabH(w) && pt.x >= 0 && pt.x < cl.right;
                if (drop && !inStrip && i < (int)w->tabs.size()) {
                    ClientToScreen(hwnd, &pt);
                    DropTab(w, i, pt);  // may destroy this window
                }
                return 0;
            }
            if (w->splitDrag) {
                w->splitDrag = false;
                ReleaseCapture();
                g_settings.Save();
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (w->splitDrag) g_settings.Save();  // (the drag ended without the button release, e.g. Alt+Tab)
            w->splitDrag = false;
            w->dragTab = -1;
            w->dragging = false;
            return 0;
        case WM_SETFOCUS:  // the tooltip only while the catalog itself has the focus
            if (w && w->tip) SendMessageW(w->tip, TTM_ACTIVATE, TRUE, 0);
            return 0;
        case WM_KILLFOCUS:
            if (w && w->tip) {
                SendMessageW(w->tip, TTM_POP, 0, 0);
                SendMessageW(w->tip, TTM_ACTIVATE, FALSE, 0);
            }
            return 0;
        case WM_NOTIFY: {
            NMHDR* nm = (NMHDR*)lp;
            if (w->tip && nm->hwndFrom == w->tip && nm->code == TTN_GETDISPINFOW) {
                NMTTDISPINFOW* di = (NMTTDISPINFOW*)lp;
                di->lpszText = const_cast<LPWSTR>(TipText(w));
                di->hinst = nullptr;
                return 0;
            }
            if (w->tree && nm->hwndFrom == w->tree) {
                if (nm->code == NM_CLICK && w->data && w->data->coll->isArchive) {
                    // the archive's own folder clicked (it is already selected): back to that folder
                    POINT pt;
                    GetCursorPos(&pt);
                    std::wstring p = FolderTreePathAt(w->tree, pt);
                    if (!p.empty() && _wcsicmp(StripSlash(p).c_str(), StripSlash(CurrentDir(w)).c_str()) == 0) {
                        std::wstring arc = w->data->coll->source;
                        LoadInto(w, p, arc);
                        return 0;
                    }
                }
                if (nm->code == NM_CLICK && !w->data) {
                    // an empty tab (a new one): the selected folder (left from the tab before) clicked. The selection
                    // does not change, so it is opened here (another folder: opened when the selection changes)
                    POINT pt;
                    GetCursorPos(&pt);
                    const std::wstring p = FolderTreeHitsItem(w->tree, pt) ? FolderTreePathAt(w->tree, pt) : std::wstring();
                    TVHITTESTINFO ht = {};
                    ht.pt = pt;
                    ScreenToClient(w->tree, &ht.pt);
                    const HTREEITEM sel = TreeView_GetSelection(w->tree);
                    if (!p.empty() && sel && TreeView_HitTest(w->tree, &ht) == sel) {
                        if (!LoadInto(w, p, std::wstring())) SyncTree(w);
                        return 0;
                    }
                }
                if (nm->code == NM_RCLICK) {
                    POINT pt;
                    GetCursorPos(&pt);
                    // on a folder: open it in a new tab ([カタログをタブで表示する] on) or a new window (off)
                    const std::wstring folder = FolderTreeHitsItem(w->tree, pt) ? FolderTreePathAt(w->tree, pt) : std::wstring();
                    HMENU m = CreatePopupMenu();
                    if (!folder.empty()) {
                        AppendMenuW(m, MF_STRING, IDM_TREE_OPEN_NEW, T(g_settings.catalogTabs ? "ctx.tree.opentab" : "ctx.tree.openwindow").c_str());
                        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                    }
                    AppendMenuW(m, MF_STRING, IDM_TREE_COLLAPSE_OTHERS, T("ctx.tree.collapseothers").c_str());
                    AppendMenuW(m, MF_STRING, IDM_TREE_COLLAPSE_ALL, T("ctx.tree.collapseall").c_str());
                    int cmd = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
                    DestroyMenu(m);
                    if (cmd == IDM_TREE_COLLAPSE_OTHERS || cmd == IDM_TREE_COLLAPSE_ALL)
                        FolderTreeCollapse(w->tree, cmd == IDM_TREE_COLLAPSE_OTHERS);
                    if (cmd == IDM_TREE_OPEN_NEW) {
                        std::wstring err;
                        CollectionPtr c = BuildFolderCollection(folder, &err);
                        if (!c) {
                            ErrorBox(hwnd, err);
                        } else {
                            g_lastCatalog = hwnd;  // tab mode: the new tab goes into this window
                            OpenCatalogWindow(c, 0);  // (a new tab or a new window, as the setting says)
                        }
                    }
                    return 1;  // handled: no default context menu
                }
                LRESULT cr = 0;
                if (FolderTreeCustomDraw(w->tree, nm, &cr)) return cr;
                std::wstring path;
                bool kb = false;
                if (FolderTreeNotify(w->tree, nm, &path, &kb)) {
                    if (kb) {  // arrow keys: wait until the selection settles
                        w->pendingNav = path;
                        SetTimer(hwnd, kTreeNavTimer, 350, nullptr);
                    } else if (!LoadInto(w, path, std::wstring())) {
                        SyncTree(w);  // could not open: point the tree back to the current folder
                    }
                }
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == kDisplayTimer) {
                KillTimer(hwnd, kDisplayTimer);
                KeepOnDisplays(hwnd);
                return 0;
            }
            if (wp == kWatchTimer) {
                KillTimer(hwnd, kWatchTimer);
                AutoReload(w);
                return 0;
            }
            if (wp == kRetryTimer) {
                // Thumbnails deferred by the memory limit (or an unavailable plug-in host): try again
                // once the workers are idle and memory is below 80% of the limit (a few rounds only).
                CatalogData* d = w->data.get();
                if (!d || d->deferred == 0 || d->retryRounds >= kMaxRetryRounds) {
                    KillTimer(hwnd, kRetryTimer);
                    return 0;
                }
                const uint64_t lim = ImageMemoryLimit();
                if (d->active != 0 || (lim && ImageMemoryUsed() > lim / 10 * 8)) return 0;  // later
                KillTimer(hwnd, kRetryTimer);
                d->retryRounds++;
                for (int i = 0; i < d->n; i++) {
                    int five = 5;
                    if (d->slots[i].state.compare_exchange_strong(five, 0)) d->deferred--;
                }
                d->scan = 0;
                StartWorkers(w->data, kWorkers);
                return 0;
            }
            if (wp == kSkipTimer) {  // remove broken / unreadable images from the catalog
                KillTimer(hwnd, kSkipTimer);
                if (w->data && w->data->failures > 0) {
                    CollectionPtr c = w->data->coll;
                    SetCollection(w, c, w->sel, true, true);  // reuse: failed slots are dropped there
                }
                return 0;
            }
            if (wp == kTreeNavTimer) {
                KillTimer(hwnd, kTreeNavTimer);
                std::wstring p;
                p.swap(w->pendingNav);
                if (!p.empty() && _wcsicmp(StripSlash(p).c_str(), StripSlash(CurrentDir(w)).c_str()) != 0 &&
                    !LoadInto(w, p, std::wstring()))
                    SyncTree(w);
                return 0;
            }
            break;
        case WM_LBUTTONDOWN: {
            if (w->tabList.right > w->tabList.left) {
                POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                if (PtInRect(&w->tabList, p)) {  // "▼": all tabs as a menu
                    HMENU m = CreatePopupMenu();
                    for (size_t i = 0; i < w->tabs.size(); i++) {
                        std::wstring label = TabLabel((int)i == w->active ? w->data : w->tabs[i].data);
                        AppendMenuW(m, MF_STRING | ((int)i == w->active ? MF_CHECKED : 0), 1 + i, label.c_str());
                    }
                    // right - 1: the right edge itself is already outside a window that ends at the
                    // display's edge (the menu would open on the display to the right)
                    POINT sp = {w->tabList.right - 1, w->tabList.bottom};
                    ClientToScreen(hwnd, &sp);
                    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_RIGHTALIGN, sp.x, sp.y, 0, hwnd, nullptr);
                    DestroyMenu(m);
                    if (cmd > 0) SwitchTab(w, cmd - 1);
                    return 0;
                }
            }
            {
                bool onClose = false;
                int t = TabHit(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &onClose);
                if (t >= 0 && onClose) {
                    CloseTab(w, t);
                } else if (t >= 0) {
                    SwitchTab(w, t);
                    w->dragTab = w->active;  // may become a drag (reorder / move to another window)
                    w->dragStart = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                    w->dragging = false;
                    SetCapture(hwnd);
                }
                if (t != -1) return 0;  // on the tab strip
            }
            if (w->tree && GET_Y_LPARAM(lp) >= TabH(w) && GET_X_LPARAM(lp) >= TreeW(w) &&
                GET_X_LPARAM(lp) < TreeW(w) + SplitW()) {
                w->splitDrag = true;
                SetCapture(hwnd);
                return 0;
            }
            SetFocus(hwnd);
            int i = HitTest(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (i >= 0) Select(w, i);
            return 0;
        }
        case WM_MBUTTONUP: {  // middle click on a tab closes it
            bool onClose = false;
            int t = TabHit(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &onClose);
            if (t >= 0) CloseTab(w, t);
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            if (GET_Y_LPARAM(lp) < TabH(w)) return 0;
            int i = HitTest(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (i >= 0) {
                Select(w, i);
                OpenSelected(w, false);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (GET_Y_LPARAM(lp) < TabH(w)) {  // the tab strip
                POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                bool onClose = false;
                // where there is no tab (nor the "▼" list): [新しいタブを開く] (a new empty tab in this window)
                if (TabHit(w, p.x, p.y, &onClose) == -2 && !w->tabs.empty() && !PtInRect(&w->tabList, p)) {
                    HMENU m = CreatePopupMenu();
                    const int kNewTab = 1;
                    AppendMenuW(m, MF_STRING, kNewTab, T("ctx.newtab").c_str());
                    ClientToScreen(hwnd, &p);
                    const int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
                    DestroyMenu(m);
                    if (cmd == kNewTab) {
                        AddTab(w, nullptr, 0);
                        SetFocus(hwnd);
                    }
                }
                return 0;
            }
            int i = HitTest(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (i >= 0) Select(w, i);
            HMENU m = CreatePopupMenu();
            if (i >= 0) {
                AppendMenuW(m, MF_STRING, IDM_OPEN_SEL, T("ctx.open").c_str());
                const ItemKind k = w->data->coll->items[i].kind;
                if (k == ItemKind::Folder || k == ItemKind::Archive)
                    AppendMenuW(m, MF_STRING, IDM_OPEN_SEL_NEW,
                                T(g_settings.catalogTabs ? "ctx.opentab" : "ctx.openwindow").c_str());
                // the files of an archive's catalog are not files Explorer could select
                AppendMenuW(m, MF_STRING | (w->data->coll->isArchive ? MF_GRAYED : 0), IDM_EXPLORER, T("ctx.explorer").c_str());
                if (Markable(w->data->coll->items[i]) && w->data->marks) {
                    const bool can = SelMarkable(w);
                    AppendMenuW(m, MF_STRING | (can ? 0 : MF_GRAYED), IDM_MARK_TOGGLE,
                                T(MarkAt(w->data.get(), i) ? "ctx.markoff" : "ctx.markon").c_str());
                    HMENU cm = CreateMarkColorMenu(MarkAt(w->data.get(), i));
                    UpdateMarkColorMenu(cm, MarkAt(w->data.get(), i), can);
                    AppendMenuW(m, MF_POPUP | (can ? 0 : MF_GRAYED), (UINT_PTR)cm, T("ctx.markcolor").c_str());
                }
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            }
            AppendMenuW(m, MF_STRING, IDM_UP, T("ctx.up").c_str());
            AppendMenuW(m, MF_STRING, IDM_REFRESH, T("ctx.refresh").c_str());
            if (w->data && w->data->useCache && !g_settings.spzNoWrite && w->data->coll->ImageCount() > 0)
                AppendMenuW(m, MF_STRING, IDM_MAKE_THUMBS, T("ctx.makethumbs").c_str());
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            HMENU sortMenu = CreatePopupMenu();
            AppendSortItems(sortMenu);
            UpdateMenuChecks(sortMenu);
            AppendMenuW(m, MF_POPUP, (UINT_PTR)sortMenu, T("ctx.sort").c_str());
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(hwnd, &pt);
            TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(m);
            return 0;
        }
        case WM_KEYDOWN: {
            bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
            int pageItems = std::max(1, ViewH(w) / w->tileH) * w->cols;
            switch (wp) {
                case VK_LEFT: Select(w, w->sel - 1); return 0;
                case VK_RIGHT: Select(w, w->sel + 1); return 0;
                case VK_UP: Select(w, w->sel - w->cols); return 0;
                case VK_DOWN: Select(w, w->sel + w->cols); return 0;
                case VK_PRIOR: Select(w, w->sel - pageItems); return 0;
                case VK_NEXT: Select(w, w->sel + pageItems); return 0;
                case VK_HOME: Select(w, 0); return 0;
                case VK_END: if (w->data) Select(w, w->data->n - 1); return 0;
                case VK_RETURN: OpenSelected(w, shift); return 0;
                case VK_BACK: GoUp(w); return 0;
                case VK_F5: Refresh(w); return 0;
                case VK_F6: RequestSave(w); return 0;
                case 'T':
                    if (ctrl) { HandleCommonCommand(hwnd, IDM_SHOWTREE); return 0; }
                    break;
                case 'M':  // bookmark (しおり) of the selected image
                    if (!ctrl) { ToggleMark(w); return 0; }
                    break;
                case 'B':  // next / previous bookmarked image
                    if (!ctrl) { GoMark(w, shift ? -1 : 1); return 0; }
                    break;
                case 'O':
                    if (ctrl) { HandleCommonCommand(hwnd, shift ? IDM_OPENFOLDER : IDM_OPEN); return 0; }
                    break;
                case 'N':
                    if (ctrl) { HandleCommonCommand(hwnd, IDM_NEWCATALOG); return 0; }
                    break;
                case 'W':
                    if (ctrl) { CloseTab(w, w->active); return 0; }  // the window without tabs
                    break;
                case VK_TAB:  // Ctrl+Tab / Ctrl+Shift+Tab: next / previous tab
                    if (ctrl && w->tabs.size() > 1) {
                        int n = (int)w->tabs.size();
                        SwitchTab(w, (w->active + (shift ? n - 1 : 1)) % n);
                        return 0;
                    }
                    break;
                case '1':
                    if (ctrl) { HandleCommonCommand(hwnd, IDM_SORT_NAME); return 0; }
                    break;
                case '2':
                    if (ctrl) { HandleCommonCommand(hwnd, IDM_SORT_TIME); return 0; }
                    break;
                case '3':
                    if (ctrl) { HandleCommonCommand(hwnd, g_settings.sortDesc ? IDM_SORT_ASC : IDM_SORT_DESC); return 0; }
                    break;
            }
            break;
        }
        case WM_INITMENUPOPUP: {
            UpdateMenuChecks((HMENU)wp);
            if (GetMenuState((HMENU)wp, IDM_NEWCATALOG, MF_BYCOMMAND) != (UINT)-1) {  // the file menu
                ModifyMenuW((HMENU)wp, IDM_NEWCATALOG, MF_BYCOMMAND | MF_STRING, IDM_NEWCATALOG,
                            T(g_settings.catalogTabs ? "menu.newtab" : "menu.newcatalog").c_str());
                ModifyMenuW((HMENU)wp, IDM_CLOSE, MF_BYCOMMAND | MF_STRING, IDM_CLOSE,
                            T(w->tabs.size() > 1 ? "menu.closetab" : "menu.close").c_str());
            }
            // (a folder of archives only keeps just bookmarks in its .spz: no thumbnails to save)
            UINT st = MF_BYCOMMAND | ((w->data && w->data->useCache && !g_settings.spzNoWrite && w->data->coll->ImageCount() > 0)
                                          ? MF_ENABLED : MF_GRAYED);
            EnableMenuItem((HMENU)wp, IDM_MAKE_THUMBS, st);
            EnableMenuItem((HMENU)wp, IDM_REBUILD_CACHE, st);
            {
                CatalogData* d = w->data.get();
                const bool readable = d && d->marks, writable = readable && d->marksWritable;
                EnableMenuItem((HMENU)wp, IDM_MARK_CLEAR, MF_BYCOMMAND | (writable ? MF_ENABLED : MF_GRAYED));
                EnableMenuItem((HMENU)wp, IDM_MARK_TOGGLE, MF_BYCOMMAND | (SelMarkable(w) ? MF_ENABLED : MF_GRAYED));
                EnableMenuItem((HMENU)wp, IDM_MARK_NEXT, MF_BYCOMMAND | (readable ? MF_ENABLED : MF_GRAYED));
                EnableMenuItem((HMENU)wp, IDM_MARK_PREV, MF_BYCOMMAND | (readable ? MF_ENABLED : MF_GRAYED));
                EnableMenuItem((HMENU)wp, IDM_MARK_FILTER, MF_BYCOMMAND | (readable ? MF_ENABLED : MF_GRAYED));
                CheckMenuItem((HMENU)wp, IDM_MARK_FILTER, MF_BYCOMMAND | (d && d->markFilter ? MF_CHECKED : MF_UNCHECKED));
                if (GetMenuState((HMENU)wp, IDM_MARK_COLOR_FIRST, MF_BYCOMMAND) != (UINT)-1)  // [表示] → [しおりの色]
                    UpdateMarkColorMenu((HMENU)wp, d ? MarkAt(d, w->sel) : 0, SelMarkable(w));
            }
            if (GetMenuState((HMENU)wp, IDM_MEMINFO, MF_BYCOMMAND) != (UINT)-1) {  // the help menu
                std::vector<std::wstring> t = MemoryUsageLines();
                const UINT ids[3] = {IDM_MEMINFO, IDM_MEMINFO2, IDM_MEMINFO3};
                for (int i = 0; i < 3; i++)
                    ModifyMenuW((HMENU)wp, ids[i], MF_BYCOMMAND | MF_STRING | MF_GRAYED, ids[i], t[i].c_str());
                std::wstring wc = WindowCountText();
                ModifyMenuW((HMENU)wp, IDM_WINCOUNT, MF_BYCOMMAND | MF_STRING | MF_GRAYED, IDM_WINCOUNT, wc.c_str());
            }
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDM_UP: GoUp(w); return 0;
                case IDM_REFRESH: Refresh(w); return 0;
                case IDM_REBUILD_CACHE: RebuildCache(w); return 0;
                case IDM_MARK_TOGGLE: ToggleMark(w); return 0;
                case IDM_MARK_NEXT: GoMark(w, 1); return 0;
                case IDM_MARK_PREV: GoMark(w, -1); return 0;
                case IDM_MARK_FILTER: ToggleMarkFilter(w); return 0;
                case IDM_MARK_CLEAR: ClearMarks(w); return 0;
                default:
                    if (LOWORD(wp) >= IDM_MARK_COLOR_FIRST && LOWORD(wp) <= IDM_MARK_COLOR_LAST) {
                        SetMarkColor(w, LOWORD(wp) - IDM_MARK_COLOR_FIRST);
                        return 0;
                    }
                    break;
                case IDM_MAKE_THUMBS: RequestSave(w); return 0;
                case IDM_CLOSE: CloseTab(w, w->active); return 0;  // the tab (or the window without tabs)
                case IDM_OPEN_SEL: OpenSelected(w, false); return 0;
                case IDM_OPEN_SEL_NEW: OpenSelected(w, true); return 0;
                case IDM_EXPLORER:
                    if (w->data && !w->data->coll->isArchive && w->sel >= 0 && w->sel < w->data->n)
                        ShowInExplorer(w->data->coll->items[w->sel].path, hwnd);
                    return 0;
            }
            if (HandleCommonCommand(hwnd, LOWORD(wp))) return 0;
            break;
        case WM_DROPFILES:
            g_lastCatalog = hwnd;  // in tab mode, catalogs dropped here open as tabs of this window
            HandleDropFiles(hwnd, (HDROP)wp, w->data == nullptr);
            return 0;
        case WM_EXITSIZEMOVE:
            SaveWindowSize(hwnd);
            break;
        case WM_CLOSE:
            SaveWindowSize(hwnd);  // still visible here
            break;
        case WM_ENDSESSION:  // Windows signs out / shuts down: the catalogs as they are
            if (wp) SaveCatalogSession(true);
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE) {
                g_lastCatalog = hwnd;
                WindowListRaise();  // (not left hidden behind other windows)
            }
            break;
        case WM_DESTROY: {
            SaveWindowSize(hwnd, true);
            // The last catalog window closes: [Session] = this one with all its tabs. Here and not in
            // WM_CLOSE: closing its last tab (×, Ctrl+W) destroys the window without WM_CLOSE.
            int n = 0;
            EnumThreadWindows(GetCurrentThreadId(), CountCatalogProc, (LPARAM)&n);
            if (n <= 1) SaveCatalogSession(false);
        }
            if (g_lastCatalog == hwnd) g_lastCatalog = nullptr;
            if (w)
                for (CatalogTab& t : w->tabs) CloseTabData(t.data, t.watch);  // hidden tabs
            if (w) w->watch.reset();  // stops and joins the watcher thread
            if (w && w->data) {
                w->data->closed = true;
                w->data.reset();
            }
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            delete w;
            AppWindowDestroyed(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterCatalogClass() {
    g_spzChanged = OnSpzChanged;
    SHSTOCKICONINFO sii = {sizeof sii};
    if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICON | SHGSI_LARGEICON, &sii))) g_icoFolder = sii.hIcon;
    sii = {sizeof sii};
    if (SUCCEEDED(SHGetStockIconInfo(SIID_ZIPFILE, SHGSI_ICON | SHGSI_LARGEICON, &sii))) g_icoArchive = sii.hIcon;
    sii = {sizeof sii};
    if (SUCCEEDED(SHGetStockIconInfo(SIID_DOCNOASSOC, SHGSI_ICON | SHGSI_LARGEICON, &sii))) g_icoFile = sii.hIcon;

    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = CatalogProc;
    wc.hInstance = g_hInst;
    wc.hIcon = g_appIcon;
    wc.hIconSm = g_appIconSm;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kCatalogClass;
    RegisterClassExW(&wc);
}

// A new (not yet shown) catalog window; cw / ch <= 0: the default size.
static HWND CreateCatalogFrame(bool usePos, int x, int y, int cw, int ch) {
    cw = cw > 0 ? cw : DpiScale(960);
    ch = ch > 0 ? ch : DpiScale(720);
    cw = std::max(DpiScale(320), std::min(cw, 32767));
    ch = std::max(DpiScale(240), std::min(ch, 32767));
    HWND h = CreateWindowExW(WS_EX_ACCEPTFILES, kCatalogClass, APP_NAME, WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_CLIPCHILDREN,
                             usePos ? x : CW_USEDEFAULT, usePos ? y : CW_USEDEFAULT, cw, ch, nullptr, BuildMenu(), g_hInst,
                             nullptr);
    if (!h) return nullptr;
    FitWindowToDisplays(h);  // before showing (a maximized window opens on the display it is on)
    ThemeApplyWindow(h);
    return h;
}

static BOOL CALLBACK FindCatalogProc(HWND h, LPARAM lp) {
    if (IsCatalogWindow(h) && IsWindowVisible(h) && OnCurrentVirtualDesktop(h)) {
        *(HWND*)lp = h;
        return FALSE;
    }
    return TRUE;
}

// The catalog window where new tabs / "the last catalog" go: the one used last if it is on the
// virtual desktop shown now, else another catalog window on this desktop (none: nullptr). A
// catalog on another virtual desktop is left alone: bringing it to the front would switch the desktop.
static HWND CurrentDesktopCatalog() {
    HWND h = (g_lastCatalog && IsWindow(g_lastCatalog) && IsCatalogWindow(g_lastCatalog)) ? g_lastCatalog : nullptr;
    if (h && OnCurrentVirtualDesktop(h)) return h;
    h = nullptr;
    // (top-level windows in Z order: the most recently used one on this desktop first)
    EnumWindows(FindCatalogProc, (LPARAM)&h);
    return h;
}

// Brings the catalog window used last to the front (another start of spiviewer64 without files).
bool ActivateLastCatalog() {
    HWND h = CurrentDesktopCatalog();
    if (!h) return false;  // none on this virtual desktop: a new catalog window opens here
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    SetForegroundWindow(h);
    return true;
}

// The contents in the catalog's order (e.g. opened from an image window whose list was built with
// another order): a sorted copy, `sel` moved to the same item.
static CollectionPtr InCatalogOrder(const CollectionPtr& coll, int& sel) {
    if (!coll || (coll->sortKey == g_settings.sortKey && coll->sortDesc == g_settings.sortDesc)) return coll;
    const std::wstring selPath = (sel >= 0 && sel < (int)coll->items.size()) ? coll->items[sel].path : std::wstring();
    auto c = std::make_shared<Collection>(*coll);  // image windows keep their own copy / order
    SortCollection(*c, g_settings.sortKey, g_settings.sortDesc);
    for (size_t i = 0; i < c->items.size(); i++)
        if (c->items[i].path == selPath) { sel = (int)i; break; }
    return c;
}

HWND OpenCatalogWindow(const CollectionPtr& coll, int sel) {
    // Tab mode: a new tab in the catalog window used last (a new window only when there is none).
    if (g_settings.catalogTabs) {
        HWND target = CurrentDesktopCatalog();
        if (target) {
            CatalogWin* w = GetWin(target);
            CollectionPtr c = InCatalogOrder(coll, sel);
            AddTab(w, c, sel);
            if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
            SetForegroundWindow(target);
            return target;
        }
    }
    // Position (first catalog window only; later ones are cascaded by Windows) and size of the
    // last catalog window, as saved in the INI; then fitted to the displays of this PC.
    const bool usePos = g_firstCatalog && g_settings.catalogPos;
    g_firstCatalog = false;
    HWND h = CreateCatalogFrame(usePos, g_settings.catalogX, g_settings.catalogY, g_settings.catalogW, g_settings.catalogH);
    if (!h) return nullptr;
    // later windows: next to the catalog used last (on its display), not always on the main display
    if (!usePos) {
        HWND nearWnd = CurrentDesktopCatalog();  // (a window on another virtual desktop is not seen)
        PlaceNewWindow(h, nearWnd != h ? nearWnd : nullptr);
    }
    LearnWorkspaceOffset(h);  // still normal and hidden: also for a window that opens maximized
    CatalogWin* w = GetWin(h);
    CollectionPtr c = InCatalogOrder(coll, sel);
    if (g_settings.catalogTabs) {  // the first tab of a new window
        w->tabs.resize(1);
        w->active = 0;
    }
    g_lastCatalog = h;
    SetCollection(w, c, sel);
    ShowWindow(h, g_settings.catalogMax ? SW_SHOWMAXIMIZED : SW_SHOW);
    SetForegroundWindow(h);
    return h;
}

// ---------------------------------------------------------------------------
// Catalogs of the last exit ([設定] → [起動時に前回のカタログを復元する]).
// [Session] in the INI (written by spiviewer64): Windows=<n>; Window<i>=x,y,width,height,maximized,active tab;
// Window<i>.Tab<k>=<folder or archive>. Window1 is the window in front (used last).
// ---------------------------------------------------------------------------
static BOOL CALLBACK CatalogZOrderProc(HWND h, LPARAM lp) {
    if (IsCatalogWindow(h) && GetWin(h)) ((std::vector<HWND>*)lp)->push_back(h);
    return TRUE;
}

static bool g_sessionOwner = true;  // this spiviewer64 restores / records [Session] (see SetSessionOwner)

void SetSessionOwner(bool owner) { g_sessionOwner = owner; }

void SaveCatalogSession(bool final) {
    if (g_sessionFinal || !g_sessionOwner) return;
    if (final) g_sessionFinal = true;
    const wchar_t* f = g_settings.iniPath.c_str();
    if (!g_settings.restoreCatalogs) {  // off: no paths kept in the INI
        WritePrivateProfileStringW(L"Session", nullptr, nullptr, f);
        return;
    }
    std::vector<HWND> wins;
    EnumWindows(CatalogZOrderProc, (LPARAM)&wins);  // in Z order: the front one first
    // No catalog window at all (e.g. [終了] in an image window after the last catalog was closed):
    // the record made when that catalog closed is kept.
    if (wins.empty()) return;
    std::wstring body;
    int n = 0;
    for (HWND h : wins) {
        CatalogWin* w = GetWin(h);
        std::vector<std::wstring> paths;
        int active = 0;
        auto add = [&](const std::shared_ptr<CatalogData>& d, bool shown) {
            if (!d || !d->coll || d->coll->source.empty()) return;
            if (shown) active = (int)paths.size();
            paths.push_back(d->coll->source);
        };
        if (w->tabs.empty()) add(w->data, true);
        else
            for (int i = 0; i < (int)w->tabs.size(); i++) add(i == w->active ? w->data : w->tabs[i].data, i == w->active);
        if (paths.empty()) continue;  // an empty catalog
        RECT r = {};
        bool mx = false;
        if (!NormalScreenRect(h, r, mx)) GetWindowRect(h, &r);
        const std::wstring key = L"Window" + std::to_wstring(++n);
        body += key + L"=" + std::to_wstring(r.left) + L"," + std::to_wstring(r.top) + L"," + std::to_wstring(r.right - r.left) +
                L"," + std::to_wstring(r.bottom - r.top) + L"," + (mx ? L"1" : L"0") + L"," + std::to_wstring(active + 1) + L'\0';
        for (size_t k = 0; k < paths.size(); k++) body += key + L".Tab" + std::to_wstring(k + 1) + L"=" + paths[k] + L'\0';
    }
    const std::wstring sec = L"Windows=" + std::to_wstring(n) + L'\0' + body + L'\0';
    WritePrivateProfileSectionW(L"Session", sec.c_str(), f);
}

static CollectionPtr SessionCollection(const std::wstring& path) {
    if (path.empty()) return nullptr;
    if (IsDirectory(path)) return BuildFolderCollection(path, nullptr);
    if (FileExists(path)) return BuildArchiveCollection(path, nullptr);
    return nullptr;  // gone (e.g. a removed drive): left out
}

bool RestoreCatalogSession() {
    if (!g_sessionOwner) return false;
    const wchar_t* f = g_settings.iniPath.c_str();
    std::vector<wchar_t> buf(32768);
    auto read = [&](const std::wstring& key) {
        GetPrivateProfileStringW(L"Session", key.c_str(), L"", buf.data(), (DWORD)buf.size(), f);
        return std::wstring(buf.data());
    };
    const int n = std::min(64, (int)GetPrivateProfileIntW(L"Session", L"Windows", 0, f));
    HWND front = nullptr;
    HCURSOR oldCur = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    for (int i = n; i >= 1; i--) {  // the front one last (it ends up in front)
        const std::wstring key = L"Window" + std::to_wstring(i);
        int x = 0, y = 0, cw = 0, ch = 0, mx = 0, active = 1;
        const bool havePos = swscanf(read(key).c_str(), L"%d,%d,%d,%d,%d,%d", &x, &y, &cw, &ch, &mx, &active) >= 4;
        std::vector<CollectionPtr> colls;
        int act = 0;
        for (int k = 1; k <= 1024; k++) {
            const std::wstring p = read(key + L".Tab" + std::to_wstring(k));
            if (p.empty()) break;
            CollectionPtr c = SessionCollection(p);
            if (!c) continue;
            if (k <= active) act = (int)colls.size();  // the shown tab (or the one before it when it is gone)
            colls.push_back(c);
        }
        if (colls.empty()) continue;
        HWND h = CreateCatalogFrame(havePos, x, y, havePos ? cw : 0, havePos ? ch : 0);
        if (!h) continue;
        if (!havePos) PlaceNewWindow(h, front);
        LearnWorkspaceOffset(h);
        CatalogWin* w = GetWin(h);
        const bool tabs = colls.size() > 1 || g_settings.catalogTabs;
        if (tabs) {
            w->tabs.resize(1);
            w->active = 0;
        }
        g_lastCatalog = h;
        SetCollection(w, colls[0], 0);
        for (size_t k = 1; k < colls.size(); k++) AddTab(w, colls[k], 0);
        if (tabs) SwitchTab(w, act);
        ShowWindow(h, mx ? SW_SHOWMAXIMIZED : SW_SHOW);
        front = h;
    }
    SetCursor(oldCur);
    if (!front) return false;
    g_firstCatalog = false;  // windows opened later are placed next to these (not at the INI's position)
    g_lastCatalog = front;
    SetForegroundWindow(front);
    const std::wstring d = CurrentDir(GetWin(front));  // the front catalog's folder: the current folder
    if (!d.empty() && d != g_settings.lastDir) {
        g_settings.lastDir = d;
        g_settings.Save();
    }
    return true;
}

// ---------------------------------------------------------------------------
// For the window list: the tabs of a catalog window, and switching to one of them
// ---------------------------------------------------------------------------
bool CatalogTabsOf(HWND h, std::vector<CatalogTabInfo>& out, int& active) {
    out.clear();
    active = -1;
    if (!IsCatalogWindow(h)) return false;
    CatalogWin* w = GetWin(h);
    if (!w || w->tabs.empty()) return w != nullptr;
    for (int i = 0; i < (int)w->tabs.size(); i++) {
        const std::shared_ptr<CatalogData>& d = i == w->active ? w->data : w->tabs[i].data;
        CatalogTabInfo t;
        t.label = TabLabel(d);
        if (d && d->coll) {
            t.path = d->coll->source;
            t.isArchive = d->coll->isArchive;
        }
        out.push_back(std::move(t));
    }
    active = w->active;
    return true;
}

void CatalogSwitchTab(HWND h, int i) {
    if (!IsCatalogWindow(h)) return;
    if (CatalogWin* w = GetWin(h)) SwitchTab(w, i);
}
