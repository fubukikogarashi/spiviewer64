// Folder tree pane shown at the left of a catalog window
#include "app.h"
#include <algorithm>
#include <commctrl.h>
#include <uxtheme.h>

namespace {

const wchar_t* kPropBold = L"spiviewer64.TreeBold";   // HTREEITEM shown in bold (the open folder)
const wchar_t* kPropSync = L"spiviewer64.TreeSync";   // non-zero while selecting programmatically

const std::wstring* ItemPath(HWND tree, HTREEITEM h) {
    TVITEMW it = {};
    it.mask = TVIF_PARAM;
    it.hItem = h;
    if (!TreeView_GetItem(tree, &it)) return nullptr;
    return (const std::wstring*)it.lParam;
}

int FolderIcon(bool open) {
    if (FolderTreeImageList()) return open ? 1 : 0;  // folders in the [Display] FolderColor color
    SHFILEINFOW sfi = {};
    SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof sfi,
                   SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON | (open ? SHGFI_OPENICON : 0));
    return sfi.iIcon;
}

HTREEITEM Insert(HWND tree, HTREEITEM parent, const std::wstring& path, const std::wstring& label, int icon,
                 int iconOpen) {
    TVINSERTSTRUCTW ins = {};
    ins.hParent = parent;
    ins.hInsertAfter = TVI_LAST;
    ins.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_CHILDREN | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
    ins.item.pszText = const_cast<LPWSTR>(label.c_str());
    ins.item.lParam = (LPARAM) new std::wstring(path);
    ins.item.cChildren = 1;  // real children are listed when the item is expanded
    ins.item.iImage = icon;
    ins.item.iSelectedImage = iconOpen;
    return TreeView_InsertItem(tree, &ins);
}

HTREEITEM InsertRoot(HWND tree, const std::wstring& root) {
    SHFILEINFOW sfi = {};
    std::wstring label = root;
    int icon = FolderIcon(false);
    if (SHGetFileInfoW(root.c_str(), 0, &sfi, sizeof sfi, SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_DISPLAYNAME)) {
        icon = sfi.iIcon;
        if (sfi.szDisplayName[0]) label = sfi.szDisplayName;
    }
    if (FolderTreeImageList()) icon = FolderTreeRootIcon(root);  // own image list: drive icon copied into it
    return Insert(tree, TVI_ROOT, root, label, icon, icon);
}

