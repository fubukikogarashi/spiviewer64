// Light / dark theme support
//  - colors for everything spiviewer64 paints itself
//  - dark title bar (DWM), dark scroll bars and popup menus (uxtheme, Windows 10 1903+)
//  - dark menu bar (owner drawing through the undocumented WM_UAHDRAWMENU* messages)
#include "app.h"
#include <dwmapi.h>
#include <uxtheme.h>

namespace {

enum PreferredAppMode { AppModeDefault = 0, AppModeAllowDark = 1, AppModeForceDark = 2, AppModeForceLight = 3 };
typedef PreferredAppMode(WINAPI* PFN_SetPreferredAppMode)(PreferredAppMode);
typedef bool(WINAPI* PFN_AllowDarkModeForWindow)(HWND, bool);
typedef void(WINAPI* PFN_FlushMenuThemes)();
typedef void(WINAPI* PFN_RefreshImmersiveColorPolicyState)();

PFN_SetPreferredAppMode pSetPreferredAppMode = nullptr;
PFN_AllowDarkModeForWindow pAllowDarkModeForWindow = nullptr;
PFN_FlushMenuThemes pFlushMenuThemes = nullptr;
PFN_RefreshImmersiveColorPolicyState pRefreshPolicy = nullptr;
DWORD g_build = 0;

ThemeColors g_colors;
bool g_dark = false;
HBRUSH g_menuBg = nullptr, g_menuHot = nullptr;

const ThemeColors kLight = {
    false,
    RGB(0xFF, 0xFF, 0xFF),  // bg
    RGB(0x1A, 0x1A, 0x1A),  // text
    RGB(0x6B, 0x6B, 0x6B),  // subtext
    RGB(0xCC, 0xE4, 0xF7),  // selFill
    RGB(0x99, 0xD1, 0xFF),  // selBorder
    RGB(0xD2, 0xD2, 0xD2),  // frame
    RGB(0xC8, 0x3C, 0x3C),  // error
    RGB(0xEC, 0xEC, 0xEC),  // imageBg
    RGB(0x40, 0x40, 0x40),  // imageText
    RGB(0xF9, 0xF9, 0xF9),  // menuBg
    RGB(0x1A, 0x1A, 0x1A),  // menuText
    RGB(0xE5, 0xE5, 0xE5),  // menuHot
    RGB(0xA0, 0xA0, 0xA0),  // menuDisabled
};

const ThemeColors kDark = {
    true,
    RGB(0x20, 0x20, 0x20),  // bg
    RGB(0xE6, 0xE6, 0xE6),  // text
    RGB(0x9A, 0x9A, 0x9A),  // subtext
    RGB(0x26, 0x4F, 0x78),  // selFill
    RGB(0x3D, 0x7F, 0xBF),  // selBorder
    RGB(0x4A, 0x4A, 0x4A),  // frame
    RGB(0xFF, 0x7B, 0x7B),  // error
    RGB(0x18, 0x18, 0x18),  // imageBg
    RGB(0xDC, 0xDC, 0xDC),  // imageText
    RGB(0x2B, 0x2B, 0x2B),  // menuBg
    RGB(0xE6, 0xE6, 0xE6),  // menuText
    RGB(0x41, 0x41, 0x41),  // menuHot
    RGB(0x80, 0x80, 0x80),  // menuDisabled
};

bool SystemUsesDark() {
    DWORD v = 1, cb = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &cb) != ERROR_SUCCESS)
        return false;
    return v == 0;
}

void RebuildBrushes() {
    if (g_menuBg) DeleteObject(g_menuBg);
    if (g_menuHot) DeleteObject(g_menuHot);
    g_menuBg = CreateSolidBrush(g_colors.menuBg);
    g_menuHot = CreateSolidBrush(g_colors.menuHot);
}

// --- undocumented menu bar drawing messages -------------------------------
const UINT WM_UAHDRAWMENU = 0x0091;
const UINT WM_UAHDRAWMENUITEM = 0x0092;

typedef union {
    struct { DWORD cx, cy; } rgsizeBar[2];
    struct { DWORD cx, cy; } rgsizePopup[4];
} UAHMENUITEMMETRICS;
typedef struct {
    DWORD rgcx[4];
    DWORD fUpdateMaxWidths : 2;
} UAHMENUPOPUPMETRICS;
typedef struct {
    HMENU hmenu;
    HDC hdc;
    DWORD dwFlags;
} UAHMENU;
typedef struct {
    int iPosition;
    UAHMENUITEMMETRICS umim;
    UAHMENUPOPUPMETRICS umpm;
} UAHMENUITEM;
typedef struct {
    DRAWITEMSTRUCT dis;
    UAHMENU um;
    UAHMENUITEM umi;
} UAHDRAWMENUITEM;

// Paints over the 1px light line Windows draws between the menu bar and the client area.
void DrawMenuBottomLine(HWND hwnd) {
    if (!GetMenu(hwnd)) return;
    RECT rcClient, rcWindow;
    GetClientRect(hwnd, &rcClient);
    MapWindowPoints(hwnd, nullptr, (POINT*)&rcClient, 2);
    GetWindowRect(hwnd, &rcWindow);
    OffsetRect(&rcClient, -rcWindow.left, -rcWindow.top);
    RECT line = rcClient;
    line.bottom = line.top;
    line.top--;
    HDC dc = GetWindowDC(hwnd);
    FillRect(dc, &line, g_menuBg);
    ReleaseDC(hwnd, dc);
}

}  // namespace

