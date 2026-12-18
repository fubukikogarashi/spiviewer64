// Window list ([設定] → [現在のウインドウ一覧を表示する], [View] WindowList): a tall tool window, by default at the
// right edge of the main display, listing the catalog and image windows of this spiviewer64 by their title bar text
// (in the order they were opened). A catalog window with two or more tabs can be opened ("+") to list its tabs
// (by the name on the tab; the full path in the hint), closed at first. A click on a window brings it to the
// front (the list itself never takes the focus); a click on a tab brings its window to the front and switches to
// that tab. The window in front is selected (its shown tab, when its tabs are listed). [ウインドウ一覧を常に最前面に
// 表示する] ([View] WindowListTopmost, on by default) keeps it above the other windows; when it is off, the list
// comes to the front together with a catalog window that comes to the front (it is not left hidden behind other
// windows). Its position and size are kept in [View] WindowListX / Y / Width / Height. The list scrolls when the
// windows do not fit. It is not one of the windows that keep spiviewer64 running.
#include "app.h"
#include <uxtheme.h>

namespace {

const wchar_t* kClass = L"spiviewer64.WindowList";
const UINT_PTR kRefreshTimer = 1;
const int kTreeId = 100;
const UINT WM_APP_ACTIVATE = WM_APP + 70;  // lp: tree item (after the click has been handled: the list keeps no focus)
const UINT WM_APP_RAISE = WM_APP + 71;     // a catalog came to the front (posted: after its activation is over)
enum { kImgCatalog, kImgImage, kImgFolderTab, kImgArchiveTab };

struct Node {  // one listed window
    HWND hwnd = nullptr;
    std::wstring title;
    bool catalog = false;
    std::vector<CatalogTabInfo> tabs;  // listed only when there are two or more
    int activeTab = -1;
    HTREEITEM item = nullptr;
    std::vector<HTREEITEM> kids;  // tree items of the tabs
};

HWND g_wl = nullptr, g_tree = nullptr, g_tip = nullptr;
HTREEITEM g_tipItem = nullptr;  // the tab the hint is for
WNDPROC g_treeProc = nullptr;
std::vector<Node> g_nodes;  // listed windows, in the order they were opened
std::set<HWND> g_open;      // catalogs whose tabs are shown (for this run)
HIMAGELIST g_images = nullptr;
HWND g_owner = nullptr;  // hidden owner: keeps the list off the taskbar (a tool window has no icon)

std::wstring TitleOf(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring t(n > 0 ? (size_t)n + 1 : 1, L'\0');
    const int got = GetWindowTextW(h, &t[0], (int)t.size());
    t.resize(got > 0 ? (size_t)got : 0);
    return t;
}

bool SameTabs(const std::vector<CatalogTabInfo>& a, const std::vector<CatalogTabInfo>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].label != b[i].label || a[i].path != b[i].path || a[i].isArchive != b[i].isArchive) return false;
    return true;
}

int ItemHeight() {
    HDC dc = GetDC(nullptr);
    HGDIOBJ o = SelectObject(dc, g_uiFont);
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, o);
    ReleaseDC(nullptr, dc);
    return std::max<int>(tm.tmHeight + DpiScale(8), DpiScale(16) + DpiScale(6));  // (room for a 16 px icon)
}

// Icons: a folder (in [Display] FolderColor) for a catalog, file.ico for an image window; for the tabs, a folder
// or an archive (in [Display] ArchiveColor).
void MakeImages() {
    const int is = DpiScale(16);
    HIMAGELIST il = ImageList_Create(is, is, ILC_COLOR32 | ILC_MASK, 4, 0);
    if (!il) return;
    const HICON icons[] = {FolderColorIcon(is, false), ResourceIcon(IDI_FILE, is), FolderColorIcon(is, false), ArchiveIcon(is)};
    for (HICON ic : icons) {
        if (ic) ImageList_AddIcon(il, ic);
        else {  // (keeps the numbering: an empty picture)
            HICON blank = CreateIcon(g_hInst, 1, 1, 1, 1, nullptr, nullptr);
            ImageList_AddIcon(il, blank);
            if (blank) DestroyIcon(blank);
        }
    }
    TreeView_SetImageList(g_tree, il, TVSIL_NORMAL);
    if (g_images) ImageList_Destroy(g_images);
    g_images = il;
}