// Lists the sub folders of an item (once, when it is first expanded).
void Populate(HWND tree, HTREEITEM h) {
    const std::wstring* p = ItemPath(tree, h);
    if (!p) return;
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(JoinPath(*p, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories,
                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            names.push_back(fd.cFileName);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    std::sort(names.begin(), names.end(),
              [](const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
    int ic = FolderIcon(false), io = FolderIcon(true);
    for (const auto& n : names) Insert(tree, h, JoinPath(*p, n), n, ic, io);
    if (names.empty()) {
        TVITEMW it = {};
        it.mask = TVIF_CHILDREN;
        it.hItem = h;
        it.cChildren = 0;
        TreeView_SetItem(tree, &it);
    }
}

HTREEITEM FindChild(HWND tree, HTREEITEM parent, const std::wstring& path) {
    for (HTREEITEM c = parent ? TreeView_GetChild(tree, parent) : TreeView_GetRoot(tree); c;
         c = TreeView_GetNextSibling(tree, c)) {
        const std::wstring* p = ItemPath(tree, c);
        if (p && _wcsicmp(StripSlash(*p).c_str(), StripSlash(path).c_str()) == 0) return c;
    }
    return nullptr;
}

void SetBold(HWND tree, HTREEITEM h, bool bold) {
    if (!h) return;
    TVITEMW it = {};
    it.mask = TVIF_STATE;
    it.hItem = h;
    it.stateMask = TVIS_BOLD;
    it.state = bold ? TVIS_BOLD : 0;
    TreeView_SetItem(tree, &it);
}

}  // namespace

HWND FolderTreeCreate(HWND parent) {
    HWND tree = CreateWindowExW(0, WC_TREEVIEWW, L"",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT |
                                    TVS_SHOWSELALWAYS,
                                0, 0, 100, 100, parent, (HMENU)(INT_PTR)1, g_hInst, nullptr);
    if (!tree) return nullptr;
    SendMessageW(tree, WM_SETFONT, (WPARAM)g_treeFont, FALSE);  // [Font] TreeFont / TreeFontSize
    SHFILEINFOW sfi = {};
    HIMAGELIST il = FolderTreeImageList();  // colored folders ([Display] FolderColor), else the system list
    if (!il) il = (HIMAGELIST)SHGetFileInfoW(L"C:\\", 0, &sfi, sizeof sfi, SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    if (il) TreeView_SetImageList(tree, il, TVSIL_NORMAL);
    wchar_t drives[512] = {0};
    DWORD n = GetLogicalDriveStringsW(511, drives);
    for (wchar_t* d = drives; n && *d; d += wcslen(d) + 1) {
        UINT type = GetDriveTypeW(d);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) continue;
        InsertRoot(tree, d);
    }
    FolderTreeApplyTheme(tree);
    return tree;
}

void FolderTreeApplyTheme(HWND tree) {
    const ThemeColors& tc = Theme();
    SetWindowTheme(tree, tc.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    TreeView_SetBkColor(tree, tc.bg);
    TreeView_SetTextColor(tree, tc.text);
    TreeView_SetLineColor(tree, tc.frame);
    InvalidateRect(tree, nullptr, TRUE);
}

// Expands the tree down to `dir`, selects it and shows it in bold.
void FolderTreeSync(HWND tree, const std::wstring& dirIn) {
    std::wstring dir = StripSlash(dirIn);
    if (dir.empty()) return;
    std::wstring root, rest;
    if (dir.size() >= 2 && dir[1] == L':') {
        root = dir.substr(0, 2) + L"\\";
        rest = dir.size() > 3 ? dir.substr(3) : std::wstring();
    } else if (dir.compare(0, 2, L"\\\\") == 0) {  // \\server\share\...
        size_t a = dir.find(L'\\', 2);
        size_t b = a == std::wstring::npos ? std::wstring::npos : dir.find(L'\\', a + 1);
        root = b == std::wstring::npos ? dir : dir.substr(0, b);
        rest = b == std::wstring::npos ? std::wstring() : dir.substr(b + 1);
    } else {
        return;
    }
    SetPropW(tree, kPropSync, (HANDLE)1);
    HTREEITEM cur = FindChild(tree, nullptr, root);
    if (!cur) cur = InsertRoot(tree, root);
    std::wstring path = root;
    size_t s = 0;
    while (cur && s < rest.size()) {
        size_t e = rest.find_first_of(L"\\/", s);
        if (e == std::wstring::npos) e = rest.size();
        std::wstring comp = rest.substr(s, e - s);
        s = e + 1;
        if (comp.empty()) continue;
        path = JoinPath(path, comp);
        TreeView_Expand(tree, cur, TVE_EXPAND);
        HTREEITEM next = FindChild(tree, cur, path);
        if (!next) next = Insert(tree, cur, path, comp, FolderIcon(false), FolderIcon(true));  // e.g. hidden folder
        cur = next;
    }
    if (cur) {
        SetBold(tree, (HTREEITEM)GetPropW(tree, kPropBold), false);
        SetBold(tree, cur, true);
        SetPropW(tree, kPropBold, (HANDLE)cur);
        TreeView_SelectItem(tree, cur);
        TreeView_EnsureVisible(tree, cur);
    }
    RemovePropW(tree, kPropSync);
}

// Colors items ourselves so the open folder stays clearly highlighted in both themes,
// even when the tree does not have the focus.
bool FolderTreeCustomDraw(HWND tree, NMHDR* nm, LRESULT* result) {
    if (nm->code != NM_CUSTOMDRAW) return false;
    NMTVCUSTOMDRAW* cd = (NMTVCUSTOMDRAW*)nm;
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            *result = CDRF_NOTIFYITEMDRAW;
            return true;
        case CDDS_ITEMPREPAINT: {
            const ThemeColors& tc = Theme();
            HTREEITEM h = (HTREEITEM)cd->nmcd.dwItemSpec;
            bool current = h == (HTREEITEM)GetPropW(tree, kPropBold);
            bool selected = (cd->nmcd.uItemState & CDIS_SELECTED) != 0;
            if (current || selected) {
                cd->clrText = tc.text;
                cd->clrTextBk = tc.selFill;
                cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS);
            } else {
                cd->clrText = tc.text;
                cd->clrTextBk = tc.bg;
            }
            *result = CDRF_DODEFAULT;
            return true;
        }
    }
    *result = CDRF_DODEFAULT;
    return true;
}

// Returns true when the user picked a folder; *path receives it, *byKeyboard tells how.
bool FolderTreeNotify(HWND tree, NMHDR* nm, std::wstring* path, bool* byKeyboard) {
    switch (nm->code) {
        case TVN_ITEMEXPANDINGW: {
            NMTREEVIEWW* tv = (NMTREEVIEWW*)nm;
            if (tv->action == TVE_EXPAND && !(tv->itemNew.state & TVIS_EXPANDEDONCE) &&
                !TreeView_GetChild(tree, tv->itemNew.hItem)) {
                HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
                Populate(tree, tv->itemNew.hItem);
                SetCursor(old);
            }
            return false;
        }
        case TVN_DELETEITEMW: {
            NMTREEVIEWW* tv = (NMTREEVIEWW*)nm;
            delete (std::wstring*)tv->itemOld.lParam;
            return false;
        }
        case TVN_SELCHANGEDW: {
            NMTREEVIEWW* tv = (NMTREEVIEWW*)nm;
            if (GetPropW(tree, kPropSync) || !tv->itemNew.hItem) return false;
            if (tv->action != TVC_BYMOUSE && tv->action != TVC_BYKEYBOARD) return false;
            const std::wstring* p = ItemPath(tree, tv->itemNew.hItem);
            if (!p) return false;
            *path = *p;
            *byKeyboard = tv->action == TVC_BYKEYBOARD;
            return true;
        }
    }
    return false;
}

namespace {

// Collapses the expanded descendants of `parent` (children before parents), except the items in `keep`.
void CollapseBelow(HWND tree, HTREEITEM parent, const std::vector<HTREEITEM>& keep) {
    for (HTREEITEM c = parent ? TreeView_GetChild(tree, parent) : TreeView_GetRoot(tree); c;
         c = TreeView_GetNextSibling(tree, c)) {
        if (!(TreeView_GetItemState(tree, c, TVIS_EXPANDED) & TVIS_EXPANDED)) continue;
        CollapseBelow(tree, c, keep);
        if (std::find(keep.begin(), keep.end(), c) == keep.end()) TreeView_Expand(tree, c, TVE_COLLAPSE);
    }
}

}  // namespace

void FolderTreeCollapse(HWND tree, bool keepCurrent) {
    HTREEITEM cur = (HTREEITEM)GetPropW(tree, kPropBold);
    std::vector<HTREEITEM> keep;
    if (keepCurrent)
        for (HTREEITEM h = cur; h; h = TreeView_GetParent(tree, h)) keep.push_back(h);
    SetPropW(tree, kPropSync, (HANDLE)1);  // selection changes made by collapsing do not open folders
    SendMessageW(tree, WM_SETREDRAW, FALSE, 0);
    CollapseBelow(tree, nullptr, keep);
    // collapsing a parent of the open folder moves the selection there; show no selection then
    if (cur && TreeView_GetSelection(tree) != cur) TreeView_SelectItem(tree, nullptr);
    SendMessageW(tree, WM_SETREDRAW, TRUE, 0);
    if (keepCurrent && cur) TreeView_EnsureVisible(tree, cur);
    else TreeView_EnsureVisible(tree, TreeView_GetRoot(tree));
    RemovePropW(tree, kPropSync);
    InvalidateRect(tree, nullptr, TRUE);
}

bool FolderTreeHitsItem(HWND tree, POINT pt) {
    TVHITTESTINFO ht = {};
    ht.pt = pt;
    ScreenToClient(tree, &ht.pt);
    return TreeView_HitTest(tree, &ht) && (ht.flags & (TVHT_ONITEM | TVHT_ONITEMBUTTON));
}

std::wstring FolderTreePathAt(HWND tree, POINT pt) {
    TVHITTESTINFO ht = {};
    ht.pt = pt;
    ScreenToClient(tree, &ht.pt);
    HTREEITEM h = TreeView_HitTest(tree, &ht);
    if (!h || !(ht.flags & TVHT_ONITEM)) return std::wstring();
    const std::wstring* path = ItemPath(tree, h);
    return path ? *path : std::wstring();
}