const ThemeColors& Theme() { return g_colors; }

void ThemeInit() {
    typedef void(WINAPI * PFN_RtlGetNtVersionNumbers)(LPDWORD, LPDWORD, LPDWORD);
    auto rtl = (PFN_RtlGetNtVersionNumbers)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetNtVersionNumbers");
    if (rtl) {
        DWORD major = 0, minor = 0, build = 0;
        rtl(&major, &minor, &build);
        g_build = build & 0x0FFFFFFF;
    }
    // The ordinals below are stable since Windows 10 1903 (build 18362).
    if (g_build >= 18362) {
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) {
            pRefreshPolicy = (PFN_RefreshImmersiveColorPolicyState)GetProcAddress(ux, MAKEINTRESOURCEA(104));
            pAllowDarkModeForWindow = (PFN_AllowDarkModeForWindow)GetProcAddress(ux, MAKEINTRESOURCEA(133));
            pSetPreferredAppMode = (PFN_SetPreferredAppMode)GetProcAddress(ux, MAKEINTRESOURCEA(135));
            pFlushMenuThemes = (PFN_FlushMenuThemes)GetProcAddress(ux, MAKEINTRESOURCEA(136));
        }
    }
    ThemeRefresh();
}

bool ThemeRefresh() {
    bool dark = g_settings.themeMode == THEME_DARK || (g_settings.themeMode == THEME_SYSTEM && SystemUsesDark());
    bool changed = (dark != g_dark) || !g_menuBg;
    g_dark = dark;
    g_colors = dark ? kDark : kLight;
    if (changed) {
        RebuildBrushes();
        if (pSetPreferredAppMode) pSetPreferredAppMode(dark ? AppModeForceDark : AppModeForceLight);
        if (pRefreshPolicy) pRefreshPolicy();
        if (pFlushMenuThemes) pFlushMenuThemes();
    }
    return changed;
}

// Done only when the window does not have this theme yet (the frame and the menu bar are not drawn again
// for every change of a setting). Returns whether it was done.
bool ThemeApplyWindow(HWND hwnd) {
    const wchar_t* kProp = L"spiviewer64.Theme";
    const HANDLE want = (HANDLE)(INT_PTR)(g_dark ? 2 : 1);
    if (GetPropW(hwnd, kProp) == want) return false;
    SetPropW(hwnd, kProp, want);
    if (pAllowDarkModeForWindow) pAllowDarkModeForWindow(hwnd, g_dark);
    BOOL v = g_dark ? TRUE : FALSE;
    // DWMWA_USE_IMMERSIVE_DARK_MODE: 20 (20H1+), 19 on older Windows 10 builds
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &v, sizeof v))) DwmSetWindowAttribute(hwnd, 19, &v, sizeof v);
    SetWindowTheme(hwnd, g_dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);  // scroll bars
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (GetMenu(hwnd)) DrawMenuBar(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool ThemeHandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    switch (msg) {
        case WM_SETTINGCHANGE:
            if (lp && lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet") == 0 && g_settings.themeMode == THEME_SYSTEM) {
                if (ThemeRefresh()) BroadcastSettingsChanged();
            }
            return false;
        case WM_UAHDRAWMENU: {
            if (!g_dark) return false;
            UAHMENU* um = (UAHMENU*)lp;
            MENUBARINFO mbi = {sizeof mbi};
            if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return false;
            RECT rcWindow;
            GetWindowRect(hwnd, &rcWindow);
            RECT rc = mbi.rcBar;
            OffsetRect(&rc, -rcWindow.left, -rcWindow.top);
            FillRect(um->hdc, &rc, g_menuBg);
            *result = TRUE;
            return true;
        }
        case WM_UAHDRAWMENUITEM: {
            if (!g_dark) return false;
            UAHDRAWMENUITEM* di = (UAHDRAWMENUITEM*)lp;
            wchar_t text[256] = {0};
            MENUITEMINFOW mii = {sizeof mii};
            mii.fMask = MIIM_STRING;
            mii.dwTypeData = text;
            mii.cch = 255;
            GetMenuItemInfoW(di->um.hmenu, di->umi.iPosition, TRUE, &mii);
            UINT st = di->dis.itemState;
            bool hot = (st & (ODS_HOTLIGHT | ODS_SELECTED)) != 0;
            bool disabled = (st & (ODS_INACTIVE | ODS_DISABLED | ODS_GRAYED)) != 0;
            FillRect(di->um.hdc, &di->dis.rcItem, hot ? g_menuHot : g_menuBg);
            SetBkMode(di->um.hdc, TRANSPARENT);
            SetTextColor(di->um.hdc, disabled && !hot ? g_colors.menuDisabled : g_colors.menuText);
            UINT fmt = DT_CENTER | DT_SINGLELINE | DT_VCENTER;
            if (st & ODS_NOACCEL) fmt |= DT_HIDEPREFIX;
            DrawTextW(di->um.hdc, text, -1, &di->dis.rcItem, fmt);
            *result = TRUE;
            return true;
        }
        case WM_NCPAINT:
        case WM_NCACTIVATE:
            if (!g_dark || !GetMenu(hwnd)) return false;
            *result = DefWindowProcW(hwnd, msg, wp, lp);
            DrawMenuBottomLine(hwnd);
            return true;
    }
    return false;
}