void ApplyTheme() {
    const ThemeColors& tc = Theme();
    ThemeApplyWindow(g_wl);
    SetWindowTheme(g_tree, tc.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    TreeView_SetBkColor(g_tree, tc.bg);
    TreeView_SetTextColor(g_tree, tc.text);
    TreeView_SetLineColor(g_tree, tc.frame);
    TreeView_SetItemHeight(g_tree, ItemHeight());
    MakeImages();
    InvalidateRect(g_tree, nullptr, TRUE);
}

HTREEITEM Insert(HTREEITEM parent, const std::wstring& text, int image) {
    TVINSERTSTRUCTW is = {};
    is.hParent = parent;
    is.hInsertAfter = TVI_LAST;
    is.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
    is.item.pszText = const_cast<wchar_t*>(text.c_str());
    is.item.iImage = is.item.iSelectedImage = image;
    return (HTREEITEM)SendMessageW(g_tree, TVM_INSERTITEMW, 0, (LPARAM)&is);
}

void SetText(HTREEITEM h, const std::wstring& text) {
    TVITEMW it = {};
    it.mask = TVIF_TEXT;
    it.hItem = h;
    it.pszText = const_cast<wchar_t*>(text.c_str());
    SendMessageW(g_tree, TVM_SETITEMW, 0, (LPARAM)&it);
}

// The tab items of a catalog (none for fewer than two tabs), opened again if they were open.
void FillKids(Node& n) {
    for (HTREEITEM k : n.kids) TreeView_DeleteItem(g_tree, k);
    n.kids.clear();
    if (n.tabs.size() < 2) {
        g_open.erase(n.hwnd);  // (when they come back: closed again)
        return;
    }
    for (const auto& t : n.tabs) n.kids.push_back(Insert(n.item, t.label, t.isArchive ? kImgArchiveTab : kImgFolderTab));
    TreeView_Expand(g_tree, n.item, g_open.count(n.hwnd) ? TVE_EXPAND : TVE_COLLAPSE);
}

// The windows (and tabs) of now, compared with the list: only what changed is put in again, and nothing is
// drawn again when nothing changed (it is called every 300 ms).
void Refresh() {
    if (!g_tree) return;
    std::vector<Node> now;  // in the order they were opened (hidden ones, e.g. while being created, left out)
    for (HWND h : AppWindowsInOrder()) {
        if (!IsWindow(h) || !IsWindowVisible(h)) continue;
        Node n;
        n.hwnd = h;
        n.title = TitleOf(h);
        n.catalog = CatalogTabsOf(h, n.tabs, n.activeTab);
        if (n.tabs.size() < 2) n.tabs.clear();
        now.push_back(std::move(n));
    }
    bool same = now.size() == g_nodes.size();
    for (size_t i = 0; same && i < now.size(); i++) same = now[i].hwnd == g_nodes[i].hwnd;
    bool frozen = false;  // drawing held back while items are put in again (drawn once after)
    auto freeze = [&frozen] {
        if (!frozen) SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);
        frozen = true;
    };
    if (!same) {
        freeze();  // windows opened or closed: all again (the open catalogs stay open)
        std::set<HWND> alive;
        for (const auto& n : now) alive.insert(n.hwnd);
        for (auto it = g_open.begin(); it != g_open.end();) it = alive.count(*it) ? std::next(it) : g_open.erase(it);
        const HWND top = [] {  // the first one shown stays first, if it can
            const HTREEITEM f = TreeView_GetFirstVisible(g_tree);
            for (const auto& n : g_nodes)
                if (n.item == f) return n.hwnd;
            return (HWND) nullptr;
        }();
        TreeView_DeleteAllItems(g_tree);
        g_nodes.swap(now);
        for (auto& n : g_nodes) {
            n.item = Insert(TVI_ROOT, n.title, n.catalog ? kImgCatalog : kImgImage);
            FillKids(n);
        }
        for (const auto& n : g_nodes)
            if (n.hwnd == top) TreeView_SelectSetFirstVisible(g_tree, n.item);
    } else {
        for (size_t i = 0; i < now.size(); i++) {
            Node& n = g_nodes[i];
            if (now[i].title != n.title) {
                n.title = now[i].title;
                SetText(n.item, n.title);
            }
            n.activeTab = now[i].activeTab;
            if (!SameTabs(now[i].tabs, n.tabs)) {
                freeze();
                n.tabs.swap(now[i].tabs);
                FillKids(n);
            }
        }
    }
    // the window in front (of this spiviewer64) is the selected one; its shown tab when its tabs are open
    const HWND fg = GetForegroundWindow();
    for (const auto& n : g_nodes) {
        if (n.hwnd != fg) continue;
        HTREEITEM want = n.item;
        if (!n.kids.empty() && n.activeTab >= 0 && n.activeTab < (int)n.kids.size() &&
            (TreeView_GetItemState(g_tree, n.item, TVIS_EXPANDED) & TVIS_EXPANDED))
            want = n.kids[n.activeTab];
        if (TreeView_GetSelection(g_tree) != want) TreeView_SelectItem(g_tree, want);
        break;
    }
    if (frozen) {
        SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_tree, nullptr, FALSE);
    }
}

