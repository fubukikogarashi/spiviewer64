// Catalog icons, loaded from the icon resources (res/*.ico, editable; see tools/make_icons.py).
// Colors from the INI ([Display]):
//   FolderColor  -> res/folder_<color>.ico (+ folder_<color>_open.ico for the selected folder in
//                   the folder tree)
//   ArchiveColor -> res/archive_<color>.ico     SpzColor -> res/spz_<color>.ico
//   res/file.ico: files that cannot be opened
// Each .ico holds several sizes; Windows picks the one closest to the size asked for.
#include "app.h"
#include <commctrl.h>
#include <map>

namespace {

std::map<std::pair<int, int>, HICON> g_icons;  // (resource id, size) -> icon
HIMAGELIST g_treeList = nullptr;
std::map<std::wstring, int> g_treeRoots;  // drive / share root -> index in g_treeList

}  // namespace

HICON ResourceIcon(int id, int size) {
    if (size <= 0) return nullptr;
    auto key = std::make_pair(id, size);
    auto it = g_icons.find(key);
    if (it != g_icons.end()) return it->second;
    HICON ico = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(id), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    g_icons[key] = ico;  // nullptr is remembered too (callers fall back to the Windows icons)
    return ico;
}

HICON FolderColorIcon(int size, bool open) {
    const int c = std::max(0, std::min(g_settings.folderColor, ICON_COLOR_COUNT - 1));
    return ResourceIcon((open ? IDI_FOLDER_OPEN_BASE : IDI_FOLDER_BASE) + c, size);  // nullptr -> Windows' icon
}

HICON ArchiveIcon(int size) {
    return ResourceIcon(IDI_ARCHIVE_BASE + std::max(0, std::min(g_settings.archiveColor, ICON_COLOR_COUNT - 1)), size);
}
HICON SpzIcon(int size) { return ResourceIcon(IDI_SPZ_BASE + std::max(0, std::min(g_settings.spzColor, ICON_COLOR_COUNT - 1)), size); }

// Image list for folder trees in the chosen color: 0 = folder, 1 = open (selected) folder, then drive icons.
HIMAGELIST FolderTreeImageList() {
    if (!g_treeList) {
        int s = GetSystemMetrics(SM_CXSMICON);
        HICON closed = FolderColorIcon(s, false), open = FolderColorIcon(s, true);
        if (!closed || !open) return nullptr;  // fall back to the system icons
        g_treeList = ImageList_Create(s, s, ILC_COLOR32 | ILC_MASK, 8, 8);
        if (!g_treeList) return nullptr;
        if (ImageList_AddIcon(g_treeList, closed) != 0 || ImageList_AddIcon(g_treeList, open) != 1) {
            ImageList_Destroy(g_treeList);
            g_treeList = nullptr;
            return nullptr;
        }
    }
    return g_treeList;
}

int FolderTreeRootIcon(const std::wstring& root) {
    if (!FolderTreeImageList()) return 0;
    auto it = g_treeRoots.find(root);
    if (it != g_treeRoots.end()) return it->second;
    SHFILEINFOW sfi = {};
    int idx = 0;
    if (SHGetFileInfoW(root.c_str(), 0, &sfi, sizeof sfi, SHGFI_ICON | SHGFI_SMALLICON) && sfi.hIcon) {
        idx = ImageList_AddIcon(g_treeList, sfi.hIcon);
        DestroyIcon(sfi.hIcon);
        if (idx < 0) idx = 0;
    }
    g_treeRoots[root] = idx;
    return idx;
}