// A click on a window: to the front. On a tab: its window to the front, and that tab shown.
void Activate(HTREEITEM item) {
    HWND h = nullptr;
    int tab = -1;
    for (const auto& n : g_nodes) {
        if (n.item == item) h = n.hwnd;
        for (size_t k = 0; !h && k < n.kids.size(); k++)
            if (n.kids[k] == item) {
                h = n.hwnd;
                tab = (int)k;
            }
        if (h) break;
    }
    if (!h || !IsWindow(h)) return;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    if (tab >= 0) CatalogSwitchTab(h, tab);
    Refresh();
}

void Toggle(HTREEITEM item) {
    for (const auto& n : g_nodes) {
        if (n.item != item || n.kids.empty()) continue;
        const bool open = (TreeView_GetItemState(g_tree, item, TVIS_EXPANDED) & TVIS_EXPANDED) == 0;
        TreeView_Expand(g_tree, item, open ? TVE_EXPAND : TVE_COLLAPSE);
        if (open) g_open.insert(n.hwnd);
        else g_open.erase(n.hwnd);
        Refresh();
        return;
    }
}

// The tab item under a point of the tree (nullptr: none, or a window's item).
HTREEITEM TabAt(POINT pt, std::wstring* path) {
    TVHITTESTINFO ht = {};
    ht.pt = pt;
    const HTREEITEM item = TreeView_HitTest(g_tree, &ht);
    if (!item || !(ht.flags & (TVHT_ONITEM | TVHT_ONITEMRIGHT))) return nullptr;
    for (const auto& n : g_nodes)
        for (size_t k = 0; k < n.kids.size() && k < n.tabs.size(); k++)
            if (n.kids[k] == item) {
                if (path) *path = n.tabs[k].path;
                return item;
            }
    return nullptr;
}

// The clicks are handled here (not by the tree): it would take the focus and start dragging.
LRESULT CALLBACK TreeProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
        TVHITTESTINFO ht = {};
        ht.pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const HTREEITEM item = TreeView_HitTest(hwnd, &ht);
        if (item && (ht.flags & TVHT_ONITEMBUTTON)) Toggle(item);  // "+" / "-": tabs shown or hidden
        else if (item && (ht.flags & (TVHT_ONITEM | TVHT_ONITEMRIGHT | TVHT_ONITEMINDENT))) {
            TreeView_SelectItem(hwnd, item);
            PostMessageW(GetParent(hwnd), WM_APP_ACTIVATE, 0, (LPARAM)item);
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE && g_tip) {  // another tab under the cursor: its hint (or none)
        const HTREEITEM t = TabAt(POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, nullptr);
        if (t != g_tipItem) {
            g_tipItem = t;
            SendMessageW(g_tip, TTM_POP, 0, 0);
            SendMessageW(g_tip, TTM_UPDATE, 0, 0);
        }
    }
    if (msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) {
        if (msg == WM_RBUTTONUP) {  // the menu of the list
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(hwnd, &pt);
            SendMessageW(GetParent(hwnd), WM_CONTEXTMENU, (WPARAM)hwnd, MAKELPARAM(pt.x, pt.y));
        }
        return 0;
    }
    return CallWindowProcW(g_treeProc, hwnd, msg, wp, lp);
}

void Remember() {  // position and size, for the next start ([View] WindowListX / Y / Width / Height)
    if (!g_wl || IsIconic(g_wl)) return;
    RECT r;
    GetWindowRect(g_wl, &r);
    g_settings.windowListX = r.left;
    g_settings.windowListY = r.top;
    g_settings.windowListW = r.right - r.left;
    g_settings.windowListH = r.bottom - r.top;
    g_settings.windowListPos = true;
    g_settings.Save();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT themed = 0;
    if (ThemeHandleMessage(hwnd, msg, wp, lp, &themed)) return themed;
    switch (msg) {
        case WM_CREATE: {
            g_wl = hwnd;
            g_tree = CreateWindowExW(0, WC_TREEVIEWW, L"",
                                     WS_CHILD | WS_VISIBLE | TVS_HASBUTTONS | TVS_LINESATROOT | TVS_FULLROWSELECT |
                                         TVS_SHOWSELALWAYS | TVS_NOTOOLTIPS | TVS_NOHSCROLL,
                                     0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)kTreeId, g_hInst, nullptr);
            if (!g_tree) return -1;
            g_treeProc = (WNDPROC)SetWindowLongPtrW(g_tree, GWLP_WNDPROC, (LONG_PTR)TreeProc);
            SendMessageW(g_tree, WM_SETFONT, (WPARAM)g_uiFont, FALSE);
            TreeView_SetExtendedStyle(g_tree, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);  // (no flicker when it changes)
            // the hint of a tab (its full path); TTS_ALWAYSTIP: shown while another window has the focus (it always
            // has: the list never takes it)
            g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0,
                                    0, 0, hwnd, nullptr, g_hInst, nullptr);
            if (g_tip) {
                TTTOOLINFOW ti = {sizeof ti};
                ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                ti.hwnd = hwnd;
                ti.uId = (UINT_PTR)g_tree;
                ti.lpszText = LPSTR_TEXTCALLBACKW;
                SendMessageW(g_tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, DpiScale(600));
            }
            ApplyTheme();
            SetTimer(hwnd, kRefreshTimer, 300, nullptr);
            return 0;
        }
        case WM_SIZE:
            if (g_tree) MoveWindow(g_tree, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
            return 0;
        case WM_MOUSEACTIVATE:  // a click on an item does not take the focus from the windows it lists
            return LOWORD(lp) == HTCLIENT ? MA_NOACTIVATE : MA_ACTIVATE;
        case WM_APP_ACTIVATE:
            Activate((HTREEITEM)lp);
            return 0;
        case WM_APP_RAISE:  // above the catalog that came to the front (always on top: it is there already)
            if (!g_settings.windowListTopmost && IsWindowVisible(hwnd))
                SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            return 0;
        case WM_TIMER:
            if (wp == kRefreshTimer) Refresh();
            return 0;
        case WM_NOTIFY: {
            auto* nh = (NMHDR*)lp;
            if (nh->hwndFrom == g_tip && nh->code == TTN_GETDISPINFOW) {
                static std::wstring text;  // (kept while the hint is shown)
                text.clear();
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(g_tree, &pt);
                g_tipItem = TabAt(pt, &text);
                ((NMTTDISPINFOW*)lp)->lpszText = const_cast<wchar_t*>(text.c_str());
                return 0;
            }
            if (nh->hwndFrom != g_tree) break;
            if (nh->code == NM_CUSTOMDRAW) {  // the selected one in the theme's colors (the list never has the focus)
                auto* cd = (NMTVCUSTOMDRAW*)lp;
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    const bool sel = (cd->nmcd.uItemState & CDIS_SELECTED) != 0 ||
                                     (HTREEITEM)cd->nmcd.dwItemSpec == TreeView_GetSelection(g_tree);
                    cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS | CDIS_HOT);
                    cd->clrText = Theme().text;
                    cd->clrTextBk = sel ? Theme().selFill : Theme().bg;
                    return CDRF_DODEFAULT;
                }
                return CDRF_DODEFAULT;
            }
            if (nh->code == TVN_KEYDOWN && ((NMTVKEYDOWN*)lp)->wVKey == VK_RETURN) {
                PostMessageW(hwnd, WM_APP_ACTIVATE, 0, (LPARAM)TreeView_GetSelection(g_tree));
                return 0;
            }
            if (nh->code == TVN_ITEMEXPANDEDW) {  // (from the keyboard)
                auto* tv = (NMTREEVIEWW*)lp;
                for (const auto& n : g_nodes)
                    if (n.item == tv->itemNew.hItem) {
                        if (tv->action & TVE_EXPAND) g_open.insert(n.hwnd);
                        else g_open.erase(n.hwnd);
                    }
                return 0;
            }
            break;
        }
        case WM_SETFOCUS:
            if (g_tree) SetFocus(g_tree);
            return 0;
        case WM_CONTEXTMENU: {
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, IDM_WINDOWLIST_TOPMOST, T("menu.windowlisttopmost").c_str());
            UpdateMenuChecks(m);
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (pt.x == -1 && pt.y == -1) {
                pt = {0, 0};
                ClientToScreen(hwnd, &pt);
            }
            const int id = (int)TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(m);
            if (id) HandleCommonCommand(hwnd, id);
            return 0;
        }
        case WM_EXITSIZEMOVE:
            Remember();
            return 0;
        case WM_APP_SETTINGS:  // a theme change (other settings: nothing to draw again)
            if (GetPropW(hwnd, L"spiviewer64.Theme") != (HANDLE)(INT_PTR)(Theme().dark ? 2 : 1)) ApplyTheme();
            return 0;
        case WM_CLOSE:  // the "×" of the list turns [現在のウインドウ一覧を表示する] off
            g_settings.showWindowList = false;
            Remember();
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kRefreshTimer);
            if (g_tip) DestroyWindow(g_tip);
            g_wl = g_tree = g_tip = nullptr;
            g_tipItem = nullptr;
            g_nodes.clear();
            if (g_images) ImageList_Destroy(g_images);
            g_images = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Default place: the right edge of the main display's work area, its whole height.
RECT DefaultRect() {
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT wa = mi.rcWork;
    const int w = std::min<int>(DpiScale(280), (wa.right - wa.left) / 2);
    return RECT{wa.right - w, wa.top, wa.right, wa.bottom};
}

void Create() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = g_hInst;
        wc.hIcon = g_appIcon;
        wc.hIconSm = g_appIconSm;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    RECT r = DefaultRect();
    if (g_settings.windowListPos && g_settings.windowListW > 0 && g_settings.windowListH > 0) {
        const RECT saved = {g_settings.windowListX, g_settings.windowListY, g_settings.windowListX + g_settings.windowListW,
                            g_settings.windowListY + g_settings.windowListH};
        if (RectOnDisplays(saved, DpiScale(8))) r = saved;  // (a display that is gone: the default place)
    }
    // An ordinary caption with spiviewer64's icon, "<title> - spiviewer64"; owned by a hidden window, so that it has
    // no button on the taskbar. WS_EX_NOACTIVATE: a click on the list leaves the focus where it is (then the
    // window clicked in the list can be brought to the front at once); it is moved, sized and closed as usual.
    if (!g_owner) g_owner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, g_hInst, nullptr);
    const std::wstring title = T("wl.title") + L" - " APP_NAME;
    g_wl = CreateWindowExW(WS_EX_NOACTIVATE | (g_settings.windowListTopmost ? WS_EX_TOPMOST : 0), kClass, title.c_str(),
                           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN, r.left, r.top,
                           r.right - r.left, r.bottom - r.top, g_owner, nullptr, g_hInst, nullptr);
    if (!g_wl) return;
    Refresh();
    ShowWindow(g_wl, SW_SHOWNOACTIVATE);
}

}  // namespace

bool IsWindowListWindow(HWND h) { return h && h == g_wl; }

void WindowListRaise() {
    if (g_wl && !g_settings.windowListTopmost) PostMessageW(g_wl, WM_APP_RAISE, 0, 0);
}

void WindowListUpdate() {
    if (!g_settings.showWindowList) {
        if (g_wl) {
            Remember();
            DestroyWindow(g_wl);
        }
        return;
    }
    if (!g_wl) Create();
    if (g_wl)
        SetWindowPos(g_wl, g_settings.windowListTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
